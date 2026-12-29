#include "Project.h"

#include "Json.h"
#include "Sha256.h"
#include "../parse/Helper.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>

#ifndef _WIN32
#include <climits>
#include <dirent.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#else
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <process.h>
#include <sys/stat.h>
#include <windows.h>
#include <filesystem>
#endif

namespace build {

const TargetSpec* ProjectConfig::find(const std::string& name) const {
    for (const TargetSpec& t : targets) {
        if (t.name == name) return &t;
    }
    return nullptr;
}

namespace {

// ---------- 基础工具 ----------

[[noreturn]] void fail(const std::string& message) { throw std::runtime_error(message); }

// 错误说明：原因与处理方法，附在错误消息后面的两行。
std::string note(const std::string& reason, const std::string& action) {
    return "\n  原因: " + reason + "\n  处理: " + action;
}

#ifdef _WIN32

// Windows 内部统一用 "/" 表示路径分隔符，避免各处混用两种分隔符。
std::string slashPath(std::string path) {
    for (char& c : path) {
        if (c == '\\') c = '/';
    }
    return path;
}

// 某些 Windows 文件系统 API 会返回 \\?\C:\... 形式的扩展路径；内部保存时去掉前缀。
std::string stripExtendedPrefix(std::string path) {
    if (path.rfind("\\\\?\\UNC\\", 0) == 0) return "//" + path.substr(8);
    if (path.rfind("\\\\?\\", 0) == 0) return path.substr(4);
    return path;
}

// CreateProcess 的命令行转义规则：反斜杠只在引号前特殊处理。
std::string quoteWindowsArgument(const std::string& argument) {
    if (argument.empty()) return "\"\"";
    if (argument.find_first_of(" \t\n\v\"") == std::string::npos) return argument;
    std::string quoted = "\"";
    size_t backslashes = 0;
    for (char c : argument) {
        if (c == '\\') {
            ++backslashes;
            continue;
        }
        if (c == '"') {
            quoted.append(backslashes * 2 + 1, '\\');
            quoted.push_back('"');
            backslashes = 0;
            continue;
        }
        quoted.append(backslashes, '\\');
        backslashes = 0;
        quoted.push_back(c);
    }
    quoted.append(backslashes * 2, '\\');
    quoted.push_back('"');
    return quoted;
}

bool isDirectory(const std::string& path) {
    std::error_code ec;
    return std::filesystem::is_directory(std::filesystem::path(path), ec);
}

bool isRegularFile(const std::string& path) {
    std::error_code ec;
    return std::filesystem::is_regular_file(std::filesystem::path(path), ec);
}

std::string currentDirectory() {
    std::error_code ec;
    const std::filesystem::path cwd = std::filesystem::current_path(ec);
    if (ec) fail("无法获取当前目录");
    return slashPath(cwd.string());
}

std::string joinPath(const std::string& base, const std::string& rel) {
    if (!rel.empty() && (rel[0] == '/' || rel[0] == '\\')) return slashPath(rel);
    if (rel.size() >= 2 && rel[1] == ':') return slashPath(rel);   // 盘符绝对路径
    if (base.empty()) return rel;
    if (rel.empty()) return base;
    if (base.back() == '/' || base.back() == '\\') return base + rel;
    return base + "/" + rel;
}

// 词法规范化：去掉 "." 与多余的 "/"，消解 ".."。不访问文件系统。
std::string normalizePath(const std::string& path) {
    std::string normalized = slashPath(path);
    const std::filesystem::path result =
        std::filesystem::path(normalized).lexically_normal();
    normalized = slashPath(result.string());
    while (normalized.size() > 1 && normalized.back() == '/' &&
           !(normalized.size() == 3 && normalized[1] == ':')) {
        normalized.pop_back();
    }
    if (normalized.empty()) normalized = ".";
    return normalized;
}

std::string absolutePath(const std::string& base, const std::string& rel) {
    return normalizePath(joinPath(base, rel));
}

std::string canonicalPath(const std::string& path) {
    std::error_code ec;
    const std::filesystem::path resolved =
        std::filesystem::canonical(std::filesystem::path(path), ec);
    if (!ec) return slashPath(stripExtendedPrefix(resolved.string()));
    return normalizePath(path);
}

std::string parentPath(const std::string& path) {
    std::string p = slashPath(path);
    while (p.size() > 1 && p.back() == '/' && !(p.size() == 3 && p[1] == ':')) p.pop_back();
    if (p.size() > 2 && p[0] == '/' && p[1] == '/') {
        // UNC 根 \\server\share 的父目录是它自己。
        const size_t serverEnd = p.find('/', 2);
        if (serverEnd == std::string::npos) return p;
        const size_t shareEnd = p.find('/', serverEnd + 1);
        if (shareEnd == std::string::npos) return p;
    }
    const size_t slash = p.find_last_of('/');
    if (slash == std::string::npos) return ".";
    if (slash == 0) return "/";
    if (slash == 2 && p[1] == ':') return p.substr(0, 3);   // C:/
    return p.substr(0, slash);
}

#else

bool isDirectory(const std::string& path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool isRegularFile(const std::string& path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

std::string currentDirectory() {
    char buf[PATH_MAX];
    if (!getcwd(buf, sizeof buf)) fail("无法获取当前目录");
    return buf;
}

std::string joinPath(const std::string& base, const std::string& rel) {
    if (!rel.empty() && rel[0] == '/') return rel;
    if (base.empty()) return rel;
    if (rel.empty()) return base;
    return base + "/" + rel;
}

// 词法规范化：去掉 "." 与多余的 "/"，消解 ".."。不访问文件系统。
std::string normalizePath(const std::string& path) {
    bool absolute = !path.empty() && path[0] == '/';
    std::vector<std::string> parts;
    size_t start = 0;
    while (start <= path.size()) {
        size_t end = path.find('/', start);
        if (end == std::string::npos) end = path.size();
        std::string part = path.substr(start, end - start);
        start = end + 1;
        if (part.empty() || part == ".") continue;
        if (part == "..") {
            if (!parts.empty() && parts.back() != "..") parts.pop_back();
            else if (!absolute) parts.push_back("..");
            continue;
        }
        parts.push_back(part);
    }
    std::string out = absolute ? "/" : "";
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) out += "/";
        out += parts[i];
    }
    if (out.empty()) out = ".";
    return out;
}

std::string absolutePath(const std::string& base, const std::string& rel) {
    return normalizePath(joinPath(base, rel));
}

std::string canonicalPath(const std::string& path) {
    char buf[PATH_MAX];
    if (realpath(path.c_str(), buf)) return buf;
    return normalizePath(path);
}

std::string parentPath(const std::string& path) {
    size_t slash = path.find_last_of('/');
    if (slash == std::string::npos) return ".";
    if (slash == 0) return "/";
    return path.substr(0, slash);
}

#endif

bool isInside(const std::string& root, const std::string& path) {
    if (path.size() <= root.size() || path.compare(0, root.size(), root) != 0) return false;
    // 根目录本身以 "/" 结尾（POSIX 的 "/"、Windows 的 "C:/"）时，前缀即代表包含。
    if (!root.empty() && root.back() == '/') return true;
    return path[root.size()] == '/';
}

bool readFile(const std::string& path, std::string& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::ostringstream buffer;
    buffer << f.rdbuf();
    out = buffer.str();
    return true;
}

unsigned long processId() {
#ifdef _WIN32
    return static_cast<unsigned long>(_getpid());
#else
    return static_cast<unsigned long>(getpid());
#endif
}

bool replacePath(const std::string& from, const std::string& to) {
#ifdef _WIN32
    return MoveFileExA(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
#else
    return std::rename(from.c_str(), to.c_str()) == 0;
#endif
}

void writeFileAtomic(const std::string& path, const std::string& text) {
    // 固定的 .tmp 名字在并发构建下会互相截断：用 pid + 序号保证每次写入独占临时文件。
    static unsigned long sequence = 0;
    const std::string temp = path + ".tmp." + std::to_string(processId()) + "." +
                             std::to_string(sequence++);
    {
        std::ofstream f(temp, std::ios::binary | std::ios::trunc);
        if (!f) fail("无法写入 " + path);
        f.write(text.data(), static_cast<std::streamsize>(text.size()));
        if (!f) {
            std::remove(temp.c_str());
            fail("无法写入 " + path);
        }
    }
    if (!replacePath(temp, path)) {
        std::remove(temp.c_str());
        fail("无法写入 " + path);
    }
}

void makeDirs(const std::string& path) {
    if (path.empty() || isDirectory(path)) return;
#ifdef _WIN32
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path), ec);
    if (ec && !isDirectory(path)) fail("无法创建目录: " + path);
#else
    makeDirs(parentPath(path));
    if (mkdir(path.c_str(), 0755) != 0 && errno != EEXIST) fail("无法创建目录: " + path);
#endif
}

std::vector<std::string> listDirectory(const std::string& path) {
    std::vector<std::string> names;
#ifdef _WIN32
    std::error_code ec;
    std::filesystem::directory_iterator it(std::filesystem::path(path), ec);
    if (ec) fail("无法读取目录: " + path);
    const std::filesystem::directory_iterator end;
    while (it != end) {
        names.push_back(slashPath(it->path().filename().string()));
        it.increment(ec);
        if (ec) fail("无法读取目录: " + path);
    }
#else
    DIR* dir = opendir(path.c_str());
    if (!dir) fail("无法读取目录: " + path);
    while (struct dirent* entry = readdir(dir)) {
        std::string name = entry->d_name;
        if (name == "." || name == "..") continue;
        names.push_back(name);
    }
    closedir(dir);
#endif
    std::sort(names.begin(), names.end());
    return names;
}

enum class FileKind { Missing, File, Directory, Symlink, Other };

FileKind fileKindNoFollow(const std::string& path) {
#ifdef _WIN32
    std::error_code ec;
    const std::filesystem::file_status st = std::filesystem::symlink_status(std::filesystem::path(path), ec);
    if (ec || st.type() == std::filesystem::file_type::not_found) return FileKind::Missing;
    if (st.type() == std::filesystem::file_type::symlink) return FileKind::Symlink;
    if (st.type() == std::filesystem::file_type::directory) return FileKind::Directory;
    if (st.type() == std::filesystem::file_type::regular) return FileKind::File;
    return FileKind::Other;
#else
    struct stat st;
    if (lstat(path.c_str(), &st) != 0) return FileKind::Missing;
    if (S_ISLNK(st.st_mode)) return FileKind::Symlink;
    if (S_ISDIR(st.st_mode)) return FileKind::Directory;
    if (S_ISREG(st.st_mode)) return FileKind::File;
    return FileKind::Other;
#endif
}

void removeTree(const std::string& path) {
    const FileKind kind = fileKindNoFollow(path);
    if (kind == FileKind::Missing) return;
    if (kind == FileKind::Directory) {
        for (const std::string& name : listDirectory(path)) removeTree(joinPath(path, name));
#ifdef _WIN32
        std::error_code ec;
        std::filesystem::remove(std::filesystem::path(path), ec);
        if (ec) fail("无法删除目录: " + path);
#else
        if (rmdir(path.c_str()) != 0) fail("无法删除目录: " + path);
#endif
    } else {
#ifdef _WIN32
        std::error_code ec;
        std::filesystem::remove(std::filesystem::path(path), ec);
        if (ec) fail("无法删除文件: " + path);
#else
        if (unlink(path.c_str()) != 0) fail("无法删除文件: " + path);
#endif
    }
}

// 同一项目同一时间只允许一个构建写缓存、锁文件与快照。
// 多目标构建由父进程持锁，子进程通过 CMINUS_BUILD_CHILD 跳过加锁。
class BuildLock {
public:
    explicit BuildLock(const std::string& root) {
        makeDirs(root + "/.cminus");
        path_ = root + "/.cminus/build.lock";
#ifdef _WIN32
        handle_ = CreateFileA(path_.c_str(), GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle_ == INVALID_HANDLE_VALUE)
            fail("无法打开项目构建锁: " + path_ +
                 note("目录不可写或文件不可创建", "检查项目目录权限，或删除损坏的 .cminus/build.lock"));
        OVERLAPPED overlapped;
        ZeroMemory(&overlapped, sizeof overlapped);
        if (!LockFileEx(handle_, LOCKFILE_EXCLUSIVE_LOCK, 0, MAXDWORD, MAXDWORD, &overlapped)) {
            const DWORD error = GetLastError();
            CloseHandle(handle_);
            handle_ = INVALID_HANDLE_VALUE;
            fail("无法获取项目构建锁: " + path_ + "（Windows 错误 " + std::to_string(error) + "）" +
                 note("另一个 c-- build 正在使用同一项目", "等待其结束后重试"));
        }
#else
        fd_ = ::open(path_.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0644);
        if (fd_ < 0)
            fail("无法打开项目构建锁: " + path_ +
                 note("目录不可写或文件不可创建", "检查项目目录权限，或删除损坏的 .cminus/build.lock"));
        int rc;
        do {
            rc = ::flock(fd_, LOCK_EX);
        } while (rc != 0 && errno == EINTR);
        if (rc != 0) {
            ::close(fd_);
            fd_ = -1;
            fail("无法获取项目构建锁: " + path_ +
                 note("另一个 c-- build 正在使用同一项目", "等待其结束后重试"));
        }
#endif
    }

    BuildLock(const BuildLock&) = delete;
    BuildLock& operator=(const BuildLock&) = delete;

    ~BuildLock() {
#ifdef _WIN32
        if (handle_ == INVALID_HANDLE_VALUE) return;
        OVERLAPPED overlapped;
        ZeroMemory(&overlapped, sizeof overlapped);
        UnlockFileEx(handle_, 0, MAXDWORD, MAXDWORD, &overlapped);
        CloseHandle(handle_);
        handle_ = INVALID_HANDLE_VALUE;
#else
        if (fd_ < 0) return;
        ::flock(fd_, LOCK_UN);
        ::close(fd_);
#endif
    }

private:
    std::string path_;
#ifdef _WIN32
    HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
    int fd_ = -1;
#endif
};

// 多目标构建会为每个目标拉起子进程；子进程不能重复加锁，否则自己把自己挡在外面。
bool isBuildChild() {
    const char* value = std::getenv("CMINUS_BUILD_CHILD");
    return value && *value && std::strcmp(value, "0") != 0;
}

void setEnvVar(const std::string& name, const std::string& value) {
#ifdef _WIN32
    _putenv_s(name.c_str(), value.c_str());
    // 同时更新 Win32 环境块：CreateProcess 继承的是后者。
    SetEnvironmentVariableA(name.c_str(), value.c_str());
#else
    ::setenv(name.c_str(), value.c_str(), 1);
#endif
}

void unsetEnvVar(const std::string& name) {
#ifdef _WIN32
    _putenv_s(name.c_str(), "");
    SetEnvironmentVariableA(name.c_str(), nullptr);
#else
    ::unsetenv(name.c_str());
#endif
}

// 运行固定命令（不经过 shell），返回退出码。quiet 时丢弃 stdout/stderr，
// 用于签名校验这类只需退出码、不应污染构建输出的辅助命令。
int runProcess(const std::vector<std::string>& argv, bool quiet = false) {
#ifdef _WIN32
    if (argv.empty()) return 127;
    std::string commandLine;
    for (size_t i = 0; i < argv.size(); ++i) {
        if (i > 0) commandLine += ' ';
        std::string argument = argv[i];
        if (i == 0) {
            // CreateProcess 要求模块路径使用反斜杠；其余参数保持调用方给出的原文。
            for (char& c : argument) {
                if (c == '/') c = '\\';
            }
        }
        commandLine += quoteWindowsArgument(argument);
    }
    std::vector<char> mutableCommand(commandLine.begin(), commandLine.end());
    mutableCommand.push_back('\0');

    STARTUPINFOA startup;
    ZeroMemory(&startup, sizeof startup);
    startup.cb = sizeof startup;
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);

    HANDLE nullHandle = INVALID_HANDLE_VALUE;
    if (quiet) {
        SECURITY_ATTRIBUTES inherited;
        inherited.nLength = sizeof inherited;
        inherited.lpSecurityDescriptor = nullptr;
        inherited.bInheritHandle = TRUE;
        nullHandle = CreateFileA("NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                 &inherited, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (nullHandle == INVALID_HANDLE_VALUE) {
            std::cerr << "无法启动 " << argv[0] << "\n";
            return 127;
        }
        startup.hStdOutput = nullHandle;
        startup.hStdError = nullHandle;
    } else {
        std::cout.flush();
        std::cerr.flush();
    }

    PROCESS_INFORMATION process;
    ZeroMemory(&process, sizeof process);
    const BOOL started = CreateProcessA(nullptr, mutableCommand.data(), nullptr, nullptr, TRUE, 0,
                                        nullptr, nullptr, &startup, &process);
    if (nullHandle != INVALID_HANDLE_VALUE) CloseHandle(nullHandle);
    if (!started) {
        std::cerr << "无法启动 " << argv[0] << "\n";
        return 127;
    }
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD exitCode = 128;
    GetExitCodeProcess(process.hProcess, &exitCode);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return static_cast<int>(exitCode);
#else
    std::vector<char*> args;
    for (const std::string& a : argv) args.push_back(const_cast<char*>(a.c_str()));
    args.push_back(nullptr);
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_t* fileActions = nullptr;
    if (quiet) {
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
        posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
        fileActions = &actions;
    }
    pid_t pid;
    const int spawnError = posix_spawnp(&pid, args[0], fileActions, nullptr, args.data(), environ);
    if (quiet) posix_spawn_file_actions_destroy(&actions);
    if (spawnError != 0) {
        std::cerr << "无法启动 " << argv[0] << "\n";
        return 127;
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128;
#endif
}

// ---------- 源码树与摘要 ----------

struct SourceFile {
    std::string rel;
    std::string abs;
};

bool isSourceName(const std::string& name) {
    if (name == "config.json") return true;
    return name.size() > 4 && name.compare(name.size() - 4, 4, ".c--") == 0;
}

// 收集 .c-- 与 config.json。跳过隐藏项和名为 build 的目录。
// strict 为真（包）时遇到符号链接报错；否则忽略符号链接。
void collectSources(const std::string& dir, const std::string& rel, bool strict, std::vector<SourceFile>& out) {
    for (const std::string& name : listDirectory(dir)) {
        if (name[0] == '.') continue;
        std::string abs = dir + "/" + name;
        std::string relPath = rel.empty() ? name : rel + "/" + name;
        const FileKind kind = fileKindNoFollow(abs);
        if (kind == FileKind::Missing) fail("无法读取: " + abs);
        if (kind == FileKind::Symlink) {
            if (strict) fail("包中不允许符号链接: " + relPath);
            continue;
        }
        if (kind == FileKind::Directory) {
            if (name == "build") continue;
            collectSources(abs, relPath, strict, out);
        } else if (kind == FileKind::File && isSourceName(name)) {
            out.push_back(SourceFile{relPath, abs});
        }
    }
}

std::string hashFiles(const std::vector<SourceFile>& files) {
    Sha256 h;
    for (const SourceFile& f : files) {
        std::string content;
        if (!readFile(f.abs, content)) fail("无法读取: " + f.abs);
        h.update(f.rel);
        h.update("\0", 1);
        h.update(std::to_string(content.size()));
        h.update("\0", 1);
        h.update(content);
    }
    return h.finish();
}

std::string hashDirectory(const std::string& dir, bool strict) {
    std::vector<SourceFile> files;
    collectSources(dir, "", strict, files);
    std::sort(files.begin(), files.end(),
              [](const SourceFile& a, const SourceFile& b) { return a.rel < b.rel; });
    return hashFiles(files);
}

// 按内容摘要复制源码快照。快照目录已存在且摘要匹配时直接复用。
// 复制先落到同目录的暂存目录，校验摘要后再整体替换：并发构建或中途失败
// 不会让别的进程读到半成品快照。
void ensureSnapshot(const std::string& source, const std::string& snapshot, const std::string& sha) {
    if (isDirectory(snapshot) && hashDirectory(snapshot, true) == sha) return;
    static unsigned long sequence = 0;
    const std::string suffix = std::to_string(processId()) + "." + std::to_string(sequence++);
    const std::string staging = snapshot + ".staging." + suffix;
    removeTree(staging);
    makeDirs(staging);

    std::vector<SourceFile> files;
    collectSources(source, "", true, files);
    for (const SourceFile& f : files) {
        std::string content;
        if (!readFile(f.abs, content)) fail("无法读取: " + f.abs);
        std::string dest = staging + "/" + f.rel;
        makeDirs(parentPath(dest));
        std::ofstream out(dest, std::ios::binary | std::ios::trunc);
        if (!out) fail("无法写入: " + dest);
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
        if (!out) fail("无法写入: " + dest);
    }
    if (hashDirectory(staging, true) != sha) {
        removeTree(staging);
        fail("依赖包内容在复制时发生了变化: " + source);
    }

    if (isDirectory(snapshot)) {
        const std::string stale = snapshot + ".stale." + suffix;
        if (replacePath(snapshot, stale)) removeTree(stale);
        else removeTree(snapshot);
    }
    if (!replacePath(staging, snapshot)) {
        // 另一进程可能刚好发布了同样的快照：摘要一致就复用它的结果。
        const bool usable = isDirectory(snapshot) && hashDirectory(snapshot, true) == sha;
        removeTree(staging);
        if (usable) return;
        fail("无法发布依赖包快照: " + snapshot);
    }
}

// ---------- JSON 辅助 ----------

JsonValue stringValue(const std::string& text) {
    JsonValue v;
    v.kind = JsonValue::Kind::String;
    v.text = text;
    return v;
}

std::string requireString(const JsonValue& v, const std::string& where) {
    if (v.kind != JsonValue::Kind::String) fail(where + " 必须是字符串");
    return v.text;
}

std::string requireStringOrNumber(const JsonValue& v, const std::string& where) {
    if (v.kind == JsonValue::Kind::String || v.kind == JsonValue::Kind::Number) return v.text;
    fail(where + " 必须是字符串或数字");
}

int requirePositiveInt(const JsonValue& v, const std::string& where) {
    const std::string text = requireStringOrNumber(v, where);
    if (text.empty()) fail(where + " 必须是正整数");
    int parsed = 0;
    for (char c : text) {
        if (c < '0' || c > '9') fail(where + " 必须是正整数");
        parsed = parsed * 10 + (c - '0');
        if (parsed > 100000) fail(where + " 超出范围");
    }
    if (parsed <= 0) fail(where + " 必须是正整数");
    return parsed;
}

bool requireBool(const JsonValue& v, const std::string& where) {
    if (v.kind != JsonValue::Kind::Bool) fail(where + " 必须是 true 或 false");
    return v.boolValue;
}

bool endsWithPng(const std::string& path) {
    if (path.size() < 4) return false;
    std::string ext = path.substr(path.size() - 4);
    for (char& c : ext) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return ext == ".png";
}

void parseAndroidPackage(const JsonValue& value, const std::string& root, backend::PackageOptions& package) {
    if (value.kind != JsonValue::Kind::Object) fail("package.android 必须是对象");
    for (const auto& field : value.members) {
        const std::string& key = field.first;
        const JsonValue& v = field.second;
        if (key == "minSdk") {
            package.minSdk = requirePositiveInt(v, "package.android.minSdk");
        } else if (key == "targetSdk") {
            package.targetSdk = requirePositiveInt(v, "package.android.targetSdk");
        } else if (key == "keystore") {
            package.keystore = absolutePath(root, requireString(v, "package.android.keystore"));
        } else if (key == "keyAlias") {
            package.keyAlias = requireString(v, "package.android.keyAlias");
        } else {
            fail("package.android 有未知字段: " + key + note("android 只允许 minSdk、targetSdk、keystore、keyAlias", "删除多余字段或修正拼写"));
        }
    }
}

void parseIosPackage(const JsonValue& value, const std::string& root, backend::PackageOptions& package) {
    if (value.kind != JsonValue::Kind::Object) fail("package.ios 必须是对象");
    for (const auto& field : value.members) {
        const std::string& key = field.first;
        const JsonValue& v = field.second;
        if (key == "identity") {
            package.identity = requireString(v, "package.ios.identity");
        } else if (key == "provisioningProfile") {
            package.provisioningProfile = absolutePath(root, requireString(v, "package.ios.provisioningProfile"));
        } else if (key == "entitlements") {
            package.entitlements = absolutePath(root, requireString(v, "package.ios.entitlements"));
        } else if (key == "timestamp") {
            package.timestamp = requireBool(v, "package.ios.timestamp");
        } else {
            fail("package.ios 有未知字段: " + key + note("ios 只允许 identity、provisioningProfile、entitlements、timestamp", "删除多余字段或修正拼写"));
        }
    }
}

void parseAppPackage(const JsonValue& value, ProjectConfig& cfg) {
    if (value.kind != JsonValue::Kind::Object) fail("package 必须是对象" + note("应用包名、图标、版本和签名写在 package 对象中", "按 document/impl/project-build.md 填写 package"));
    for (const auto& field : value.members) {
        const std::string& key = field.first;
        const JsonValue& v = field.second;
        if (key == "id") {
            cfg.package.packageName = requireString(v, "package.id");
        } else if (key == "label") {
            cfg.package.label = requireString(v, "package.label");
        } else if (key == "version") {
            cfg.package.versionName = requireStringOrNumber(v, "package.version");
        } else if (key == "build") {
            cfg.package.versionCode = requireStringOrNumber(v, "package.build");
        } else if (key == "icon") {
            const std::string path = requireString(v, "package.icon");
            if (!endsWithPng(path)) fail("package.icon 必须是 PNG 文件" + note("当前只接受 .png 图标", "把图标换成 PNG，或修正路径"));
            cfg.package.icon = absolutePath(cfg.root, path);
        } else if (key == "android") {
            parseAndroidPackage(v, cfg.root, cfg.package);
        } else if (key == "ios") {
            parseIosPackage(v, cfg.root, cfg.package);
        } else {
            fail("package 有未知字段: " + key + note("package 只允许 id、label、version、build、icon、android、ios", "删除多余字段或修正拼写"));
        }
    }
}

// ---------- 名称校验 ----------

bool validComponent(const std::string& s) {
    if (s.empty() || s == "." || s == "..") return false;
    return s.find_first_of("/\\\n\r") == std::string::npos;
}

// 精确版本只允许字母、数字以及 . _ + -，不能是 "." 或 ".."；范围写法（^ ~ < > = * 空格 , | 等）一律拒绝。
bool validExactVersion(const std::string& s) {
    if (!validComponent(s)) return false;
    for (char c : s) {
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '.' || c == '_' || c == '+' || c == '-';
        if (!ok) return false;
    }
    return true;
}

bool validPackageName(const std::string& s) {
    if (s.empty() || s == "." || s == "..") return false;
    for (char c : s) {
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '.';
        if (!ok) return false;
    }
    return true;
}

// 入口路径必须是相对路径，且不能指向项目根之外。
void checkEntryPath(const std::string& entry, const std::string& target) {
    if (entry.empty()) fail("目标 " + target + " 缺少 entry" + note("每个目标都必须指定入口源文件", "在该目标中加入 \"entry\": \"app.c--\" 这样的字段"));
    std::string checked = entry;
#ifdef _WIN32
    for (char& c : checked) {
        if (c == '\\') c = '/';
    }
    if (!checked.empty() && (checked[0] == '/' || (checked.size() >= 2 && checked[1] == ':')))
        fail("目标 " + target + " 的 entry 必须是相对路径: " + entry + note("绝对路径无法随项目移动", "改为相对项目根的路径"));
#else
    if (checked[0] == '/') fail("目标 " + target + " 的 entry 必须是相对路径: " + entry + note("绝对路径无法随项目移动", "改为相对项目根的路径"));
#endif
    size_t start = 0;
    while (start <= checked.size()) {
        size_t end = checked.find('/', start);
        if (end == std::string::npos) end = checked.size();
        std::string part = checked.substr(start, end - start);
        if (part == "..") fail("目标 " + target + " 的 entry 指向项目根之外: " + entry + note("入口必须位于项目根之内，源码快照和依赖才能完整", "把入口移到项目根下，并使用相对路径"));
        start = end + 1;
    }
}

// ---------- config.json ----------

void parseDependencies(const JsonValue& value, const std::string& root, const std::string& target,
                       std::vector<DependencySpec>& out) {
    if (value.kind != JsonValue::Kind::Object) fail("目标 " + target + " 的 dependencies 必须是对象");
    for (const auto& member : value.members) {
        const std::string& name = member.first;
        if (!validPackageName(name)) fail("目标 " + target + " 的依赖名不合法: " + name + note("依赖名只允许字母、数字、_ 和 .", "改用合法的包名，与其 config.json 保持一致"));
        if (name == "std") fail("std 是保留包名，不能作为依赖" + note("标准库由编译器自带，通过 import @std.xxx 使用", "删除该依赖声明"));
        const JsonValue& spec = member.second;
        if (spec.kind != JsonValue::Kind::Object) fail("依赖 " + name + " 必须是对象");
        for (const auto& field : spec.members) {
            if (field.first != "path" && field.first != "version") {
                fail("依赖 " + name + " 有未知字段: " + field.first);
            }
        }
        const JsonValue* path = spec.find("path");
        const JsonValue* version = spec.find("version");
        if ((path == nullptr) == (version == nullptr)) fail("依赖 " + name + " 必须且只能指定 path 或 version" + note("每个依赖只能有一个来源", "只保留 path（本地源码目录）或 version（Hub 中的精确版本）其中之一"));

        DependencySpec dep;
        dep.name = name;
        dep.declaredDir = root;
        if (path) {
            dep.fromPath = true;
            dep.value = requireString(*path, "依赖 " + name + " 的 path");
            if (dep.value.empty()) fail("依赖 " + name + " 的 path 不能为空");
        } else {
            dep.value = requireString(*version, "依赖 " + name + " 的 version");
            if (!validExactVersion(dep.value)) fail("依赖 " + name + " 的版本必须是精确版本（不支持范围）: " + dep.value + note("Hub 只按精确目录名查找，不解析版本范围", "写出确切版本，例如 \"1.2.0\""));
        }
        out.push_back(dep);
    }
}

std::string hubRoot() {
    if (const char* env = std::getenv("CMINUS_HUB_ROOT")) {
        if (*env) return absolutePath(currentDirectory(), env);
    }
    const char* home = std::getenv("HOME");
#ifdef _WIN32
    if (!home || !*home) home = std::getenv("USERPROFILE");
    if (!home || !*home) fail("无法确定 Hub 位置：请设置 CMINUS_HUB_ROOT 或 USERPROFILE" + note("环境中既没有 CMINUS_HUB_ROOT，也没有 USERPROFILE", "设置 CMINUS_HUB_ROOT 指向本地 Hub 目录"));
#else
    if (!home || !*home) fail("无法确定 Hub 位置：请设置 CMINUS_HUB_ROOT 或 HOME" + note("环境中既没有 CMINUS_HUB_ROOT，也没有 HOME", "设置 CMINUS_HUB_ROOT 指向本地 Hub 目录"));
#endif
    return std::string(home) + "/.cminus/hub";
}

// ---------- 远端 Hub ----------

// 官方注册表地址，可用 CMINUS_HUB_URL 覆盖（镜像或本地测试）。
const char* defaultHubURL = "https://cminus.roc.top/";

std::string hubURL() {
    const char* env = std::getenv("CMINUS_HUB_URL");
    std::string base = env && *env ? env : defaultHubURL;
    while (!base.empty() && base.back() == '/') base.pop_back();
    return base;
}

bool startsWith(const std::string& text, const char* prefix) {
    const size_t n = std::strlen(prefix);
    return text.size() >= n && text.compare(0, n, prefix) == 0;
}

bool insecureHubHTTPAllowed() {
    const char* env = std::getenv("CMINUS_HUB_INSECURE_HTTP");
    return env && *env && std::strcmp(env, "0") != 0;
}

// 远端 Hub 的传输边界：默认只允许 HTTPS；file:// 供本地测试/内网镜像；
// 明文 HTTP 必须显式设置 CMINUS_HUB_INSECURE_HTTP=1，并在 stderr 留下警告。
bool validateHubTransport(const std::string& base, std::string& error) {
    if (startsWith(base, "https://") || startsWith(base, "file://")) return true;
    if (startsWith(base, "http://")) {
        if (insecureHubHTTPAllowed()) {
            static bool warned = false;
            if (!warned) {
                warned = true;
                std::cerr << "warning: 远端 Hub 使用明文 HTTP（CMINUS_HUB_INSECURE_HTTP=1），只应用于本地测试/受信内网\n";
            }
            return true;
        }
        error = "远端 Hub 默认要求 HTTPS；拒绝明文地址 " + base +
                note("CMINUS_HUB_URL 应为 https://..., 本地测试可用 file:// 或显式设置 CMINUS_HUB_INSECURE_HTTP=1",
                     "绝不应对公网依赖使用明文 HTTP");
        return false;
    }
    error = "不支持的 CMINUS_HUB_URL 协议（只支持 https://、http://（需显式允许）和 file://）: " + base;
    return false;
}

// 受信任的注册表公钥：CMINUS_HUB_PUBKEY_FILE 优先；发行包可以把官方公钥
// 放在标准库目录的 hub-public.pem，使默认构建无需环境变量。
std::string hubPublicKeyFile() {
    const char* env = std::getenv("CMINUS_HUB_PUBKEY_FILE");
    if (env && *env) return absolutePath(currentDirectory(), env);
#ifdef CMINUS_STD_DIR
    const std::string installed = std::string(CMINUS_STD_DIR) + "/hub-public.pem";
    if (isRegularFile(installed)) return installed;
#endif
    return {};
}

// 清单签名使用 detached RSA/ECDSA 签名（openssl dgst -sha256 -verify）。
// 签名覆盖清单原始字节；必须在解析清单/信任 archive 摘要之前完成。
bool verifyManifestSignature(const std::string& manifestPath, const std::string& signaturePath,
                             std::string& error) {
    const std::string key = hubPublicKeyFile();
    if (key.empty()) {
        error = "远端 Hub 缺少受信任公钥：" +
                note("设置 CMINUS_HUB_PUBKEY_FILE 指向发行方公钥 PEM，或把 hub-public.pem 放在标准库目录",
                     "不信任未签名清单");
        return false;
    }
    if (!isRegularFile(key)) {
        error = "CMINUS_HUB_PUBKEY_FILE 不是可读的普通文件: " + key;
        return false;
    }
    const int rc = runProcess({"openssl", "dgst", "-sha256", "-verify", key,
                               "-signature", signaturePath, manifestPath}, true);
    if (rc == 0) return true;
    if (rc == 127) {
        error = "找不到 openssl 命令；远端 Hub 清单签名校验需要 OpenSSL CLI";
        return false;
    }
    error = "版本清单签名校验失败（公钥 " + key + "，清单 " + manifestPath + "）";
    return false;
}

// 清单中的归档路径只能是注册表内的相对路径。
bool validArchivePath(const std::string& path) {
    if (path.empty() || path[0] == '/' || path[0] == '\\') return false;
    if (path.find('\\') != std::string::npos || path.find("://") != std::string::npos) return false;
    size_t start = 0;
    while (start <= path.size()) {
        size_t end = path.find('/', start);
        if (end == std::string::npos) end = path.size();
        const std::string part = path.substr(start, end - start);
        if (part.empty() || part == "." || part == "..") return false;
        start = end + 1;
    }
    return true;
}

bool validSha256(const std::string& text) {
    if (text.size() != 64) return false;
    for (char c : text) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

std::string curlFailure(int code, const std::string& url) {
    std::string reason;
    switch (code) {
        case 6: reason = "无法解析远端主机"; break;
        case 7: reason = "无法连接远端"; break;
        case 22: reason = "远端返回 HTTP 错误（版本或文件不存在）"; break;
        case 28: reason = "远端请求超时"; break;
        case 127: reason = "找不到 curl 命令"; break;
        default: reason = "curl 退出码 " + std::to_string(code); break;
    }
    return reason + "：" + url;
}

bool downloadFile(const std::string& url, const std::string& dest, std::string& error) {
    const int rc = runProcess({"curl", "-fsSL", "--connect-timeout", "10", "--max-time", "120",
                               "--retry", "1", "--retry-delay", "1", "-o", dest, url});
    if (rc == 0 && isRegularFile(dest)) return true;
    std::remove(dest.c_str());
    error = curlFailure(rc, url);
    return false;
}

bool sha256OfFile(const std::string& path, std::string& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    Sha256 h;
    char buffer[65536];
    while (f) {
        f.read(buffer, sizeof buffer);
        const std::streamsize n = f.gcount();
        if (n > 0) h.update(buffer, static_cast<size_t>(n));
    }
    if (f.bad()) return false;
    out = h.finish();
    return true;
}

struct RemoteManifest {
    std::string name;
    std::string version;
    std::string archive;
    std::string sha256;
};

bool readRemoteManifest(const std::string& text, RemoteManifest& out, std::string& error) {
    JsonValue doc;
    try {
        doc = parseJson(text);
    } catch (const std::runtime_error& e) {
        error = "版本清单不是合法 JSON：" + std::string(e.what());
        return false;
    }
    if (doc.kind != JsonValue::Kind::Object) {
        error = "版本清单顶层必须是对象";
        return false;
    }
    const JsonValue* name = doc.find("name");
    const JsonValue* version = doc.find("version");
    const JsonValue* archive = doc.find("archive");
    const JsonValue* sha = doc.find("sha256");
    if (!name || name->kind != JsonValue::Kind::String ||
        !version || version->kind != JsonValue::Kind::String ||
        !archive || archive->kind != JsonValue::Kind::String ||
        !sha || sha->kind != JsonValue::Kind::String) {
        error = "版本清单缺少 name、version、archive 或 sha256 字符串字段";
        return false;
    }
    out.name = name->text;
    out.version = version->text;
    out.archive = archive->text;
    out.sha256 = sha->text;
    if (!validArchivePath(out.archive)) {
        error = "版本清单的 archive 不是注册表内的相对路径：" + out.archive;
        return false;
    }
    if (!validSha256(out.sha256)) {
        error = "版本清单的 sha256 不是 64 位小写十六进制";
        return false;
    }
    return true;
}

bool archiveMemberSafe(const std::string& raw) {
    std::string name = raw;
    for (char& c : name) {
        if (c == '\\') c = '/';
    }
    while (!name.empty() && (name.back() == '\n' || name.back() == '\r')) name.pop_back();
    if (name.empty() || name == "." || name == "./") return true;
    if (name[0] == '/' || (name.size() >= 2 && name[1] == ':')) return false;
    std::string part;
    for (size_t i = 0; i <= name.size(); ++i) {
        if (i < name.size() && name[i] != '/') {
            part.push_back(name[i]);
            continue;
        }
        if (part == "..") return false;
        part.clear();
    }
    return true;
}

bool captureProcessStdout(const std::vector<std::string>& argv, std::string& out, std::string& error) {
    out.clear();
#ifdef _WIN32
    if (argv.empty()) { error = "无法列出归档内容"; return false; }
    std::string commandLine;
    for (size_t i = 0; i < argv.size(); ++i) {
        if (i) commandLine.push_back(' ');
        commandLine += quoteWindowsArgument(argv[i]);
    }
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof sa;
    sa.bInheritHandle = TRUE;
    HANDLE readPipe = nullptr, writePipe = nullptr;
    if (!CreatePipe(&readPipe, &writePipe, &sa, 0)) { error = "无法列出归档内容"; return false; }
    SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = writePipe;
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION pi{};
    std::vector<char> mutableCmd(commandLine.begin(), commandLine.end());
    mutableCmd.push_back('\0');
    const BOOL ok = CreateProcessA(nullptr, mutableCmd.data(), nullptr, nullptr, TRUE,
                                   CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(writePipe);
    if (!ok) {
        CloseHandle(readPipe);
        error = "无法启动 tar 列出归档内容";
        return false;
    }
    char buffer[4096];
    DWORD got = 0;
    while (ReadFile(readPipe, buffer, sizeof buffer, &got, nullptr) && got > 0)
        out.append(buffer, buffer + got);
    CloseHandle(readPipe);
    WaitForSingleObject(pi.hProcess, 120000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (code != 0) { error = "无法列出归档内容"; return false; }
    return true;
#else
    int fds[2];
    if (pipe(fds) != 0) { error = "无法列出归档内容"; return false; }
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addclose(&actions, fds[0]);
    posix_spawn_file_actions_adddup2(&actions, fds[1], STDOUT_FILENO);
    posix_spawn_file_actions_addclose(&actions, fds[1]);
    std::vector<char*> args;
    for (const std::string& a : argv) args.push_back(const_cast<char*>(a.c_str()));
    args.push_back(nullptr);
    pid_t pid = 0;
    const int spawnError = posix_spawnp(&pid, args[0], &actions, nullptr, args.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    close(fds[1]);
    if (spawnError != 0) {
        close(fds[0]);
        error = "无法启动 tar 列出归档内容";
        return false;
    }
    char buffer[4096];
    ssize_t n = 0;
    while ((n = read(fds[0], buffer, sizeof buffer)) > 0) out.append(buffer, buffer + n);
    close(fds[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        error = "无法列出归档内容";
        return false;
    }
    return true;
#endif
}

bool validateArchiveMembers(const std::string& archivePath, std::string& detail) {
    std::string listing;
    if (!captureProcessStdout({"tar", "-tzf", archivePath}, listing, detail)) return false;
    std::string line;
    for (char c : listing) {
        if (c == '\n') {
            if (!archiveMemberSafe(line)) {
                detail = "归档包含不安全路径: " + line;
                return false;
            }
            line.clear();
        } else {
            line.push_back(c);
        }
    }
    if (!line.empty() && !archiveMemberSafe(line)) {
        detail = "归档包含不安全路径: " + line;
        return false;
    }
    return true;
}

bool validateExtractedTree(const std::string& root, std::string& detail) {
    std::vector<std::string> stack{root};
    const std::string prefix = normalizePath(root);
    while (!stack.empty()) {
        const std::string dir = stack.back();
        stack.pop_back();
        for (const std::string& name : listDirectory(dir)) {
            const std::string path = joinPath(dir, name);
            const std::string normalized = normalizePath(path);
            if (normalized != prefix &&
                !(normalized.size() > prefix.size() &&
                  normalized.compare(0, prefix.size(), prefix) == 0 &&
                  normalized[prefix.size()] == '/')) {
                detail = "归档解压路径越出安装目录: " + path;
                return false;
            }
            const FileKind kind = fileKindNoFollow(path);
            if (kind == FileKind::Directory) {
                stack.push_back(path);
                continue;
            }
            if (kind != FileKind::File) {
                detail = "归档包含符号链接或非常规文件: " + path;
                return false;
            }
        }
    }
    return true;
}

// 从远端注册表下载 name@version，校验后原子安装到 <hub>/<name>/<version>。
// 失败只返回原因，由调用方决定是否回退到锁文件快照。
bool fetchFromRemote(const std::string& hub, const std::string& name, const std::string& version,
                     std::string& error) {
    const std::string base = hubURL();
    const std::string pkgDir = hub + "/" + name;
    const std::string target = pkgDir + "/" + version;
    if (isDirectory(target)) return true;

    std::cerr << "正在从 " << base << " 拉取 " << name << "@" << version << "\n";

    static unsigned long sequence = 0;
    const std::string suffix = std::to_string(processId()) + "." + std::to_string(sequence++);
    const std::string manifestPath = pkgDir + "/." + version + ".manifest." + suffix;
    const std::string signaturePath = pkgDir + "/." + version + ".manifest.sig." + suffix;
    const std::string archivePath = pkgDir + "/." + version + ".archive." + suffix;
    const std::string staging = pkgDir + "/." + version + ".staging." + suffix;

    std::string transportError;
    if (!validateHubTransport(base, transportError)) {
        error = transportError;
        return false;
    }
    if (hubPublicKeyFile().empty()) {
        error = "远端 Hub 缺少受信任公钥：" +
                note("设置 CMINUS_HUB_PUBKEY_FILE 指向发行方公钥 PEM，或把 hub-public.pem 放在标准库目录",
                     "不信任未签名清单");
        return false;
    }

    bool ok = false;
    std::string detail;
    try {
        makeDirs(pkgDir);
        do {
            if (!downloadFile(base + "/packages/" + name + "/" + version + ".json", manifestPath, detail)) break;
            if (!downloadFile(base + "/packages/" + name + "/" + version + ".json.sig", signaturePath, detail)) break;
            if (!verifyManifestSignature(manifestPath, signaturePath, detail)) break;
            std::string text;
            if (!readFile(manifestPath, text)) { detail = "无法读取下载的版本清单"; break; }
            RemoteManifest m;
            if (!readRemoteManifest(text, m, detail)) break;
            if (m.name != name || m.version != version) {
                detail = "版本清单与请求不一致：" + m.name + "@" + m.version;
                break;
            }
            if (!downloadFile(base + "/" + m.archive, archivePath, detail)) break;
            std::string actual;
            if (!sha256OfFile(archivePath, actual)) { detail = "无法计算归档摘要：" + archivePath; break; }
            if (actual != m.sha256) {
                detail = "归档 SHA-256 校验失败（期望 " + m.sha256 + "，实际 " + actual + "）";
                break;
            }

            removeTree(staging);
            makeDirs(staging);
            if (!validateArchiveMembers(archivePath, detail)) break;
            const int rc = runProcess({"tar", "-xzf", archivePath, "-C", staging});
            if (rc != 0) { detail = "解压归档失败（tar 退出码 " + std::to_string(rc) + "）"; break; }
            if (!validateExtractedTree(staging, detail)) break;

            if (isDirectory(target)) { ok = true; break; }   // 另一进程已抢先安装
            if (!replacePath(staging, target)) {
                if (isDirectory(target)) { ok = true; break; }
                detail = "无法发布安装目录：" + target;
                break;
            }
            ok = true;
        } while (false);
    } catch (const std::runtime_error& e) {
        detail = e.what();
    }

    try {
        std::remove(manifestPath.c_str());
        std::remove(signaturePath.c_str());
        std::remove(archivePath.c_str());
        removeTree(staging);
    } catch (const std::runtime_error&) {
        // 清理失败只留下隐藏的临时项，不影响安装结果。
    }
    if (ok) {
        std::cerr << "已安装 " << name << "@" << version << " 到 " << target << "\n";
    } else {
        error = detail;
    }
    return ok;
}

// ---------- cminus.lock ----------

struct LockEntry {
    std::string source;
    std::string version;
    std::string sha256;
};

using LockMap = std::map<std::string, LockEntry>;

std::string requireField(const JsonValue& object, const std::string& key, const std::string& where) {
    const JsonValue* v = object.find(key);
    if (!v || v->kind != JsonValue::Kind::String) fail(where + " 缺少字符串字段 " + key);
    return v->text;
}

LockMap readLock(const std::string& root) {
    LockMap lock;
    std::string text;
    if (!readFile(root + "/cminus.lock", text)) return lock;
    JsonValue doc;
    try {
        doc = parseJson(text);
    } catch (const std::runtime_error& e) {
        fail("cminus.lock 解析失败: " + std::string(e.what()) + note("锁文件可能被手工修改或损坏", "从版本控制中还原 cminus.lock"));
    }
    if (doc.kind != JsonValue::Kind::Object) fail("cminus.lock 顶层必须是对象" + note("锁文件格式不正确", "从版本控制中还原 cminus.lock"));
    const JsonValue* format = doc.find("format");
    if (!format || format->kind != JsonValue::Kind::String || format->text != "1") {
        fail("cminus.lock 的格式版本不受支持" + note("锁文件由更新的 c-- 写入，或者被改写", "使用生成该锁文件的 c-- 版本，或从版本控制中还原"));
    }
    const JsonValue* packages = doc.find("packages");
    if (!packages || packages->kind != JsonValue::Kind::Object) fail("cminus.lock 缺少 packages 对象");
    for (const auto& member : packages->members) {
        if (member.second.kind != JsonValue::Kind::Object) fail("cminus.lock 中的包 " + member.first + " 格式错误");
        LockEntry e;
        e.source = requireField(member.second, "source", "cminus.lock 中的包 " + member.first);
        e.version = requireField(member.second, "version", "cminus.lock 中的包 " + member.first);
        e.sha256 = requireField(member.second, "sha256", "cminus.lock 中的包 " + member.first);
        lock[member.first] = e;
    }
    return lock;
}

void writeLock(const std::string& root, const std::map<std::string, PackageInfo>& all) {
    JsonValue doc;
    doc.kind = JsonValue::Kind::Object;
    doc.members.emplace_back("format", stringValue("1"));
    JsonValue packages;
    packages.kind = JsonValue::Kind::Object;
    for (const auto& entry : all) {
        JsonValue item;
        item.kind = JsonValue::Kind::Object;
        item.members.emplace_back("source", stringValue(entry.second.source));
        item.members.emplace_back("version", stringValue(entry.second.version));
        item.members.emplace_back("sha256", stringValue(entry.second.sha256));
        packages.members.emplace_back(entry.first, item);
    }
    doc.members.emplace_back("packages", packages);

    std::string text = writeJson(doc);
    std::string existing;
    if (readFile(root + "/cminus.lock", existing) && existing == text) return;
    writeFileAtomic(root + "/cminus.lock", text);
}

// ---------- 依赖解析 ----------

struct Resolver {
    std::string hub;
    std::string projectRoot;
    bool forBuild = true;      // false: 直接编译，不写快照，也不写锁
    LockMap lock;
    std::map<std::string, PackageInfo> all;   // 项目范围内的全部包：用于冲突检查与写锁
};

void resolveDependencies(Resolver& r, const std::vector<DependencySpec>& deps, std::vector<std::string>& stack,
                         Closure& out);

// 解析一个依赖及其递归依赖，结果写入 out。
void resolveOne(Resolver& r, const DependencySpec& dep, std::vector<std::string>& stack, Closure& out) {
    const std::string& name = dep.name;
    std::string source = dep.fromPath ? absolutePath(dep.declaredDir, dep.value)
                                      : absolutePath(r.hub, name + "/" + dep.value);
    bool available = isDirectory(source);
    std::string fetchError;

    // Hub 缺该版本时离线优先：先用锁文件快照，快照不可用才访问远端。
    if (!available && !dep.fromPath) {
        bool snapshotUsable = false;
        auto locked = r.lock.find(name);
        if (locked != r.lock.end() && locked->second.version == dep.value) {
            const std::string snapshot = r.projectRoot + "/.cminus/packages/" + name + "/" + locked->second.sha256;
            try {
                snapshotUsable = isDirectory(snapshot) && hashDirectory(snapshot, true) == locked->second.sha256;
            } catch (const std::runtime_error&) {
                snapshotUsable = false;   // 损坏的快照不应阻止重新拉取
            }
        }
        if (!snapshotUsable && fetchFromRemote(r.hub, name, dep.value, fetchError)) {
            available = isDirectory(source);
        }
    }

    std::string sourceKey = available ? canonicalPath(source) : source;

    if (std::find(stack.begin(), stack.end(), sourceKey) != stack.end()) {
        fail("循环依赖: 包 " + name + " (" + sourceKey + ")" + note("该包直接或间接地依赖它自己", "移除循环中的一条依赖声明"));
    }

    std::string sha;
    if (available) {
        sha = hashDirectory(sourceKey, true);
    } else if (!dep.fromPath) {
        // 仓库不可用：只有锁中记录了同一版本，并且快照摘要校验通过，才继续使用快照。
        auto locked = r.lock.find(name);
        if (locked == r.lock.end() || locked->second.version != dep.value) {
            std::string message = "找不到依赖包 " + name + "@" + dep.value + "：" + source +
                note("Hub 中没有该精确版本的目录，远端拉取也失败，且锁文件中没有可用快照",
                     "检查网络或 CMINUS_HUB_URL，或设置 CMINUS_HUB_ROOT 指向包含 <包名>/<版本>/ 的 Hub");
            if (!fetchError.empty()) message += "\n  远端: " + fetchError;
            fail(message);
        }
        sha = locked->second.sha256;
        std::string snapshot = r.projectRoot + "/.cminus/packages/" + name + "/" + sha;
        if (!isDirectory(snapshot) || hashDirectory(snapshot, true) != sha) {
            std::string message = "依赖包 " + name + "@" + dep.value + " 不可用，且没有经过摘要校验的快照" +
                note("Hub 无法访问，锁文件记录的快照缺失或摘要不符",
                     "恢复对 Hub 或远端注册表的访问，或从其他机器复制 .cminus/packages 中的快照");
            if (!fetchError.empty()) message += "\n  远端: " + fetchError;
            fail(message);
        }
    } else {
        fail("找不到依赖包 " + name + "：" + source + note("path 依赖的目录不存在；路径相对声明它的 config.json 解析", "检查 path 的写法和目录是否存在"));
    }

    if (!dep.fromPath) {
        auto locked = r.lock.find(name);
        if (locked != r.lock.end() && locked->second.version == dep.value && locked->second.sha256 != sha) {
            fail("锁定的依赖包 " + name + "@" + dep.value + " 内容已改变，拒绝构建" + note("Hub 中该版本的内容与 cminus.lock 记录的摘要不一致；已锁定的版本不能悄悄改动", "如需使用新内容，请发布新版本并修改 config.json 中的 version，再重新 c-- build"));
        }
    }

    PackageInfo info;
    info.name = name;
    info.version = dep.fromPath ? "" : dep.value;
    info.source = sourceKey;
    info.sha256 = sha;
    std::string snapshot = r.projectRoot + "/.cminus/packages/" + name + "/" + sha;
    if (!available) {
        info.snapshotDir = snapshot;             // 仓库不可用时已校验过快照
    } else if (r.forBuild) {
        ensureSnapshot(sourceKey, snapshot, sha);
        info.snapshotDir = snapshot;
    } else {
        info.snapshotDir = sourceKey;            // 直接编译：直接读取源码，不写入项目
    }

    auto existing = r.all.find(name);
    if (existing != r.all.end()) {
        if (existing->second.source != info.source || existing->second.version != info.version) {
            fail("依赖包 " + name + " 在同一构建中来源或版本不一致" + note("同一个包名在一次构建中只能对应一个来源和版本", "统一各目标中该依赖的 path 或 version"));
        }
        if (existing->second.sha256 != info.sha256) fail("依赖包 " + name + " 的内容在构建过程中发生了变化" + note("构建期间依赖源码被修改", "停止编辑依赖包后重新构建"));
    }
    r.all[name] = info;
    out[name] = info;

    // 递归解析包自己的依赖；路径依赖相对包的源目录解析。
    ProjectConfig pkg = loadProjectConfig(info.snapshotDir, true);
    std::vector<DependencySpec> children;
    for (const TargetSpec& t : pkg.targets) {
        for (DependencySpec child : t.dependencies) {
            child.declaredDir = sourceKey;
            children.push_back(child);
        }
    }
    stack.push_back(sourceKey);
    resolveDependencies(r, children, stack, out);
    stack.pop_back();
}

void resolveDependencies(Resolver& r, const std::vector<DependencySpec>& deps, std::vector<std::string>& stack,
                         Closure& out) {
    for (const DependencySpec& dep : deps) resolveOne(r, dep, stack, out);
}

// ---------- 目标 ----------

std::string hostOs() {
#if defined(__APPLE__)
    return "macos";
#elif defined(_WIN32)
    return "windows";
#else
    return "linux";
#endif
}

// 编译选项集合：args 与直接编译的选项相同。路径选项保留原文，由调用方按规则解析。
struct OptionSet {
    bool check = false;
    bool loopSafepoints = false;
    bool pollSafepoints = true;
    bool loopBackedgePoll = true;
    bool deepOptimize = false;
    bool timePhases = false;
    int debugInfo = -1;               // -1 默认，0 关闭，1 开启
    std::string type;                 // 空表示未指定，默认 cli
    std::string platform;             // 空表示宿主
    std::string arch;                 // 空表示宿主
    bool hasOutput = false;
    std::string output;
    std::vector<std::string> links;
    std::vector<std::string> features;
    // -w / -Wall / -Werror / -W<类别>。原样保留，编译该目标时再生效，
    // 这样不同目标可以用不同的警告策略。
    std::vector<std::string> warningFlags;
};

// 按空白切分 args；每个词必须是以 - 开头的选项，源文件由 entry 指定。
std::vector<std::string> splitArgs(const std::string& text, const std::string& where) {
    std::vector<std::string> tokens;
    std::istringstream in(text);
    std::string token;
    bool valueNext = false;   // 上一个词是 -o，本词是它的路径值
    while (in >> token) {
        if (valueNext) {
            valueNext = false;
            tokens.push_back(token);
            continue;
        }
        if (token == "-o") valueNext = true;
        if (token[0] != '-') {
            fail(where + " 中有非选项的词: " + token + note("args 只能包含编译选项，与直接编译的选项相同；源文件由 entry 指定", "删除该词，或把它写成选项"));
        }
        tokens.push_back(token);
    }
    return tokens;
}

// 解析 args 中的选项。已预留或不支持的选项在这里报错。
OptionSet parseOptionTokens(const std::vector<std::string>& tokens, const std::string& where) {
    OptionSet o;
    for (size_t i = 0; i < tokens.size(); ++i) {
        const std::string& a = tokens[i];
        auto valueOf = [&](const char* prefix) { return a.substr(std::string(prefix).size()); };
        if (a == "--check") {
            o.check = true;
        } else if (a == "-o") {
            if (i + 1 >= tokens.size()) fail(where + " 的 -o 需要一个路径" + note("-o 后面必须跟输出路径", "在 args 中写出路径"));
            o.hasOutput = true;
            o.output = tokens[++i];
        } else if (a.rfind("--type=", 0) == 0) {
            o.type = valueOf("--type=");
        } else if (a.rfind("--platform=", 0) == 0) {
            o.platform = valueOf("--platform=");
        } else if (a.rfind("--arch=", 0) == 0) {
            o.arch = valueOf("--arch=");
        } else if (a.rfind("--feature=", 0) == 0) {
            const std::string feature = valueOf("--feature=");
            bool ok = !feature.empty() && (feature[0] == '_' || (feature[0] >= 'A' && feature[0] <= 'Z') ||
                                           (feature[0] >= 'a' && feature[0] <= 'z'));
            for (size_t i = 1; ok && i < feature.size(); ++i) {
                const unsigned char c = static_cast<unsigned char>(feature[i]);
                ok = c == '_' || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
            }
            if (!ok) fail(where + " 的 --feature 名字必须是标识符: " + feature);
            o.features.push_back(feature);
        } else if (a.rfind("--package", 0) == 0 || a.rfind("--label", 0) == 0 || a.rfind("--app-version", 0) == 0 ||
                   a.rfind("--build-number", 0) == 0 || a.rfind("--min-sdk", 0) == 0 || a.rfind("--target-sdk", 0) == 0 ||
                   a.rfind("--keystore", 0) == 0 || a.rfind("--key-alias", 0) == 0 || a.rfind("--ks-pass", 0) == 0 ||
                   a.rfind("--key-pass", 0) == 0 || a.rfind("--android-home", 0) == 0 || a.rfind("--identity", 0) == 0 ||
                   a.rfind("--provisioning-profile", 0) == 0 || a.rfind("--entitlements", 0) == 0 || a == "--timestamp" ||
                   a.rfind("--icon", 0) == 0) {
            fail(where + " 不能写打包选项 " + a + note("包名、图标、版本和签名写在 config.json 的 package 中", "从 args 中删掉该选项，改写 package 字段"));
        } else if (a.rfind("--safepoints=", 0) == 0) {
            const auto mode = valueOf("--safepoints=");
            if (mode == "off" || mode == "none") {
                o.loopSafepoints = false;
                o.loopBackedgePoll = false;
            } else if (mode == "poll" || mode == "always") {
                o.loopSafepoints = true;
                o.pollSafepoints = mode == "poll";
            } else {
                fail(where + " 的 --safepoints 仅支持 poll、always 或 off");
            }
        } else if (a.rfind("--link=", 0) == 0) {
            o.links.push_back(valueOf("--link="));
        } else if (a == "--deep-optimize") {
            o.deepOptimize = true;
        } else if (a == "--time-phases") {
            o.timePhases = true;
        } else if (a == "-g") {
            o.debugInfo = 1;
        } else if (a == "--no-debug-info") {
            o.debugInfo = 0;
        } else if (a == "-w" || a.rfind("-W", 0) == 0) {
            o.warningFlags.push_back(a);
        } else if (backend::isReservedOption(a)) {
            fail(where + " 中的 " + a.substr(0, a.find('=')) + " 尚未实现" + note("该选项已预留，当前版本不能使用", "从 args 中去掉该选项"));
        } else {
            fail(where + " 中有无法识别的选项: " + a + note("args 支持 --type、--check、-o、--platform、--arch、--feature、--link、--safepoints、--deep-optimize、--time-phases、-g、--no-debug-info、-w、-W<类别>", "检查拼写，或删除该选项"));
        }
    }
    return o;
}

// 目标经过字段与 args 解析后的结果，构建时直接使用。
struct ResolvedTarget {
    bool loopSafepoints = false;
    bool pollSafepoints = true;
    bool loopBackedgePoll = true;
    bool deepOptimize = false;
    bool timePhases = false;
    int debugInfo = -1;               // -1 默认，0 关闭，1 开启
    std::string target;               // 内部目标名，如 linux-x64；空表示宿主
    std::string type;                 // cli、obj 或 app
    backend::PackageOptions package;
    bool check = false;               // 只做前端检查，不写产物
    std::string output;               // 绝对路径；check 时为空
    std::vector<std::string> links;   // 绝对路径
    std::vector<std::string> features;
    std::vector<std::string> warningFlags;   // -w / -Wall / -Werror / -W<类别>
};

ResolvedTarget resolveTarget(const ProjectConfig& project, const TargetSpec& t) {
    const std::string where = "目标 " + t.name + " 的 args";
    OptionSet o = parseOptionTokens(splitArgs(t.args, where), where);

    ResolvedTarget r;
    std::string error;
    std::string type = o.type.empty() ? "cli" : o.type;
    std::string arch = o.arch;
    bool universalAndroid = false;
    if (arch == "all") {
        if (type != "app" || o.platform != "android") {
            fail("目标 " + t.name + " 的 --arch=all 只用于 Android 应用包" + note("--arch=all 会同时打 arm64 与 x86_64", "改成 --platform=android --arch=all --type=app"));
        }
        universalAndroid = true;
        arch = "arm64";
    }
    if (!backend::composeTarget(o.platform, arch, r.target, error)) {
        fail("目标 " + t.name + ": " + error + note("桌面平台使用 windows、linux、macos。移动平台使用 android、ios、ios-simulator，并且要写 --arch。ios 真机只支持 arm64", "修改 args 中的 --platform 或 --arch"));
    }

    const bool ios = o.platform == "ios" || o.platform == "ios-simulator";
    const bool android = o.platform == "android";
    if (ios && type != "app" && type != "obj") {
        fail("目标 " + t.name + " 不能把 iOS 打成命令行程序" + note("iOS 用 --type=app 打 IPA，或用 --type=obj 只生成目标文件", "修改 args 中的 --type"));
    }
    if (type == "desktop" || type == "web" || (type == "app" && !ios && !android)) {
        fail("目标 " + t.name + " 的 --type=" + type + " 尚未实现" + note("桌面用 cli 或 obj。Android 和 iOS 的应用包用 --type=app", "修改 args 中的 --type"));
    }
    if (type != "cli" && type != "obj" && type != "app") {
        fail("目标 " + t.name + " 的 --type 未知: " + type + note("--type 可取 cli、obj 或 app", "修改 args 中的 --type"));
    }
    r.package = project.package;
    r.package.universalAndroid = universalAndroid;
    if (o.check && o.type == "obj") {
        fail("目标 " + t.name + " 的 args 中 --check 与 --type=obj 不能同时使用" + note("--check 只做检查，不生成产物", "去掉其中一个选项"));
    }
    if (type == "obj" && !o.links.empty()) {
        fail("目标 " + t.name + " 的 args 中 --link 与 --type=obj 不能同时使用" + note("--link 只用于链接可执行文件，--type=obj 不链接", "去掉 --link，或去掉 --type=obj"));
    }
    r.type = type;
    r.warningFlags = o.warningFlags;
    r.check = o.check;
    r.pollSafepoints = o.pollSafepoints;
    r.loopSafepoints = o.loopSafepoints;
    r.loopBackedgePoll = o.loopBackedgePoll;
    r.deepOptimize = o.deepOptimize;
    r.timePhases = o.timePhases;
    r.debugInfo = o.debugInfo;
    r.features = o.features;
    if (r.check) return r;

    for (const std::string& l : o.links) r.links.push_back(absolutePath(project.root, l));
    if (o.hasOutput) {
        r.output = absolutePath(project.root, o.output);
    } else {
        std::string os = r.target.empty() ? hostOs() : r.target.substr(0, r.target.find('-'));
        std::string suffix = type == "obj" ? ".o" : (type == "app" ? (android ? ".apk" : ".ipa") : (os == "windows" ? ".exe" : ""));
        r.output = project.root + "/build/bin/" + t.name + suffix;
    }
    return r;
}

void checkOutput(const ProjectConfig& project, const std::string& entryAbs, const std::string& output,
                 const std::vector<std::string>& links) {
    const std::string& root = project.root;
    bool protectedFile = output == entryAbs || output == root + "/config.json" || output == root + "/cminus.lock" ||
                         (output.size() > 4 && output.compare(output.size() - 4, 4, ".c--") == 0) ||
                         std::find(links.begin(), links.end(), output) != links.end();
    if (protectedFile) fail("输出路径 " + output + " 会覆盖源文件或构建输入" + note("输出会覆盖源文件、config.json、cminus.lock 或链接输入", "把 output 改为 build/bin/<目标名> 之类的路径"));
    const bool appBundle = output.size() > 4 && output.compare(output.size() - 4, 4, ".app") == 0;
    if (isDirectory(output) && !appBundle) fail("输出路径是一个目录: " + output + note("输出必须是文件名，不能是已存在的目录", "在 output 中写出完整的文件名"));
}

// ---------- 构建缓存 ----------

struct BuildRecord {
    std::string key;
    std::string objectSha256;
    bool hit = false;
};

std::map<std::string, BuildRecord> loadBuildRecords(const std::string& root) {
    std::map<std::string, BuildRecord> records;
    std::string text;
    if (!readFile(root + "/.cminus/native/build.json", text)) return records;
    try {
        JsonValue doc = parseJson(text);
        const JsonValue* targets = doc.find("targets");
        if (!targets || targets->kind != JsonValue::Kind::Object) return records;
        for (const auto& member : targets->members) {
            const JsonValue& item = member.second;
            if (item.kind != JsonValue::Kind::Object) continue;
            BuildRecord r;
            r.key = requireField(item, "key", "build.json");
            r.objectSha256 = requireField(item, "objectSha256", "build.json");
            const JsonValue* hit = item.find("hit");
            r.hit = hit && hit->kind == JsonValue::Kind::Bool && hit->boolValue;
            records[member.first] = r;
        }
    } catch (const std::runtime_error&) {
        // 缓存损坏：忽略旧记录，重新生成。
        records.clear();
    }
    return records;
}

void saveBuildRecords(const std::string& root, const std::map<std::string, BuildRecord>& records) {
    makeDirs(root + "/.cminus/native");
    JsonValue doc;
    doc.kind = JsonValue::Kind::Object;
    doc.members.emplace_back("format", stringValue("1"));
    JsonValue targets;
    targets.kind = JsonValue::Kind::Object;
    for (const auto& entry : records) {
        JsonValue item;
        item.kind = JsonValue::Kind::Object;
        item.members.emplace_back("key", stringValue(entry.second.key));
        item.members.emplace_back("objectSha256", stringValue(entry.second.objectSha256));
        JsonValue hit;
        hit.kind = JsonValue::Kind::Bool;
        hit.boolValue = entry.second.hit;
        item.members.emplace_back("hit", hit);
        targets.members.emplace_back(entry.first, item);
    }
    doc.members.emplace_back("targets", targets);
    writeFileAtomic(root + "/.cminus/native/build.json", writeJson(doc));
}

// 模块缓存只增不减会让 CI 与长期开发机的 .cminus/native/modules 无限增长。
// 按修改时间保留最近 keep 个目标文件，其余删除。keep=0 表示不回收。
void pruneCache(const std::string& dir, size_t keep) {
    if (keep == 0) return;
    std::vector<std::pair<long long, std::string>> entries;
#ifdef _WIN32
    if (!isDirectory(dir)) return;
    for (const std::string& name : listDirectory(dir)) {
        if (name.size() <= 2 || name.compare(name.size() - 2, 2, ".o") != 0) continue;
        std::string path = dir + "/" + name;
        if (fileKindNoFollow(path) != FileKind::File) continue;
        std::error_code ec;
        const auto stamp = std::filesystem::last_write_time(std::filesystem::path(path), ec);
        if (ec) continue;
        entries.emplace_back(static_cast<long long>(stamp.time_since_epoch().count()), std::move(path));
    }
#else
    DIR* handle = opendir(dir.c_str());
    if (!handle) return;
    while (struct dirent* entry = readdir(handle)) {
        std::string name = entry->d_name;
        if (name.size() <= 2 || name.compare(name.size() - 2, 2, ".o") != 0) continue;
        std::string path = dir + "/" + name;
        struct stat st;
        if (stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode))
            entries.emplace_back(static_cast<long long>(st.st_mtime), std::move(path));
    }
    closedir(handle);
#endif
    if (entries.size() <= keep) return;
    std::sort(entries.begin(), entries.end(),
              [](const std::pair<long long, std::string>& a,
                 const std::pair<long long, std::string>& b) {
                  if (a.first != b.first) return a.first > b.first;
                  return a.second > b.second;
              });
    for (size_t i = keep; i < entries.size(); ++i) std::remove(entries[i].second.c_str());
}

// CMINUS_CACHE_KEEP：模块缓存保留的目标文件数量，默认 128。
size_t cacheKeepLimit() {
    const char* setting = std::getenv("CMINUS_CACHE_KEEP");
    if (setting && *setting) {
        char* end = nullptr;
        const long value = std::strtol(setting, &end, 10);
        if (end && *end == '\0' && value > 0) return static_cast<size_t>(value);
        std::cerr << "警告: CMINUS_CACHE_KEEP=" << setting
                  << " 无效（要求正整数），使用默认值 128\n";
    }
    return 128;
}

// 编译器内容的摘要。argv0 不含路径分隔符时按 PATH 查找。找不到则返回空，此时不使用缓存。
std::string compilerHash(const std::string& argv0) {
    std::string path = argv0;
#ifdef _WIN32
    const bool hasSeparator = path.find('/') != std::string::npos || path.find('\\') != std::string::npos ||
                              (path.size() >= 2 && path[1] == ':');
    if (!hasSeparator) {
        const char* pathEnv = std::getenv("PATH");
        if (!pathEnv) return "";
        std::vector<std::string> suffixes;
        suffixes.push_back("");   // argv0 已带扩展名时直接匹配。
        const char* pathExt = std::getenv("PATHEXT");
        std::string extensions = pathExt && *pathExt ? pathExt : ".EXE;.COM;.BAT;.CMD";
        size_t extStart = 0;
        while (extStart <= extensions.size()) {
            const size_t extEnd = extensions.find(';', extStart);
            const size_t stop = extEnd == std::string::npos ? extensions.size() : extEnd;
            if (stop > extStart) suffixes.push_back(extensions.substr(extStart, stop - extStart));
            if (extEnd == std::string::npos) break;
            extStart = extEnd + 1;
        }
        const std::string dirs = pathEnv;
        size_t start = 0;
        bool found = false;
        while (start <= dirs.size() && !found) {
            const size_t end = dirs.find(';', start);
            const size_t stop = end == std::string::npos ? dirs.size() : end;
            std::string dir = dirs.substr(start, stop - start);
            if (dir.size() >= 2 && dir.front() == '"' && dir.back() == '"')
                dir = dir.substr(1, dir.size() - 2);
            for (const std::string& suffix : suffixes) {
                std::string candidate = (dir.empty() ? "." : dir) + "/" + argv0 + suffix;
                if (isRegularFile(candidate)) {
                    path = candidate;
                    found = true;
                    break;
                }
            }
            if (end == std::string::npos) break;
            start = end + 1;
        }
        if (!found) return "";
    }
#else
    if (path.find('/') == std::string::npos) {
        const char* pathEnv = std::getenv("PATH");
        if (!pathEnv) return "";
        std::string dirs = pathEnv;
        size_t start = 0;
        bool found = false;
        while (start <= dirs.size() && !found) {
            size_t end = dirs.find(':', start);
            if (end == std::string::npos) end = dirs.size();
            std::string dir = dirs.substr(start, end - start);
            std::string candidate = (dir.empty() ? "." : dir) + "/" + argv0;
            if (access(candidate.c_str(), X_OK) == 0 && isRegularFile(candidate)) {
                path = candidate;
                found = true;
            }
            start = end + 1;
        }
        if (!found) return "";
    }
#endif
    std::string bytes;
    if (!readFile(path, bytes)) return "";
    return sha256Hex(bytes);
}

// ---------- 目标构建 ----------

// c-- build 的命令行参数：只接受 --all、目标名与 --config=路径。
struct BuildArgs {
    bool all = false;
    std::vector<std::string> names;
    std::string configPath;           // 空表示使用项目根下的 config.json
};

std::vector<const TargetSpec*> selectTargets(const ProjectConfig& project, const BuildArgs& cli) {
    if (project.targets.empty()) fail("config.json 中没有目标" + note("targets 为空或缺失，没有任何可构建的内容", "至少定义一个目标，例如 \"targets\": {\"app\": {\"entry\": \"app.c--\"}}"));
    if (cli.all && !cli.names.empty()) fail("--all 不能与目标名同时使用" + note("--all 表示全部目标，不能再指定目标名", "去掉目标名，或去掉 --all"));
    std::vector<const TargetSpec*> result;
    if (cli.all) {
        for (const TargetSpec& t : project.targets) result.push_back(&t);
    } else if (!cli.names.empty()) {
        std::set<std::string> seen;
        for (const std::string& name : cli.names) {
            const TargetSpec* t = project.find(name);
            if (!t) fail("没有名为 " + name + " 的目标" + note("config.json 的 targets 中没有这个名字", "检查拼写，或运行 c-- build --all 查看已定义的目标"));
            if (!seen.insert(name).second) fail("目标重复: " + name + note("同一个目标在命令行中只能出现一次", "删除重复的目标名"));
            result.push_back(t);
        }
    } else if (!project.defaultTarget.empty()) {
        result.push_back(project.find(project.defaultTarget));
    } else if (project.targets.size() == 1) {
        result.push_back(&project.targets[0]);
    } else {
        fail("没有 defaultTarget，请指定要构建的目标" + note("项目有多个目标，却没有设置默认目标", "在 config.json 中设置 defaultTarget，或在命令行写出目标名或 --all"));
    }
    return result;
}

BuildArgs parseBuildArgs(const std::vector<std::string>& args) {
    BuildArgs cli;
    for (const std::string& a : args) {
        if (a.empty() || a[0] != '-') {
            cli.names.push_back(a);
        } else if (a == "--all") {
            cli.all = true;
        } else if (a.rfind("--config=", 0) == 0) {
            cli.configPath = a.substr(sizeof("--config=") - 1);
            if (cli.configPath.empty()) fail("--config 需要一个路径" + note("--config= 后面必须跟配置文件路径", "写成 --config=路径"));
        } else if (a == "--config") {
            fail("--config 需写成 --config=路径" + note("路径必须写在等号后面", "改写为 --config=路径"));
        } else if (a == "-o" || a == "--check" || a.rfind("--type", 0) == 0 || a.rfind("--platform", 0) == 0 ||
                   a.rfind("--arch", 0) == 0 || a.rfind("--feature", 0) == 0 || a.rfind("--link", 0) == 0 || a.rfind("--safepoints", 0) == 0 ||
                   a == "-w" || a.rfind("-W", 0) == 0) {
            fail("c-- build 不接受 " + a + note("build 只接受 --all、目标名与 --config=路径；编译选项写在目标的 args 中", "把该选项写到 config.json 中对应目标的 args 里"));
        } else {
            fail("build 不认识的选项: " + a + note("build 只接受 --all、目标名与 --config=路径", "检查拼写"));
        }
    }
    return cli;
}

// 构建单个目标：准备选项与缓存，调用编译器入口，并记录缓存。
int buildTarget(const ProjectConfig& project, const TargetSpec& t, const Closure& closure, const ResolvedTarget& r,
                const backend::Options& base, const std::string& argv0, const std::string& cwd,
                const CompileFn& compileOne) {
    const std::string& root = project.root;
    const bool checkOnly = r.check;

    std::string entryAbs = absolutePath(root, t.entry);
    if (!isInside(root, entryAbs)) fail("目标 " + t.name + " 的入口不在项目根之内: " + t.entry + note("入口必须位于项目根之内", "把入口移到项目根下"));
    if (!isRegularFile(entryAbs)) fail("入口文件不存在: " + t.entry + note("config.json 中 entry 指向的文件不存在", "检查 entry 的路径和文件名"));

    const std::string output = r.output;
    if (!checkOnly) checkOutput(project, entryAbs, output, r.links);

    backend::Options opts = base;
    opts.emit = checkOnly ? backend::Emit::None
                          : (r.type == "obj" ? backend::Emit::Object : backend::Emit::Executable);
    const bool androidApp = r.type == "app" && r.target.rfind("android-", 0) == 0;
    const bool iosApp = r.type == "app" && (r.target.rfind("ios-", 0) == 0 || r.target.rfind("ios-simulator-", 0) == 0);
    opts.packageApk = androidApp;
    opts.packageIosApp = iosApp;
    opts.bundleApp = false;
    opts.package = r.package;
    opts.output = output;
    opts.target = r.target;
    opts.links = r.links;
    opts.pollSafepoints = r.pollSafepoints;
    opts.loopSafepoints = r.loopSafepoints;
    opts.loopBackedgePoll = r.loopBackedgePoll;
    opts.deepOptimize = r.deepOptimize;
    opts.features = r.features;
    opts.timePhases = r.timePhases;
    opts.debugInfo = r.debugInfo < 0 ? irgen::DebugInfo::Default
                   : (r.debugInfo == 0 ? irgen::DebugInfo::Off : irgen::DebugInfo::On);

    CompileRequest request;
    request.entry = entryAbs;
    request.projectRoot = root;
    request.options = opts;
    request.warningFlags = r.warningFlags;
    for (const auto& entry : closure) request.packageRoots[entry.first] = entry.second.snapshotDir;

    if (checkOnly) return compileOne(request);

    makeDirs(parentPath(output));

    // 缓存键：编译器、目标平台、入口、项目全部源码、标准库源码和依赖包摘要。
    std::string key;
    std::string compiler = compilerHash(argv0);
    if (!compiler.empty()) {
        Sha256 h;
        h.update("cminus-object-cache-v1\n");
        h.update(compiler);
        h.update("\n");
        h.update(opts.target);
        h.update(opts.loopSafepoints ? (opts.pollSafepoints ? "\npoll\n" : "\nalways\n")
                                    : (opts.loopBackedgePoll ? "\ncall\n" : "\noff\n"));
        h.update("default-opt-o2-v2\n");
        if (opts.deepOptimize) h.update("deep-inline+bit-idiom-ror-rol\n");
        if (!opts.features.empty()) {
            std::vector<std::string> features = opts.features;
            std::sort(features.begin(), features.end());
            features.erase(std::unique(features.begin(), features.end()), features.end());
            h.update("features");
            for (const std::string& feature : features) {
                h.update(" ");
                h.update(feature);
            }
            h.update("\n");
        }
        h.update(opts.debugInfo == irgen::DebugInfo::Off ? "\nnodebug\n"
               : opts.debugInfo == irgen::DebugInfo::On ? "\ndebug\n" : "\ndefault\n");
        h.update(t.entry);
        h.update("\n");
        h.update(hashDirectory(root, false));
        h.update("\n");
        h.update(Helper::stdRoot.empty() ? std::string("-") : hashDirectory(Helper::stdRoot, false));
        h.update("\n");
        for (const auto& entry : closure) {
            h.update(entry.first + "=" + entry.second.sha256 + "\n");
        }
        key = h.finish();
    }

    int rc = 0;
    if (key.empty()) {
        rc = compileOne(request);
        return rc;
    }

    std::string cacheDir = root + "/.cminus/native";
    if (const char* shared = std::getenv("CMINUS_CACHE_DIR")) {
        if (*shared) cacheDir = absolutePath(cwd, shared);
    }
    std::string objectPath = cacheDir + "/modules/" + key + ".o";
    makeDirs(cacheDir + "/modules");

    std::map<std::string, BuildRecord> records = loadBuildRecords(root);
    bool hit = false;
    auto recorded = records.find(t.name);
    std::string cached;
    if (recorded != records.end() && recorded->second.key == key && readFile(objectPath, cached) &&
        sha256Hex(cached) == recorded->second.objectSha256) {
        hit = true;
    }
    request.options.objectCache = objectPath;
    request.options.objectCacheHit = hit;

    rc = compileOne(request);
    if (rc != 0) return rc;

    std::string produced;
    if (readFile(objectPath, produced)) {
        BuildRecord r;
        r.key = key;
        r.objectSha256 = sha256Hex(produced);
        r.hit = hit;
        records[t.name] = r;
        saveBuildRecords(root, records);
    }
    pruneCache(cacheDir + "/modules", cacheKeepLimit());
    return 0;
}

} // 结束匿名命名空间。

ProjectConfig loadProjectConfig(const std::string& root, bool isPackage, const std::string& configFile) {
    ProjectConfig cfg;
    cfg.root = root;
    std::string path = configFile.empty() ? root + "/config.json" : configFile;
    if (!isRegularFile(path)) {
        if (isPackage) return cfg;
        fail("找不到配置文件: " + path + note("该文件不存在", "检查 --config 的路径，或先创建 config.json"));
    }
    std::string text;
    if (!readFile(path, text)) fail("无法读取 " + path);
    JsonValue doc;
    try {
        doc = parseJson(text);
    } catch (const std::runtime_error& e) {
        fail(path + ": " + e.what());
    }
    if (doc.kind != JsonValue::Kind::Object) fail("config.json 顶层必须是对象" + note("config.json 的最外层必须是 JSON 对象 { ... }", "按 document/impl/project-build.md 的格式重写"));
    for (const auto& member : doc.members) {
        if (member.first != "defaultTarget" && member.first != "targets" && member.first != "package") {
            fail("config.json 中有未知字段: " + member.first + note("顶层只允许 defaultTarget、targets 和 package", "删除多余字段或修正拼写"));
        }
    }
    if (const JsonValue* pack = doc.find("package")) parseAppPackage(*pack, cfg);
    if (const JsonValue* d = doc.find("defaultTarget")) {
        cfg.defaultTarget = requireString(*d, "defaultTarget");
        if (cfg.defaultTarget.empty()) fail("defaultTarget 不能为空" + note("defaultTarget 必须是 targets 中已定义的目标名", "填写目标名，或删除该字段"));
    }
    if (const JsonValue* targets = doc.find("targets")) {
        if (targets->kind != JsonValue::Kind::Object) fail("targets 必须是对象");
        for (const auto& member : targets->members) {
            const std::string& name = member.first;
            if (!validComponent(name)) fail("目标名不合法: " + name + note("目标名不能为空、\".\"、\"..\"，也不能包含 / \\ 或换行", "改用普通的名字"));
            const JsonValue& body = member.second;
            if (body.kind != JsonValue::Kind::Object) fail("目标 " + name + " 必须是对象");

            TargetSpec spec;
            spec.name = name;
            for (const auto& field : body.members) {
                const std::string& key = field.first;
                const JsonValue& value = field.second;
                if (key == "entry") {
                    spec.entry = requireString(value, "目标 " + name + " 的 entry");
                } else if (key == "args") {
                    spec.args = requireString(value, "目标 " + name + " 的 args");
                    // 加载时就检查语法与已知选项，错误不会等到构建时才出现。
                    parseOptionTokens(splitArgs(spec.args, "目标 " + name + " 的 args"), "目标 " + name + " 的 args");
                } else if (key == "dependencies") {
                    parseDependencies(value, root, name, spec.dependencies);
                } else {
                    fail("目标 " + name + " 有未知字段: " + key + note("目标只允许 entry、args、dependencies；编译选项写在 args 中，应用包信息写在顶层 package 中", "删除该字段，或把选项移到 args / package"));
                }
            }
            if (!isPackage || !spec.entry.empty()) checkEntryPath(spec.entry, name);
            cfg.targets.push_back(spec);
        }
    }
    if (!cfg.defaultTarget.empty() && !cfg.find(cfg.defaultTarget)) {
        fail("defaultTarget 指向不存在的目标: " + cfg.defaultTarget + note("defaultTarget 必须是 targets 中已定义的目标名", "修正 defaultTarget，或添加该目标"));
    }
    return cfg;
}

bool findProjectRoot(const std::string& startDir, std::string& root) {
    std::string dir = canonicalPath(startDir);
    for (;;) {
        if (isRegularFile(dir + "/config.json")) {
            root = dir;
            return true;
        }
        if (dir.empty()) return false;
        const std::string parent = parentPath(dir);
        if (parent == dir) return false;   // 已到达 "/" 或 "C:/" 等文件系统根。
        dir = parent;
    }
}

std::map<std::string, Closure> resolveClosures(const ProjectConfig& project,
                                               const std::vector<const TargetSpec*>& targets, bool forBuild) {
    Resolver r;
    r.hub = hubRoot();
    r.projectRoot = project.root;
    r.forBuild = forBuild;
    r.lock = readLock(project.root);
    std::map<std::string, Closure> result;
    for (const TargetSpec* t : targets) {
        Closure closure;
        std::vector<std::string> stack{project.root};
        std::vector<DependencySpec> deps = t->dependencies;
        for (DependencySpec& d : deps) d.declaredDir = project.root;
        resolveDependencies(r, deps, stack, closure);
        result[t->name] = closure;
    }
    if (forBuild) {
        // 只解析了本次选中的目标：锁文件里其他目标的条目必须保留，
        // 否则 `c-- build app` 会把 tool 等目标的依赖记录抹掉。
        std::map<std::string, PackageInfo> merged = r.all;
        for (const auto& entry : r.lock) {
            if (merged.count(entry.first)) continue;
            PackageInfo info;
            info.name = entry.first;
            info.version = entry.second.version;
            info.source = entry.second.source;
            info.sha256 = entry.second.sha256;
            merged[entry.first] = info;
        }
        writeLock(project.root, merged);
    }
    return result;
}

int runBuild(const std::vector<std::string>& args, const std::string& argv0, const backend::Options& base,
             const CompileFn& compileOne) {
    try {
        BuildArgs cli = parseBuildArgs(args);
        std::string cwd = currentDirectory();
        std::string root;
        if (!findProjectRoot(cwd, root)) fail("找不到 config.json：请在项目目录中运行 c-- build" + note("c-- build 从当前目录向上查找 config.json，直到根目录都没有找到", "进入项目目录后再运行，或先创建 config.json"));
        // 项目根仍由当前目录向上查找决定；--config 只选择读取的配置文件。
        const std::string configFile = cli.configPath.empty() ? "" : absolutePath(cwd, cli.configPath);
        ProjectConfig project = loadProjectConfig(root, false, configFile);

        std::vector<const TargetSpec*> selected = selectTargets(project, cli);

        // 只解析选中目标的参数；未选中目标不参与本次构建。
        std::map<std::string, ResolvedTarget> resolved;
        for (const TargetSpec* t : selected) resolved[t->name] = resolveTarget(project, *t);

        // 同一次构建中目标输出不能冲突。
        std::set<std::string> outputs;
        for (const TargetSpec* t : selected) {
            const ResolvedTarget& r = resolved[t->name];
            if (!r.check && !outputs.insert(r.output).second) fail("目标 " + t->name + " 的输出与其他目标相同: " + r.output + note("两个目标会写入同一个文件，后一个会覆盖前一个", "为其中一个目标在 args 中设置不同的 -o"));
        }

        // 缓存、锁文件与源码快照都是项目级共享状态，整个构建期间独占。
        // 多目标由父进程持锁并给子进程设置 CMINUS_BUILD_CHILD，避免自锁。
        std::unique_ptr<BuildLock> buildLock;
        if (!isBuildChild()) buildLock.reset(new BuildLock(root));

        // 只为本次选中的目标解析依赖：无关目标的配置问题不应阻止本次构建。
        std::map<std::string, Closure> closures = resolveClosures(project, selected, true);

        if (selected.size() > 1) {
            // 多目标：每个目标在独立进程中构建，互不共享编译器状态。
            // 保持串行：并行子进程会各自重写 build.json，后写者覆盖先写者。
            setEnvVar("CMINUS_BUILD_CHILD", "1");
            int failure = 0;
            for (const TargetSpec* t : selected) {
                std::vector<std::string> childArgs{argv0, "build", t->name};
                if (!configFile.empty()) childArgs.push_back("--config=" + configFile);
                const int rc = runProcess(childArgs);
                if (rc != 0) {
                    failure = rc;
                    break;
                }
            }
            unsetEnvVar("CMINUS_BUILD_CHILD");
            return failure;
        }

        const TargetSpec* t = selected[0];
        return buildTarget(project, *t, closures[t->name], resolved[t->name], base, argv0, cwd, compileOne);
    } catch (const std::runtime_error& e) {
        std::cerr << "错误: " << e.what() << "\n";
        return 1;
    }
}

void prepareDirectCompile(const std::string& entryFile, std::map<std::string, std::string>& packageRoots,
                          std::string& projectRoot, backend::Options* options) {
#ifdef _WIN32
    // 项目根来自 canonicalPath；先规范化当前目录，避免盘符大小写或 8.3 短名
    // 造成入口路径与目标 entry 的字面比较失败。
    const std::string cwd = canonicalPath(currentDirectory());
#else
    const std::string cwd = currentDirectory();
#endif
    std::string entryAbs = absolutePath(cwd, entryFile);
#ifdef _WIN32
    entryAbs = canonicalPath(entryAbs);
#endif
    std::string dir = parentPath(entryAbs);
    std::string root;
    if (!findProjectRoot(dir, root)) {
        projectRoot = "";   // 保持旧行为：项目根由 Helper 取入口所在目录
        return;
    }
    ProjectConfig project = loadProjectConfig(root);
    projectRoot = root;
    if (options && (options->packageApk || options->packageIosApp)) {
        const bool universal = options->package.universalAndroid;
        options->package = project.package;
        options->package.universalAndroid = universal;
    }
    for (const TargetSpec& t : project.targets) {
        std::string targetEntry = absolutePath(root, t.entry);
#ifdef _WIN32
        targetEntry = canonicalPath(targetEntry);
#endif
        if (targetEntry != entryAbs) continue;
        std::vector<const TargetSpec*> one{&t};
        Closure closure = resolveClosures(project, one, false)[t.name];   // 直接编译：不写锁、不写快照
        for (const auto& entry : closure) packageRoots[entry.first] = entry.second.snapshotDir;
        break;
    }
}

} // 结束 build 命名空间。

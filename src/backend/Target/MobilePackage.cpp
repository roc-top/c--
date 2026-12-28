// MobilePackage.cpp：编译器内置的 Android APK / iOS IPA 打包。
#include "MobilePackage.h"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include <sys/stat.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <direct.h>
#else
#include <dirent.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace backend {
namespace {

constexpr uint32_t kZipLocal = 0x04034b50u;
constexpr uint32_t kZipCentral = 0x02014b50u;
constexpr uint32_t kZipEocd = 0x06054b50u;

struct ZipEntry {
    std::string name;
    std::vector<uint8_t> data;
    uint32_t crc = 0;
    uint32_t mode = 0644;
    bool directory = false;
    uint32_t localOffset = 0;
};

void failPrint(const std::string& message) {
    std::cerr << message;
    if (message.empty() || message.back() != '\n') std::cerr << '\n';
}

bool isDir(const std::string& path) {
    struct stat info;
    return stat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
}

bool isFile(const std::string& path) {
    struct stat info;
    return stat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode);
}

std::string joinPath(const std::string& a, const std::string& b) {
    if (a.empty()) return b;
    if (b.empty()) return a;
    const char last = a.back();
    if (last == '/' || last == '\\') return a + b;
    return a + "/" + b;
}

std::string baseName(const std::string& path) {
    const auto slash = path.find_last_of("/\\");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::string parentPath(const std::string& path) {
    const auto slash = path.find_last_of("/\\");
    if (slash == std::string::npos) return ".";
    if (slash == 0) return path.substr(0, 1);
    return path.substr(0, slash);
}

bool makeDir(const std::string& path) {
    if (path.empty() || path == "." || isDir(path)) return true;
#ifdef _WIN32
    return _mkdir(path.c_str()) == 0 || isDir(path);
#else
    return mkdir(path.c_str(), 0755) == 0 || isDir(path);
#endif
}

bool makeDirs(const std::string& path) {
    if (path.empty() || isDir(path)) return true;
    const std::string parent = parentPath(path);
    if (parent != path && !makeDirs(parent)) return false;
    return makeDir(path);
}

bool readFile(const std::string& path, std::vector<uint8_t>& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    in.seekg(0, std::ios::end);
    const auto size = in.tellg();
    if (size < 0) return false;
    in.seekg(0, std::ios::beg);
    out.resize(static_cast<size_t>(size));
    if (!out.empty()) in.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(out.size()));
    return static_cast<bool>(in) || in.eof();
}

bool readText(const std::string& path, std::string& out) {
    std::vector<uint8_t> data;
    if (!readFile(path, data)) return false;
    out.assign(reinterpret_cast<const char*>(data.data()), data.size());
    return true;
}

bool writeFile(const std::string& path, const void* data, size_t size) {
    if (!makeDirs(parentPath(path))) return false;
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    if (size) out.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
    return static_cast<bool>(out);
}

bool writeText(const std::string& path, const std::string& text) {
    return writeFile(path, text.data(), text.size());
}

bool copyFile(const std::string& from, const std::string& to) {
    std::vector<uint8_t> data;
    if (!readFile(from, data)) return false;
    return writeFile(to, data.data(), data.size());
}

uint32_t crc32Bytes(const uint8_t* data, size_t size) {
    static uint32_t table[256];
    static bool ready = false;
    if (!ready) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int j = 0; j < 8; ++j) c = (c & 1) ? (0xedb88320u ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        ready = true;
    }
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < size; ++i) crc = table[(crc ^ data[i]) & 0xffu] ^ (crc >> 8);
    return crc ^ 0xffffffffu;
}

void put16(std::vector<uint8_t>& out, uint16_t value) {
    out.push_back(static_cast<uint8_t>(value));
    out.push_back(static_cast<uint8_t>(value >> 8));
}

void put32(std::vector<uint8_t>& out, uint32_t value) {
    out.push_back(static_cast<uint8_t>(value));
    out.push_back(static_cast<uint8_t>(value >> 8));
    out.push_back(static_cast<uint8_t>(value >> 16));
    out.push_back(static_cast<uint8_t>(value >> 24));
}

uint16_t get16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

uint32_t get32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0] | (p[1] << 8) | (p[2] << 16) | (p[3] << 24));
}

bool writeZip(const std::string& path, std::vector<ZipEntry> entries) {
    std::vector<uint8_t> out;
    for (auto& entry : entries) {
        if (entry.directory && (entry.name.empty() || entry.name.back() != '/')) entry.name.push_back('/');
        entry.crc = entry.directory ? 0 : crc32Bytes(entry.data.data(), entry.data.size());
        entry.localOffset = static_cast<uint32_t>(out.size());
        put32(out, kZipLocal);
        put16(out, 20);
        put16(out, 0);
        put16(out, 0); // stored
        put16(out, 0); // time
        put16(out, 0x21); // 1980-01-01
        put32(out, entry.crc);
        put32(out, static_cast<uint32_t>(entry.data.size()));
        put32(out, static_cast<uint32_t>(entry.data.size()));
        put16(out, static_cast<uint16_t>(entry.name.size()));
        put16(out, 0);
        out.insert(out.end(), entry.name.begin(), entry.name.end());
        out.insert(out.end(), entry.data.begin(), entry.data.end());
    }
    const uint32_t cdOffset = static_cast<uint32_t>(out.size());
    for (const auto& entry : entries) {
        put32(out, kZipCentral);
        put16(out, 0x0314); // Unix
        put16(out, 20);
        put16(out, 0);
        put16(out, 0);
        put16(out, 0);
        put16(out, 0x21);
        put32(out, entry.crc);
        put32(out, static_cast<uint32_t>(entry.data.size()));
        put32(out, static_cast<uint32_t>(entry.data.size()));
        put16(out, static_cast<uint16_t>(entry.name.size()));
        put16(out, 0);
        put16(out, 0);
        put16(out, 0);
        put16(out, 0);
        const uint32_t unixMode = entry.directory ? (0040000u | 0755u) : (0100000u | entry.mode);
        put32(out, unixMode << 16);
        put32(out, entry.localOffset);
        out.insert(out.end(), entry.name.begin(), entry.name.end());
    }
    const uint32_t cdSize = static_cast<uint32_t>(out.size()) - cdOffset;
    put32(out, kZipEocd);
    put16(out, 0);
    put16(out, 0);
    put16(out, static_cast<uint16_t>(entries.size()));
    put16(out, static_cast<uint16_t>(entries.size()));
    put32(out, cdSize);
    put32(out, cdOffset);
    put16(out, 0);
    return writeFile(path, out.data(), out.size());
}

bool findEocd(const std::vector<uint8_t>& zip, size_t& offset) {
    if (zip.size() < 22) return false;
    const size_t maxBack = std::min(zip.size(), size_t{22 + 65535});
    for (size_t i = 22; i <= maxBack; ++i) {
        const size_t at = zip.size() - i;
        if (get32(zip.data() + at) == kZipEocd) {
            offset = at;
            return true;
        }
    }
    return false;
}

bool appendZip(const std::string& path, const std::vector<ZipEntry>& added) {
    std::vector<uint8_t> zip;
    if (!readFile(path, zip)) return false;
    size_t eocd = 0;
    if (!findEocd(zip, eocd)) return false;
    const uint16_t oldCount = get16(zip.data() + eocd + 10);
    const uint32_t cdSize = get32(zip.data() + eocd + 12);
    const uint32_t cdOffset = get32(zip.data() + eocd + 16);
    if (cdOffset + cdSize > zip.size()) return false;

    std::vector<uint8_t> out(zip.begin(), zip.begin() + cdOffset);
    std::vector<ZipEntry> extras = added;
    for (auto& entry : extras) {
        entry.crc = crc32Bytes(entry.data.data(), entry.data.size());
        entry.localOffset = static_cast<uint32_t>(out.size());
        put32(out, kZipLocal);
        put16(out, 20);
        put16(out, 0);
        put16(out, 0);
        put16(out, 0);
        put16(out, 0x21);
        put32(out, entry.crc);
        put32(out, static_cast<uint32_t>(entry.data.size()));
        put32(out, static_cast<uint32_t>(entry.data.size()));
        put16(out, static_cast<uint16_t>(entry.name.size()));
        put16(out, 0);
        out.insert(out.end(), entry.name.begin(), entry.name.end());
        out.insert(out.end(), entry.data.begin(), entry.data.end());
    }
    const uint32_t newCd = static_cast<uint32_t>(out.size());
    out.insert(out.end(), zip.begin() + cdOffset, zip.begin() + cdOffset + cdSize);
    for (const auto& entry : extras) {
        put32(out, kZipCentral);
        put16(out, 0x0314);
        put16(out, 20);
        put16(out, 0);
        put16(out, 0);
        put16(out, 0);
        put16(out, 0x21);
        put32(out, entry.crc);
        put32(out, static_cast<uint32_t>(entry.data.size()));
        put32(out, static_cast<uint32_t>(entry.data.size()));
        put16(out, static_cast<uint16_t>(entry.name.size()));
        put16(out, 0);
        put16(out, 0);
        put16(out, 0);
        put16(out, 0);
        put32(out, (0100000u | entry.mode) << 16);
        put32(out, entry.localOffset);
        out.insert(out.end(), entry.name.begin(), entry.name.end());
    }
    const uint32_t newCdSize = static_cast<uint32_t>(out.size()) - newCd;
    const uint16_t newCount = static_cast<uint16_t>(oldCount + extras.size());
    put32(out, kZipEocd);
    put16(out, 0);
    put16(out, 0);
    put16(out, newCount);
    put16(out, newCount);
    put32(out, newCdSize);
    put32(out, newCd);
    put16(out, 0);
    return writeFile(path, out.data(), out.size());
}

#ifdef _WIN32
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
#endif

int runTool(const std::vector<std::string>& argv, std::string& output,
            const std::map<std::string, std::string>& extraEnv = {}) {
    output.clear();
    if (argv.empty()) return -1;
#ifdef _WIN32
    std::vector<std::string> actual = argv;
    const std::string lower = [&] {
        std::string s = argv[0];
        for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        return s;
    }();
    if (lower.size() >= 4 && (lower.compare(lower.size() - 4, 4, ".bat") == 0 ||
                              lower.compare(lower.size() - 4, 4, ".cmd") == 0)) {
        actual.insert(actual.begin(), {"cmd.exe", "/d", "/s", "/c"});
    }
    std::string cmdline;
    for (size_t i = 0; i < actual.size(); ++i) {
        if (i) cmdline.push_back(' ');
        cmdline += quoteWindowsArgument(actual[i]);
    }
    for (const auto& item : extraEnv) SetEnvironmentVariableA(item.first.c_str(), item.second.c_str());
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof sa;
    sa.bInheritHandle = TRUE;
    HANDLE readPipe = nullptr, writePipe = nullptr;
    if (!CreatePipe(&readPipe, &writePipe, &sa, 0)) return -1;
    SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = writePipe;
    si.hStdError = writePipe;
    PROCESS_INFORMATION pi{};
    std::vector<char> mutableCmd(cmdline.begin(), cmdline.end());
    mutableCmd.push_back('\0');
    const BOOL ok = CreateProcessA(nullptr, mutableCmd.data(), nullptr, nullptr, TRUE,
                                   CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(writePipe);
    if (!ok) {
        CloseHandle(readPipe);
        return -1;
    }
    char buffer[4096];
    for (;;) {
        DWORD got = 0;
        if (!ReadFile(readPipe, buffer, sizeof buffer, &got, nullptr) || got == 0) break;
        output.append(buffer, buffer + got);
    }
    CloseHandle(readPipe);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return static_cast<int>(code);
#else
    int fds[2];
    if (pipe(fds) != 0) return -1;
    std::vector<std::string> envStore;
    std::vector<char*> envp;
    if (extraEnv.empty()) {
        // posix_spawn 直接继承当前环境。
    } else {
        for (char** e = environ; e && *e; ++e) envStore.push_back(*e);
        for (const auto& item : extraEnv) {
            const std::string prefix = item.first + "=";
            envStore.erase(std::remove_if(envStore.begin(), envStore.end(),
                                          [&](const std::string& line) {
                                              return line.compare(0, prefix.size(), prefix) == 0;
                                          }),
                           envStore.end());
            envStore.push_back(prefix + item.second);
        }
        for (auto& line : envStore) envp.push_back(const_cast<char*>(line.c_str()));
        envp.push_back(nullptr);
    }
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addclose(&actions, fds[0]);
    posix_spawn_file_actions_adddup2(&actions, fds[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, fds[1], STDERR_FILENO);
    posix_spawn_file_actions_addclose(&actions, fds[1]);
    std::vector<char*> args;
    for (const auto& arg : argv) args.push_back(const_cast<char*>(arg.c_str()));
    args.push_back(nullptr);
    pid_t pid = 0;
    const int spawnRc = posix_spawnp(&pid, args[0], &actions, nullptr, args.data(),
                                     extraEnv.empty() ? environ : envp.data());
    posix_spawn_file_actions_destroy(&actions);
    close(fds[1]);
    if (spawnRc != 0) {
        close(fds[0]);
        return -1;
    }
    char buffer[4096];
    for (;;) {
        const ssize_t got = read(fds[0], buffer, sizeof buffer);
        if (got > 0) output.append(buffer, buffer + got);
        else if (got < 0 && errno == EINTR) continue;
        else break;
    }
    close(fds[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return 1;
#endif
}

bool runOk(const std::vector<std::string>& argv, const std::string& what,
           const std::map<std::string, std::string>& extraEnv = {}) {
    std::string output;
    const int rc = runTool(argv, output, extraEnv);
    if (rc == 0) return true;
    failPrint(what + " 失败（退出码 " + std::to_string(rc) + "）");
    if (!output.empty()) std::cerr << output;
    return false;
}

std::string findOnPath(const std::string& name) {
#ifdef _WIN32
    const char* path = std::getenv("PATH");
    if (!path) return "";
    std::stringstream ss(path);
    std::string dir;
    const char* exts[] = {"", ".exe", ".bat", ".cmd"};
    while (std::getline(ss, dir, ';')) {
        for (const char* ext : exts) {
            const std::string candidate = joinPath(dir, name + ext);
            if (isFile(candidate)) return candidate;
        }
    }
    return "";
#else
    std::string output;
    if (runTool({"which", name}, output) != 0) return "";
    while (!output.empty() && (output.back() == '\n' || output.back() == '\r')) output.pop_back();
    return output;
#endif
}

std::string findToolIn(const std::string& dir, const std::string& name) {
    const char* suffixes[] = {"", ".exe", ".bat", ".cmd"};
    for (const char* suffix : suffixes) {
        const std::string path = joinPath(dir, name + suffix);
        if (isFile(path)) return path;
    }
    return "";
}

std::string xmlEscape(const std::string& text) {
    std::string out;
    for (char c : text) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        case '\'': out += "&apos;"; break;
        default: out.push_back(c); break;
        }
    }
    return out;
}

std::string makeTempDir(const char* prefix) {
#ifdef _WIN32
    char tempPath[MAX_PATH];
    const DWORD n = GetTempPathA(MAX_PATH, tempPath);
    if (n == 0 || n >= MAX_PATH) return "";
    char unique[MAX_PATH];
    if (GetTempFileNameA(tempPath, prefix, 0, unique) == 0) return "";
    DeleteFileA(unique);
    if (!makeDir(unique)) return "";
    return unique;
#else
    std::string pattern = std::string("/tmp/") + prefix + "XXXXXX";
    std::vector<char> buf(pattern.begin(), pattern.end());
    buf.push_back('\0');
    if (!mkdtemp(buf.data())) return "";
    return std::string(buf.data());
#endif
}

void removeTree(const std::string& path) {
#ifdef _WIN32
    // 打包临时目录用完即弃；失败不影响产物。
    std::string cmd = "cmd.exe /c rmdir /s /q \"" + path + "\"";
    std::system(cmd.c_str());
#else
    DIR* dir = opendir(path.c_str());
    if (!dir) {
        std::remove(path.c_str());
        return;
    }
    while (struct dirent* entry = readdir(dir)) {
        const std::string name = entry->d_name;
        if (name == "." || name == "..") continue;
        const std::string child = joinPath(path, name);
        if (isDir(child)) removeTree(child);
        else std::remove(child.c_str());
    }
    closedir(dir);
    rmdir(path.c_str());
#endif
}

bool copyTree(const std::string& from, const std::string& to) {
    if (!makeDirs(to)) return false;
#ifdef _WIN32
    WIN32_FIND_DATAA data;
    HANDLE handle = FindFirstFileA((from + "\\*").c_str(), &data);
    if (handle == INVALID_HANDLE_VALUE) return false;
    bool ok = true;
    do {
        const std::string name = data.cFileName;
        if (name == "." || name == "..") continue;
        const std::string src = joinPath(from, name);
        const std::string dst = joinPath(to, name);
        if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ok = copyTree(src, dst) && ok;
        else ok = copyFile(src, dst) && ok;
    } while (FindNextFileA(handle, &data));
    FindClose(handle);
    return ok;
#else
    DIR* dir = opendir(from.c_str());
    if (!dir) return false;
    bool ok = true;
    while (struct dirent* entry = readdir(dir)) {
        const std::string name = entry->d_name;
        if (name == "." || name == "..") continue;
        const std::string src = joinPath(from, name);
        const std::string dst = joinPath(to, name);
        struct stat info;
        if (lstat(src.c_str(), &info) != 0) {
            ok = false;
            continue;
        }
        if (S_ISLNK(info.st_mode)) {
            char target[PATH_MAX];
            const ssize_t n = readlink(src.c_str(), target, sizeof target - 1);
            if (n < 0) {
                ok = false;
                continue;
            }
            target[n] = '\0';
            if (symlink(target, dst.c_str()) != 0) ok = false;
        } else if (S_ISDIR(info.st_mode)) {
            ok = copyTree(src, dst) && ok;
        } else {
            ok = copyFile(src, dst) && ok;
        }
    }
    closedir(dir);
    return ok;
#endif
}

bool collectTree(const std::string& root, const std::string& archiveRoot, std::vector<ZipEntry>& entries) {
#ifdef _WIN32
    WIN32_FIND_DATAA data;
    HANDLE handle = FindFirstFileA((root + "\\*").c_str(), &data);
    if (handle == INVALID_HANDLE_VALUE) return false;
    bool ok = true;
    do {
        const std::string name = data.cFileName;
        if (name == "." || name == "..") continue;
        const std::string src = joinPath(root, name);
        const std::string arc = archiveRoot + "/" + name;
        ZipEntry entry;
        entry.name = arc;
        if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            entry.directory = true;
            entry.mode = 0755;
            entries.push_back(entry);
            ok = collectTree(src, arc, entries) && ok;
        } else {
            entry.mode = 0644;
            if (!readFile(src, entry.data)) ok = false;
            else entries.push_back(std::move(entry));
        }
    } while (FindNextFileA(handle, &data));
    FindClose(handle);
    return ok;
#else
    DIR* dir = opendir(root.c_str());
    if (!dir) return false;
    bool ok = true;
    while (struct dirent* entry = readdir(dir)) {
        const std::string name = entry->d_name;
        if (name == "." || name == "..") continue;
        const std::string src = joinPath(root, name);
        const std::string arc = archiveRoot + "/" + name;
        struct stat info;
        if (lstat(src.c_str(), &info) != 0) {
            ok = false;
            continue;
        }
        ZipEntry item;
        item.name = arc;
        item.mode = static_cast<uint32_t>(info.st_mode & 0777);
        if (S_ISDIR(info.st_mode)) {
            item.directory = true;
            entries.push_back(item);
            ok = collectTree(src, arc, entries) && ok;
        } else if (S_ISLNK(info.st_mode)) {
            char target[PATH_MAX];
            const ssize_t n = readlink(src.c_str(), target, sizeof target - 1);
            if (n < 0) {
                ok = false;
                continue;
            }
            item.data.assign(target, target + n);
            item.mode = 0777;
            entries.push_back(std::move(item));
        } else {
            if (!readFile(src, item.data)) ok = false;
            else entries.push_back(std::move(item));
        }
    }
    closedir(dir);
    return ok;
#endif
}

bool require16kAlign(const std::string& executable, const std::string& arch) {
    std::vector<uint8_t> data;
    if (!readFile(executable, data) || data.size() < 64 || data[0] != 0x7f || data[1] != 'E' ||
        data[2] != 'L' || data[3] != 'F' || data[4] != 2 || data[5] != 1) {
        failPrint("Android " + arch + " 产物不是小端 ELF64 可执行文件");
        return false;
    }
    const uint64_t phoff = static_cast<uint64_t>(get32(data.data() + 32)) |
                           (static_cast<uint64_t>(get32(data.data() + 36)) << 32);
    const uint16_t phentsize = get16(data.data() + 54);
    const uint16_t phnum = get16(data.data() + 56);
    if (phentsize < 56) {
        failPrint("Android " + arch + " 产物的 ELF 程序头大小无效");
        return false;
    }
    for (uint16_t i = 0; i < phnum; ++i) {
        const size_t offset = static_cast<size_t>(phoff + static_cast<uint64_t>(i) * phentsize);
        if (offset + 56 > data.size()) {
            failPrint("Android " + arch + " 产物的 ELF 程序头被截断");
            return false;
        }
        if (get32(data.data() + offset) != 1) continue;
        const uint64_t align = static_cast<uint64_t>(get32(data.data() + offset + 48)) |
                               (static_cast<uint64_t>(get32(data.data() + offset + 52)) << 32);
        if (align < 0x4000) {
            failPrint("Android " + arch + " 产物按 " + std::to_string(align) +
                      " 对齐，不满足 16 KiB 页；请用当前编译器重新链接");
            return false;
        }
    }
    return true;
}

std::string findAndroidSdk(const std::string& explicitHome) {
    std::vector<std::string> candidates;
    if (!explicitHome.empty()) candidates.push_back(explicitHome);
    if (const char* home = std::getenv("ANDROID_HOME")) if (*home) candidates.push_back(home);
    if (const char* home = std::getenv("ANDROID_SDK_ROOT")) if (*home) candidates.push_back(home);
#ifdef _WIN32
    if (const char* local = std::getenv("LOCALAPPDATA"))
        candidates.push_back(joinPath(local, "Android/Sdk"));
#else
    if (const char* home = std::getenv("HOME")) {
        candidates.push_back(joinPath(home, "Library/Android/sdk"));
        candidates.push_back(joinPath(home, "Android/Sdk"));
    }
    candidates.push_back("/usr/local/lib/android/sdk");
    candidates.push_back("/opt/android-sdk");
#endif
    for (const auto& candidate : candidates) {
        if (isDir(joinPath(candidate, "build-tools"))) return candidate;
    }
    return "";
}

std::vector<int> versionKey(const std::string& name) {
    std::vector<int> parts;
    int current = -1;
    for (char c : name) {
        if (c >= '0' && c <= '9') {
            if (current < 0) current = 0;
            current = current * 10 + (c - '0');
        } else if (current >= 0) {
            parts.push_back(current);
            current = -1;
        }
    }
    if (current >= 0) parts.push_back(current);
    if (parts.empty()) parts.push_back(0);
    return parts;
}

std::string findBuildTools(const std::string& sdk) {
    const std::string root = joinPath(sdk, "build-tools");
    std::vector<std::string> versions;
#ifdef _WIN32
    WIN32_FIND_DATAA data;
    HANDLE handle = FindFirstFileA((root + "\\*").c_str(), &data);
    if (handle == INVALID_HANDLE_VALUE) return "";
    do {
        if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && data.cFileName[0] != '.')
            versions.push_back(data.cFileName);
    } while (FindNextFileA(handle, &data));
    FindClose(handle);
#else
    DIR* dir = opendir(root.c_str());
    if (!dir) return "";
    while (struct dirent* entry = readdir(dir)) {
        if (entry->d_name[0] == '.') continue;
        if (isDir(joinPath(root, entry->d_name))) versions.push_back(entry->d_name);
    }
    closedir(dir);
#endif
    std::sort(versions.begin(), versions.end(), [](const std::string& a, const std::string& b) {
        return versionKey(a) < versionKey(b);
    });
    for (auto it = versions.rbegin(); it != versions.rend(); ++it) {
        const std::string dir = joinPath(root, *it);
        if (!findToolIn(dir, "aapt2").empty() && !findToolIn(dir, "d8").empty() &&
            !findToolIn(dir, "zipalign").empty() && !findToolIn(dir, "apksigner").empty())
            return dir;
    }
    return "";
}

std::string findAndroidJar(const std::string& sdk, int targetSdk) {
    const std::string root = joinPath(sdk, "platforms");
    std::vector<std::pair<int, std::string>> platforms;
#ifdef _WIN32
    WIN32_FIND_DATAA data;
    HANDLE handle = FindFirstFileA((root + "\\android-*").c_str(), &data);
    if (handle != INVALID_HANDLE_VALUE) {
        do {
            const std::string jar = joinPath(joinPath(root, data.cFileName), "android.jar");
            if (isFile(jar)) {
                const auto key = versionKey(data.cFileName);
                platforms.push_back({key.empty() ? 0 : key.back(), jar});
            }
        } while (FindNextFileA(handle, &data));
        FindClose(handle);
    }
#else
    DIR* dir = opendir(root.c_str());
    if (dir) {
        while (struct dirent* entry = readdir(dir)) {
            const std::string name = entry->d_name;
            if (name.compare(0, 8, "android-") != 0) continue;
            const std::string jar = joinPath(joinPath(root, name), "android.jar");
            if (!isFile(jar)) continue;
            const auto key = versionKey(name);
            platforms.push_back({key.empty() ? 0 : key.back(), jar});
        }
        closedir(dir);
    }
#endif
    std::sort(platforms.begin(), platforms.end());
    for (auto it = platforms.rbegin(); it != platforms.rend(); ++it) {
        if (it->first >= targetSdk) return it->second;
    }
    return "";
}

std::string findJavaTool(const std::string& name) {
    if (const char* home = std::getenv("JAVA_HOME")) {
        const std::string candidate = findToolIn(joinPath(home, "bin"), name);
        if (!candidate.empty()) return candidate;
    }
    return findOnPath(name);
}

std::string findRunnerJava(const std::string& exeDir) {
    const std::string installed = joinPath(joinPath(exeDir, "android"), "RunnerActivity.java");
    if (isFile(installed)) return installed;
#ifdef CMINUS_ANDROID_RUNNER
    if (isFile(CMINUS_ANDROID_RUNNER)) return CMINUS_ANDROID_RUNNER;
#endif
    return "";
}

std::string findRunnerDex(const std::string& exeDir) {
    const std::string installed = joinPath(joinPath(exeDir, "android"), "classes.dex");
    return isFile(installed) ? installed : "";
}

bool validPackageName(const std::string& name) {
    if (name.empty() || name.front() == '.' || name.back() == '.') return false;
    bool start = true;
    bool sawDot = false;
    for (char c : name) {
        if (c == '.') {
            if (start) return false;
            start = true;
            sawDot = true;
            continue;
        }
        const bool letter = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
        const bool digit = c >= '0' && c <= '9';
        if (start) {
            if (!letter) return false;
            start = false;
        } else if (!letter && !digit && c != '_') {
            return false;
        }
    }
    return sawDot && !start;
}

std::string defaultLabel(const std::string& output) {
    std::string name = baseName(output);
    const auto dot = name.find_last_of('.');
    if (dot != std::string::npos) name.resize(dot);
    return name.empty() ? "C--" : name;
}

bool ensureDebugKeystore(std::string& keystore) {
#ifdef _WIN32
    const char* home = std::getenv("USERPROFILE");
#else
    const char* home = std::getenv("HOME");
#endif
    if (!home || !*home) {
        failPrint("找不到用户主目录，无法准备 Android debug keystore");
        return false;
    }
    const std::string dir = joinPath(home, ".android");
    keystore = joinPath(dir, "debug.keystore");
    if (isFile(keystore)) return true;
    if (!makeDirs(dir)) {
        failPrint("无法创建 " + dir);
        return false;
    }
    const std::string keytool = findJavaTool("keytool");
    if (keytool.empty()) {
        failPrint("找不到 keytool，无法生成 Android debug keystore\n"
                  "  处理: 安装 JDK，或设置 JAVA_HOME");
        return false;
    }
    return runOk({keytool, "-genkeypair", "-keystore", keystore, "-storepass", "android",
                  "-keypass", "android", "-alias", "androiddebugkey", "-keyalg", "RSA",
                  "-keysize", "2048", "-validity", "10000",
                  "-dname", "CN=Android Debug,O=Android,C=US"},
                 "生成 Android debug keystore");
}

int packageAndroid(const Options& options, const MobileCompileFn& compile) {
    const PackageOptions& pack = options.package;
    if (!validPackageName(pack.packageName.empty() ? "org.cminus.app" : pack.packageName)) {
        failPrint("无效的 Android 包名: " + pack.packageName);
        return 1;
    }
    const std::string packageName = pack.packageName.empty() ? "org.cminus.app" : pack.packageName;
    const std::string sdk = findAndroidSdk(pack.androidHome);
    if (sdk.empty()) {
        failPrint("找不到 Android SDK\n"
                  "  处理: 设置 ANDROID_HOME 或 ANDROID_SDK_ROOT");
        return 1;
    }
    const std::string buildTools = findBuildTools(sdk);
    if (buildTools.empty()) {
        failPrint("Android SDK 里没有完整的 aapt2/d8/zipalign/apksigner");
        return 1;
    }
    const std::string androidJar = findAndroidJar(sdk, pack.targetSdk);
    if (androidJar.empty()) {
        failPrint("找不到 API >= " + std::to_string(pack.targetSdk) + " 的 android.jar");
        return 1;
    }
    const std::string aapt2 = findToolIn(buildTools, "aapt2");
    const std::string d8 = findToolIn(buildTools, "d8");
    const std::string zipalign = findToolIn(buildTools, "zipalign");
    const std::string apksigner = findToolIn(buildTools, "apksigner");

    std::vector<std::string> arches;
    if (pack.universalAndroid) arches = {"arm64", "x86_64"};
    else if (options.target.find("x86_64") != std::string::npos) arches = {"x86_64"};
    else arches = {"arm64"};

    for (const auto& arch : arches) {
        const std::string runtime = joinPath(options.exeDir, "rt/android-" + arch + "/libcminus_rt.a");
        if (!isFile(runtime)) {
            failPrint("找不到 Android 运行时 " + runtime + "\n"
                      "  处理: 用 -DCMINUS_MOBILE_RT=ON 并安装 Android NDK 后重新构建编译器");
            return 1;
        }
    }

    const std::string temp = makeTempDir("cminus-apk-");
    if (temp.empty()) {
        failPrint("无法创建 APK 临时目录");
        return 1;
    }

    int rc = 1;
    do {
        std::vector<ZipEntry> libs;
        for (const auto& arch : arches) {
            Options compileOpts = options;
            compileOpts.packageApk = false;
            compileOpts.packageIosApp = false;
            compileOpts.bundleApp = false;
            compileOpts.emit = Emit::Executable;
            compileOpts.objectCache.clear();
            compileOpts.objectCacheHit = false;
            compileOpts.target = "android-" + arch;
            compileOpts.output = joinPath(temp, "program-" + arch);
            if (compile(compileOpts) != 0) break;
            std::string produced = compileOpts.output;
            if (!isFile(produced) && isFile(produced + ".exe")) produced += ".exe";
            if (!isFile(produced)) {
                failPrint("没有生成 Android " + arch + " 可执行文件");
                break;
            }
            if (!require16kAlign(produced, arch)) break;
            ZipEntry lib;
            lib.name = std::string("lib/") + (arch == "arm64" ? "arm64-v8a" : "x86_64") +
                       "/libcminus_program.so";
            lib.mode = 0755;
            if (!readFile(produced, lib.data)) {
                failPrint("无法读取 " + produced);
                break;
            }
            libs.push_back(std::move(lib));
        }
        if (libs.size() != arches.size()) break;

        std::string dexPath = findRunnerDex(options.exeDir);
        if (dexPath.empty()) {
            const std::string javaSource = findRunnerJava(options.exeDir);
            if (javaSource.empty()) {
                failPrint("找不到 Android 控制台 RunnerActivity.java\n"
                          "  处理: 使用完整发行目录，或从源码树运行编译器");
                break;
            }
            const std::string javac = findJavaTool("javac");
            if (javac.empty()) {
                failPrint("找不到 javac\n  处理: 安装 JDK，或设置 JAVA_HOME");
                break;
            }
            const std::string classes = joinPath(temp, "classes");
            if (!makeDirs(classes)) break;
            if (!runOk({javac, "-source", "8", "-target", "8", "-classpath", androidJar, "-d", classes,
                        javaSource},
                       "编译 Android 控制台 Activity"))
                break;
            const std::string dexDir = joinPath(temp, "dex");
            if (!makeDirs(dexDir)) break;
            std::vector<std::string> classFiles;
            const std::string classRoot = joinPath(classes, "org/cminus/runner");
#ifdef _WIN32
            WIN32_FIND_DATAA data;
            HANDLE handle = FindFirstFileA((classRoot + "\\*.class").c_str(), &data);
            if (handle != INVALID_HANDLE_VALUE) {
                do { classFiles.push_back(joinPath(classRoot, data.cFileName)); }
                while (FindNextFileA(handle, &data));
                FindClose(handle);
            }
#else
            DIR* dir = opendir(classRoot.c_str());
            if (dir) {
                while (struct dirent* entry = readdir(dir)) {
                    const std::string name = entry->d_name;
                    if (name.size() > 6 && name.compare(name.size() - 6, 6, ".class") == 0)
                        classFiles.push_back(joinPath(classRoot, name));
                }
                closedir(dir);
            }
#endif
            if (classFiles.empty()) {
                failPrint("javac 没有生成 class 文件");
                break;
            }
            std::vector<std::string> d8Args = {d8, "--release", "--lib", androidJar, "--min-api",
                                               std::to_string(pack.minSdk), "--output", dexDir};
            d8Args.insert(d8Args.end(), classFiles.begin(), classFiles.end());
            if (!runOk(d8Args, "生成 classes.dex")) break;
            dexPath = joinPath(dexDir, "classes.dex");
        }
        if (!isFile(dexPath)) {
            failPrint("找不到 classes.dex");
            break;
        }

        const std::string label = pack.label.empty() ? defaultLabel(options.output) : pack.label;
        std::string compiledRes;
        if (!pack.icon.empty()) {
            if (!isFile(pack.icon)) {
                failPrint("找不到应用图标: " + pack.icon);
                break;
            }
            const std::string resDir = joinPath(temp, "res");
            const std::string mipmap = joinPath(resDir, "mipmap");
            if (!makeDirs(mipmap) || !copyFile(pack.icon, joinPath(mipmap, "ic_launcher.png"))) {
                failPrint("无法准备 Android 图标资源");
                break;
            }
            compiledRes = joinPath(temp, "res.zip");
            if (!runOk({aapt2, "compile", "--dir", resDir, "-o", compiledRes}, "编译 Android 图标"))
                break;
        }
        const std::string manifest = joinPath(temp, "AndroidManifest.xml");
        std::ostringstream xml;
        xml << "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
            << "<manifest xmlns:android=\"http://schemas.android.com/apk/res/android\" package=\""
            << xmlEscape(packageName) << "\">\n"
            << "    <uses-sdk android:minSdkVersion=\"" << pack.minSdk
            << "\" android:targetSdkVersion=\"" << pack.targetSdk << "\" />\n"
            << "    <application android:label=\"" << xmlEscape(label)
            << "\" android:theme=\"@android:style/Theme.Material.Light.NoActionBar\""
            << " android:extractNativeLibs=\"true\"";
        if (!pack.icon.empty()) xml << " android:icon=\"@mipmap/ic_launcher\"";
        xml << ">\n"
            << "        <activity android:name=\"org.cminus.runner.RunnerActivity\""
            << " android:exported=\"true\""
            << " android:configChanges=\"orientation|screenSize|keyboardHidden\""
            << " android:windowSoftInputMode=\"adjustResize\">\n"
            << "            <intent-filter>\n"
            << "                <action android:name=\"android.intent.action.MAIN\" />\n"
            << "                <category android:name=\"android.intent.category.LAUNCHER\" />\n"
            << "            </intent-filter>\n"
            << "        </activity>\n"
            << "    </application>\n"
            << "</manifest>\n";
        if (!writeText(manifest, xml.str())) {
            failPrint("无法写入 AndroidManifest.xml");
            break;
        }

        const std::string baseApk = joinPath(temp, "base.apk");
        std::vector<std::string> link = {aapt2, "link", "-I", androidJar, "--manifest", manifest, "-o", baseApk,
                                         "--min-sdk-version", std::to_string(pack.minSdk),
                                         "--target-sdk-version", std::to_string(pack.targetSdk),
                                         "--version-code", pack.versionCode.empty() ? "1" : pack.versionCode,
                                         "--version-name", pack.versionName.empty() ? "1.0" : pack.versionName};
        if (!compiledRes.empty()) link.push_back(compiledRes);
        if (!runOk(link, "链接 Android 清单"))
            break;

        ZipEntry dex;
        dex.name = "classes.dex";
        dex.mode = 0644;
        if (!readFile(dexPath, dex.data)) {
            failPrint("无法读取 classes.dex");
            break;
        }
        std::vector<ZipEntry> added;
        added.push_back(std::move(dex));
        added.insert(added.end(), libs.begin(), libs.end());
        if (!appendZip(baseApk, added)) {
            failPrint("无法把程序和 classes.dex 写入 APK");
            break;
        }

        const std::string aligned = joinPath(temp, "aligned.apk");
        if (!runOk({zipalign, "-f", "4", baseApk, aligned}, "zipalign APK")) break;

        std::string keystore = pack.keystore;
        std::string alias = pack.keyAlias;
        std::string storePass = pack.ksPass;
        std::string keyPass = pack.keyPass;
        std::string signing = "release keystore";
        if (keystore.empty()) {
            if (!ensureDebugKeystore(keystore)) break;
            alias = "androiddebugkey";
            storePass = "android";
            keyPass = "android";
            signing = "Android debug keystore";
        } else {
            if (!isFile(keystore)) {
                failPrint("找不到 keystore: " + keystore);
                break;
            }
            if (alias.empty()) {
                failPrint("package.android.keystore 需要同时提供 package.android.keyAlias");
                break;
            }
            if (storePass.empty()) {
                if (const char* env = std::getenv("CMINUS_ANDROID_KS_PASS")) storePass = env;
            }
            if (storePass.empty()) {
                failPrint("发行签名需要环境变量 CMINUS_ANDROID_KS_PASS");
                break;
            }
            if (keyPass.empty()) {
                if (const char* env = std::getenv("CMINUS_ANDROID_KEY_PASS")) keyPass = env;
            }
            if (keyPass.empty()) keyPass = storePass;
        }

        if (!makeDirs(parentPath(options.output))) {
            failPrint("无法创建输出目录");
            break;
        }
        std::map<std::string, std::string> env;
        env["CMINUS_APK_STORE_PASS"] = storePass;
        env["CMINUS_APK_KEY_PASS"] = keyPass;
        if (!runOk({apksigner, "sign", "--ks", keystore, "--ks-key-alias", alias,
                    "--ks-pass", "env:CMINUS_APK_STORE_PASS", "--key-pass", "env:CMINUS_APK_KEY_PASS",
                    "--out", options.output, aligned},
                   "签署 APK", env))
            break;
        if (!runOk({apksigner, "verify", "--verbose", options.output}, "校验 APK 签名")) break;

        std::cout << "APK: " << options.output << "\n"
                  << "  package: " << packageName << "\n"
                  << "  label:   " << label << "\n"
                  << "  ABIs:    ";
        for (size_t i = 0; i < arches.size(); ++i) {
            if (i) std::cout << ", ";
            std::cout << (arches[i] == "arm64" ? "arm64-v8a" : "x86_64");
        }
        std::cout << "\n  signing: " << signing << "\n";
        rc = 0;
    } while (false);

    removeTree(temp);
    return rc;
}

bool replacePlistString(std::string& plist, const std::string& key, const std::string& value) {
    const std::string keyTag = "<key>" + key + "</key>";
    const auto keyPos = plist.find(keyTag);
    if (keyPos == std::string::npos) {
        const auto dictEnd = plist.rfind("</dict>");
        if (dictEnd == std::string::npos) return false;
        plist.insert(dictEnd, keyTag + "<string>" + xmlEscape(value) + "</string>\n");
        return true;
    }
    const auto stringStart = plist.find("<string>", keyPos);
    const auto stringEnd = plist.find("</string>", stringStart);
    if (stringStart == std::string::npos || stringEnd == std::string::npos) return false;
    plist.replace(stringStart + 8, stringEnd - (stringStart + 8), xmlEscape(value));
    return true;
}

std::string plistStringValue(const std::string& plist, const std::string& key) {
    const std::string keyTag = "<key>" + key + "</key>";
    const auto keyPos = plist.find(keyTag);
    if (keyPos == std::string::npos) return "";
    const auto stringStart = plist.find("<string>", keyPos);
    const auto stringEnd = plist.find("</string>", stringStart);
    if (stringStart == std::string::npos || stringEnd == std::string::npos) return "";
    return plist.substr(stringStart + 8, stringEnd - (stringStart + 8));
}

bool bundleIdMatches(const std::string& applicationId, const std::string& bundleId) {
    std::string suffix = applicationId;
    const auto dot = applicationId.find('.');
    if (dot != std::string::npos) suffix = applicationId.substr(dot + 1);
    if (!suffix.empty() && suffix.back() == '*')
        return bundleId.compare(0, suffix.size() - 1, suffix.substr(0, suffix.size() - 1)) == 0;
    return suffix == bundleId;
}

int packageIosApp(const Options& options, const MobileCompileFn& compile) {
#ifndef __APPLE__
    (void)options;
    (void)compile;
    failPrint("iOS 应用包需要在 macOS 上运行\n  原因: 要用 codesign 和 Xcode。");
    return 1;
#else
    const std::string temp = makeTempDir("cminus-ios-app-");
    if (temp.empty()) {
        failPrint("无法创建 iOS 应用包临时目录");
        return 1;
    }
    int rc = 1;
    do {
        std::string appName = baseName(options.output);
        if (appName.size() > 4 && (appName.compare(appName.size() - 4, 4, ".ipa") == 0 ||
                                   appName.compare(appName.size() - 4, 4, ".app") == 0))
            appName.resize(appName.size() - 4);
        if (appName.empty()) appName = "App";
        const std::string builtApp = joinPath(temp, appName + ".app");

        Options compileOpts = options;
        compileOpts.packageApk = false;
        compileOpts.packageIosApp = false;
        compileOpts.bundleApp = true;
        compileOpts.emit = Emit::Executable;
        compileOpts.objectCache.clear();
        compileOpts.objectCacheHit = false;
        compileOpts.output = builtApp;
        if (compile(compileOpts) != 0) break;

        const std::string staged = joinPath(temp, "signed-" + appName + ".app");
        if (!copyTree(builtApp, staged)) {
            failPrint("无法复制 .app 到签名临时目录");
            break;
        }

        std::string plist;
        const std::string plistPath = joinPath(staged, "Info.plist");
        if (!readText(plistPath, plist)) {
            failPrint("找不到 Info.plist");
            break;
        }
        const PackageOptions& pack = options.package;
        if (!pack.packageName.empty() && !replacePlistString(plist, "CFBundleIdentifier", pack.packageName)) {
            failPrint("无法改写 CFBundleIdentifier");
            break;
        }
        if (!pack.versionName.empty() &&
            !replacePlistString(plist, "CFBundleShortVersionString", pack.versionName)) {
            failPrint("无法改写 CFBundleShortVersionString");
            break;
        }
        if (!pack.versionCode.empty() && !replacePlistString(plist, "CFBundleVersion", pack.versionCode)) {
            failPrint("无法改写 CFBundleVersion");
            break;
        }
        if (!pack.label.empty()) {
            if (!replacePlistString(plist, "CFBundleDisplayName", pack.label) ||
                !replacePlistString(plist, "CFBundleName", pack.label)) {
                failPrint("无法改写显示名");
                break;
            }
        }
        if (!pack.icon.empty()) {
            if (!isFile(pack.icon)) {
                failPrint("找不到应用图标: " + pack.icon);
                break;
            }
            if (!copyFile(pack.icon, joinPath(staged, "AppIcon.png"))) {
                failPrint("无法写入 AppIcon.png");
                break;
            }
            if (!replacePlistString(plist, "CFBundleIconFile", "AppIcon")) {
                failPrint("无法写入 CFBundleIconFile");
                break;
            }
            if (plist.find("<key>CFBundleIcons</key>") == std::string::npos) {
                const auto dictEnd = plist.rfind("</dict>");
                if (dictEnd == std::string::npos) {
                    failPrint("无法写入 CFBundleIcons");
                    break;
                }
                plist.insert(dictEnd,
                             "<key>CFBundleIcons</key><dict>"
                             "<key>CFBundlePrimaryIcon</key><dict>"
                             "<key>CFBundleIconFiles</key><array><string>AppIcon</string></array>"
                             "</dict></dict>\n");
            }
        }
        if (!writeText(plistPath, plist)) {
            failPrint("无法写回 Info.plist");
            break;
        }
        const std::string bundleId = plistStringValue(plist, "CFBundleIdentifier");

        std::string entitlements = pack.entitlements;
        if (!pack.identity.empty() && !pack.provisioningProfile.empty()) {
            if (!isFile(pack.provisioningProfile)) {
                failPrint("找不到 provisioning profile: " + pack.provisioningProfile);
                break;
            }
            if (!copyFile(pack.provisioningProfile, joinPath(staged, "embedded.mobileprovision"))) {
                failPrint("无法写入 embedded.mobileprovision");
                break;
            }
            if (entitlements.empty()) {
                std::string decoded;
                if (runTool({"security", "cms", "-D", "-i", pack.provisioningProfile}, decoded) != 0) {
                    failPrint("无法解码 provisioning profile");
                    if (!decoded.empty()) std::cerr << decoded;
                    break;
                }
                const std::string decodedPath = joinPath(temp, "profile.plist");
                if (!writeText(decodedPath, decoded)) break;
                const std::string applicationId = plistStringValue(decoded, "application-identifier");
                if (!applicationId.empty() && !bundleIdMatches(applicationId, bundleId)) {
                    failPrint("provisioning profile " + applicationId + " 与 " + bundleId + " 不匹配");
                    break;
                }
                entitlements = joinPath(temp, "entitlements.plist");
                if (!runOk({"plutil", "-extract", "Entitlements", "xml1", "-o", entitlements, decodedPath},
                           "提取 entitlements"))
                    break;
            }
        } else if (!pack.provisioningProfile.empty() && pack.identity.empty()) {
            failPrint("package.ios.provisioningProfile 需要同时提供 package.ios.identity");
            break;
        } else if (!pack.entitlements.empty() && pack.identity.empty()) {
            failPrint("package.ios.entitlements 需要同时提供 package.ios.identity");
            break;
        }

        std::vector<std::string> sign = {"codesign", "--force", "--sign",
                                         pack.identity.empty() ? "-" : pack.identity};
        if (!entitlements.empty()) {
            if (!isFile(entitlements)) {
                failPrint("找不到 entitlements: " + entitlements);
                break;
            }
            sign.push_back("--entitlements");
            sign.push_back(entitlements);
        }
        if (pack.timestamp) sign.push_back("--timestamp");
        sign.push_back(staged);
        if (!runOk(sign, "签署 iOS app")) break;
        if (!runOk({"codesign", "--verify", "--deep", "--strict", "--verbose=2", staged},
                   "校验 iOS app 签名"))
            break;

        std::vector<ZipEntry> entries;
        ZipEntry payloadDir;
        payloadDir.name = "Payload";
        payloadDir.directory = true;
        payloadDir.mode = 0755;
        entries.push_back(payloadDir);
        ZipEntry appDir;
        appDir.name = "Payload/" + appName + ".app";
        appDir.directory = true;
        appDir.mode = 0755;
        entries.push_back(appDir);
        if (!collectTree(staged, appDir.name, entries)) {
            failPrint("无法收集 .app 内容");
            break;
        }
        if (!makeDirs(parentPath(options.output))) {
            failPrint("无法创建输出目录");
            break;
        }
        if (!writeZip(options.output, std::move(entries))) {
            failPrint("无法写入 IPA: " + options.output);
            break;
        }
        std::cout << "IPA: " << options.output << "\n"
                  << "  app:     " << appName << ".app\n"
                  << "  bundle:  " << (bundleId.empty() ? "(unknown)" : bundleId) << "\n"
                  << "  signing: " << (pack.identity.empty() ? "ad-hoc" : ("identity " + pack.identity))
                  << "\n";
        rc = 0;
    } while (false);
    removeTree(temp);
    return rc;
#endif
}

} // namespace

int packageMobile(const Options& options, const MobileCompileFn& compile) {
    if (options.packageApk) return packageAndroid(options, compile);
    if (options.packageIosApp) return packageIosApp(options, compile);
    failPrint("内部错误: 没有请求移动端打包");
    return 1;
}

} // namespace backend

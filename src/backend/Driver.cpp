#include "Driver.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <stdexcept>
#include <vector>

#ifndef _WIN32
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#else
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>
#include <process.h>
#include <sys/stat.h>
#endif

#include "Lower.h"
#include "ir/IR.h"
#include "obj/Coff.h"
#include "obj/Elf.h"
#include "obj/MachO.h"
#include "obj/Object.h"
#include "x64/CodeGen.h"
#include "arm64/CodeGen.h"

namespace backend {

namespace {

namespace {

std::string hostOsName() {
#if defined(_WIN32)
    return "windows";
#elif defined(__APPLE__)
    return "macos";
#else
    return "linux";
#endif
}

std::string hostArchName() {
#if defined(__aarch64__) || defined(_M_ARM64)
    return "arm64";
#else
    return "x86_64";
#endif
}

} // 结束匿名命名空间。

} // 结束匿名命名空间，以下为对外接口

bool composeTarget(const std::string& platform, const std::string& arch, std::string& target, std::string& error) {
    target.clear();
    if (platform.empty() && arch.empty()) return true;
    std::string os = platform.empty() ? hostOsName() : platform;
    std::string cpu = arch.empty() ? hostArchName() : arch;
    if (os == "android" || os == "ios" || os == "ipados") {
        error = "平台 " + os + " 尚未实现";
        return false;
    }
    if (os != "windows" && os != "linux" && os != "macos") {
        error = "未知平台: " + os;
        return false;
    }
    if (cpu == "riscv64") {
        error = "架构 riscv64 尚未实现";
        return false;
    }
    if (cpu == "x86_64") cpu = "x64";
    else if (cpu != "arm64") {
        error = "未知架构: " + cpu;
        return false;
    }
    target = os + "-" + cpu;
    return true;
}

bool isReservedOption(const std::string& arg) {
    static const char* const kReserved[] = {
        "--deep-optimize",
    };
    std::string name = arg.substr(0, arg.find('='));
    for (const char* reserved : kReserved) {
        if (name == reserved) return true;
    }
    return false;
}

namespace {

bool parseTarget(const std::string& text, obj::Target& target, std::string& error) {
    target = obj::hostTarget();
    if (text.empty()) return true;
    size_t dash = text.find('-');
    std::string os = text.substr(0, dash);
    std::string arch = dash == std::string::npos ? "" : text.substr(dash + 1);
    if (os == "macos") target.os = obj::Os::MacOS;
    else if (os == "linux") target.os = obj::Os::Linux;
    else if (os == "windows") target.os = obj::Os::Windows;
    else { error = "未知目标系统: " + os; return false; }
    if (arch == "x64" || arch == "x86_64") target.arch = obj::Arch::X64;
    else if (arch == "arm64" || arch == "aarch64") target.arch = obj::Arch::Arm64;
    else if (!arch.empty()) { error = "未知目标架构: " + arch; return false; }
    return true;
}

// 目标身份字符串，如 linux-x64；用于清单中的 {target} 占位符。
std::string targetIdentity(const obj::Target& target) {
    std::string os = target.os == obj::Os::MacOS ? "macos" : target.os == obj::Os::Linux ? "linux" : "windows";
    std::string arch = target.arch == obj::Arch::X64 ? "x64" : "arm64";
    return os + "-" + arch;
}

bool readFileBytes(const std::string& path, std::vector<uint8_t>& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return true;
}

bool writeFile(const std::string& path, const std::vector<uint8_t>& bytes) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(f);
}

#ifdef _WIN32
int runCommand(const std::vector<std::string>& argv) {
    std::vector<char*> args;
    for (const std::string& a : argv) args.push_back(const_cast<char*>(a.c_str()));
    args.push_back(nullptr);
    intptr_t rc = ::_spawnvp(_P_WAIT, args[0], args.data());
    if (rc < 0) {
        std::cerr << "无法启动链接器: " << argv[0] << "\n"
                  << "  原因: 该文件不存在或无法执行。\n"
                  << "  处理: 确认 MSYS2 的 C++ 编译器（UCRT64 的 g++ 或 clangarm64 的 clang++）已在 PATH 中。\n";
        return 127;
    }
    return static_cast<int>(rc);
}

std::string findInPath(const std::string& name) {
    const char* pathEnv = std::getenv("PATH");
    if (!pathEnv) return "";
    std::string dirs = pathEnv;
    std::vector<std::string> names = {name};
    if (name.size() < 4 || name.compare(name.size() - 4, 4, ".exe") != 0)
        names.push_back(name + ".exe");
    size_t start = 0;
    while (start <= dirs.size()) {
        size_t end = dirs.find(';', start);
        if (end == std::string::npos) end = dirs.size();
        std::string dir = dirs.substr(start, end - start);
        if (dir.empty()) dir = ".";
        for (const std::string& n : names) {
            std::string candidate = dir + "\\" + n;
            struct stat st;
            if (stat(candidate.c_str(), &st) == 0 && (st.st_mode & S_IFREG))
                return candidate;
            candidate = dir + "/" + n;
            if (stat(candidate.c_str(), &st) == 0 && (st.st_mode & S_IFREG))
                return candidate;
        }
        start = end + 1;
    }
    return "";
}

std::string pathSearched() {
    const char* pathEnv = std::getenv("PATH");
    return pathEnv && *pathEnv ? pathEnv : "(PATH 未设置)";
}
#else
// 运行一个固定的命令并取第一行输出；不经过 shell。
std::string captureLine(const std::vector<std::string>& argv) {
    int fds[2];
    if (pipe(fds) != 0) return "";
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, fds[1], 1);
    posix_spawn_file_actions_addclose(&actions, fds[0]);
    std::vector<char*> args;
    for (const std::string& a : argv) args.push_back(const_cast<char*>(a.c_str()));
    args.push_back(nullptr);
    pid_t pid;
    int rc = posix_spawnp(&pid, args[0], &actions, nullptr, args.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    close(fds[1]);
    std::string out;
    if (rc == 0) {
        char buf[256];
        ssize_t n;
        while ((n = read(fds[0], buf, sizeof buf)) > 0) out.append(buf, static_cast<size_t>(n));
        int status = 0;
        waitpid(pid, &status, 0);
    }
    close(fds[0]);
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    return out;
}

int runCommand(const std::vector<std::string>& argv) {
    std::vector<char*> args;
    for (const std::string& a : argv) args.push_back(const_cast<char*>(a.c_str()));
    args.push_back(nullptr);
    pid_t pid;
    int rc = posix_spawnp(&pid, args[0], nullptr, nullptr, args.data(), environ);
    if (rc != 0) {
        std::cerr << "无法启动链接器: " << argv[0] << "\n"
                  << "  原因: 该文件存在但无法执行（权限不足或损坏）。\n"
                  << "  处理: 检查该文件的权限，或重新安装系统工具链。\n";
        return 127;
    }
    int status = 0;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128;
}
#endif

std::string findRuntime(const Options& options) {
    if (!options.exeDir.empty()) return options.exeDir + "/libcminus_rt.a";
    return "libcminus_rt.a";
}

#ifndef _WIN32
// 在 PATH 中查找可执行文件，返回找到的路径；找不到返回空串。
std::string findInPath(const std::string& name) {
    const char* pathEnv = std::getenv("PATH");
    if (!pathEnv) return "";
    std::string dirs = pathEnv;
    size_t start = 0;
    while (start <= dirs.size()) {
        size_t end = dirs.find(':', start);
        if (end == std::string::npos) end = dirs.size();
        std::string dir = dirs.substr(start, end - start);
        if (dir.empty()) dir = ".";
        std::string candidate = dir + "/" + name;
        struct stat st;
        if (stat(candidate.c_str(), &st) == 0 && S_ISREG(st.st_mode) && access(candidate.c_str(), X_OK) == 0) {
            return candidate;
        }
        start = end + 1;
    }
    return "";
}

std::string pathSearched() {
    const char* pathEnv = std::getenv("PATH");
    return pathEnv && *pathEnv ? pathEnv : "(PATH 未设置)";
}
#endif

// 链接器只使用系统自带的工具：Linux 为 cc（它再调用系统的 ld），macOS 为 ld（配合 xcrun 提供的 SDK）。
// 只查找系统工具；缺失时报告具体原因和安装方法，不回退到其他路径。
bool resolveLinker(const std::string& identity, const char* systemTool, std::string& out) {
    std::string found = findInPath(systemTool);
    if (!found.empty()) { out = found; return true; }
    std::cerr << "目标 " << identity << ": 找不到系统链接器 " << systemTool << "\n"
              << "  原因: 系统 PATH 中没有可执行的 " << systemTool << "，编译器需要它完成链接。\n"
              << "  搜索的 PATH: " << pathSearched() << "\n";
#if defined(_WIN32)
    std::cerr << "  处理: 在 MSYS2 UCRT64 终端安装 mingw-w64-ucrt-x86_64-gcc，并确认 `which g++` 指向 /ucrt64/bin/g++。\n";
#elif defined(__APPLE__)
    std::cerr << "  处理: 安装 Xcode 命令行工具：运行 xcode-select --install，然后确认 `xcrun --find ld` 有输出，再重试。\n";
#else
    std::cerr << "  处理: 安装 C 工具链：Debian/Ubuntu 用 sudo apt install build-essential，"
                 "Fedora 用 sudo dnf install gcc binutils，Arch 用 sudo pacman -S base-devel；"
                 "然后确认 `command -v cc` 有输出，再重试。\n";
#endif
    return false;
}

// 探测工具是否存在但不输出错误；需要尝试多个候选工具时先静默探测，全部失败再统一报错。
bool findTool(const char* name, std::string& out) {
    std::string found = findInPath(name);
    if (found.empty()) return false;
    out = found;
    return true;
}

bool isClangTool(const std::string& path) {
    size_t slash = path.find_last_of("/\\");
    std::string base = slash == std::string::npos ? path : path.substr(slash + 1);
    return base.find("clang") != std::string::npos;
}

// 链接到临时路径，成功后再替换目标；失败时保留旧产物并清理临时文件。
int link(const Options& options, const obj::Target& target, const std::string& objectPath,
         const std::string& output) {
    std::string identity = targetIdentity(target);
    std::string runtime = findRuntime(options);
    if (access(runtime.c_str(), 4 /*R_OK*/) != 0) {
        std::cerr << "目标 " << identity << ": 找不到运行时库: " << runtime << "\n"
                  << "  原因: 语言运行时 libcminus_rt.a 与编译器一起发行，这个路径下没有它。\n"
                  << "  处理: 确认 libcminus_rt.a 与 c-- 位于同一目录；开发构建可先执行 cmake --build 生成它。\n";
        return 1;
    }
    for (const std::string& input : options.links) {
        if (access(input.c_str(), 4 /*R_OK*/) != 0) {
            std::cerr << "目标 " << identity << ": 找不到链接输入: " << input << "\n"
                      << "  原因: 配置中 args 的 --link 相对项目根解析，直接编译的 --link 相对当前目录解析；该文件不存在或不可读。\n"
                      << "  处理: 修正路径，或先生成这个目标文件或静态库。\n";
            return 1;
        }
    }
    // 系统链接器只能链接宿主平台的程序：跨平台链接需要目标平台的 SDK 或 sysroot，当前不提供。
#if defined(_WIN32)
    const obj::Os host = obj::Os::Windows;
#elif defined(__APPLE__)
    const obj::Os host = obj::Os::MacOS;
#else
    const obj::Os host = obj::Os::Linux;
#endif
    if (target.os != host) {
        const char* hostName =
            host == obj::Os::MacOS ? "macOS" : host == obj::Os::Linux ? "Linux" : "Windows";
        std::cerr << "目标 " << identity << ": 不能在当前主机上链接该目标\n"
                  << "  原因: 当前主机是 " << hostName
                  << "，系统链接器只能生成当前平台的程序；目标平台的运行时、系统库和 SDK 不在本机。\n"
                  << "  处理: 在目标平台上链接，或用 --type=obj 只生成目标文件。\n";
        return 1;
    }
    std::string temp = output + ".tmp";
#ifdef _WIN32
    temp += ".exe";
#endif
    std::vector<std::string> argv;
    if (target.os == obj::Os::MacOS) {
#ifndef _WIN32
        std::string sdk = captureLine({"xcrun", "--sdk", "macosx", "--show-sdk-path"});
        std::string sdkVersion = captureLine({"xcrun", "--sdk", "macosx", "--show-sdk-version"});
        if (sdk.empty() || sdkVersion.empty()) {
            std::cerr << "目标 " << identity << ": 找不到 macOS SDK\n"
                      << "  原因: xcrun 无法给出 SDK 路径，通常是没有安装 Xcode 命令行工具。\n"
                      << "  处理: 运行 xcode-select --install 后重试。\n";
            return 1;
        }
        std::string ld;
        if (!resolveLinker(identity, "ld", ld)) return 1;
        argv = {ld, "-arch", target.arch == obj::Arch::X64 ? "x86_64" : "arm64",
                "-platform_version", "macos", sdkVersion, sdkVersion,
                "-syslibroot", sdk, "-o", temp, objectPath};
        argv.insert(argv.end(), options.links.begin(), options.links.end());
        argv.insert(argv.end(), {runtime, "-lc++", "-lSystem"});
#else
        std::cerr << "目标 " << identity << ": 不能在 Windows 主机上链接 macOS 目标\n";
        return 1;
#endif
    } else if (target.os == obj::Os::Linux) {
        std::string cc;
        if (!resolveLinker(identity, "cc", cc)) return 1;
        argv = {cc, "-o", temp, objectPath};
        argv.insert(argv.end(), options.links.begin(), options.links.end());
        argv.insert(argv.end(), {runtime, "-lstdc++", "-lpthread", "-lm"});
    } else if (target.os == obj::Os::Windows) {
        // Windows x86_64 的工具链一般在 UCRT64（g++ + libstdc++），
        // ARM64 则在 clangarm64（clang++ + libc++，没有 g++）。
        // 这里按可用性选择 C++ 编译器，并链接与之匹配的标准库。
        std::string cxx;
        std::string stdlib;
        if (findTool("g++", cxx)) {
            stdlib = "-lstdc++";
        } else if (findTool("clang++", cxx)) {
            stdlib = "-lc++";
        } else if (findTool("c++", cxx)) {
            stdlib = isClangTool(cxx) ? "-lc++" : "-lstdc++";
        } else {
            std::cerr << "目标 " << identity << ": 找不到 C++ 编译器驱动\n"
                      << "  原因: 系统 PATH 中没有 g++、clang++ 或 c++，编译器需要它们完成链接。\n"
                      << "  搜索的 PATH: " << pathSearched() << "\n"
                      << "  处理: x86_64 用 MSYS2 UCRT64 安装 mingw-w64-ucrt-x86_64-gcc；"
                         "ARM64 用 MSYS2 clangarm64 安装 mingw-w64-clang-aarch64-clang。\n";
            return 1;
        }
        argv = {cxx, "-o", temp, objectPath};
        argv.insert(argv.end(), options.links.begin(), options.links.end());
        argv.insert(argv.end(), {runtime, stdlib, "-lpthread", "-lws2_32", "-lwinmm", "-lntdll"});
    } else {
        std::cerr << "目标 " << identity << ": 当前版本尚未实现该平台的链接\n"
                  << "  原因: 只支持 macOS、Linux 与 Windows 目标的链接。\n"
                  << "  处理: 使用 --type=obj 只生成目标文件。\n";
        return 1;
    }
    int rc = runCommand(argv);
    if (rc != 0) {
        std::cerr << "目标 " << identity << ": 链接失败，退出码 " << rc << "\n"
                  << "  原因: 链接器报告了错误（见上方输出）。常见原因是缺少系统库、运行时库与目标架构或平台不一致。\n"
                  << "  处理: 查看上方链接器输出；确认目标平台与运行时库 " << runtime << " 是同一平台。\n";
        std::remove(temp.c_str());
        return rc;
    }
#ifdef _WIN32
    std::remove(output.c_str());
#endif
    if (std::rename(temp.c_str(), output.c_str()) != 0) {
        std::cerr << "无法写入输出: " << output << "\n"
                  << "  原因: 输出目录不存在，或没有写入权限。\n"
                  << "  处理: 创建目录或修改 -o 指定的路径。\n";
        std::remove(temp.c_str());
        return 1;
    }
    return 0;
}

} // 结束匿名命名空间

int compile(const Options& options) {
    if (options.emit == Emit::None) return 0;
    try {
        obj::Target target;
        std::string error;
        if (!parseTarget(options.target, target, error)) {
            std::cerr << error << "\n";
            return 1;
        }

        std::vector<uint8_t> bytes;
        bool cached = options.objectCacheHit && !options.objectCache.empty() &&
                      readFileBytes(options.objectCache, bytes) && !bytes.empty();
        if (!cached) {
            ir::Module module = lowerProgram(options.pollSafepoints, options.asyncSafepoints);
            std::string problem = ir::verify(module);
            if (!problem.empty()) {
                std::cerr << "内部错误: IR 校验失败: " << problem << "\n";
                return 2;
            }
            obj::Object object = target.arch == obj::Arch::X64 ? x64::generate(module, target)
                                                               : arm64::generate(module, target);

            if (target.os == obj::Os::MacOS) bytes = obj::writeMachO(object, target.arch);
            else if (target.os == obj::Os::Linux) bytes = obj::writeElf(object, target.arch);
            else bytes = obj::writeCoff(object, target.arch);

            if (!options.objectCache.empty()) {
                // 缓存写入失败不影响构建结果，只是下次需要重新生成。
                std::string temp = options.objectCache + ".tmp";
                if (writeFile(temp, bytes)) {
                    if (std::rename(temp.c_str(), options.objectCache.c_str()) != 0) std::remove(temp.c_str());
                }
            }
        }

        std::string output = options.output;
        if (options.emit == Emit::Object) {
            if (output.empty()) output = "a.o";
            if (!writeFile(output, bytes)) {
                std::cerr << "无法写入 " << output << "\n";
                return 1;
            }
            return 0;
        }

        if (output.empty()) output = "a.out";
        std::string objectPath = output + ".o";
        if (!writeFile(objectPath, bytes)) {
            std::cerr << "无法写入 " << objectPath << "\n";
            return 1;
        }
        int rc = link(options, target, objectPath, output);
        std::remove(objectPath.c_str());
        return rc;
    } catch (const LowerError& e) {
        std::cerr << e.file << ":" << e.row << ":" << e.col << ": 错误: " << e.what() << "\n";
        return 1;
    } catch (const std::exception& e) {
        std::cerr << "内部错误: " << e.what() << "\n";
        return 2;
    }
}

} // 结束 backend 命名空间

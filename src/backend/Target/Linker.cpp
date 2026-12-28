#include "Linker.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <vector>
#ifndef _WIN32
#include <dirent.h>
#endif

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace backend {

namespace {

#ifndef _WIN32

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

// 链接器卡住时整次构建会永久挂起；这里给一个可调的硬上限，默认 10 分钟。
int64_t linkTimeoutMs() {
    if (const char* setting = std::getenv("CMINUS_LINK_TIMEOUT_MS")) {
        if (*setting) {
            char* end = nullptr;
            const long long value = std::strtoll(setting, &end, 10);
            if (end && *end == '\0' && value > 0 && value <= 24LL * 3600 * 1000)
                return static_cast<int64_t>(value);
            std::cerr << "警告: CMINUS_LINK_TIMEOUT_MS=" << setting
                      << " 无效（要求 1..86400000 的整数），使用默认 600000\n";
        }
    }
    return 10LL * 60 * 1000;
}

// 读取子进程输出，同时限制总时长与保留字节数：
// 超时直接杀掉子进程，超长输出只保留前 1 MiB 并注明截断。
bool collectOutput(int fd, pid_t pid, std::string& output, int& status, bool* timedOut) {
    if (timedOut) *timedOut = false;
    constexpr size_t kMaxKeep = 1u << 20;
    const int64_t deadline = nowMs() + linkTimeoutMs();
    bool truncated = false;
    bool done = false;
    char buffer[4096];
    while (!done) {
        const int64_t remaining = deadline - nowMs();
        if (remaining <= 0) {
            if (timedOut) *timedOut = true;
            ::kill(pid, SIGKILL);
            break;
        }
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        const int ready = ::poll(&pfd, 1, static_cast<int>(std::min<int64_t>(remaining, 1000)));
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (ready == 0) continue;
        const ssize_t count = ::read(fd, buffer, sizeof buffer);
        if (count > 0) {
            const size_t got = static_cast<size_t>(count);
            if (output.size() < kMaxKeep) {
                const size_t room = kMaxKeep - output.size();
                output.append(buffer, std::min(room, got));
                if (got > room) truncated = true;
            } else {
                truncated = true;
            }
            continue;
        }
        if (count < 0 && errno == EINTR) continue;
        done = true;   // count == 0（EOF），或读错误
    }
    close(fd);
    if (truncated) output += "\n（诊断输出过长，已截断）\n";
    pid_t waited;
    do {
        waited = waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (timedOut && *timedOut) return false;
    return waited == pid;
}

int spawnWithPipe(const std::vector<std::string>& argv, const int (&fds)[2],
                  int outputFd, pid_t& pid) {
    std::vector<char*> args;
    for (const std::string& arg : argv) args.push_back(const_cast<char*>(arg.c_str()));
    args.push_back(nullptr);

    posix_spawn_file_actions_t actions;
    int status = posix_spawn_file_actions_init(&actions);
    if (status != 0) return status;
    status = posix_spawn_file_actions_addclose(&actions, fds[0]);
    if (status == 0)
        status = posix_spawn_file_actions_adddup2(&actions, fds[1], outputFd);
    if (status == 0 && fds[1] != outputFd)
        status = posix_spawn_file_actions_addclose(&actions, fds[1]);
    if (status == 0)
        status = posix_spawnp(&pid, args[0], &actions, nullptr, args.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    return status;
}

// 运行一个固定命令（参数数组，不经过 shell），捕获 stderr。
int runCapture(const std::vector<std::string>& argv, std::string& errOut) {
    int fds[2];
    if (pipe(fds) != 0) return -1;

    pid_t pid = 0;
    const int rc = spawnWithPipe(argv, fds, STDERR_FILENO, pid);
    close(fds[1]);

    errOut.clear();
    if (rc != 0) {
        close(fds[0]);
        return -1;
    }

    int status = 0;
    bool timedOut = false;
    if (!collectOutput(fds[0], pid, errOut, status, &timedOut)) {
        if (timedOut) {
            if (!errOut.empty() && errOut.back() != '\n') errOut += '\n';
            errOut += "链接器超时（可用 CMINUS_LINK_TIMEOUT_MS 调整上限）\n";
            return 124;
        }
        return -1;
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return 128;
}

// xcrun 询问 SDK 路径/版本。
std::string xcrun(const std::string& what) {
    std::string out;
    int fds[2];
    if (pipe(fds) != 0) return out;

    const std::vector<std::string> argv = {"xcrun", "--sdk", "macosx", what};

    pid_t pid = 0;
    const int rc = spawnWithPipe(argv, fds, STDOUT_FILENO, pid);
    close(fds[1]);
    if (rc != 0) {
        close(fds[0]);
        return out;
    }

    int status = 0;
    if (!collectOutput(fds[0], pid, out, status, nullptr) ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 0) return {};
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    return out;
}

#endif

} // namespace

#ifdef _WIN32
int64_t nowMsWin() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

int64_t linkTimeoutMsWin() {
    if (const char* setting = std::getenv("CMINUS_LINK_TIMEOUT_MS")) {
        if (*setting) {
            char* end = nullptr;
            const long long value = std::strtoll(setting, &end, 10);
            if (end && *end == '\0' && value > 0 && value <= 24LL * 3600 * 1000)
                return static_cast<int64_t>(value);
        }
    }
    return 10LL * 60 * 1000;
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

// Windows：用 MinGW g++/clang++ 驱动链接 COFF 目标文件。
int runCaptureWin(const std::vector<std::string>& argv, std::string& errOut) {
    errOut.clear();
    std::string cmdline;
    for (size_t i = 0; i < argv.size(); ++i) {
        if (i) cmdline.push_back(' ');
        cmdline += quoteWindowsArgument(argv[i]);
    }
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
    const int64_t deadline = nowMsWin() + linkTimeoutMsWin();
    char buffer[4096];
    bool timedOut = false;
    for (;;) {
        DWORD avail = 0;
        if (!PeekNamedPipe(readPipe, nullptr, 0, nullptr, &avail, nullptr)) break;
        if (avail > 0) {
            DWORD got = 0;
            const DWORD want = avail < sizeof buffer ? avail : static_cast<DWORD>(sizeof buffer);
            if (!ReadFile(readPipe, buffer, want, &got, nullptr) || got == 0) break;
            errOut.append(buffer, buffer + got);
            continue;
        }
        const DWORD wait = WaitForSingleObject(pi.hProcess, 50);
        if (wait == WAIT_OBJECT_0) {
            while (PeekNamedPipe(readPipe, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
                DWORD got = 0;
                const DWORD want = avail < sizeof buffer ? avail : static_cast<DWORD>(sizeof buffer);
                if (!ReadFile(readPipe, buffer, want, &got, nullptr) || got == 0) break;
                errOut.append(buffer, buffer + got);
            }
            break;
        }
        if (nowMsWin() >= deadline) {
            timedOut = true;
            TerminateProcess(pi.hProcess, 124);
            WaitForSingleObject(pi.hProcess, 5000);
            break;
        }
    }
    CloseHandle(readPipe);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (timedOut) {
        if (!errOut.empty() && errOut.back() != '\n') errOut += '\n';
        errOut += "链接器超时（可用 CMINUS_LINK_TIMEOUT_MS 调整上限）\n";
        return 124;
    }
    return static_cast<int>(code);
}

bool fileExistsWin(const char* path) {
    const DWORD attr = GetFileAttributesA(path);
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

std::string findMingwDriver() {
    if (const char* env = std::getenv("CMINUS_WINDOWS_CXX")) {
        if (env && *env) return env;
    }
#if defined(__aarch64__) || defined(_M_ARM64)
    return "clang++.exe";
#else
    // 运行时库由构建编译器的同一条工具链生成：CLANG64 构建应优先用
    // clang++ 链接，UCRT64/GCC 构建才优先用 g++。否则同时安装两套 MSYS2
    // 工具链时，UCRT64 g++ 会被默认选中，并把 CLANG64 的 libc++ 目标链接坏。
    // CMINUS_WINDOWS_CXX 仍可显式覆盖。
#if defined(__clang__)
    static const char* pathCandidates[] = {
        "C:\\msys64\\clang64\\bin\\clang++.exe",
        "C:\\msys64\\ucrt64\\bin\\g++.exe",
        "C:\\msys64\\mingw64\\bin\\g++.exe",
    };
#else
    static const char* pathCandidates[] = {
        "C:\\msys64\\ucrt64\\bin\\g++.exe",
        "C:\\msys64\\mingw64\\bin\\g++.exe",
        "C:\\msys64\\clang64\\bin\\clang++.exe",
    };
#endif
    for (const char* c : pathCandidates) {
        if (fileExistsWin(c)) return c;
    }
#if defined(__clang__)
    static const char* names[] = {"clang++.exe", "g++.exe", "c++.exe"};
#else
    static const char* names[] = {"g++.exe", "clang++.exe", "c++.exe"};
#endif
    for (const char* n : names) {
        char buf[MAX_PATH];
        if (SearchPathA(nullptr, n, nullptr, MAX_PATH, buf, nullptr)) return buf;
    }
#if defined(__clang__)
    return "clang++.exe";
#else
    return "g++.exe";
#endif
#endif
}
#endif

std::string newestNdkUnder(const std::string& root) {
#ifndef _WIN32
    DIR* dir = opendir(root.c_str());
    if (!dir) return {};
    std::string best;
    while (dirent* ent = readdir(dir)) {
        if (ent->d_name[0] == '.') continue;
        const std::string path = root + "/" + ent->d_name;
        if (path > best) best = path;
    }
    closedir(dir);
    return best;
#else
    (void)root;
    return {};
#endif
}

std::string findAndroidNdk() {
    if (const char* env = std::getenv("ANDROID_NDK_HOME"))
        if (*env) return env;
    if (const char* env = std::getenv("ANDROID_NDK_ROOT"))
        if (*env) return env;
    const char* home = std::getenv("HOME");
    const char* androidHome = std::getenv("ANDROID_HOME");
    std::string best;
    auto consider = [&](const std::string& path) {
        if (!path.empty() && path > best) best = path;
    };
    if (androidHome && *androidHome) consider(newestNdkUnder(std::string(androidHome) + "/ndk"));
    if (home && *home) {
        consider(newestNdkUnder(std::string(home) + "/Library/Android/sdk/ndk"));
        consider(newestNdkUnder(std::string(home) + "/Android/Sdk/ndk"));
    }
    return best;
}

std::string ndkClang(const std::string& ndk) {
    const char* tags[] = {
#if defined(__APPLE__) && defined(__aarch64__)
        "darwin-arm64", "darwin-x86_64",
#elif defined(__APPLE__)
        "darwin-x86_64", "darwin-arm64",
#elif defined(_WIN32)
        "windows-x86_64",
#elif defined(__aarch64__)
        "linux-aarch64", "linux-x86_64",
#else
        "linux-x86_64", "linux-aarch64",
#endif
    };
    for (const char* tag : tags) {
        std::string path = ndk + "/toolchains/llvm/prebuilt/" + tag + "/bin/clang++";
#ifdef _WIN32
        path += ".exe";
#endif
        if (std::ifstream(path).good()) return path;
    }
    return {};
}

int Linker::link(const Input& input) {
    std::vector<std::string> extraObjects;
    for (const auto& path : input.extraObjects) {
        if (path.empty()) {
            std::cerr << "链接输入路径不能为空\n";
            return 1;
        }
        extraObjects.push_back(path.front() == '-' || path.front() == '@' ? "./" + path : path);
    }

    auto capture = [](const std::vector<std::string>& argv, std::string& err) {
#ifdef _WIN32
        return runCaptureWin(argv, err);
#else
        return runCapture(argv, err);
#endif
    };
    auto report = [](int rc, const std::string& err, const char* missing) {
        std::cerr << "链接失败（退出码 " << rc << "）\n";
        if (!err.empty()) std::cerr << err;
        else std::cerr << missing;
        return 1;
    };

    if (input.platform == "ios" || input.platform == "ios-simulator") {
#ifndef __APPLE__
        std::cerr << "iOS 链接需要在 macOS 上运行\n"
                  << "  原因: 要用 Xcode 的 iphoneos 或 iphonesimulator SDK。\n";
        return 1;
#else
        const bool device = input.platform == "ios";
        const char* sdk = device ? "iphoneos" : "iphonesimulator";
        const char* minFlag = device ? "-miphoneos-version-min=15.0" : "-mios-simulator-version-min=15.0";
        std::vector<std::string> argv = {
            "xcrun", "--sdk", sdk, "clang++",
            "-arch", input.arch,
            minFlag,
            "-fno-stack-check",
            "-o", input.outputPath,
            input.objectPath,
            input.runtimeLib,
        };
        if (!input.sanitize.empty())
            argv.push_back("-fsanitize=" + input.sanitize);
        argv.insert(argv.end(), extraObjects.begin(), extraObjects.end());
        argv.insert(argv.end(), {"-lc++", "-framework", "Foundation", "-framework", "UIKit"});
        std::string err;
        const int rc = capture(argv, err);
        if (rc != 0)
            return report(rc, err, "  原因: xcrun 或对应的 iOS SDK 不可用。\n  处理: 安装 Xcode。\n");
        return 0;
#endif
    }

    if (input.platform == "android") {
        const std::string ndk = findAndroidNdk();
        const std::string clang = ndk.empty() ? std::string() : ndkClang(ndk);
        if (clang.empty()) {
            std::cerr << "找不到 Android NDK\n"
                      << "  原因: 交叉链接需要 NDK 里的 clang++。\n"
                      << "  处理: 安装 NDK，或设置 ANDROID_NDK_HOME。\n";
            return 1;
        }
        const std::string triple = input.arch == "arm64"
            ? "aarch64-linux-android24" : "x86_64-linux-android24";
        std::vector<std::string> argv = {
            clang,
            "--target=" + triple,
            "-fPIE", "-pie",
            // Android 15 devices can use 16 KiB pages. Align the generated
            // executable's load segments for that page size; 16 KiB-aligned
            // PIE images remain valid on 4 KiB devices.
            "-Wl,-z,max-page-size=16384",
            "-static-libstdc++",
            "-o", input.outputPath,
            input.objectPath,
            input.runtimeLib,
        };
        if (!input.sanitize.empty())
            argv.push_back("-fsanitize=" + input.sanitize);
        argv.insert(argv.end(), extraObjects.begin(), extraObjects.end());
        std::string err;
        const int rc = capture(argv, err);
        if (rc != 0)
            return report(rc, err, "  原因: NDK clang++ 链接失败。\n");
        return 0;
    }

#ifdef _WIN32
    // ---- Windows / MinGW UCRT：g++ 当驱动，补上 ws2_32 ----
    const std::string driver = findMingwDriver();
    std::vector<std::string> argv = {
        driver,
        "-o", input.outputPath,
        input.objectPath,
        input.runtimeLib,
    };
    if (!input.sanitize.empty())
        argv.push_back("-fsanitize=" + input.sanitize);
    argv.insert(argv.end(), extraObjects.begin(), extraObjects.end());
    argv.insert(argv.end(), {"-lstdc++", "-lpthread", "-lws2_32"});
    std::string err;
    int rc = runCaptureWin(argv, err);
    if (rc != 0) {
        std::cerr << "链接失败（退出码 " << rc << "）\n";
        if (!err.empty()) std::cerr << err;
        else std::cerr << "  原因: 找不到或无法运行 MinGW g++/clang++。\n"
                       << "  处理: 安装与编译器匹配的 MSYS2 工具链（CLANG64/UCRT64），或设置 CMINUS_WINDOWS_CXX。\n";
        return 1;
    }
    return 0;
#else

#if defined(__APPLE__)
    // ---- macOS：直接调用系统 ld ----
    //
    // ld 不像 clang 那样自动补系统库与 SDK 路径，参数必须自己给全：
    //   -arch x86_64              目标架构
    //   -platform_version  ...    平台与最低/目标版本
    //   -syslibroot <sdk>         系统库搜索根
    //   -lSystem                  基础 C 运行时
    //   -lc++                     运行时库由 C++ 写成，需要 libc++

    const std::string sdk = input.sdkPath.empty() ? xcrun("--show-sdk-path") : input.sdkPath;
    if (sdk.empty() || access(sdk.c_str(), R_OK) != 0) {
        std::cerr << "找不到 macOS SDK\n"
                  << "  原因: xcrun --sdk macosx --show-sdk-path 没有输出可用路径。\n"
                  << "  处理: 运行 xcode-select --install 安装 Xcode 命令行工具。\n";
        return 1;
    }
    std::string sdkVersion = input.sdkVersion.empty()
        ? xcrun("--show-sdk-version") : input.sdkVersion;
    if (sdkVersion.empty()) sdkVersion = "14.0";
    const std::string minVersion = input.minVersion.empty() ? "14.0.0" : input.minVersion;

    if (!input.sanitize.empty()) {
        // ASan/TSan 的运行时由 clang 驱动选择与链接；ld 不认识 -fsanitize。
        // 只有启用 CMINUS_RUNTIME_SANITIZE 时改走 clang++，正常构建仍直接用 ld。
        std::vector<std::string> argv = {
            "xcrun", "--sdk", "macosx", "clang++",
            "-arch", input.arch,
            "-isysroot", sdk,
            "-mmacosx-version-min=" + minVersion,
            "-fsanitize=" + input.sanitize,
            "-fno-omit-frame-pointer",
            "-o", input.outputPath,
            input.objectPath,
            input.runtimeLib,
        };
        argv.insert(argv.end(), extraObjects.begin(), extraObjects.end());
        argv.push_back("-lc++");
        std::string err;
        const int rc = runCapture(argv, err);
        if (rc != 0) {
            std::cerr << "链接失败（退出码 " << rc << "）\n";
            if (!err.empty()) std::cerr << err;
            else std::cerr << "  原因: 找不到 xcrun/clang++，或 sanitizer 运行时不可用。\n";
            return 1;
        }
        return 0;
    }

    // Let xcrun resolve and execute the selected SDK's linker in one step.
    std::vector<std::string> argv = {
        "xcrun", "--sdk", "macosx", "ld",
        "-demangle", "-dynamic",
        "-arch", input.arch,
        "-platform_version", "macos", minVersion, sdkVersion,
        "-syslibroot", sdk,
        "-o", input.outputPath,
        input.objectPath,
        input.runtimeLib,
        "-lSystem",
        "-lc++",
    };

    argv.insert(argv.end() - 3, extraObjects.begin(), extraObjects.end());
    std::string err;
    int rc = runCapture(argv, err);
    if (rc != 0) {
        std::cerr << "链接失败（退出码 " << rc << "）\n";
        if (!err.empty()) std::cerr << err;
        else std::cerr << "  链接器没有输出诊断。\n";
        return 1;
    }
    return 0;
#else
    // ---- Linux：用系统 cc 当驱动 ----
    // 它自己会补 crt 目标文件、libc、libm 与动态链接器路径。
    // 正常产物静态链接 libstdc++/libgcc，避免短程序在启动时再装入这两份动态库。
    // sanitizer 构建仍走动态 libstdc++，以便与插桩运行时一起解析。
    std::vector<std::string> argv = {
        "cc",
        "-o", input.outputPath,
        input.objectPath,
        input.runtimeLib,
    };
    if (!input.sanitize.empty())
        argv.push_back("-fsanitize=" + input.sanitize);
    argv.insert(argv.end(), extraObjects.begin(), extraObjects.end());
    if (input.sanitize.empty()) {
        argv.insert(argv.end(), {
            "-static-libgcc",
            "-Wl,-Bstatic", "-lstdc++", "-Wl,-Bdynamic",
            "-lpthread", "-lm",
        });
    } else {
        argv.insert(argv.end(), {"-lstdc++", "-lpthread", "-lm"});
    }
    std::string err;
    int rc = runCapture(argv, err);
    if (rc != 0) {
        std::cerr << "链接失败（退出码 " << rc << "）\n";
        if (!err.empty()) std::cerr << err;
        else std::cerr << "  原因: 找不到或无法运行系统 cc。\n"
                       << "  处理: Debian/Ubuntu 执行 sudo apt install build-essential；"
                       << "Fedora 执行 sudo dnf install gcc gcc-c++ binutils libstdc++-static；"
                       << "Arch 执行 sudo pacman -S base-devel。\n";
        return 1;
    }
    return 0;
#endif

#endif
}

} // namespace backend

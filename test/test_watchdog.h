#pragma once
// 测试进程的可选超时看门狗。与生成的 C-- 程序不同，这些 C++ 测试有自己的
// main，不会经过 runtime_main 的 CMINUS_WATCHDOG_MS 路径；CMake 在 CTest
// 属性里给它们设置同一个环境变量，超时后先打印标记再 abort（或按测试要求 exit），
// 让 CI 的 core/LocalDumps 和测试日志能指出挂起进程。
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#if defined(_WIN32)
#include <io.h>
#else
#include <unistd.h>
#endif

inline void installTestWatchdog() {
    const char* setting = std::getenv("CMINUS_WATCHDOG_MS");
    if (!setting || !*setting) return;
    char* end = nullptr;
    const long long milliseconds = std::strtoll(setting, &end, 10);
    if (!end || *end || milliseconds <= 0) {
        std::fprintf(stderr, "warning: invalid CMINUS_WATCHDOG_MS=%s\n", setting);
        return;
    }
    bool exitMode = false;
    int exitCode = 124;
    if (const char* mode = std::getenv("CMINUS_WATCHDOG_MODE")) {
        if (std::strcmp(mode, "exit") == 0) {
            exitMode = true;
            if (const char* code = std::getenv("CMINUS_WATCHDOG_EXIT_CODE")) {
                char* codeEnd = nullptr;
                const long parsed = std::strtol(code, &codeEnd, 10);
                if (codeEnd && !*codeEnd && parsed > 0 && parsed <= 255)
                    exitCode = static_cast<int>(parsed);
            }
        }
    }
    // Prebuild the message and use the raw OS write at expiry: the main
    // thread may be stuck holding the C stdio/allocation lock, and an
    // fprintf() from the watchdog would then block forever instead of
    // reporting the timeout.
    std::string message = "=== CMINUS TEST WATCHDOG TIMEOUT after " +
                          std::to_string(milliseconds) + " ms ===\n";
    std::thread([message = std::move(message), milliseconds, exitMode, exitCode] {
        std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
#if defined(_WIN32)
        (void)::_write(2, message.data(), static_cast<unsigned>(message.size()));
#else
        (void)::write(STDERR_FILENO, message.data(), message.size());
#endif
        if (exitMode) std::_Exit(exitCode);
        std::abort();
    }).detach();
}

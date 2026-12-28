#include "../src/runtime/Runtime.h"
#include <csignal>
#include <cstdio>
#include <cstring>

#if CM_ASYNC_PREEMPT && !defined(_WIN32)
namespace {
void customSignalInfo(int, siginfo_t*, void*) {}

int runMode(const char* mode) {
    struct sigaction setup {};
    sigemptyset(&setup.sa_mask);
    setup.sa_flags = SA_SIGINFO;
    int expected = 0;
    bool expectInstall = false;
    if (std::strcmp(mode, "default") == 0) {
        setup.sa_handler = SIG_DFL;
        expectInstall = true;
    } else if (std::strcmp(mode, "ignored") == 0) {
        setup.sa_handler = SIG_IGN;
        expectInstall = true;
    } else if (std::strcmp(mode, "custom") == 0) {
        setup.sa_sigaction = customSignalInfo;
        expectInstall = false;
    } else {
        std::fprintf(stderr, "unknown signal-conflict mode: %s\n", mode);
        return 2;
    }
    if (sigaction(SIGURG, &setup, nullptr) != 0) {
        std::perror("sigaction(SIGURG)");
        return 3;
    }
    const bool installed = runtime::installAsyncPreemptSignal();
    struct sigaction current {};
    if (sigaction(SIGURG, nullptr, &current) != 0) {
        std::perror("sigaction(SIGURG query)");
        return 4;
    }
    if (installed != expectInstall) {
        std::fprintf(stderr, "%s mode: install returned %d, expected %d\n",
                     mode, installed ? 1 : 0, expectInstall ? 1 : 0);
        return 5;
    }
    if (expectInstall) {
        if (current.sa_handler == SIG_DFL || current.sa_handler == SIG_IGN) {
            std::fprintf(stderr, "%s mode: runtime handler was not installed\n", mode);
            return 6;
        }
    } else if (current.sa_sigaction != customSignalInfo) {
        std::fprintf(stderr, "custom mode: host handler was overwritten\n");
        return 7;
    }
    return 0;
}
}

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    return runMode(argv[1]);
}
#else
int main() { return 0; }
#endif

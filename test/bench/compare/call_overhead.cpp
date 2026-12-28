#include <cstdio>

#if defined(_MSC_VER)
#define CMINUS_NOINLINE __declspec(noinline)
#else
#define CMINUS_NOINLINE __attribute__((noinline))
#endif

volatile int N = 1000000;
int sink = 0;

int pong(int n);

CMINUS_NOINLINE int ping(int n) {
    if (n <= 0) {
        sink = sink + 1;
        return 0;
    }
    return pong(n - 1) + 1;
}

CMINUS_NOINLINE int pong(int n) {
    if (n <= 0) {
        sink = sink + 1;
        return 1;
    }
    return ping(n - 1) + 1;
}

int main() {
    int total = 0;
    for (int i = 0; i < N; i++) {
        total = total + ping(20);
    }
    std::printf("call %d %d\n", total, sink);
    return 0;
}

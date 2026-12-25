#include <cstdio>

volatile int N = 40;

int fib(int n) {
    if (n < 2) {
        return n;
    }
    return fib(n - 1) + fib(n - 2);
}

int main() {
    std::printf("fib %d\n", fib(N));
    return 0;
}

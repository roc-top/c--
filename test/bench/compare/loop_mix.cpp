#include <cstdint>
#include <cstdio>

volatile int N = 50000000;

uint32_t mixLoop(int n) {
    uint32_t s = 1;
    for (int i = 0; i < n; i++) {
        s = s * 1664525u + 1013904223u;
        s = s ^ (s >> 13);
    }
    return s;
}

int main() {
    std::printf("loop_mix %u\n", mixLoop(N));
    return 0;
}

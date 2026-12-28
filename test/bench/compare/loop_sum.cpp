#include <cstdint>
#include <cstdio>

volatile int N = 150000000;

uint64_t sumLoop(int n) {
    uint64_t s = 0;
    for (int i = 0; i < n; i++) {
        s = s + static_cast<uint32_t>(i);
    }
    return s;
}

int main() {
    std::printf("loop_sum %llu\n",
                static_cast<unsigned long long>(sumLoop(N)));
    return 0;
}

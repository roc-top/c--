#include <cstdint>
#include <cstdio>
struct Box {
    uint32_t v = 0;
    uint32_t run(int n) {
        for (int i = 0; i < n; i++) v = v + static_cast<uint32_t>(i);
        return v;
    }
};
volatile int N = 50000000;
int main() { Box* b = new Box(); std::printf("object_this %u\n", b->run(N)); delete b; return 0; }

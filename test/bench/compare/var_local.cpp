#include <cstdint>
#include <cstdio>

struct Var { uint64_t tag; uint64_t payload; };
volatile int N = 20000000;

uint32_t varLocalLoop(int n) {
    Var v{1, 0};
    uint32_t s = 0;
    for (int i = 0; i < n; i++) {
        v.tag = 1;
        v.payload = static_cast<uint32_t>(i);
        s = s + static_cast<uint32_t>(v.payload);
    }
    return s;
}

int main() { std::printf("var_local %u\n", varLocalLoop(N)); return 0; }

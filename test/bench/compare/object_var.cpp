#include <cstdint>
#include <cstdio>

// Matches the 16-byte tagged representation used by C-- var on 64-bit targets.
struct Var {
    uint64_t tag;
    uint64_t payload;
};

struct Box {
    Var v;
};

volatile int N = 20000000;

uint32_t varLoop(int n) {
    Box* box = new Box{};
    box->v.tag = 1; // integer
    box->v.payload = 0;
    uint32_t s = 0;
    for (int i = 0; i < n; i++) {
        box->v.tag = 1;
        box->v.payload = static_cast<uint32_t>(i);
        s = s + static_cast<uint32_t>(box->v.payload);
    }
    uint32_t result = s;
    delete box;
    return result;
}

int main() {
    std::printf("object_var %u\n", varLoop(N));
    return 0;
}

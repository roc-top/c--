#include <cstdint>
#include <cstdio>

struct Box {
    uint32_t v;
};

volatile int N = 50000000;

uint32_t objectLoop(int n) {
    Box* box = new Box{1};
    for (int i = 0; i < n; i++) {
        box->v = box->v + static_cast<uint32_t>(i);
    }
    uint32_t result = box->v;
    delete box;
    return result;
}

int main() {
    std::printf("object_fields %u\n", objectLoop(N));
    return 0;
}

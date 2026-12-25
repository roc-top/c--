#include <cstdint>
#include <cstdio>
struct Var { uint64_t tag; uint64_t payload; };
struct Box { Var v; };
volatile int N = 20000000;
int varFieldWrite(int n) {
    Box* box = new Box{};
    for (int i = 0; i < n; i++) {
        box->v.tag = 1;
        box->v.payload = static_cast<uint32_t>(i);
    }
    int result = static_cast<int>(box->v.payload);
    delete box;
    return result;
}
int main() { std::printf("var_field_write %d\n", varFieldWrite(N)); return 0; }

#include <cstdint>
#include <cstdio>
struct Var { uint64_t tag; uint64_t payload; };
struct Box { Var v; };
volatile int N = 20000000;
int varFieldRead(int n) {
    Box* box = new Box{};
    box->v.tag = 1;
    box->v.payload = 7;
    int s = 0;
    for (int i = 0; i < n; i++) s += static_cast<int>(box->v.payload);
    int result = s;
    delete box;
    return result;
}
int main() { std::printf("var_field_read %d\n", varFieldRead(N)); return 0; }

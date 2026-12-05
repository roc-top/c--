#include "../src/runtime/VarValue.h"
#include <cstdlib>
#include <cstring>
#include <limits>
#include <cstdio>
using runtime::value::Value;
using runtime::value::Kind;
static void check(bool condition) { if (!condition) std::abort(); }
int main() {
    check(Value{}.kind() == Kind::Null && !Value{}.hasReference());
    auto max = Value::scalar(Kind::U64, UINT64_MAX);
    check(max.payload == UINT64_MAX && !max.hasReference());
    auto ch = Value::scalar(Kind::Char,65), small = Value::scalar(Kind::I8,65);
    check(ch.kind() != small.kind() && ch.payload == small.payload);
    uint64_t samples[] = {0,UINT64_MAX,UINT64_C(0x8000000000000000),UINT64_C(0x7ff8000000001234)};
    for (auto bits : samples) check(Value::scalar(Kind::F64,bits).payload == bits);
    unsigned char bytes[14] = {0,255,1,2,3,4,5,6,7,8,9,10,11,12};
    for (size_t n=0;n<=14;++n) {
        auto string = Value::shortString(bytes,n);
        unsigned char copied[14] = {};
        check(string.kind() == Kind::String && !string.hasReference());
        check(string.copyShortString(copied) == n && std::memcmp(copied,bytes,n) == 0);
    }
    int object = 0;
    auto ref = Value::reference(Kind::Object,&object);
    check(ref.hasReference() && ref.reference() == &object);
    bool rejected = false;
    try { Value::shortString(bytes,15); } catch (const std::length_error&) { rejected = true; }
    check(rejected);
    std::puts("compact value encoding ok");
}

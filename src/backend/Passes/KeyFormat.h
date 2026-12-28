#pragma once

#include <cstdint>
#include <string>

namespace backend {
namespace keyfmt {

// GVN 键只需要在同一进程内保持相等判定一致；手工输出十进制/十六进制
// 可以避开 glibc snprintf 的重型格式化路径。
inline void appendUnsigned(std::string& out, unsigned value) {
    char buffer[16];
    size_t count = 0;
    do {
        buffer[count++] = static_cast<char>('0' + value % 10);
        value /= 10;
    } while (value);
    while (count) out.push_back(buffer[--count]);
}

inline void appendPointer(std::string& out, const void* pointer) {
    static const char digits[] = "0123456789abcdef";
    uintptr_t value = reinterpret_cast<uintptr_t>(pointer);
    if (!value) {
        out.push_back('0');
        return;
    }
    char buffer[sizeof(uintptr_t) * 2];
    size_t count = 0;
    while (value) {
        buffer[count++] = digits[value & 0xf];
        value >>= 4;
    }
    while (count) out.push_back(buffer[--count]);
}

} // namespace keyfmt
} // namespace backend

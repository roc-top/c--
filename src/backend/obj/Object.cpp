#include "Object.h"

namespace backend {
namespace obj {

Target hostTarget() {
    Target t;
#if defined(__APPLE__)
    t.os = Os::MacOS;
#elif defined(_WIN32)
    t.os = Os::Windows;
#else
    t.os = Os::Linux;
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
    t.arch = Arch::Arm64;
#else
    t.arch = Arch::X64;
#endif
    return t;
}

} // 结束 obj 命名空间
} // 结束 backend 命名空间

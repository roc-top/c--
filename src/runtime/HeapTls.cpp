// Heap 屏障 TLS：单独编译，保证整进程只有一份 thread_local。
#define RUNTIME_SKIP_STACK_HELPERS
#include "Runtime.h"

namespace runtime {

Heap::Sink& Heap::sink() {
#if defined(__GNUC__) || defined(__clang__)
    static thread_local Sink state __attribute__((tls_model("initial-exec"))) =
        {nullptr, nullptr, nullptr, nullptr};
#else
    static thread_local Sink state{nullptr, nullptr, nullptr, nullptr};
#endif
    return state;
}

#if defined(__GNUC__) || defined(__clang__)
static thread_local StackThread g_stackThreadTls __attribute__((tls_model("initial-exec")));
// 指针本身是常量初始化，热路径只做一次 TLV，不再走 StackThread 的动态初始化守卫。
thread_local StackThread* stackThreadCache __attribute__((tls_model("initial-exec"))) = nullptr;
#else
static thread_local StackThread g_stackThreadTls;
thread_local StackThread* stackThreadCache = nullptr;
#endif

StackThread& stackThreadSlow() {
    stackThreadCache = &g_stackThreadTls;
    return g_stackThreadTls;
}

Heap::Scratch& Heap::scratch() {
#if defined(__GNUC__) || defined(__clang__)
    static thread_local Scratch state __attribute__((tls_model("initial-exec")));
#else
    static thread_local Scratch state;
#endif
    return state;
}

} // namespace runtime

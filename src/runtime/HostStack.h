#pragma once
// 宿主栈：执行外部 C 调用时使用的稳定原生栈。语言栈会增长/收缩，
// 因此原生指针、TLS 与 libc 调用状态不能放在语言栈上。
#include "Stack.h"

namespace runtime {
#if defined(_WIN32)
// Win64 UCRT（堆/stdio）在宿主栈上比 POSIX libc 更吃栈；128KiB 在多 M
// 并发 await/cancel 时会偶发顶穿到 lo（RtlAllocateHeap 里 push 踩 PROT_NONE）。
constexpr size_t kHostStack = 512 * 1024;
#else
constexpr size_t kHostStack = 128 * 1024;
#endif

struct HostBlock {
    uintptr_t mem = 0, lo = 0, hi = 0;
    HostBlock* next = nullptr;
};
#if defined(_WIN32)
inline void useHostStackBounds(HostBlock* host) {
    if (!host) return;
    useStackBounds(host->hi, host->lo, host->mem);
    // 同步 systemStack*：callOnSystem / grow 必须按 HostBlock 恢复 TEB，不能依赖
    // 可能已被语言栈污染的 TEB 快照。
    StackThread& t = stackThread();
    t.systemStackBase = reinterpret_cast<void*>(host->hi);
    t.systemStackLimit = reinterpret_cast<void*>(host->lo);
    t.systemStackDealloc = reinterpret_cast<void*>(host->mem);
}
#else
inline void useHostStackBounds(HostBlock*) {}
#endif
}  // namespace runtime

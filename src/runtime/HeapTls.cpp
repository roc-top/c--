// Heap 屏障 TLS：单独编译，保证整进程只有一份 thread_local。
#define RUNTIME_SKIP_STACK_HELPERS
#include "Runtime.h"

namespace runtime {

Heap::Sink& Heap::sink() {
    static thread_local Sink state{nullptr, nullptr, nullptr, nullptr};
    return state;
}

Heap::Scratch& Heap::scratch() {
    static thread_local Scratch state;
    return state;
}

} // namespace runtime

#pragma once
// ThreadSanitizer 构建探测。只有显式 -fsanitize=thread 时 CM_THREAD_SANITIZER 为 1；
// 测试/运行时可以用它选择 sanitizer 友好的子集或补充诊断。
#if defined(__has_feature)
#  if __has_feature(thread_sanitizer)
#    define CM_THREAD_SANITIZER 1
#  endif
#endif
#if defined(__SANITIZE_THREAD__)
#  ifndef CM_THREAD_SANITIZER
#    define CM_THREAD_SANITIZER 1
#  endif
#endif
#ifndef CM_THREAD_SANITIZER
#  define CM_THREAD_SANITIZER 0
#endif

#if CM_THREAD_SANITIZER
extern "C" {
void* __tsan_get_current_fiber(void);
void* __tsan_create_fiber(unsigned flags);
void __tsan_destroy_fiber(void* fiber);
void __tsan_switch_to_fiber(void* fiber, unsigned flags);
}
#endif

namespace runtime {
// 语言栈是用户态 fiber。TSan 默认把同一 OS 线程上的所有任务记成一条影子
// 调用栈；切栈后 CurrentStackId 会自己 SEGV。检测构建为每条语言栈建一个
// fiber，并在真正换栈前切换过去。
inline void* tsanCurrentFiber() {
#if CM_THREAD_SANITIZER
    return __tsan_get_current_fiber();
#else
    return nullptr;
#endif
}
inline void* tsanCreateFiber() {
#if CM_THREAD_SANITIZER
    return __tsan_create_fiber(0);
#else
    return nullptr;
#endif
}
inline void tsanDestroyFiber(void*& fiber) {
#if CM_THREAD_SANITIZER
    if (fiber) {
        __tsan_destroy_fiber(fiber);
        fiber = nullptr;
    }
#else
    fiber = nullptr;
#endif
}
}

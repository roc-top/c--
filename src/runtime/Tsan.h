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

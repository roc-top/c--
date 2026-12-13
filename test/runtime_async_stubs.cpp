// 头文件式 Runtime 测试不链 libcminus_rt 时，为共享异步跳板提供弱桩。
#include <stdint.h>

extern "C" void cm_async_note_spill(uintptr_t, uintptr_t) {}
extern "C" void cm_async_clear_spill(void) {}

// preempt_signal_test 可提供强符号以真正挂起；其它测试用此弱默认。
extern "C" void* cm_async_preempt(int) __attribute__((weak));
extern "C" void* cm_async_preempt(int) { return nullptr; }

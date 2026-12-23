// 头文件式 Runtime 测试不链 libcminus_rt 时，为共享异步跳板提供弱桩。
#include <stdint.h>

extern "C" void cm_async_note_spill(uintptr_t, uintptr_t) {}
extern "C" void cm_async_clear_spill(void) {}

// preempt_signal_test 可提供强符号以真正挂起；其它测试用此弱默认。
extern "C" void* cm_async_preempt(int) __attribute__((weak));
extern "C" void* cm_async_preempt(int) { return nullptr; }

// Standalone tests have no compiler-generated language frames. Use the
// same empty map ABI as the runtime library, without linking a second main.
#include "../src/runtime/Runtime.h"
extern "C" __attribute__((weak)) const runtime::CmGcFrameInfo cm_gc_frames[1]
    __asm__(CM_GC_FRAMES_ASM) = {};
extern "C" __attribute__((weak)) const uint32_t cm_gc_frame_count
    __asm__(CM_GC_FRAME_COUNT_ASM) = 0;
// 独立运行时测试没有编译器生成的异步函数区间表。
extern "C" __attribute__((weak)) const CmAsyncRange cm_async_funcs[1]
    __asm__(CM_ASYNC_RANGES_ASM) = {};
extern "C" __attribute__((weak)) const uint32_t cm_async_func_count
    __asm__(CM_ASYNC_RANGE_COUNT_ASM) = 0;
// 独立测试没有逐 PC 寄存器根表；运行时回退保守扫描。
extern "C" __attribute__((weak)) const CmGcRootFunc cm_gc_rootfuncs[1]
    __asm__(CM_GC_ROOTFUNCS_ASM) = {};
extern "C" __attribute__((weak)) const uint32_t cm_gc_rootfunc_count
    __asm__(CM_GC_ROOTFUNC_COUNT_ASM) = 0;
// 独立测试没有编译器生成的逐 PC 指针溢出槽表；运行时按空表处理。
extern "C" __attribute__((weak)) const CmGcStackRootFunc cm_gc_stackroots[1]
    __asm__(CM_GC_STACKROOTS_ASM) = {};
extern "C" __attribute__((weak)) const uint32_t cm_gc_stackroot_count
    __asm__(CM_GC_STACKROOT_COUNT_ASM) = 0;
extern "C" __attribute__((weak)) const runtime::CmGcFrameInfo cm_gc_precise_frames[1]
    __asm__(CM_GC_PRECISE_FRAMES_ASM) = {};
extern "C" __attribute__((weak)) const uint32_t cm_gc_precise_frame_count
    __asm__(CM_GC_PRECISE_FRAME_COUNT_ASM) = 0;

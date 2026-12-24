// AArch64 Linux system-stack switch with frame-pointer-based CFI.
//
// callOnSystem() changes SP to a separate system stack. GCC emits an
// SP-relative CFA for the surrounding C++ frame, so a native DWARF unwinder
// started from a frame on the system stack cannot find its way back to the
// language stack. This out-of-line switch has a fixed frame whose CFA is x29,
// which stays on the language stack across the switch.
#include "../Stack.h"

#include <cstddef>

#if defined(__aarch64__) && defined(__linux__) && !defined(__ANDROID__)
static_assert(offsetof(runtime::StackThread, fp) == 8,
              "StackThread::fp offset used by the arm64 switch changed");
static_assert(offsetof(runtime::StackThread, systemSp) == 16,
              "StackThread::systemSp offset used by the arm64 switch changed");
static_assert(offsetof(runtime::StackThread, heldSp) == 24,
              "StackThread::heldSp offset used by the arm64 switch changed");

__asm__(
    ".text\n"
    ".p2align 2\n"
    ".globl cm_call_on_system_aarch64\n"
    ".type cm_call_on_system_aarch64, %function\n"
    "cm_call_on_system_aarch64:\n"
    ".cfi_startproc\n"
    "stp x29, x30, [sp, #-16]!\n"
    ".cfi_def_cfa_offset 16\n"
    ".cfi_offset 29, -16\n"
    ".cfi_offset 30, -8\n"
    "mov x29, sp\n"
    ".cfi_def_cfa x29, 16\n"
    "stp x19, x20, [sp, #-32]!\n"
    "stp x21, x22, [sp, #16]\n"
    ".cfi_offset 19, -48\n"
    ".cfi_offset 20, -40\n"
    ".cfi_offset 21, -32\n"
    ".cfi_offset 22, -24\n"
    "mov x19, x2\n"
    "mov x20, x0\n"
    "mov x21, x1\n"
    "mov x22, x3\n"
    "mov x2, sp\n"
    "str x2, [x19, #24]\n"
    "str x29, [x19, #8]\n"
    "ldr x2, [x19, #16]\n"
    "bic x2, x2, #15\n"
    "mov sp, x2\n"
    "mov x0, x21\n"
    "blr x20\n"
    "blr x22\n"
    "mov x19, x0\n"
    "ldr x2, [x19, #24]\n"
    "mov sp, x2\n"
    "ldp x21, x22, [sp, #16]\n"
    "ldp x19, x20, [sp], #32\n"
    ".cfi_restore 19\n"
    ".cfi_restore 20\n"
    ".cfi_restore 21\n"
    ".cfi_restore 22\n"
    "ldp x29, x30, [sp], #16\n"
    ".cfi_def_cfa sp, 0\n"
    ".cfi_restore 29\n"
    ".cfi_restore 30\n"
    "ret\n"
    ".cfi_endproc\n"
    ".size cm_call_on_system_aarch64, .-cm_call_on_system_aarch64\n"
);
#endif

#pragma once
// 平台栈切换：x64/ARM64 汇编跳板、Win64 TEB 更新、宿主栈块，
// 以及从系统栈进入语言栈、再回到系统栈的调用封装。
#include "Stack.h"

namespace runtime {
#if defined(__aarch64__) && \
    ((defined(__linux__) && !defined(__ANDROID__)) || defined(__APPLE__))
// Has its own x29-based CFI so a native unwind can cross the system-stack
// switch. The inline path below cannot: GCC emits SP-relative CFA for the C++
// frame around the switch, which becomes invalid once SP moves to the system
// stack. macOS AArch64 also needs the explicit x29 CFI for lldb to cross the
// FFI system-stack boundary.
extern "C" void cm_call_on_system_aarch64(void (*fn)(void*), void* arg,
                                          StackThread* thread,
                                          StackThread* (*getter)());
#endif
// 栈切换内联汇编改变 rsp 并手写固定寄存器约束；ASan/TSan 插桩会额外占用寄存器
// 或插入栈检查，导致内联汇编无法编码。只关闭这两个汇编封装自身的插桩，被调用的
// fn 仍在各自定义处插桩。
#if defined(__clang__)
#define CM_NO_STACK_SWITCH_SANITIZE     __attribute__((no_sanitize("address"), no_sanitize("thread")))
#elif defined(__GNUC__)
#define CM_NO_STACK_SWITCH_SANITIZE     __attribute__((no_sanitize_address, no_sanitize_thread))
#else
#define CM_NO_STACK_SWITCH_SANITIZE
#endif
// 合成语言栈帧和扫描语言栈会直接访问 ASan 无法识别的自定义栈内存；这些函数
// 由运行时自己维护边界，关闭 ASan 地址检查以避免把合法栈访问误判为 redzone。
#if defined(__clang__)
#define CM_NO_RAW_STACK_ASAN            __attribute__((no_sanitize("address")))
#elif defined(__GNUC__)
#define CM_NO_RAW_STACK_ASAN            __attribute__((no_sanitize_address))
#else
#define CM_NO_RAW_STACK_ASAN
#endif
#if defined(_WIN32) && defined(__x86_64__)
// Win64：GS 基址即 TEB。切栈后写 StackBase/Limit；DeallocationStack 仍走
// setTibDeallocationStack（C++），避免在 asm 里写错 TEB 尾部偏移。
#define CM_WIN_TEB_APPLY_SYS(baseReg, limitReg, deallocReg) \
    "movq " baseReg ", %%gs:0x8\n" \
    "movq " limitReg ", %%gs:0x10\n" \
    "movq " deallocReg ", %%gs:0x1478\n"
#define CM_WIN_TEB_APPLY_LANG_FROM_STACK(blockReg) \
    "movq 8(" blockReg "), %%rax\n" \
    "movq %%rax, %%gs:0x8\n" \
    "movq (" blockReg "), %%rax\n" \
    "movq %%rax, %%gs:0x10\n" \
    "movq 32(" blockReg "), %%rax\n" \
    "movq %%rax, %%gs:0x1478\n"
#endif

CM_NO_STACK_SWITCH_SANITIZE inline void callOnStack(void* sp, void (*fn)(void*), void* arg) {
    // 可能在一个挂起点之后被调用；任务可能已换到另一个 OS 线程。
    StackThread* thread = &stackThreadAfterSwitch();
#if defined(_WIN32)
    // 宿主栈边界以 HostBlock 为准（useHostStackBounds 已写入 systemStack*）。
    // 若此处再从 TEB 抓一次，可能把语言栈的 StackLimit 误存进去（hostActive 期间
    // TEB 已是语言栈），随后 callOnSystem 恢复错界，UCRT _chkstk 会朝语言护页探测并 SEGV。
    if (!thread->hostActive || !thread->systemStackBase) {
        runtime::platform::tibStackBounds(&thread->systemStackBase, &thread->systemStackLimit,
                                          &thread->systemStackDealloc);
    }
#endif
#if defined(__x86_64__) && defined(_WIN32)
    void* sysBase = thread->systemStackBase;
    void* sysLimit = thread->systemStackLimit;
    void* sysDealloc = thread->systemStackDealloc;
    // 先切到语言栈再写语言 TEB；返回宿主栈后再写系统 TEB。
    // 所有 "m" 操作数必须在改 rsp 之前读入寄存器。
    asm volatile(
        "movq %[sp], %%r11\n"
        "movq %[fn], %%r10\n"
        "movq %[arg], %%r9\n"
        "movq %[thread], %%r8\n"
        "movq %[sysBase], %%rax\n"
        "movq %[sysLimit], %%rdx\n"
        "movq %[sysDealloc], %%rcx\n"
        "pushq %%rbp\n"
        "pushq %%rbx\n"
        "pushq %%rsi\n"
        "pushq %%rdi\n"
        "pushq %%r12\n"
        "pushq %%r13\n"
        "pushq %%r14\n"
        "pushq %%r15\n"
        "movq %%rax, %%r12\n"
        "movq %%rdx, %%r13\n"
        "movq %%rcx, %%rsi\n"
        "movq %%r8, %%rdi\n"
        "movq %%r10, %%r14\n"
        "movq %%r9, %%r15\n"
        "movq %%rsp, %%rbx\n"
        "movq %%rbx, 16(%%rdi)\n"
        "movq %%r11, %%rsp\n"
        "andq $-16, %%rsp\n"
        "subq $32, %%rsp\n"
        "movq %[stackOff], %%rax\n"
        "movq (%%rdi,%%rax), %%rdx\n"
        "testq %%rdx, %%rdx\n"
        "jz 1f\n"
        CM_WIN_TEB_APPLY_LANG_FROM_STACK("%%rdx")
        "1:\n"
        "movq %%r15, %%rcx\n"
        "callq *%%r14\n"
        "movq %%rbx, %%rsp\n"
        CM_WIN_TEB_APPLY_SYS("%%r12", "%%r13", "%%rsi")
        "popq %%r15\n"
        "popq %%r14\n"
        "popq %%r13\n"
        "popq %%r12\n"
        "popq %%rdi\n"
        "popq %%rsi\n"
        "popq %%rbx\n"
        "popq %%rbp\n"
        :
        : [sp] "m"(sp), [fn] "m"(fn), [arg] "m"(arg), [thread] "m"(thread),
          [sysBase] "m"(sysBase), [sysLimit] "m"(sysLimit), [sysDealloc] "m"(sysDealloc),
          [stackOff] "i"(offsetof(StackThread, stack))
        : "rax", "rcx", "rdx", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "memory", "cc");
#elif defined(__x86_64__)
    useLanguageStackBounds(*thread);
    asm volatile(
        "movq %[sp], %%r11\n"
        "movq %[fn], %%r10\n"
        "movq %[arg], %%rdi\n"
        "movq %[thread], %%r8\n"
        "pushq %%rbp\n"
        "pushq %%rbx\n"
        "pushq %%r12\n"
        "pushq %%r13\n"
        "pushq %%r14\n"
        "pushq %%r15\n"
        "movq %%rsp, %%rbx\n"
        "movq %%rbx, 16(%%r8)\n"
        "movq %%r11, %%rsp\n"
        "callq *%%r10\n"
        "movq %%rbx, %%rsp\n"
        "popq %%r15\n"
        "popq %%r14\n"
        "popq %%r13\n"
        "popq %%r12\n"
        "popq %%rbx\n"
        "popq %%rbp\n"
        :
        : [sp] "m"(sp), [fn] "m"(fn), [arg] "m"(arg), [thread] "m"(thread)
        : "rax", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11", "memory", "cc");
    useSystemStackBounds(*thread);
#elif defined(__aarch64__)
    useLanguageStackBounds(*thread);
    asm volatile(
        "ldr x9, %[sp]\n"
        "ldr x10, %[fn]\n"
        "ldr x11, %[arg]\n"
        "ldr x12, %[thread]\n"
        "stp x29, x30, [sp, #-16]!\n"
        "stp x19, x20, [sp, #-16]!\n"
        "stp x21, x22, [sp, #-16]!\n"
        "stp x23, x24, [sp, #-16]!\n"
        "stp x25, x26, [sp, #-16]!\n"
        "stp x27, x28, [sp, #-16]!\n"
        "mov x19, sp\n"
        "str x19, [x12, #16]\n"
        "mov sp, x9\n"
        "mov x0, x11\n"
        "blr x10\n"
        "mov sp, x19\n"
        "ldp x27, x28, [sp], #16\n"
        "ldp x25, x26, [sp], #16\n"
        "ldp x23, x24, [sp], #16\n"
        "ldp x21, x22, [sp], #16\n"
        "ldp x19, x20, [sp], #16\n"
        "ldp x29, x30, [sp], #16\n"
        :
        : [sp] "m"(sp), [fn] "m"(fn), [arg] "m"(arg), [thread] "m"(thread)
        : "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
          "x12", "x13", "x14", "x15", "x16", "x17", "memory", "cc");
    useSystemStackBounds(*thread);
#else
    (void)sp; (void)fn; (void)arg;
    std::fputs("fatal runtime error: unsupported stack architecture\n", stderr);
    std::abort();
#endif
}

// 在系统栈上运行 fn。语言帧保持已发布状态，因此回收
// 在 fn 内部仍能看到其指针字。保存的语言 SP 位于 heldSp 中，
// 即使嵌套复制覆盖了普通的 sp 槽，扩容时也会调整它。
CM_NO_STACK_SWITCH_SANITIZE inline void callOnSystem(void (*fn)(void*), void* arg) {
    StackThread* thread = &stackThreadAfterSwitch();
    StackThread* (*getter)() = &runtime_current_stack_thread;
    if (!thread->onLanguage) {
        fn(arg);
        return;
    }
    thread->onLanguage = 0;
#if defined(__x86_64__) && defined(_WIN32)
    rememberOsStackBounds(*thread);
    void* sysBase = thread->systemStackBase;
    void* sysLimit = thread->systemStackLimit;
    void* sysDealloc = thread->systemStackDealloc;
    // Win64：先切到系统栈再写 TEB，再调 fn；回到语言栈后再写语言 TEB。
    asm volatile(
        "movq %[thread], %%rbx\n"
        "movq %[fn], %%r12\n"
        "movq %[arg], %%r14\n"
        "movq %[getter], %%r13\n"
        "movq %[sysBase], %%r10\n"
        "movq %[sysLimit], %%r11\n"
        "movq %[sysDealloc], %%r15\n"
        "movq %%rsp, 24(%%rbx)\n"
        "movq %%rbp, 8(%%rbx)\n"
        "movq 16(%%rbx), %%rsp\n"
        "andq $-16, %%rsp\n"
        "subq $48, %%rsp\n"
        "movq %%rbx, 32(%%rsp)\n"
        "movq %%r13, 40(%%rsp)\n"
        CM_WIN_TEB_APPLY_SYS("%%r10", "%%r11", "%%r15")
        "movq %%r14, %%rcx\n"
        "callq *%%r12\n"
        "movq 32(%%rsp), %%rbx\n"
        "movq 40(%%rsp), %%r13\n"
        "addq $48, %%rsp\n"
        "subq $32, %%rsp\n"
        "callq *%%r13\n"
        "addq $32, %%rsp\n"
        "movq %%rax, %%rbx\n"
        "movq 24(%%rbx), %%rsp\n"
        "movq %[stackOff], %%rax\n"
        "movq (%%rbx,%%rax), %%rdx\n"
        "testq %%rdx, %%rdx\n"
        "jz 2f\n"
        CM_WIN_TEB_APPLY_LANG_FROM_STACK("%%rdx")
        "2:\n"
        :
        : [thread] "m"(thread), [fn] "m"(fn), [arg] "m"(arg), [getter] "m"(getter),
          [sysBase] "m"(sysBase), [sysLimit] "m"(sysLimit), [sysDealloc] "m"(sysDealloc),
          [stackOff] "i"(offsetof(StackThread, stack))
        : "rax", "rcx", "rdx", "r8", "r9", "r10", "r11", "rbx", "r12", "r13", "r14", "r15", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "memory", "cc");
#elif defined(__x86_64__)
    useSystemStackBounds(*thread);
    // 所有内存操作数都必须在切换到系统栈之前读出：切换后 rsp 指向系统栈，
    // 而编译器给 "m" 操作数选的是相对 rsp 的地址，读到的会是系统栈上的垃圾。
    // getter 放进被调用者保存的 r13，跨越 fn 调用仍然有效。
    asm volatile(
        "movq %[thread], %%rbx\n"
        "movq %[fn], %%r10\n"
        "movq %[arg], %%rdi\n"
        "movq %[getter], %%r13\n"
        "movq %%rsp, 24(%%rbx)\n"
        "movq %%rbp, 8(%%rbx)\n"
        "movq 16(%%rbx), %%rsp\n"
        "andq $-16, %%rsp\n"
        "pushq %%rbx\n"
        "pushq %%rbx\n"
        "callq *%%r10\n"
        "popq %%rbx\n"
        "popq %%rbx\n"
        "callq *%%r13\n"
        "movq %%rax, %%rbx\n"
        "movq 24(%%rbx), %%rsp\n"
        :
        : [thread] "m"(thread), [fn] "m"(fn), [arg] "m"(arg), [getter] "m"(getter)
        : "rax", "rcx", "rdx", "rsi", "rdi", "rbx", "r8", "r9", "r10", "r11",
          "r13", "memory", "cc");
#elif defined(__aarch64__) && \
    ((defined(__linux__) && !defined(__ANDROID__)) || defined(__APPLE__))
    useSystemStackBounds(*thread);
    cm_call_on_system_aarch64(fn, arg, thread, getter);
#elif defined(__aarch64__)
    useSystemStackBounds(*thread);
    asm volatile(
        "ldr x19, %[thread]\n"
        "ldr x20, %[fn]\n"
        "ldr x0, %[arg]\n"
        "ldr x21, %[getter]\n"
        "mov x2, sp\n"
        "str x2, [x19, #24]\n"
        "str x29, [x19, #8]\n"
        "ldr x2, [x19, #16]\n"
        "bic x2, x2, #15\n"
        "mov sp, x2\n"
        "blr x20\n"
        "blr x21\n"
        "mov x19, x0\n"
        "ldr x2, [x19, #24]\n"
        "mov sp, x2\n"
        :
        : [thread] "m"(thread), [fn] "m"(fn), [arg] "m"(arg), [getter] "m"(getter)
        : "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
          "x12", "x13", "x14", "x15", "x16", "x17", "x19", "x20", "x21", "memory", "cc");
#else
    thread->onLanguage = 1;
    std::fputs("fatal runtime error: unsupported stack architecture\n", stderr);
    std::abort();
#endif
    // 返回语言栈后同样不能复用切换前的 TLS 地址：任务可能已经换 OS 线程。
    StackThread* resumed = &stackThreadAfterSwitch();
    captureSystemStackLimit(*resumed);
    resumed->onLanguage = 1;
    useLanguageStackBounds(*resumed);
}

// 栈搬迁之后回到生成代码：把语言栈 sp/fp 换成新块里的值，返回值清零
//（cm_function_enter 的结果是「挂起的异常」，搬迁点还没有任何挂起异常）。
// sp 指向入口跳板压在返回地址下方的被调用者保存区（见 runtime_cabi.cpp 的
// CM_ENTER_SAVE）：搬迁复制的是 [sp, hi)，所以这份保存区也跟着搬过来了。
// 这里先把它弹回 rbx/r12-r15（arm64 为 x19-x28/x30），再跳过保存区返回；
// 否则生成代码在调用点之后仍要用的被调用者保存寄存器会变成运行时残留值。
// x86-64 直接从新 sp 处 `ret`（返回地址已经随栈一起复制过去）；
// arm64 的返回地址在链接寄存器里，搬迁不影响它，直接 `br`。
// inline + 裸函数 => 每个翻译单元各留一份弱符号，不会重复定义。
#define CM_RELOC_X86_RESTORE \
    "movq 0(%rsp), %r15\n\t" "movq 8(%rsp), %r14\n\t" "movq 16(%rsp), %r13\n\t" \
    "movq 24(%rsp), %r12\n\t" "movq 32(%rsp), %rbx\n\t" "addq $40, %rsp\n\t"
#define CM_RELOC_ARM_RESTORE \
    "ldp x19, x20, [sp, #0]\n\t" "ldp x21, x22, [sp, #16]\n\t" \
    "ldp x23, x24, [sp, #32]\n\t" "ldp x25, x26, [sp, #48]\n\t" \
    "ldp x27, x28, [sp, #64]\n\t" "ldr x30, [sp, #80]\n\t" "add sp, sp, #96\n\t"
#if defined(__x86_64__) && defined(_WIN32)
#define CM_RELOC_RETURN_BODY \
    "movq %rcx, %rsp\n\t" "movq %rdx, %rbp\n\t" CM_RELOC_X86_RESTORE \
    "xorl %eax, %eax\n\t" "ret\n\t"
#elif defined(__x86_64__)
#define CM_RELOC_RETURN_BODY \
    "movq %rdi, %rsp\n\t" "movq %rsi, %rbp\n\t" CM_RELOC_X86_RESTORE \
    "xorl %eax, %eax\n\t" "ret\n\t"
#elif defined(__aarch64__)
#define CM_RELOC_RETURN_BODY \
    "mov sp, x0\n\t" "mov x29, x1\n\t" CM_RELOC_ARM_RESTORE \
    "mov x0, #0\n\t" "br x2\n\t"
#endif
#if defined(CM_RELOC_RETURN_BODY)
#if defined(__aarch64__) && !defined(__clang__)
extern "C" void cm_stack_relocated_return(void* sp, void* fp, void* entry);
#if defined(_WIN32)
#define CM_RELOC_SYMBOL "cm_stack_relocated_return"
#define CM_RELOC_HEADER ".globl " CM_RELOC_SYMBOL "\n"
#elif defined(__APPLE__)
#define CM_RELOC_SYMBOL "_cm_stack_relocated_return"
#define CM_RELOC_HEADER ".globl " CM_RELOC_SYMBOL "\n.weak_definition " CM_RELOC_SYMBOL "\n"
#else
#define CM_RELOC_SYMBOL "cm_stack_relocated_return"
#define CM_RELOC_HEADER ".weak " CM_RELOC_SYMBOL "\n.type " CM_RELOC_SYMBOL ", %function\n"
#endif
asm(".text\n.p2align 2\n" CM_RELOC_HEADER CM_RELOC_SYMBOL ":\n" CM_RELOC_RETURN_BODY);
#undef CM_RELOC_SYMBOL
#undef CM_RELOC_HEADER
#else
__attribute__((naked, noinline)) inline void cm_stack_relocated_return(void*, void*, void*) {
    __asm__ __volatile__(CM_RELOC_RETURN_BODY);
}
#endif
#endif

// 整个函数就是切换本身：编译器生成的序言会使帧跨越 ret 而泄漏。
#if defined(__x86_64__) && defined(_WIN32)
__attribute__((naked)) inline void stackSwap(uintptr_t* save, uintptr_t dest) {
    __asm__ __volatile__(
        "pushq %rbp\n\t"
        "pushq %rbx\n\t"
        "pushq %rsi\n\t"
        "pushq %rdi\n\t"
        "pushq %r12\n\t"
        "pushq %r13\n\t"
        "pushq %r14\n\t"
        "pushq %r15\n\t"
        "subq $160, %rsp\n\t"
        "movdqu %xmm6, 0(%rsp)\n\t"
        "movdqu %xmm7, 16(%rsp)\n\t"
        "movdqu %xmm8, 32(%rsp)\n\t"
        "movdqu %xmm9, 48(%rsp)\n\t"
        "movdqu %xmm10, 64(%rsp)\n\t"
        "movdqu %xmm11, 80(%rsp)\n\t"
        "movdqu %xmm12, 96(%rsp)\n\t"
        "movdqu %xmm13, 112(%rsp)\n\t"
        "movdqu %xmm14, 128(%rsp)\n\t"
        "movdqu %xmm15, 144(%rsp)\n\t"
        "movq %rsp, (%rcx)\n\t"
        "movq %rdx, %rsp\n\t"
        "movdqu 0(%rsp), %xmm6\n\t"
        "movdqu 16(%rsp), %xmm7\n\t"
        "movdqu 32(%rsp), %xmm8\n\t"
        "movdqu 48(%rsp), %xmm9\n\t"
        "movdqu 64(%rsp), %xmm10\n\t"
        "movdqu 80(%rsp), %xmm11\n\t"
        "movdqu 96(%rsp), %xmm12\n\t"
        "movdqu 112(%rsp), %xmm13\n\t"
        "movdqu 128(%rsp), %xmm14\n\t"
        "movdqu 144(%rsp), %xmm15\n\t"
        "addq $160, %rsp\n\t"
        "popq %r15\n\t"
        "popq %r14\n\t"
        "popq %r13\n\t"
        "popq %r12\n\t"
        "popq %rdi\n\t"
        "popq %rsi\n\t"
        "popq %rbx\n\t"
        "popq %rbp\n\t"
        "ret\n\t");
}
#elif defined(__x86_64__)
__attribute__((naked)) inline void stackSwap(uintptr_t* save, uintptr_t dest) {
    __asm__ __volatile__(
        "pushq %rbp\n\t"
        "pushq %rbx\n\t"
        "pushq %r12\n\t"
        "pushq %r13\n\t"
        "pushq %r14\n\t"
        "pushq %r15\n\t"
        "subq $8, %rsp\n\t"
        "stmxcsr 0(%rsp)\n\t"
        "fnstcw 4(%rsp)\n\t"
        "movq %rsp, (%rdi)\n\t"
        "movq %rsi, %rsp\n\t"
        "ldmxcsr 0(%rsp)\n\t"
        "fldcw 4(%rsp)\n\t"
        "addq $8, %rsp\n\t"
        "popq %r15\n\t"
        "popq %r14\n\t"
        "popq %r13\n\t"
        "popq %r12\n\t"
        "popq %rbx\n\t"
        "popq %rbp\n\t"
        "ret\n\t");
}
#elif defined(__aarch64__)
#if defined(__clang__)
__attribute__((naked, noinline)) inline void stackSwap(uintptr_t* save, uintptr_t dest) {
    __asm__ __volatile__(
        "stp x29, x30, [sp, #-16]!\n\t"
        "stp x27, x28, [sp, #-16]!\n\t"
        "stp x25, x26, [sp, #-16]!\n\t"
        "stp x23, x24, [sp, #-16]!\n\t"
        "stp x21, x22, [sp, #-16]!\n\t"
        "stp x19, x20, [sp, #-16]!\n\t"
        "stp d15, d14, [sp, #-16]!\n\t"
        "stp d13, d12, [sp, #-16]!\n\t"
        "stp d11, d10, [sp, #-16]!\n\t"
        "stp d9, d8, [sp, #-16]!\n\t"
        "mrs x2, fpcr\n\t"
        "mrs x3, fpsr\n\t"
        "stp x2, x3, [sp, #-16]!\n\t"
        "mov x2, sp\n\t"
        "str x2, [x0]\n\t"
        "mov sp, x1\n\t"
        "ldp x2, x3, [sp], #16\n\t"
        "msr fpcr, x2\n\t"
        "msr fpsr, x3\n\t"
        "ldp d9, d8, [sp], #16\n\t"
        "ldp d11, d10, [sp], #16\n\t"
        "ldp d13, d12, [sp], #16\n\t"
        "ldp d15, d14, [sp], #16\n\t"
        "ldp x19, x20, [sp], #16\n\t"
        "ldp x21, x22, [sp], #16\n\t"
        "ldp x23, x24, [sp], #16\n\t"
        "ldp x25, x26, [sp], #16\n\t"
        "ldp x27, x28, [sp], #16\n\t"
        "ldp x29, x30, [sp], #16\n\t"
        "ret\n\t"
    );
}
#if !defined(_WIN32)
// New task entry: clear LR before jumping so a native DWARF walk terminates
// at the fabricated frame instead of treating the trampoline as its own caller.
__attribute__((naked, noinline)) inline void stackSwapEnter(uintptr_t* save, uintptr_t dest) {
    __asm__ __volatile__(
        "stp x29, x30, [sp, #-16]!\n\t"
        "stp x27, x28, [sp, #-16]!\n\t"
        "stp x25, x26, [sp, #-16]!\n\t"
        "stp x23, x24, [sp, #-16]!\n\t"
        "stp x21, x22, [sp, #-16]!\n\t"
        "stp x19, x20, [sp, #-16]!\n\t"
        "stp d15, d14, [sp, #-16]!\n\t"
        "stp d13, d12, [sp, #-16]!\n\t"
        "stp d11, d10, [sp, #-16]!\n\t"
        "stp d9, d8, [sp, #-16]!\n\t"
        "mrs x2, fpcr\n\t"
        "mrs x3, fpsr\n\t"
        "stp x2, x3, [sp, #-16]!\n\t"
        "mov x2, sp\n\t"
        "str x2, [x0]\n\t"
        "mov sp, x1\n\t"
        "ldp x2, x3, [sp], #16\n\t"
        "msr fpcr, x2\n\t"
        "msr fpsr, x3\n\t"
        "ldp d9, d8, [sp], #16\n\t"
        "ldp d11, d10, [sp], #16\n\t"
        "ldp d13, d12, [sp], #16\n\t"
        "ldp d15, d14, [sp], #16\n\t"
        "ldp x19, x20, [sp], #16\n\t"
        "ldp x21, x22, [sp], #16\n\t"
        "ldp x23, x24, [sp], #16\n\t"
        "ldp x25, x26, [sp], #16\n\t"
        "ldp x27, x28, [sp], #16\n\t"
        "ldp x29, x30, [sp], #16\n\t"
        "mov x16, x30\n\t"
        "mov x30, #0\n\t"
        "br x16\n\t"
    );
}
#endif
#else
// GCC AArch64 ignores naked and may inline basic asm with hard-coded x0/x1.
// A real assembly entry keeps the ABI independent of compiler prologues and
// parameter register allocation. Weak linkage preserves the header-only API.
extern "C" void cm_stack_swap_arm64(uintptr_t* save, uintptr_t dest);
#if defined(__APPLE__)
#define CM_STACK_SWAP_SYMBOL "_cm_stack_swap_arm64"
#define CM_STACK_SWAP_HEADER ".globl " CM_STACK_SWAP_SYMBOL "\n.weak_definition " CM_STACK_SWAP_SYMBOL "\n"
#define CM_STACK_SWAP_FOOTER ""
#elif defined(_WIN32)
#define CM_STACK_SWAP_SYMBOL "cm_stack_swap_arm64"
#define CM_STACK_SWAP_HEADER ".def " CM_STACK_SWAP_SYMBOL "; .scl 2; .type 32; .endef\n.weak " CM_STACK_SWAP_SYMBOL "\n"
#define CM_STACK_SWAP_FOOTER ""
#else
#define CM_STACK_SWAP_SYMBOL "cm_stack_swap_arm64"
#define CM_STACK_SWAP_HEADER ".weak " CM_STACK_SWAP_SYMBOL "\n.type " CM_STACK_SWAP_SYMBOL ", %function\n"
#define CM_STACK_SWAP_FOOTER ".size " CM_STACK_SWAP_SYMBOL ", .-" CM_STACK_SWAP_SYMBOL "\n"
#endif
asm(".text\n.p2align 2\n" CM_STACK_SWAP_HEADER CM_STACK_SWAP_SYMBOL ":\n"
        "stp x29, x30, [sp, #-16]!\n\t"
        "stp x27, x28, [sp, #-16]!\n\t"
        "stp x25, x26, [sp, #-16]!\n\t"
        "stp x23, x24, [sp, #-16]!\n\t"
        "stp x21, x22, [sp, #-16]!\n\t"
        "stp x19, x20, [sp, #-16]!\n\t"
        "stp d15, d14, [sp, #-16]!\n\t"
        "stp d13, d12, [sp, #-16]!\n\t"
        "stp d11, d10, [sp, #-16]!\n\t"
        "stp d9, d8, [sp, #-16]!\n\t"
        "mrs x2, fpcr\n\t"
        "mrs x3, fpsr\n\t"
        "stp x2, x3, [sp, #-16]!\n\t"
        "mov x2, sp\n\t"
        "str x2, [x0]\n\t"
        "mov sp, x1\n\t"
        "ldp x2, x3, [sp], #16\n\t"
        "msr fpcr, x2\n\t"
        "msr fpsr, x3\n\t"
        "ldp d9, d8, [sp], #16\n\t"
        "ldp d11, d10, [sp], #16\n\t"
        "ldp d13, d12, [sp], #16\n\t"
        "ldp d15, d14, [sp], #16\n\t"
        "ldp x19, x20, [sp], #16\n\t"
        "ldp x21, x22, [sp], #16\n\t"
        "ldp x23, x24, [sp], #16\n\t"
        "ldp x25, x26, [sp], #16\n\t"
        "ldp x27, x28, [sp], #16\n\t"
        "ldp x29, x30, [sp], #16\n\t"
        "ret\n\t"
    CM_STACK_SWAP_FOOTER);
#undef CM_STACK_SWAP_SYMBOL
#undef CM_STACK_SWAP_HEADER
#undef CM_STACK_SWAP_FOOTER
inline void stackSwap(uintptr_t* save, uintptr_t dest) { cm_stack_swap_arm64(save, dest); }
#if !defined(_WIN32)
extern "C" void cm_stack_swap_enter_arm64(uintptr_t* save, uintptr_t dest);
#if defined(__APPLE__)
#define CM_STACK_SWAP_ENTER_SYMBOL "_cm_stack_swap_enter_arm64"
#define CM_STACK_SWAP_ENTER_HEADER ".globl " CM_STACK_SWAP_ENTER_SYMBOL "\n.weak_definition " CM_STACK_SWAP_ENTER_SYMBOL "\n"
#define CM_STACK_SWAP_ENTER_FOOTER ""
#else
#define CM_STACK_SWAP_ENTER_SYMBOL "cm_stack_swap_enter_arm64"
#define CM_STACK_SWAP_ENTER_HEADER ".weak " CM_STACK_SWAP_ENTER_SYMBOL "\n.type " CM_STACK_SWAP_ENTER_SYMBOL ", %function\n"
#define CM_STACK_SWAP_ENTER_FOOTER ".size " CM_STACK_SWAP_ENTER_SYMBOL ", .-" CM_STACK_SWAP_ENTER_SYMBOL "\n"
#endif
asm(".text\n.p2align 2\n" CM_STACK_SWAP_ENTER_HEADER CM_STACK_SWAP_ENTER_SYMBOL ":\n"
        "stp x29, x30, [sp, #-16]!\n\t"
        "stp x27, x28, [sp, #-16]!\n\t"
        "stp x25, x26, [sp, #-16]!\n\t"
        "stp x23, x24, [sp, #-16]!\n\t"
        "stp x21, x22, [sp, #-16]!\n\t"
        "stp x19, x20, [sp, #-16]!\n\t"
        "stp d15, d14, [sp, #-16]!\n\t"
        "stp d13, d12, [sp, #-16]!\n\t"
        "stp d11, d10, [sp, #-16]!\n\t"
        "stp d9, d8, [sp, #-16]!\n\t"
        "mrs x2, fpcr\n\t"
        "mrs x3, fpsr\n\t"
        "stp x2, x3, [sp, #-16]!\n\t"
        "mov x2, sp\n\t"
        "str x2, [x0]\n\t"
        "mov sp, x1\n\t"
        "ldp x2, x3, [sp], #16\n\t"
        "msr fpcr, x2\n\t"
        "msr fpsr, x3\n\t"
        "ldp d9, d8, [sp], #16\n\t"
        "ldp d11, d10, [sp], #16\n\t"
        "ldp d13, d12, [sp], #16\n\t"
        "ldp d15, d14, [sp], #16\n\t"
        "ldp x19, x20, [sp], #16\n\t"
        "ldp x21, x22, [sp], #16\n\t"
        "ldp x23, x24, [sp], #16\n\t"
        "ldp x25, x26, [sp], #16\n\t"
        "ldp x27, x28, [sp], #16\n\t"
        "ldp x29, x30, [sp], #16\n\t"
        "mov x16, x30\n\t"
        "mov x30, #0\n\t"
        "br x16\n\t"
    CM_STACK_SWAP_ENTER_FOOTER);
#undef CM_STACK_SWAP_ENTER_SYMBOL
#undef CM_STACK_SWAP_ENTER_HEADER
#undef CM_STACK_SWAP_ENTER_FOOTER
inline void stackSwapEnter(uintptr_t* save, uintptr_t dest) {
    cm_stack_swap_enter_arm64(save, dest);
}
#endif // !_WIN32

#endif

#endif

// TSan 要求 __tsan_switch_to_fiber 紧挨着真正的换栈，中间不能再执行被插桩
// 的代码。这两个封装自身关闭 thread sanitizer，只负责先切 fiber 再换栈。
#if defined(__x86_64__) || defined(__aarch64__)
CM_NO_STACK_SWITCH_SANITIZE
inline void stackSwapFiber(void* fiber, uintptr_t* save, uintptr_t dest) {
#if CM_THREAD_SANITIZER
    if (fiber) __tsan_switch_to_fiber(fiber, 0);
#else
    (void)fiber;
#endif
    stackSwap(save, dest);
}
#if defined(__aarch64__) && !defined(_WIN32)
CM_NO_STACK_SWITCH_SANITIZE
inline void stackSwapEnterFiber(void* fiber, uintptr_t* save, uintptr_t dest) {
#if CM_THREAD_SANITIZER
    if (fiber) __tsan_switch_to_fiber(fiber, 0);
#else
    (void)fiber;
#endif
    stackSwapEnter(save, dest);
}
#endif
#endif
}  // namespace runtime

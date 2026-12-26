// 异步抢占的运行时落地区：信号/线程挂起、恢复块和调度桥。
// x86-64 POSIX 使用 SIGURG；Windows x86-64 使用 SuspendThread/上下文改写。
// 其它平台保留空入口以兼容旧目标文件。

#include "../AsyncPreempt.h"

#if CM_ASYNC_PREEMPT

#include "../Scheduler.h"

#include <csignal>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <mutex>
#if defined(_WIN32)
#include <windows.h>
#else
#include <pthread.h>
#if defined(__APPLE__)
#include <sys/ucontext.h>
#elif defined(__linux__)
#include <ucontext.h>
#endif
#endif

// 落地区/Hook。调用约定与生成语言代码一致：x86-64 SysV，在语言栈上运行。
// 入口由信号处理器或监控线程改写 RIP 进入；它保存的是任务上下文，
// 不需要原调用者的返回地址。
#if defined(__APPLE__)
#define CM_ASYNC_ENTRY_SYM "_cm_async_preempt_entry"
#define CM_ASYNC_HOOK_SYM "_cm_async_preempt_hook"
#define CM_ASYNC_RESTORE_SYM "_cm_async_restore_aarch64"
#else
#define CM_ASYNC_ENTRY_SYM "cm_async_preempt_entry"
#define CM_ASYNC_HOOK_SYM "cm_async_preempt_hook"
#define CM_ASYNC_RESTORE_SYM "cm_async_restore_aarch64"
#endif
#if defined(_WIN32)
// 生成代码在 Win64 上也使用 SysV 语言 ABI；从汇编进入的 hook 必须声明为 SysV。
#define CM_ASYNC_HOOK_ABI __attribute__((sysv_abi))
#else
#define CM_ASYNC_HOOK_ABI
#endif

#if defined(__x86_64__)
asm(
    ".text\n"
    ".p2align 4\n"
    ".globl " CM_ASYNC_ENTRY_SYM "\n"
    CM_ASYNC_ENTRY_SYM ":\n"
    // RDI 是信号处理器写入的 CmAsyncContext 地址；RBX 由 C++ hook 按 ABI 保留。
    "movq %rdi, %rbx\n\t"
    "call " CM_ASYNC_HOOK_SYM "\n\t"
    "movq %rbx, %rdi\n\t"
    "jmp .Lcm_async_restore\n\t"
    ".p2align 4\n"
    ".Lcm_async_restore:\n\t"
    // RDI 仍指向 CmAsyncContext；在语言栈上构造 512 字节恢复块。
    "movq 120(%rdi), %rsp\n\t"
    "subq $512, %rsp\n\t"
    "movdqu 160(%rsp), %xmm0\n\t"
    "movdqu 176(%rsp), %xmm1\n\t"
    "movdqu 192(%rsp), %xmm2\n\t"
    "movdqu 208(%rsp), %xmm3\n\t"
    "movdqu 224(%rsp), %xmm4\n\t"
    "movdqu 240(%rsp), %xmm5\n\t"
    "movdqu 256(%rsp), %xmm6\n\t"
    "movdqu 272(%rsp), %xmm7\n\t"
    "movdqu 288(%rsp), %xmm8\n\t"
    "movdqu 304(%rsp), %xmm9\n\t"
    "movdqu 320(%rsp), %xmm10\n\t"
    "movdqu 336(%rsp), %xmm11\n\t"
    "movdqu 352(%rsp), %xmm12\n\t"
    "movdqu 368(%rsp), %xmm13\n\t"
    "movdqu 384(%rsp), %xmm14\n\t"
    "movdqu 400(%rsp), %xmm15\n\t"
    "ldmxcsr 144(%rsp)\n\t"
    // RFLAGS 通过临时栈槽恢复；随后所有 GPR 从块里读回。
    "movq 136(%rsp), %r11\n\t"
    "pushq %r11\n\t"
    "popfq\n\t"
    "movq 0(%rsp), %rax\n\t"
    "movq 8(%rsp), %rbx\n\t"
    "movq 16(%rsp), %rcx\n\t"
    "movq 24(%rsp), %rdx\n\t"
    "movq 32(%rsp), %rsi\n\t"
    "movq 40(%rsp), %rdi\n\t"
    "movq 48(%rsp), %rbp\n\t"
    "movq 56(%rsp), %r8\n\t"
    "movq 64(%rsp), %r9\n\t"
    "movq 72(%rsp), %r10\n\t"
    "movq 80(%rsp), %r11\n\t"
    "movq 88(%rsp), %r12\n\t"
    "movq 96(%rsp), %r13\n\t"
    "movq 104(%rsp), %r14\n\t"
    "movq 112(%rsp), %r15\n\t"
    // 块末 8 字节是原 RIP；ret 同时把 rsp 恢复成原 sp。
    "leaq 504(%rsp), %rsp\n\t"
    "ret\n\t"
);

extern "C" CM_ASYNC_HOOK_ABI void cm_async_preempt_hook() noexcept {
    try {
        runtime::Scheduler::asyncPreemptHook();
    } catch (...) {
        std::terminate();
    }
}
#elif defined(__aarch64__)
// AArch64：x8 不参与生成代码和 AAPCS64 的保留寄存器约定，作为恢复跳转的
// 临时寄存器。落地区先在原 SP 下方 2 KiB 处构造恢复块，再跳到裸汇编恢复
// x0-x7、x9-x30、SP、PC、NZCV 和全部 FPSIMD 状态；原 x8 丢弃。
// 仅恢复 NZCV，用户态无法恢复到 CPSR 的其他位。
struct alignas(16) CmAsyncRestoreBlock {
    uint64_t gpr[31];                 // 0..247；x8 也保存，但不恢复
    uint64_t pstate;                  // 248
    uint64_t target;                  // 256
    uint32_t fpsr;                    // 264
    uint32_t fpcr;                    // 268
    alignas(16) unsigned char v[32 * 16]; // 272..783
};
static_assert(sizeof(CmAsyncRestoreBlock) <= 2048, "AArch64 restore block too large");
static_assert(offsetof(CmAsyncRestoreBlock, v) == 272, "AArch64 restore block layout changed");
constexpr uintptr_t kAsyncRestoreBlockOffset = 2048;

extern "C" [[noreturn]] void cm_async_restore_aarch64(CmAsyncRestoreBlock* block);

asm(
    ".text\n"
    ".p2align 4\n"
    ".globl " CM_ASYNC_RESTORE_SYM "\n"
    CM_ASYNC_RESTORE_SYM ":\n"
    // x0 指向语言栈上的恢复块。先切到该块，再全部从 SP 相对寻址。
    "mov sp, x0\n\t"
    // FPSIMD：在改写 x8 之前恢复 FPSR/FPCR，然后恢复全部 q0-q31。
    "ldp q0, q1, [sp, #272]\n\t"
    "ldp q2, q3, [sp, #288]\n\t"
    "ldp q4, q5, [sp, #304]\n\t"
    "ldp q6, q7, [sp, #320]\n\t"
    "ldp q8, q9, [sp, #336]\n\t"
    "ldp q10, q11, [sp, #352]\n\t"
    "ldp q12, q13, [sp, #368]\n\t"
    "ldp q14, q15, [sp, #384]\n\t"
    "ldp q16, q17, [sp, #400]\n\t"
    "ldp q18, q19, [sp, #416]\n\t"
    "ldp q20, q21, [sp, #432]\n\t"
    "ldp q22, q23, [sp, #448]\n\t"
    "ldp q24, q25, [sp, #464]\n\t"
    "ldp q26, q27, [sp, #480]\n\t"
    "ldp q28, q29, [sp, #496]\n\t"
    "ldp q30, q31, [sp, #512]\n\t"
    "ldr w8, [sp, #264]\n\t"
    "msr fpsr, x8\n\t"
    "ldr w8, [sp, #268]\n\t"
    "msr fpcr, x8\n\t"
    // GPR：恢复除 x8 之外的全部寄存器。x8 是恢复跳转的临时寄存器。
    "ldp x0, x1, [sp, #0]\n\t"
    "ldp x2, x3, [sp, #16]\n\t"
    "ldp x4, x5, [sp, #32]\n\t"
    "ldp x6, x7, [sp, #48]\n\t"
    "ldp x9, x10, [sp, #72]\n\t"
    "ldp x11, x12, [sp, #88]\n\t"
    "ldp x13, x14, [sp, #104]\n\t"
    "ldp x15, x16, [sp, #120]\n\t"
    "ldp x17, x18, [sp, #136]\n\t"
    "ldp x19, x20, [sp, #152]\n\t"
    "ldp x21, x22, [sp, #168]\n\t"
    "ldp x23, x24, [sp, #184]\n\t"
    "ldp x25, x26, [sp, #200]\n\t"
    "ldp x27, x28, [sp, #216]\n\t"
    "ldp x29, x30, [sp, #232]\n\t"
    "ldr x8, [sp, #248]\n\t"
    "msr nzcv, x8\n\t"
    "ldr x8, [sp, #256]\n\t"
    "add sp, sp, #2048\n\t"
    "br x8\n\t");

extern "C" [[noreturn]] void cm_async_preempt_entry(CmAsyncContext* ctx) {
    try {
        runtime::Scheduler::asyncPreemptHook();
    } catch (...) {
        std::terminate();
    }
    if (!ctx) std::abort();

#if defined(__linux__) && !defined(__ANDROID__)
    const auto& mc = ctx->uc.uc_mcontext;
    const uintptr_t originalSp = static_cast<uintptr_t>(mc.sp);
    if (originalSp < kAsyncRestoreBlockOffset) std::abort();
    auto* block = reinterpret_cast<CmAsyncRestoreBlock*>(originalSp - kAsyncRestoreBlockOffset);
    for (unsigned i = 0; i < 31; ++i) block->gpr[i] = mc.regs[i];
    block->pstate = mc.pstate;
    block->target = mc.pc;
    block->fpsr = 0;
    block->fpcr = 0;
    std::memset(block->v, 0, sizeof(block->v));
    // Linux AArch64 的 FPSIMD 记录在 __reserved 扩展区；按记录头扫描后复制。
    const auto* raw = reinterpret_cast<const unsigned char*>(mc.__reserved);
    constexpr size_t kReservedBytes = sizeof(mc.__reserved);
    size_t off = 0;
    while (off + 8 <= kReservedBytes) {
        uint32_t magic = 0, size = 0;
        std::memcpy(&magic, raw + off, sizeof(magic));
        std::memcpy(&size, raw + off + 4, sizeof(size));
        if (magic == 0) break;
        if (size < 8 || off + size > kReservedBytes) break;
        if (magic == 0x46508001u && size >= 0x210u) {
            std::memcpy(&block->fpsr, raw + off + 8, sizeof(uint32_t));
            std::memcpy(&block->fpcr, raw + off + 12, sizeof(uint32_t));
            std::memcpy(block->v, raw + off + 16, sizeof(block->v));
            break;
        }
        off += size;
    }
#elif defined(__APPLE__)
    const auto& ss = ctx->mc.__ss;
    const auto& ns = ctx->mc.__ns;
    const uintptr_t originalSp = static_cast<uintptr_t>(ss.__sp);
    if (originalSp < kAsyncRestoreBlockOffset) std::abort();
    auto* block = reinterpret_cast<CmAsyncRestoreBlock*>(originalSp - kAsyncRestoreBlockOffset);
    for (unsigned i = 0; i < 29; ++i) block->gpr[i] = ss.__x[i];
    block->gpr[29] = ss.__fp;
    block->gpr[30] = ss.__lr;
    block->pstate = ss.__cpsr;
    block->target = ss.__pc;
    block->fpsr = ns.__fpsr;
    block->fpcr = ns.__fpcr;
    std::memcpy(block->v, ns.__v, sizeof(block->v));
#elif defined(_WIN32)
    const uintptr_t originalSp = static_cast<uintptr_t>(ctx->sp);
    if (originalSp < kAsyncRestoreBlockOffset) std::abort();
    auto* block = reinterpret_cast<CmAsyncRestoreBlock*>(originalSp - kAsyncRestoreBlockOffset);
    for (unsigned i = 0; i < 31; ++i) block->gpr[i] = ctx->x[i];
    block->pstate = ctx->cpsr;
    block->target = ctx->pc;
    block->fpsr = ctx->fpsr;
    block->fpcr = ctx->fpcr;
    std::memcpy(block->v, ctx->v, sizeof(block->v));
#else
#error unsupported AArch64 async target
#endif
    asm volatile("" ::: "memory");
    cm_async_restore_aarch64(block);
    std::abort();
}
#endif

namespace runtime {
static_assert(kGrowReserve >= CM_ASYNC_SIGNAL_RESERVE, "signal landing reserve too small");
namespace {

#if defined(__x86_64__) && !defined(_WIN32)
std::atomic<bool> g_asyncSignalInstalled{false};
std::mutex g_asyncSignalMutex;

inline void copyGprs(CmAsyncContext& out, uint64_t rax, uint64_t rbx, uint64_t rcx,
                     uint64_t rdx, uint64_t rsi, uint64_t rdi, uint64_t rbp,
                     uint64_t r8, uint64_t r9, uint64_t r10, uint64_t r11,
                     uint64_t r12, uint64_t r13, uint64_t r14, uint64_t r15) {
    out.gpr[CM_ASYNC_GPR_RAX] = rax;
    out.gpr[CM_ASYNC_GPR_RBX] = rbx;
    out.gpr[CM_ASYNC_GPR_RCX] = rcx;
    out.gpr[CM_ASYNC_GPR_RDX] = rdx;
    out.gpr[CM_ASYNC_GPR_RSI] = rsi;
    out.gpr[CM_ASYNC_GPR_RDI] = rdi;
    out.gpr[CM_ASYNC_GPR_RBP] = rbp;
    out.gpr[CM_ASYNC_GPR_R8] = r8;
    out.gpr[CM_ASYNC_GPR_R9] = r9;
    out.gpr[CM_ASYNC_GPR_R10] = r10;
    out.gpr[CM_ASYNC_GPR_R11] = r11;
    out.gpr[CM_ASYNC_GPR_R12] = r12;
    out.gpr[CM_ASYNC_GPR_R13] = r13;
    out.gpr[CM_ASYNC_GPR_R14] = r14;
    out.gpr[CM_ASYNC_GPR_R15] = r15;
}

// 修改 ucontext 的返回 PC/SP/RDI。各平台的 mcontext 布局不同，集中在这里。
inline void redirectAsyncPreempt(void* raw, CmAsyncContext& context, uintptr_t sp,
                                 uintptr_t pc) {
    auto* uc = static_cast<ucontext_t*>(raw);
    uintptr_t trampolineSp = (sp - 512 - 256) & ~uintptr_t(15);
    const uintptr_t entry = reinterpret_cast<uintptr_t>(&cm_async_preempt_entry);
#if defined(__APPLE__)
    auto& ss = uc->uc_mcontext->__ss;
    ss.__rip = entry;
    ss.__rsp = trampolineSp;
    ss.__rdi = reinterpret_cast<uintptr_t>(&context);
    (void)pc;
#elif defined(__linux__)
    auto& gr = uc->uc_mcontext.gregs;
    gr[REG_RIP] = static_cast<greg_t>(entry);
    gr[REG_RSP] = static_cast<greg_t>(trampolineSp);
    gr[REG_RDI] = static_cast<greg_t>(reinterpret_cast<uintptr_t>(&context));
    (void)pc;
#endif
}

static void asyncPreemptSignal(int, siginfo_t*, void* raw) {
    auto* uc = static_cast<ucontext_t*>(raw);
    if (!uc) return;

    uintptr_t pc = 0;
    uintptr_t sp = 0;
    uintptr_t r15 = 0;
#if defined(__APPLE__)
    auto& ss = uc->uc_mcontext->__ss;
    auto& fs = uc->uc_mcontext->__fs;
    pc = static_cast<uintptr_t>(ss.__rip);
    sp = static_cast<uintptr_t>(ss.__rsp);
    r15 = static_cast<uintptr_t>(ss.__r15);
#elif defined(__linux__)
    auto& gr = uc->uc_mcontext.gregs;
    pc = static_cast<uintptr_t>(gr[REG_RIP]);
    sp = static_cast<uintptr_t>(gr[REG_RSP]);
    r15 = static_cast<uintptr_t>(gr[REG_R15]);
#endif

    if (!isAsyncSafePc(pc)) return;

    auto* lang = reinterpret_cast<LanguageFastContext*>(r15);
    if (!lang) return;
    auto* task = static_cast<Scheduler::Task*>(lang->task);
    auto* thread = static_cast<StackThread*>(lang->stackThread);
    if (!task || !thread || lang != &task->fastContext) return;
    if (thread->task != task || !thread->onLanguage || thread->hostActive) return;
    if (task->state.load(std::memory_order_relaxed) != Scheduler::Task::Running) return;
    if (task->asyncRequests.load(std::memory_order_acquire) == 0) return;
    if (!Scheduler::asyncSignalContextMatches(task, thread)) return;
    auto* stack = thread->stack;
    if (!stack) return;
    if (sp < stack->guard || sp > stack->hi) return;
    if ((sp & 7) != 0) return;
    if (sp - stack->guard < CM_ASYNC_SIGNAL_RESERVE) return;

    if (!task->asyncContext) return;
    CmAsyncContext& out = *task->asyncContext;

    uint64_t rax = 0, rbx = 0, rcx = 0, rdx = 0, rsi = 0, rdi = 0, rbp = 0;
    uint64_t r8 = 0, r9 = 0, r10 = 0, r11 = 0, r12 = 0, r13 = 0, r14 = 0;
    uint64_t rflags = 0;
    uint32_t mxcsr = 0;
#if defined(__APPLE__)
    rax = ss.__rax; rbx = ss.__rbx; rcx = ss.__rcx; rdx = ss.__rdx;
    rsi = ss.__rsi; rdi = ss.__rdi; rbp = ss.__rbp;
    r8 = ss.__r8; r9 = ss.__r9; r10 = ss.__r10; r11 = ss.__r11;
    r12 = ss.__r12; r13 = ss.__r13; r14 = ss.__r14;
    rflags = ss.__rflags;
    mxcsr = fs.__fpu_mxcsr;
    copyGprs(out, rax, rbx, rcx, rdx, rsi, rdi, rbp, r8, r9, r10, r11, r12, r13, r14, r15);
    out.rsp = sp;
    out.rip = pc;
    out.rflags = rflags;
    out.mxcsr = mxcsr;
    std::memcpy(out.xmm, &fs.__fpu_xmm0, sizeof(out.xmm));
#elif defined(__linux__)
    rax = static_cast<uint64_t>(gr[REG_RAX]);
    rbx = static_cast<uint64_t>(gr[REG_RBX]);
    rcx = static_cast<uint64_t>(gr[REG_RCX]);
    rdx = static_cast<uint64_t>(gr[REG_RDX]);
    rsi = static_cast<uint64_t>(gr[REG_RSI]);
    rdi = static_cast<uint64_t>(gr[REG_RDI]);
    rbp = static_cast<uint64_t>(gr[REG_RBP]);
    r8 = static_cast<uint64_t>(gr[REG_R8]);
    r9 = static_cast<uint64_t>(gr[REG_R9]);
    r10 = static_cast<uint64_t>(gr[REG_R10]);
    r11 = static_cast<uint64_t>(gr[REG_R11]);
    r12 = static_cast<uint64_t>(gr[REG_R12]);
    r13 = static_cast<uint64_t>(gr[REG_R13]);
    r14 = static_cast<uint64_t>(gr[REG_R14]);
    rflags = static_cast<uint64_t>(gr[REG_EFL]);
    const auto* fp = uc->uc_mcontext.fpregs;
    if (!fp) return;
    mxcsr = fp->mxcsr;
    copyGprs(out, rax, rbx, rcx, rdx, rsi, rdi, rbp, r8, r9, r10, r11, r12, r13, r14, r15);
    out.rsp = sp;
    out.rip = pc;
    out.rflags = rflags;
    out.mxcsr = mxcsr;
    std::memcpy(out.xmm, &fp->_xmm[0], sizeof(out.xmm));
#endif
    redirectAsyncPreempt(raw, out, sp, pc);
}

#elif defined(__aarch64__) && defined(__APPLE__)
std::atomic<bool> g_asyncSignalInstalled{false};
std::mutex g_asyncSignalMutex;

static void asyncPreemptSignal(int, siginfo_t*, void* raw) {
    auto* uc = static_cast<ucontext_t*>(raw);
    if (!uc || !uc->uc_mcontext) return;
    const uintptr_t pc = static_cast<uintptr_t>(uc->uc_mcontext->__ss.__pc);
    if (!isAsyncSafePc(pc)) return;
    // Darwin 的 TLV 访问不适合在任意信号处理器里执行；上下文寄存器 x28 由
    // AArch64 语言入口桥安装，只在生成代码的异步安全 PC 上保持这个含义。
    // C++ 函数可以按 ABI 把 x28 保存后当普通 callee-saved 寄存器使用，所以
    // 必须先确认 PC 是安全落点，再解引用 x28。
    auto* lang = reinterpret_cast<LanguageFastContext*>(
        static_cast<uintptr_t>(uc->uc_mcontext->__ss.__x[28]));
    if (!lang) return;
    auto* task = static_cast<Scheduler::Task*>(lang->task);
    auto* thread = static_cast<StackThread*>(lang->stackThread);
    if (!task || !thread || lang != &task->fastContext) return;
    const uintptr_t sp = static_cast<uintptr_t>(uc->uc_mcontext->__ss.__sp);
    if (thread->task != task || !thread->onLanguage || thread->hostActive) return;
    if (task->state.load(std::memory_order_relaxed) != Scheduler::Task::Running) return;
    if (task->asyncRequests.load(std::memory_order_acquire) == 0) return;
    if (!Scheduler::asyncSignalContextMatches(task, thread)) return;
    auto* stack = thread->stack;
    if (!stack) return;
    if (sp < stack->guard || sp > stack->hi) return;
    if ((sp & 15) != 0) return;
    if (sp - stack->guard < CM_ASYNC_SIGNAL_RESERVE) return;

    if (!task->asyncContext) return;
    CmAsyncContext& out = *task->asyncContext;
    out.uc = *uc;
    out.mc = *uc->uc_mcontext;
    out.uc.uc_mcontext = &out.mc;
    uc->uc_mcontext->__ss.__x[0] = reinterpret_cast<uintptr_t>(&out);
    uc->uc_mcontext->__ss.__pc = reinterpret_cast<uintptr_t>(&cm_async_preempt_entry);
}

#elif defined(__aarch64__) && defined(__linux__)
std::atomic<bool> g_asyncSignalInstalled{false};
std::mutex g_asyncSignalMutex;

static void asyncPreemptSignal(int, siginfo_t*, void* raw) {
    auto* uc = static_cast<ucontext_t*>(raw);
    if (!uc) return;
    // 信号只投递给已绑定语言栈的 M；initial-exec TLS 在 Linux AArch64 上是直接 TLS 访问。
    StackThread* thread = stackThreadCache;
    if (!thread) return;
    auto* task = static_cast<Scheduler::Task*>(thread->task);
    if (!task) return;
    const uintptr_t pc = static_cast<uintptr_t>(uc->uc_mcontext.pc);
    const uintptr_t sp = static_cast<uintptr_t>(uc->uc_mcontext.sp);
    if (!isAsyncSafePc(pc)) return;
    if (thread->task != task || !thread->onLanguage || thread->hostActive) return;
    if (task->state.load(std::memory_order_relaxed) != Scheduler::Task::Running) return;
    if (task->asyncRequests.load(std::memory_order_acquire) == 0) return;
    if (!Scheduler::asyncSignalContextMatches(task, thread)) return;
    auto* stack = thread->stack;
    if (!stack) return;
    if (sp < stack->guard || sp > stack->hi) return;
    if ((sp & 15) != 0) return;
    if (sp - stack->guard < CM_ASYNC_SIGNAL_RESERVE) return;

    if (!task->asyncContext) return;
    CmAsyncContext& out = *task->asyncContext;
    // 先保存完整原始上下文，再修改当前信号返回的上下文。
    out.uc = *uc;
    // 落地区是 C++ 函数：x0 传任务上下文；原 x0/x30 等全部在 out.uc 中。
    uc->uc_mcontext.regs[0] = reinterpret_cast<uintptr_t>(&out);
    uc->uc_mcontext.pc = reinterpret_cast<uintptr_t>(&cm_async_preempt_entry);
}

#endif
} // namespace

#if defined(_WIN32)
namespace {
std::mutex g_asyncSuspendMutex;
}

#if defined(__x86_64__)
void Scheduler::interruptWindowsThread(Machine* machine, Task* task, uintptr_t threadId) {
    if (!machine || !task || !threadId) return;
    // SuspendThread 是异步的；两次挂起可能互相卡住，必须串行。
    std::lock_guard<std::mutex> suspend(g_asyncSuspendMutex);
    HANDLE handle = OpenThread(
        THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_QUERY_INFORMATION,
        FALSE, static_cast<DWORD>(threadId));
    if (!handle) return;
    struct CloseHandleGuard {
        HANDLE h;
        ~CloseHandleGuard() { if (h) CloseHandle(h); }
    } closeGuard{handle};
    if (SuspendThread(handle) == static_cast<DWORD>(-1)) return;
    bool resumed = false;
    struct ResumeGuard {
        HANDLE h;
        bool& resumed;
        ~ResumeGuard() { if (!resumed) ResumeThread(h); }
    } resumeGuard{handle, resumed};

    CONTEXT ctx{};
    // 需要控制/整数/浮点寄存器和例外状态报告；线程处于内核或异常处理时不能改写。
    ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER | CONTEXT_FLOATING_POINT |
                       CONTEXT_EXCEPTION_REQUEST;
    if (!GetThreadContext(handle, &ctx)) return;
    const bool reporting = (ctx.ContextFlags & CONTEXT_EXCEPTION_REPORTING) != 0;
    const bool kernelOrException =
        (ctx.ContextFlags & (CONTEXT_EXCEPTION_ACTIVE | CONTEXT_SERVICE_ACTIVE)) != 0;
    if (!reporting || kernelOrException) return;

    const uintptr_t pc = static_cast<uintptr_t>(ctx.Rip);
    const uintptr_t sp = static_cast<uintptr_t>(ctx.Rsp);
    if (!isAsyncSafePc(pc)) return;
    auto* lang = reinterpret_cast<LanguageFastContext*>(static_cast<uintptr_t>(ctx.R15));
    if (!lang) return;
    auto* target = static_cast<Task*>(lang->task);
    auto* thread = static_cast<StackThread*>(lang->stackThread);
    if (!target || target != task || !thread || lang != &target->fastContext) return;
    if (thread->task != target || !thread->onLanguage || thread->hostActive) return;
    if (target->state.load(std::memory_order_relaxed) != Task::Running) return;
    if (target->asyncRequests.load(std::memory_order_acquire) == 0) return;
    if (!asyncSignalContextMatches(target, thread)) return;
    auto* stack = thread->stack;
    if (!stack) return;
    if (sp < stack->guard || sp > stack->hi) return;
    if ((sp & 7) != 0) return;
    if (sp - stack->guard < CM_ASYNC_SIGNAL_RESERVE) return;

    if (!target->asyncContext) return;
    CmAsyncContext& out = *target->asyncContext;
    out.gpr[CM_ASYNC_GPR_RAX] = ctx.Rax;
    out.gpr[CM_ASYNC_GPR_RBX] = ctx.Rbx;
    out.gpr[CM_ASYNC_GPR_RCX] = ctx.Rcx;
    out.gpr[CM_ASYNC_GPR_RDX] = ctx.Rdx;
    out.gpr[CM_ASYNC_GPR_RSI] = ctx.Rsi;
    out.gpr[CM_ASYNC_GPR_RDI] = ctx.Rdi;
    out.gpr[CM_ASYNC_GPR_RBP] = ctx.Rbp;
    out.gpr[CM_ASYNC_GPR_R8] = ctx.R8;
    out.gpr[CM_ASYNC_GPR_R9] = ctx.R9;
    out.gpr[CM_ASYNC_GPR_R10] = ctx.R10;
    out.gpr[CM_ASYNC_GPR_R11] = ctx.R11;
    out.gpr[CM_ASYNC_GPR_R12] = ctx.R12;
    out.gpr[CM_ASYNC_GPR_R13] = ctx.R13;
    out.gpr[CM_ASYNC_GPR_R14] = ctx.R14;
    out.gpr[CM_ASYNC_GPR_R15] = ctx.R15;
    out.rsp = sp;
    out.rip = pc;
    out.rflags = ctx.EFlags;
    out.mxcsr = ctx.MxCsr;
    static_assert(sizeof(out.xmm) == 16 * 16, "async XMM layout");
    for (unsigned i = 0; i < 16; ++i)
        std::memcpy(out.xmm + i * 16, &ctx.FltSave.XmmRegisters[i], 16);

    // 与 POSIX 信号落地区相同的恢复块协议：线程从 trampoline 进入，最终恢复
    // 原 RIP/SP/全部寄存器。语言栈预留由上面的 guard 检查保证。
    ctx.Rip = reinterpret_cast<uintptr_t>(&cm_async_preempt_entry);
    ctx.Rsp = (sp - 512 - 256) & ~uintptr_t(15);
    ctx.Rdi = reinterpret_cast<uintptr_t>(&out);
    ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER | CONTEXT_FLOATING_POINT;
    if (SetThreadContext(handle, &ctx)) {
        // 调用方在恢复线程后由挂起的线程进入调度器；先 ResumeThread。
    }
    ResumeThread(handle);
    resumed = true;
}

#elif defined(__aarch64__)
void Scheduler::interruptWindowsThread(Machine* machine, Task* task, uintptr_t threadId) {
    if (!machine || !task || !threadId) return;
    std::lock_guard<std::mutex> suspend(g_asyncSuspendMutex);
    HANDLE handle = OpenThread(
        THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_QUERY_INFORMATION,
        FALSE, static_cast<DWORD>(threadId));
    if (!handle) return;
    struct CloseHandleGuard {
        HANDLE h;
        ~CloseHandleGuard() { if (h) CloseHandle(h); }
    } closeGuard{handle};
    if (SuspendThread(handle) == static_cast<DWORD>(-1)) return;
    bool resumed = false;
    struct ResumeGuard {
        HANDLE h;
        bool& resumed;
        ~ResumeGuard() { if (!resumed) ResumeThread(h); }
    } resumeGuard{handle, resumed};

    CONTEXT ctx{};
    // 控制/整数/浮点寄存器、x18 和例外状态报告都必须完整。
    ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER | CONTEXT_FLOATING_POINT |
                       CONTEXT_ARM64_X18 | CONTEXT_EXCEPTION_REQUEST;
    if (!GetThreadContext(handle, &ctx)) return;
    const bool reporting = (ctx.ContextFlags & CONTEXT_EXCEPTION_REPORTING) != 0;
    const bool kernelOrException =
        (ctx.ContextFlags & (CONTEXT_EXCEPTION_ACTIVE | CONTEXT_SERVICE_ACTIVE)) != 0;
    if (!reporting || kernelOrException) return;

    const uintptr_t pc = static_cast<uintptr_t>(ctx.Pc);
    const uintptr_t sp = static_cast<uintptr_t>(ctx.Sp);
    if (!isAsyncSafePc(pc)) return;
    // AArch64 没有 x86-64 的 R15 快速上下文寄存器；任务由机器/Task 参数确认，
    // 再用 fastContext.stackThread 验证它仍是当前绑定到该 M 的执行线程。
    auto* target = task;
    auto* thread = static_cast<StackThread*>(target->fastContext.stackThread);
    if (!thread) return;
    if (thread->task != target || !thread->onLanguage || thread->hostActive) return;
    if (target->state.load(std::memory_order_relaxed) != Task::Running) return;
    if (target->asyncRequests.load(std::memory_order_acquire) == 0) return;
    if (!asyncSignalContextMatches(target, thread)) return;
    auto* stack = thread->stack;
    if (!stack) return;
    if (sp < stack->guard || sp > stack->hi) return;
    if ((sp & 15) != 0) return;
    if (sp - stack->guard < CM_ASYNC_SIGNAL_RESERVE) return;

    if (!target->asyncContext) return;
    CmAsyncContext& out = *target->asyncContext;
    for (unsigned i = 0; i < 31; ++i) out.x[i] = ctx.X[i];
    out.sp = sp;
    out.pc = pc;
    out.cpsr = ctx.Cpsr;
    out.fpcr = ctx.Fpcr;
    out.fpsr = ctx.Fpsr;
    std::memcpy(out.v, ctx.V, sizeof(out.v));

    ctx.Pc = reinterpret_cast<uintptr_t>(&cm_async_preempt_entry);
    ctx.X[0] = reinterpret_cast<uintptr_t>(&out);
    ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER | CONTEXT_FLOATING_POINT |
                       CONTEXT_ARM64_X18;
    if (SetThreadContext(handle, &ctx)) {
        // 挂起的线程恢复后从落地区进入调度器；由落地区负责恢复原上下文。
    }
    ResumeThread(handle);
    resumed = true;
}

#endif

bool installAsyncPreemptSignal() { return true; }

void* asyncPreemptThreadPrepare(bool& ready) {
    ready = true;
    return nullptr;
}

void asyncPreemptThreadCleanup(void* handle) { (void)handle; }

#else
bool installAsyncPreemptSignal() {
    std::lock_guard<std::mutex> guard(g_asyncSignalMutex);
    if (g_asyncSignalInstalled.load(std::memory_order_acquire)) return true;
    struct sigaction previous {};
    if (sigaction(SIGURG, nullptr, &previous) != 0) return false;
    if ((previous.sa_flags & SA_SIGINFO) && previous.sa_sigaction == asyncPreemptSignal) {
        g_asyncSignalInstalled.store(true, std::memory_order_release);
        return true;
    }
    // 嵌入宿主可能已经安装了 SIGURG 处理器；不能覆盖其它处理器。
    // 但 SIG_IGN 经常由父进程（例如 CI runner/Node）继承给子进程；
    // ignored disposition 在 exec 后保留，直接继承会让运行时误判为冲突。
    // 子进程自行安装处理器不会影响父进程，因此允许覆盖 SIG_IGN。
    // SIG_IGN 也可能带着 SA_SIGINFO 标记（例如 CI runner 用 sigaction
    // 安装忽略处置）。忽略处置同样可以覆盖；只有真正的自定义处理器
    // 才需要拒绝。
    if (previous.sa_handler != SIG_DFL && previous.sa_handler != SIG_IGN)
        return false;
    struct sigaction action {};
    action.sa_sigaction = asyncPreemptSignal;
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_RESTART | SA_ONSTACK | SA_SIGINFO;
    if (sigaction(SIGURG, &action, nullptr) != 0) return false;
    g_asyncSignalInstalled.store(true, std::memory_order_release);
    return true;
}

void* asyncPreemptThreadPrepare(bool& ready) {
    ready = false;
    if (!installAsyncPreemptSignal()) return nullptr;
    constexpr size_t kAltStackSize = 64 * 1024;
    void* mem = std::malloc(kAltStackSize);
    if (!mem) return nullptr;
    stack_t ss {};
    ss.ss_sp = mem;
    ss.ss_size = kAltStackSize;
    ss.ss_flags = 0;
    if (sigaltstack(&ss, nullptr) != 0) {
        std::free(mem);
        return nullptr;
    }
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGURG);
    if (pthread_sigmask(SIG_UNBLOCK, &set, nullptr) != 0) {
        stack_t disable {};
        disable.ss_flags = SS_DISABLE;
        sigaltstack(&disable, nullptr);
        std::free(mem);
        return nullptr;
    }
    ready = true;
    return mem;
}

void asyncPreemptThreadCleanup(void* handle) {
    if (!handle) return;
    stack_t disable {};
    disable.ss_flags = SS_DISABLE;
    sigaltstack(&disable, nullptr);
    std::free(handle);
}
#endif

} // namespace runtime

#else

// 旧目标文件仍可能引用此符号；非异步目标上安全返回。
extern "C" void cm_async_preempt_entry(void) {}

#endif

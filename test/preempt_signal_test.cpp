#include "../src/runtime/Runtime.h"
#include <cassert>
#include <cfenv>
#include <type_traits>

// Every delivered preemption stops at a certified boundary and returns to the
// scheduler. Unix delivers it as a signal; Windows suspends the thread and
// rewrites the interrupted PC.
#if CM_ASYNC_PREEMPT || CM_ASYNC_PREEMPT_WIN
#if defined(__APPLE__)
#define CM_PREEMPT_SYM(name) "_" name
#else
#define CM_PREEMPT_SYM(name) name
#endif

extern "C" void async_test_spin(const std::atomic<bool>* released);
extern "C" void async_test_site();
extern "C" void async_test_site_end();
extern "C" void async_test_landing();

extern "C" void async_test_yield() {
    runtime::Scheduler::suspendQuiet({runtime::Scheduler::Action::Preempted});
}

extern "C" void* cm_async_preempt(int) {
    runtime::Scheduler::suspendQuiet({runtime::Scheduler::Action::Preempted});
    return nullptr;
}

// Win64：第一个整型参数在 RCX，且调用方必须预留 32 字节影子空间；
// SysV 用 RDI 且无影子空间。生成代码的落地垫由 callC 按 ABI 处理，这里手写，须对齐同一约定。
#if defined(_WIN32)
#define CM_TEST_ARG1 "%rcx"
#define CM_LANDING_CALL "subq $32, %rsp\n" "callq " CM_PREEMPT_SYM("async_test_yield") "\n" "addq $32, %rsp\n"
#else
#define CM_TEST_ARG1 "%rdi"
#define CM_LANDING_CALL "callq " CM_PREEMPT_SYM("async_test_yield") "\n"
#endif

#if defined(__aarch64__)
asm(".text\n"
    CM_PREEMPT_SYM("async_test_spin") ":\n"
    "stp x29, x30, [sp, #-32]!\n"
    "mov x29, sp\n"
    "str x0, [sp, #16]\n"
    CM_PREEMPT_SYM("async_test_site") ":\n"
    "ldr x0, [sp, #16]\n"
    "ldrb w1, [x0]\n"
    "cbnz w1, 2f\n"
    "b " CM_PREEMPT_SYM("async_test_site") "\n"
    CM_PREEMPT_SYM("async_test_site_end") ":\n"
    "2: ldp x29, x30, [sp], #32\n"
    "ret\n"
    CM_PREEMPT_SYM("async_test_landing") ":\n"
    "bl " CM_PREEMPT_SYM("async_test_yield") "\n"
    "b " CM_PREEMPT_SYM("async_test_site") "\n");
#else
// The loop has no calls or polls. Its sole live value is in a frame slot,
// as with a generated branch boundary. The landing pad preserves the ABI.
asm(
    ".text\n"
    CM_PREEMPT_SYM("async_test_spin") ":\n"
    "pushq %rbp\n"
    "movq %rsp, %rbp\n"
    "subq $16, %rsp\n"
    "movq " CM_TEST_ARG1 ", -8(%rbp)\n"
    CM_PREEMPT_SYM("async_test_site") ":\n"
    "movq -8(%rbp), %rax\n"
    "cmpb $0, (%rax)\n"
    "jne 2f\n"
    "jmp " CM_PREEMPT_SYM("async_test_site") "\n"
    CM_PREEMPT_SYM("async_test_site_end") ":\n"
    "2:\n"
    "leave\n"
    "retq\n"
    CM_PREEMPT_SYM("async_test_landing") ":\n"
    CM_LANDING_CALL
    "jmp " CM_PREEMPT_SYM("async_test_site") "\n");
#endif
#endif

#if CM_ASYNC_PREEMPT
// Darwin 的 ucontext 通过指针引用 mcontext，Linux 的 gregs 是内嵌数组。
#if defined(__APPLE__)
struct TestContext {
    ucontext_t context{};
    using State = std::remove_reference<decltype(*context.uc_mcontext)>::type;
    State state{};
    TestContext() { context.uc_mcontext = &state; }
#if defined(__aarch64__)
    uintptr_t pc() const { return state.__ss.__pc; }
    void pc(uintptr_t value) { state.__ss.__pc = value; }
    uintptr_t sp() const { return state.__ss.__sp; }
    void sp(uintptr_t value) { state.__ss.__sp = value; }
#else
    uintptr_t pc() const { return static_cast<uintptr_t>(state.__ss.__rip); }
    void pc(uintptr_t value) { state.__ss.__rip = value; }
    uintptr_t sp() const { return static_cast<uintptr_t>(state.__ss.__rsp); }
    void sp(uintptr_t value) { state.__ss.__rsp = value; }
#endif
    void* contextPtr() { return &context; }
    void* statePtr() { return &state; }
};
#else
struct TestContext {
    ucontext_t context{};
#if defined(__aarch64__)
    uintptr_t pc() const { return context.uc_mcontext.pc; }
    void pc(uintptr_t value) { context.uc_mcontext.pc = value; }
    uintptr_t sp() const { return context.uc_mcontext.sp; }
    void sp(uintptr_t value) { context.uc_mcontext.sp = value; }
#else
    uintptr_t pc() const { return static_cast<uintptr_t>(context.uc_mcontext.gregs[REG_RIP]); }
    void pc(uintptr_t value) { context.uc_mcontext.gregs[REG_RIP] = value; }
    uintptr_t sp() const { return static_cast<uintptr_t>(context.uc_mcontext.gregs[REG_RSP]); }
    void sp(uintptr_t value) { context.uc_mcontext.gregs[REG_RSP] = value; }
#endif
    void* contextPtr() { return &context; }
    void* statePtr() { return &context.uc_mcontext; }
};
#endif

static void verifyRejectedContexts() {
    TestContext ctx;
    const runtime::AsyncPreemptSite sites[] = {{0, 0, 0}};
    std::atomic<uint64_t> slice{2}, request{1};
    std::atomic<bool> active{true};
    const runtime::AsyncPreemptWorker worker{sites, 0, &slice, &request, &active};
    runtime::asyncPreemptWorker() = &worker;
    alignas(16) unsigned char stackMem[4096];
    runtime::StackBlock block;
    block.lo = reinterpret_cast<uintptr_t>(stackMem);
    block.hi = block.lo + sizeof(stackMem);
    block.guard = block.lo + runtime::kStackGuard;
    auto& thread = runtime::stackThread();
    thread.onLanguage = 1;
    thread.stack = &block;
    thread.systemSp = ctx.statePtr();
    const uintptr_t goodSp = (block.hi - 256) & ~uintptr_t(15);
    const uintptr_t entry = reinterpret_cast<uintptr_t>(&cm_async_preempt_entry);

    ctx.pc(0x1000);
    ctx.sp(goodSp);
    runtime::redirectAsyncPreempt(ctx.contextPtr());
    assert(ctx.pc() == 0x1000); // stale request

    request.store(2);
    ctx.pc(0x1000);
    // sp - guard 须 < CM_ASYNC_LANDING_MIN（512）才会走到余量拒绝分支。
    ctx.sp((block.guard + 256) & ~uintptr_t(15));
    runtime::redirectAsyncPreempt(ctx.contextPtr());
    assert(ctx.pc() == 0x1000); // insufficient headroom

    ctx.sp(goodSp);
    active.store(false);
    runtime::redirectAsyncPreempt(ctx.contextPtr());
    assert(ctx.pc() == 0x1000); // G has left language execution

    active.store(true);
    ctx.pc(0xabcdef);
    runtime::redirectAsyncPreempt(ctx.contextPtr());
    assert(ctx.pc() == entry);
#if !defined(__aarch64__)
    assert(*reinterpret_cast<uintptr_t*>(ctx.sp()) == 0xabcdef);
#endif
    runtime::asyncPreemptWorker() = nullptr;
    thread = {};
}
#endif

#if CM_ASYNC_PREEMPT_WIN
// The frozen-context classifier is a pure function over the values the monitor
// observes under SuspendThread, so every rejection path is checked directly.
static void verifyRejectedViews() {
    using runtime::WinPreemptView;
    const uintptr_t limit = 0x1000, base = 0x100000;
    const uintptr_t minSp = limit + runtime::kStackGuard + CM_ASYNC_LANDING_MIN;
    const uintptr_t entry = reinterpret_cast<uintptr_t>(&cm_async_preempt_entry);
    auto classify = [&](uint64_t generation, uint64_t request, bool inLanguage, uintptr_t pc,
                        uintptr_t sp, uintptr_t stackBase, uintptr_t stackLimit) {
        return runtime::classifyWindowsPreempt(
            nullptr, 0, WinPreemptView{generation, request, inLanguage, pc, sp, stackBase, stackLimit});
    };
    assert(classify(2, 1, true, 150, minSp, base, limit) == 0);            // stale request
    assert(classify(0, 0, true, 150, minSp, base, limit) == 0);            // no slice started
    assert(classify(2, 2, true, 150, minSp - 16, base, limit) == 0);       // insufficient headroom
    assert(classify(2, 2, true, 150, minSp + 1, base, limit) == 0);        // misaligned sp
    assert(classify(2, 2, true, 150, minSp, minSp, limit) == 0);           // sp at stack base
    assert(classify(2, 2, false, 150, minSp, base, limit) == 0);           // G has left language execution
    assert(classify(2, 2, true, 150, minSp, limit, limit) == 0);           // degenerate bounds
    assert(classify(2, 2, true, 150, minSp, base, limit) == entry);        // accepted → shared trampoline
}
#endif

#if CM_ASYNC_PREEMPT || CM_ASYNC_PREEMPT_WIN
static void verifyAsyncPreemption() {
    using Scheduler = runtime::Scheduler;
    // 共享跳板：不再需要按站点认证自旋循环。
    const runtime::AsyncPreemptSite sites[] = {{0, 0, 0}};
    runtime::Heap heap;
    // 第三参 false：关闭纯协作，强制走异步信号抢占（紧循环无调用）。
    Scheduler scheduler(1, false);
    scheduler.attach(heap);
    std::atomic<bool> running{false}, released{false};
#if CM_ASYNC_PREEMPT
    const int schedulerRounding = std::fegetround();
#endif
    auto compute = scheduler.submit([&] {
        if (!Scheduler::languageReturned()) return Scheduler::callGenerated([&] {
            void* root = nullptr;
            const uint8_t bits = 1;
            auto* frame = Scheduler::publishFrameFast(reinterpret_cast<uintptr_t>(&root), 1, &bits);
            root = heap.allocate(32);
            assert(root);
#if CM_ASYNC_PREEMPT
            // POSIX 的 stackSwap 保存 MXCSR；Win64 不保存，舍入模式不跨任务隔离。
            assert(std::fesetround(FE_DOWNWARD) == 0);
#endif
            running.store(true);
            async_test_spin(&released);
#if CM_ASYNC_PREEMPT
            assert(std::fegetround() == FE_DOWNWARD);
#endif
            Scheduler::unpublishFrameFast(frame);
        }, 16 * 1024);
        return Scheduler::Action{Scheduler::Action::Done};
    });
    while (!running.load()) std::this_thread::yield();
    auto shortTask = scheduler.submit([&] {
        heap.collect();
        assert(heap.objects() == 1);
#if CM_ASYNC_PREEMPT
        assert(std::fegetround() == schedulerRounding);
        assert(std::fesetround(FE_UPWARD) == 0);
#endif
        released.store(true);
        return Scheduler::Action{Scheduler::Action::Done};
    });
    assert(scheduler.join(shortTask).status == Scheduler::ResumeStatus::Completed);
    assert(scheduler.join(compute).status == Scheduler::ResumeStatus::Completed);
    heap.collect();
    assert(heap.objects() == 0);
}
#endif

int main(int argc, char**) {
#if CM_ASYNC_PREEMPT || CM_ASYNC_PREEMPT_WIN
    if (argc > 1) {
        verifyAsyncPreemption();
        return 0;
    }
#endif
#if CM_ASYNC_PREEMPT_WIN
    verifyRejectedViews();
#endif
#if CM_ASYNC_PREEMPT
    verifyRejectedContexts();
    runtime::PreemptSignalThreads::Registration registration;
    assert(registration.enable());
#endif
#if !defined(_WIN32)
    std::atomic<bool> pending{true};
    runtime::preemptSignalPending() = &pending;
    struct sigaction action{}, previous{};
    action.sa_sigaction = runtime::preemptSignal;
    action.sa_flags = SA_SIGINFO;
    sigemptyset(&action.sa_mask);
    assert(sigaction(SIGURG, &action, &previous) == 0);
    for (int i = 0; i < 100; ++i) {
        assert(pending.load());
        assert(raise(SIGURG) == 0);
        assert(!pending.load());
        assert(!pending.exchange(true));
    }
    assert(raise(SIGURG) == 0);
    assert(!pending.load());
    runtime::preemptSignalPending() = nullptr;
    assert(raise(SIGURG) == 0);
    // Embedding code may already own SIGURG. Scheduler startup must preserve it.
    {
        const runtime::AsyncPreemptSite sites[] = {{1, 2, 3}, {0, 0, 0}};
        runtime::Scheduler scheduler(1);
        struct sigaction current{};
        assert(sigaction(SIGURG, nullptr, &current) == 0);
        assert(current.sa_flags & SA_SIGINFO);
        assert(current.sa_sigaction == action.sa_sigaction);
        assert(!(current.sa_flags & SA_ONSTACK));
    }
    assert(sigaction(SIGURG, &previous, nullptr) == 0);
#endif
}

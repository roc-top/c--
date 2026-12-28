// ABI：二进制调用约定，规定参数传递、返回值和寄存器使用方式。
// runtime_cabi.cpp：C ABI 的实现，供生成的机器码调用
// 把 Runtime.h 的 C++ 接口包装成 runtime_cabi.h 中的稳定 C ABI。
//
// 规则：
//  1. 任何 C ABI 函数都不让 C++ 异常逃出，生成代码没有 C++ 展开信息。
//  2. 语言栈的保护区很小(Go 同款 928 字节)，所以凡是可能使用较多栈的 C++ 代码，
//     都通过 Scheduler::systemCall 切到系统栈执行，期间语言帧保持发布。
//  3. 能在一个很小的栈帧内完成的操作(读待处理异常标志等)直接在语言栈上做。
#include "runtime_cabi.h"
#include "../Atomic.h"
#include "../Runtime.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "../Platform.h"
#if defined(_WIN32)
#include <wincrypt.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
// iOS SDK 没有 sys/random.h。真机和模拟器用 arc4random_buf。
#if (defined(__APPLE__) && !TARGET_OS_IPHONE) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__linux__)
#include <sys/random.h>
#endif
#endif
#include <sys/stat.h>
#include <sys/types.h>
#if !defined(_WIN32)
#include <signal.h>
#endif

using runtime::AtomicDomain;
using runtime::Heap;
using runtime::Scheduler;
using runtime::StackMap;

// 任务初始 ensure：优先用编译器写入的静态调用树预算（cm_entry_stack_budget）。
// 弱符号缺省为 0 时不预留，靠各帧 cm_function_enter 扩栈（与 Go 式余量策略一致）。
extern "C" const volatile uint64_t cm_entry_stack_budget;
static size_t languageEntryBudget() {
    return static_cast<size_t>(cm_entry_stack_budget);
}

// ---------------------------------------------------------------------------
// 生成代码上下文桥
//
// x86-64 上生成代码把 LanguageFastContext 的地址放在 R15。C++ 编译器可以把
// R15 当普通被调用者保存寄存器使用，所以必须在真正进入生成函数那一刻设置它，
// 不能在更外层的入口 lambda 上设置一次就假设它一直到生成代码还成立。
// 下面两个桥分别包住任务体入口和 cm_main 的调用；R15 由生成代码和它调用的
// C ABI 函数按被调用者保存规则原样带回。AArch64（非 Windows/Android）在桥中
// 把 x28 安装为当前任务的 LanguageFastContext，生成代码的入口快路径直接读它，
// 避免每次入口都调用运行时或访问 TLS；Windows/Android AArch64 仍走普通调用/TLS。
// ---------------------------------------------------------------------------
static void* languageContextForCurrentTask() {
    auto* task = static_cast<Scheduler::Task*>(runtime::stackThread().task);
    return task ? static_cast<void*>(&task->fastContext) : nullptr;
}

#if defined(__aarch64__) && !defined(_WIN32) && CM_ASYNC_PREEMPT
// AArch64 的异步落地区/桥帧在 M 之间迁移不安全。只有真正进入生成代码的
// 任务才需要固定；纯 C++ 的语言回调不设置这个绑定，因而仍可搬迁。
static void pinGeneratedTask() {
    runtime::StackThread& thread = runtime::stackThread();
    if (!thread.machine) return;
    auto* task = static_cast<Scheduler::Task*>(thread.task);
    if (task) task->boundMachine.store(thread.machine, std::memory_order_release);
}
#else
static void pinGeneratedTask() {}
#endif

#if defined(__x86_64__)
// Win64 上生成代码及其入口使用 SysV 调用约定，因此桥本身也标成 CM_LANG_ABI；
// 这样 Win64 调用方会按 SysV 规则保存可能被破坏的寄存器。
static CM_LANG_ABI __attribute__((naked, noinline, used))
void callGeneratedTask(CmTaskFn fn, void* arg, void* context) {
    __asm__ __volatile__(
        "pushq %r15\n\t"
        "movq %rdi, %r10\n\t"
        "movq %rsi, %rdi\n\t"
        "movq %rdx, %r15\n\t"
        "callq *%r10\n\t"
        "popq %r15\n\t"
        "retq\n\t");
}

static CM_LANG_ABI __attribute__((naked, noinline, used))
int callGeneratedMain(int (CM_LANG_ABI *fn)(void), void* context) {
    __asm__ __volatile__(
        "pushq %r15\n\t"
        "movq %rdi, %r10\n\t"
        "movq %rsi, %r15\n\t"
        "callq *%r10\n\t"
        "popq %r15\n\t"
        "retq\n\t");
}
#elif defined(__aarch64__) && !defined(_WIN32) && !defined(__ANDROID__)
// x28 是 AArch64 的被调用者保存寄存器，生成代码在这些目标上不再分配它。
// 桥负责保存调用者的 x28，安装当前任务的上下文指针；返回时恢复。GCC 的
// AArch64 后端不支持 naked 属性，而 macOS AArch64 的 lldb 需要显式 x29 CFI
// 才能从生成的 FFI thunk 走回运行时帧，所以这些目标统一使用顶层汇编桥
// （见 stack_switch_arm64.cpp）。
extern "C" void cm_call_generated_task_aarch64(CmTaskFn fn, void* arg, void* context);
extern "C" int cm_call_generated_main_aarch64(int (CM_LANG_ABI *fn)(void), void* context);
extern "C" void cm_call_generated_ffi_aarch64(CmFfiThunk thunk, uint64_t* slots,
                                              void* context);

static CM_LANG_ABI void callGeneratedTask(CmTaskFn fn, void* arg, void* context) {
    pinGeneratedTask();
    cm_call_generated_task_aarch64(fn, arg, context);
}

static CM_LANG_ABI int callGeneratedMain(int (CM_LANG_ABI *fn)(void), void* context) {
    pinGeneratedTask();
    return cm_call_generated_main_aarch64(fn, context);
}

static CM_LANG_ABI void callGeneratedFfiThunkRaw(CmFfiThunk thunk, uint64_t* slots,
                                                void* context) {
    cm_call_generated_ffi_aarch64(thunk, slots, context);
}
#else
static CM_LANG_ABI void callGeneratedTask(CmTaskFn fn, void* arg, void* context) {
    (void)context;
    pinGeneratedTask();
    fn(arg);
}

static CM_LANG_ABI int callGeneratedMain(int (CM_LANG_ABI *fn)(void), void* context) {
    (void)context;
    pinGeneratedTask();
    return fn();
}
#endif

static void invokeGeneratedFfiThunk(CmFfiThunk thunk, uint64_t* slots) {
#if defined(__aarch64__) && !defined(_WIN32) && !defined(__ANDROID__)
    pinGeneratedTask();
    callGeneratedFfiThunkRaw(thunk, slots, languageContextForCurrentTask());
#else
    pinGeneratedTask();
    thunk(slots);
#endif
}

static void invokeGeneratedTask(CmTaskFn fn, void* arg) {
    callGeneratedTask(fn, arg, languageContextForCurrentTask());
}

extern "C" int cm_call_language_entry(int (CM_LANG_ABI *entry)(void)) {
    return callGeneratedMain(entry, languageContextForCurrentTask());
}

namespace {

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define CMINUS_USE_FAST_TASK_POOL 0
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define CMINUS_USE_FAST_TASK_POOL 0
#else
#define CMINUS_USE_FAST_TASK_POOL 1
#endif
#else
#define CMINUS_USE_FAST_TASK_POOL 1
#endif

// fast 任务控制块的线程本地空闲链：任务与其控制块通常在同一 worker 上归还，
// 避免每任务一次 malloc/free（以及堆扩展时的 mprotect）。线程本地缓存满/空时
// 经有界全局池跨线程复用；线程退出时归还全部块。sanitizer 构建回退默认分配器。
template <typename T>
struct FastTaskAllocator {
    using value_type = T;
    FastTaskAllocator() noexcept = default;
    template <typename U>
    FastTaskAllocator(const FastTaskAllocator<U>&) noexcept {}
    template <typename U>
    struct rebind { using other = FastTaskAllocator<U>; };

    // allocate_shared 会把 T 换成内部 control block；在 Apple/Windows ARM64 上
    // 它的对齐可能大于 max_align_t（例如 16 > 8），因此不能假设默认分配对齐。
    static bool overAligned() noexcept {
        return alignof(T) > alignof(std::max_align_t);
    }
    static T* allocateOverAligned(std::size_t n) {
        // C++14：没有 aligned new。多申请空间，手工对齐，并在块首保存
        // 原始指针供 deallocate 释放；n > 1 的 over-aligned 数组也会走到这里。
        const std::size_t bytes = n * sizeof(T);
        char* raw = static_cast<char*>(
            ::operator new(bytes + alignof(T) + sizeof(void*)));
        uintptr_t start = reinterpret_cast<uintptr_t>(raw) + sizeof(void*);
        start = (start + alignof(T) - 1) & ~(static_cast<uintptr_t>(alignof(T)) - 1);
        void* aligned = reinterpret_cast<void*>(start);
        reinterpret_cast<void**>(aligned)[-1] = raw;
        return static_cast<T*>(aligned);
    }
    static void deallocateOverAligned(T* p) noexcept {
        ::operator delete(reinterpret_cast<void**>(p)[-1]);
    }

    T* allocate(std::size_t n) {
        if (n == 1) {
            if (hasFree().load(std::memory_order_acquire)) {
                if (void* p = cache().pop()) return static_cast<T*>(p);
                if (void* p = global().pop()) return static_cast<T*>(p);
                if (void* p = overflow().pop()) return static_cast<T*>(p);
            }
            return bump().get();
        }
        if (overAligned()) return allocateOverAligned(n);
        return static_cast<T*>(::operator new(n * sizeof(T)));
    }
    void deallocate(T* p, std::size_t n) noexcept {
        if (n == 1) {
            hasFree().store(true, std::memory_order_release);
            if (cache().push(p)) return;
            if (global().push(p)) return;
            overflow().push(p);
            return;
        }
        if (overAligned()) {
            deallocateOverAligned(p);
            return;
        }
        ::operator delete(static_cast<void*>(p));
    }

    struct Cache {
        struct Node { void* next; };
        static constexpr size_t kMax = 64;
        void* head = nullptr;
        size_t count = 0;
        void* pop() noexcept {
            if (!head) return nullptr;
            void* p = head;
            head = static_cast<Node*>(head)->next;
            --count;
            return p;
        }
        bool push(void* p) noexcept {
            if (count >= kMax) return false;
            static_cast<Node*>(p)->next = head;
            head = p;
            ++count;
            return true;
        }
        ~Cache() {
            // 块由 Bump 的 chunk 持有；线程退出时直接放弃这些引用，
            // 避免在退场路径构造全局队列或逐块释放 chunk 内存。
            head = nullptr;
            count = 0;
        }
    };
    // fanout 会在短时间同时存活大量任务。池为空时按 chunk 批量切块，
    // 避免每个任务一次 malloc 及随之而来的堆扩展 mprotect。
    struct Bump {
        static constexpr size_t kBatch = 64;
        char* next = nullptr;
        char* end = nullptr;
        T* get() {
            if (next == end) {
                const std::size_t bytes = sizeof(T) * kBatch;
                char* memory = static_cast<char*>(
                    ::operator new(bytes + alignof(T) - 1));
                uintptr_t start = reinterpret_cast<uintptr_t>(memory);
                start = (start + alignof(T) - 1) &
                        ~(static_cast<uintptr_t>(alignof(T)) - 1);
                next = reinterpret_cast<char*>(start);
                end = next + bytes;
            }
            T* p = reinterpret_cast<T*>(next);
            next += sizeof(T);
            return p;
        }
        ~Bump() {
            // 未拆分的尾部与已分配块同在 chunk 中；保持到进程结束。
            next = end;
        }
    };
    static Bump& bump() noexcept {
        static thread_local Bump bump;
        return bump;
    }
    static Cache& cache() noexcept {
        static thread_local Cache cache;
        return cache;
    }
    struct GlobalQueue {
        static constexpr size_t kMax = 131072;
        static constexpr size_t kMask = kMax - 1;
        struct Cell {
            std::atomic<size_t> sequence{0};
            void* data = nullptr;
        };
        std::array<Cell, kMax> cells{};
        alignas(64) std::atomic<size_t> enqueue{0};
        alignas(64) std::atomic<size_t> dequeue{0};
        GlobalQueue() {
            for (size_t i = 0; i < kMax; ++i)
                cells[i].sequence.store(i, std::memory_order_relaxed);
        }
        void* pop() noexcept {
            size_t pos = dequeue.load(std::memory_order_relaxed);
            for (;;) {
                Cell& cell = cells[pos & kMask];
                size_t seq = cell.sequence.load(std::memory_order_acquire);
                ptrdiff_t dif = static_cast<ptrdiff_t>(seq) -
                                static_cast<ptrdiff_t>(pos + 1);
                if (dif == 0) {
                    if (dequeue.compare_exchange_weak(pos, pos + 1,
                            std::memory_order_relaxed, std::memory_order_relaxed)) {
                        void* data = cell.data;
                        cell.sequence.store(pos + kMax, std::memory_order_release);
                        return data;
                    }
                } else if (dif < 0) {
                    return nullptr;
                } else {
                    pos = dequeue.load(std::memory_order_relaxed);
                }
            }
        }
        bool push(void* p) noexcept {
            size_t pos = enqueue.load(std::memory_order_relaxed);
            for (;;) {
                Cell& cell = cells[pos & kMask];
                size_t seq = cell.sequence.load(std::memory_order_acquire);
                ptrdiff_t dif = static_cast<ptrdiff_t>(seq) -
                                static_cast<ptrdiff_t>(pos);
                if (dif == 0) {
                    if (enqueue.compare_exchange_weak(pos, pos + 1,
                            std::memory_order_relaxed, std::memory_order_relaxed)) {
                        cell.data = p;
                        cell.sequence.store(pos + 1, std::memory_order_release);
                        return true;
                    }
                } else if (dif < 0) {
                    return false;
                } else {
                    pos = enqueue.load(std::memory_order_relaxed);
                }
            }
        }
        ~GlobalQueue() {
            // chunk 由 Bump 持有；逐块 delete 会与批量申请不匹配。
        }
    };
    struct OverflowQueue {
        std::mutex mutex;
        std::vector<void*> blocks;
        std::atomic<size_t> count{0};
        void* pop() noexcept {
            if (count.load(std::memory_order_acquire) == 0) return nullptr;
            std::lock_guard<std::mutex> lock(mutex);
            if (blocks.empty()) return nullptr;
            void* p = blocks.back();
            blocks.pop_back();
            count.fetch_sub(1, std::memory_order_release);
            return p;
        }
        void push(void* p) noexcept {
            try {
                std::lock_guard<std::mutex> lock(mutex);
                blocks.push_back(p);
                count.fetch_add(1, std::memory_order_release);
            } catch (...) {
                // 极端的分配失败下保留在 chunk 中，不能单独释放。
            }
        }
    };
    static std::atomic<bool>& hasFree() noexcept {
        static std::atomic<bool> flag{false};
        return flag;
    }
    static OverflowQueue& overflow() noexcept {
        static OverflowQueue* pool = new OverflowQueue();
        return *pool;
    }
    static GlobalQueue& global() noexcept {
        static GlobalQueue* pool = new GlobalQueue();
        return *pool;
    }
};
template <typename T, typename U>
bool operator==(const FastTaskAllocator<T>&, const FastTaskAllocator<U>&) noexcept { return true; }
template <typename T, typename U>
bool operator!=(const FastTaskAllocator<T>&, const FastTaskAllocator<U>&) noexcept { return false; }

#ifdef CMINUS_RUNTIME_TESTING
// 测试挂钩：旧异步抢占探测位；生产路径不再置位。
std::atomic<bool> g_asyncPreempted{false};
#endif

Heap* g_heap = nullptr;
Scheduler* g_sched = nullptr;
std::mutex g_runtimeGcMutex;

// 可选的生产诊断 watchdog：环境变量 CMINUS_WATCHDOG_MS>0 时在独立线程计时。
// 超时后输出调度器无阻塞快照，并按 CMINUS_WATCHDOG_MODE=abort|exit 结束进程。
// 默认 abort，让 CI 的 core/LocalDumps 收集到全部线程；exit 模式用于测试。
std::atomic<bool> g_watchdogStop{false};
std::atomic<Scheduler*> g_watchdogScheduler{nullptr};
std::mutex g_watchdogMutex;
std::condition_variable g_watchdogCv;
std::thread g_watchdogThread;

void startRuntimeWatchdog(Scheduler* scheduler) {
    const char* setting = std::getenv("CMINUS_WATCHDOG_MS");
    if (!setting || !*setting) return;
    char* end = nullptr;
    const long long milliseconds = std::strtoll(setting, &end, 10);
    if (!end || *end || milliseconds <= 0) {
        std::fprintf(stderr, "warning: invalid CMINUS_WATCHDOG_MS=%s\n", setting);
        return;
    }
    bool exitMode = false;
    int exitCode = 124;
    if (const char* mode = std::getenv("CMINUS_WATCHDOG_MODE")) {
        if (std::strcmp(mode, "exit") == 0) {
            exitMode = true;
            if (const char* code = std::getenv("CMINUS_WATCHDOG_EXIT_CODE")) {
                char* codeEnd = nullptr;
                const long parsed = std::strtol(code, &codeEnd, 10);
                if (codeEnd && !*codeEnd && parsed > 0 && parsed <= 255)
                    exitCode = static_cast<int>(parsed);
            }
        } else if (*mode && std::strcmp(mode, "abort") != 0) {
            std::fprintf(stderr,
                         "warning: unknown CMINUS_WATCHDOG_MODE=%s, using abort\n", mode);
        }
    }
    std::string file;
    if (const char* path = std::getenv("CMINUS_WATCHDOG_FILE")) file = path;
    std::lock_guard<std::mutex> lock(g_watchdogMutex);
    if (g_watchdogThread.joinable()) return;
    g_watchdogStop.store(false, std::memory_order_release);
    g_watchdogScheduler.store(scheduler, std::memory_order_release);
    g_watchdogThread = std::thread([milliseconds, exitMode, exitCode, file] {
        std::unique_lock<std::mutex> lock(g_watchdogMutex);
        const bool stopped = g_watchdogCv.wait_for(
            lock, std::chrono::milliseconds(milliseconds),
            [] { return g_watchdogStop.load(std::memory_order_acquire); });
        if (stopped) return;
        if (g_watchdogStop.load(std::memory_order_acquire)) return;
        lock.unlock();
        std::string report;
        report.reserve(2048);
        report += "=== CMINUS WATCHDOG TIMEOUT after ";
        report += std::to_string(milliseconds);
        report += " ms ===\n";
        Scheduler* sched = g_watchdogScheduler.load(std::memory_order_acquire);
        if (sched) {
            report += sched->diagnosticSnapshot();
        } else {
            report += "scheduler=unavailable\n";
        }
        std::fputs(report.c_str(), stderr);
        std::fflush(stderr);
        if (!file.empty()) {
            FILE* out = std::fopen(file.c_str(), "w");
            if (out) {
                std::fputs(report.c_str(), out);
                std::fclose(out);
            } else {
                std::fprintf(stderr, "warning: cannot write CMINUS_WATCHDOG_FILE=%s\n",
                             file.c_str());
            }
        }
        if (exitMode) std::_Exit(exitCode);
        std::abort();
    });
}

void stopRuntimeWatchdog() {
    {
        std::lock_guard<std::mutex> lock(g_watchdogMutex);
        g_watchdogStop.store(true, std::memory_order_release);
    }
    g_watchdogCv.notify_all();
    if (g_watchdogThread.joinable()) g_watchdogThread.join();
    g_watchdogScheduler.store(nullptr, std::memory_order_release);
}

// C ABI 的 out 参数约定是语言栈/原生临时槽（编译器总是传 alloca 缓冲）。
// 若调试模式发现 out 指向堆对象内部，说明有人把“堆字段写”误当成 out 参数
// 传进了只做直接赋值的输出函数，绕过写屏障；立即中止，避免静默漏根。
void assertNativeOutput(const void* out, const char* what) {
    if (!out || !g_heap || !g_heap->verifyRequested()) return;
    if (g_heap->isHeapAddress(const_cast<void*>(out))) {
        std::fprintf(stderr, "CMINUS_GC_VERIFY: %s received a heap output slot %p\n",
                     what, out);
        std::abort();
    }
}

const CmClassInfo* g_clsRuntimeError = nullptr;
const CmClassInfo* g_clsCancelledError = nullptr;
const CmClassInfo* g_clsTimeoutError = nullptr;

// 协作取消的哨兵：不是堆对象，运行时识别后按取消处理。
alignas(16) char g_cancelSentinel[16];

[[noreturn]] void fatal(const char* what) {
    std::fflush(stdout);
    std::fprintf(stderr, "fatal runtime error: %s\n", what);
    std::fflush(stderr);
    std::_Exit(70);
}

// 故障注入只编译进单独的回归测试版运行时，正式版本里没有这些代码。
#ifdef CMINUS_RUNTIME_TESTING
bool testFault(const char* site) {
    const char* wanted = std::getenv("CMINUS_TEST_FAULT");
    if (!wanted || std::strcmp(wanted, site) != 0) return false;
    static std::atomic<unsigned> hits{0};
    const char* nth = std::getenv("CMINUS_TEST_FAULT_NTH");
    return hits.fetch_add(1) + 1 == static_cast<unsigned>(nth ? std::strtoul(nth, nullptr, 10) : 1);
}
#else
inline bool testFault(const char*) { return false; }
#endif

bool suspendLanguage(Scheduler::Action action) {
    if ((action.kind == Scheduler::Action::Sleep && testFault("wait")) ||
        ((action.kind == Scheduler::Action::Await ||
          action.kind == Scheduler::Action::AwaitRaw) && testFault("await"))) {
        Scheduler::recordResumeStatus(Scheduler::ResumeStatus::WaitFailed);
        return false;
    }
    return Scheduler::suspendQuiet(std::move(action));
}
int resumeFailure();

void raiseRuntimeError(const char* message, const CmSrcLoc* loc);
void reportCurrentRuntimeFailure(const char* message) noexcept;

// 原生层的 C++ 异常统一在 g0（系统栈）上接住，再发布成语言的异常状态。
// 不会把异常重新抛回到会被搬动的语言栈上。另外，内存不足（OOM）的报错路径
// 不允许再分配内存。
template <class F>
void onSystem(F&& fn) {
    auto error = Scheduler::systemCall([&] {
        try {
            fn();
        } catch (const std::exception& e) {
            reportCurrentRuntimeFailure(e.what());
        } catch (...) {
            reportCurrentRuntimeFailure("native runtime operation failed");
        }
    });
    if (error) Scheduler::systemCall([] { fatal("cannot report native runtime error"); });
}

// 打印和短数字格式化只用很少的原生栈。语言栈余量足够时直接执行，
// 省掉一次切到系统栈；余量不够时仍走 onSystem。
static bool languageNativeHeadroom(size_t extra) {
    runtime::StackThread& thread = runtime::stackThreadAfterSwitch();
    if (!thread.onLanguage || !thread.stack) return false;
    const uintptr_t sp = Scheduler::currentSp();
    const uintptr_t floor = thread.stack->lo + runtime::kStackGuard +
                            runtime::kGrowReserve + extra;
    return sp >= floor;
}

template <class F>
void onCheapNative(F&& fn) {
    if (!languageNativeHeadroom(8 * 1024)) {
        onSystem(std::forward<F>(fn));
        return;
    }
    try {
        fn();
    } catch (const std::exception& e) {
        reportCurrentRuntimeFailure(e.what());
    } catch (...) {
        reportCurrentRuntimeFailure("native runtime operation failed");
    }
}

static size_t defaultProcessorCount() {
#if defined(_WIN32)
    const unsigned n = std::thread::hardware_concurrency();
    return n ? static_cast<size_t>(n) : 1;
#else
    const long n = ::sysconf(_SC_NPROCESSORS_ONLN);
    if (n > 0) return static_cast<size_t>(n);
    const unsigned fallback = std::thread::hardware_concurrency();
    return fallback ? static_cast<size_t>(fallback) : 1;
#endif
}

// ---- 位图扫描器 -----------------------------------------------------------

inline bool bitSet(const uint8_t* bits, uint32_t i) { return (bits[i >> 3] >> (i & 7)) & 1; }

void visitWordsRaw(void* payload, const CmTypeDesc* desc, void* visitCtx,
                   Heap::RawVisitor visit) {
    auto* words = static_cast<void**>(payload);
    const uint8_t* values = (desc->reserved & 1) ? desc->bits + (desc->nbits+7)/8 : nullptr;
    for (uint32_t i = 0; i < desc->nbits; ++i) {
        if (values && bitSet(values,i)) {
            auto v = runtime::value::SlotAccess::load(reinterpret_cast<runtime::value::Value*>(words+i));
            if (void* ref = v.reference()) visit(visitCtx, ref);
            ++i; continue;
        }
        if (!bitSet(desc->bits, i)) continue;
        void* value = __atomic_load_n(&words[i], __ATOMIC_RELAXED);
        if (value) visit(visitCtx, value);
    }
}

void visitWords(void* payload, const CmTypeDesc* desc, const std::function<void(void*)>& visit) {
    struct Context {
        const std::function<void(void*)>* visit;
    } context{&visit};
    visitWordsRaw(payload, desc, &context, [](void* raw, void* p) {
        (*static_cast<Context*>(raw)->visit)(p);
    });
}

void scanTypedObject(void* payload, void* ctx, uint32_t, uint32_t, uint32_t,
                     void* visitCtx, Heap::RawVisitor visit) {
    visitWordsRaw(payload, static_cast<const CmTypeDesc*>(ctx), visitCtx, visit);
}

void scanTypedArray(void* payload, void* ctx, uint32_t, uint32_t count, uint32_t elemSize,
                    void* visitCtx, Heap::RawVisitor visit) {
    auto* desc = static_cast<const CmTypeDesc*>(ctx);
    auto* base = static_cast<char*>(payload);
    for (uint32_t i = 0; i < count; ++i)
        visitWordsRaw(base + static_cast<uint64_t>(i) * elemSize, desc, visitCtx, visit);
}

// 只有理论上的超长/超大数组元素才会走这条通用扫描路径；正常对象头
// 只保存 32 位元素数和元素大小。
Heap::Scanner arrayScannerFallback(uint64_t elemSize, uint64_t count, const CmTypeDesc* elem) {
    if (!elem || elem->nbits == 0 || count == 0) return {};
    return [=](void* payload, const std::function<void(void*)>& visit) {
        auto* base = static_cast<char*>(payload);
        for (uint64_t i = 0; i < count; ++i) visitWords(base + i * elemSize, elem, visit);
    };
}

void* heapAllocateObject(size_t size, const CmTypeDesc* desc) {
    if (!desc || desc->nbits == 0)
        return g_heap->allocateLean(size, nullptr);
    return g_heap->allocateLean(size, &scanTypedObject, const_cast<CmTypeDesc*>(desc));
}

void* heapAllocateArray(size_t total, uint64_t elemSize, uint64_t count, const CmTypeDesc* elem) {
    size_t bytes = total ? total : 1;
    if (!elem || elem->nbits == 0 || count == 0)
        return g_heap->allocateLean(bytes, nullptr);
    if (elemSize == 0 || count > UINT32_MAX || elemSize > UINT32_MAX)
        return g_heap->allocate(bytes, arrayScannerFallback(elemSize, count, elem));
    return g_heap->allocateLean(bytes, &scanTypedArray, const_cast<CmTypeDesc*>(elem),
                                static_cast<uint32_t>(count), static_cast<uint32_t>(elemSize));
}
// 直接分配到调用者根槽的版本：对象在分配时即发布为根，消除“返回裸指针
// 后再登记根”之间可能插入并发 GC 的窗口。
void heapAllocateObjectInto(void*& slot, size_t size, const CmTypeDesc* desc) {
    if (!desc || desc->nbits == 0)
        g_heap->allocateIntoSpec(slot, size, nullptr);
    else
        g_heap->allocateIntoSpec(slot, size, &scanTypedObject,
                                 const_cast<CmTypeDesc*>(desc));
}

void heapAllocateArrayInto(void*& slot, size_t total, uint64_t elemSize, uint64_t count,
                           const CmTypeDesc* elem) {
    size_t bytes = total ? total : 1;
    if (!elem || elem->nbits == 0 || count == 0) {
        g_heap->allocateIntoSpec(slot, bytes, nullptr);
        return;
    }
    if (elemSize == 0 || count > UINT32_MAX || elemSize > UINT32_MAX) {
        g_heap->allocateInto(slot, bytes, arrayScannerFallback(elemSize, count, elem));
        return;
    }
    g_heap->allocateIntoSpec(slot, bytes, &scanTypedArray, const_cast<CmTypeDesc*>(elem),
                             static_cast<uint32_t>(count), static_cast<uint32_t>(elemSize));
}

void* makeLanguageError(const CmClassInfo* info, const char* message) {
    if (!g_heap || !info) fatal("language exception machinery unavailable");
    size_t len = message ? std::strlen(message) : 0;
    void* obj = heapAllocateObject(24, &info->layout);
    Heap::Root guard(*g_heap, obj);
    void* buf = len ? g_heap->allocateLean(len, nullptr) : nullptr;
    if (len) std::memcpy(buf, message, len);
    auto* words = static_cast<void**>(obj);
    words[0] = const_cast<CmClassInfo*>(info);
    if (buf) g_heap->store(words[1], buf);
    reinterpret_cast<int64_t*>(words)[2] = static_cast<int64_t>(len);
    return obj;
}

// ---- 异常记录与任务上下文 -------------------------------------------------

struct ErrorDetail {
    const CmSrcLoc* origin = nullptr;
    const CmSrcLoc* created = nullptr;   // 协程创建来源(go 或 await 语句位置)
    std::vector<const CmSrcLoc*> trace;
    std::unique_ptr<Heap::Root> root;
};

struct SingleError {
    void* exception = nullptr;
    std::unique_ptr<ErrorDetail> detail;

    SingleError() = default;
    SingleError(const SingleError&) = delete;
    SingleError& operator=(const SingleError&) = delete;

    ErrorDetail& ensureDetail() {
        if (!detail) detail = std::make_unique<ErrorDetail>();
        return *detail;
    }
    const CmSrcLoc* origin() const { return detail ? detail->origin : nullptr; }
    const CmSrcLoc* created() const { return detail ? detail->created : nullptr; }
    const std::vector<const CmSrcLoc*>& trace() const {
        static const std::vector<const CmSrcLoc*> empty;
        return detail ? detail->trace : empty;
    }
    std::vector<const CmSrcLoc*>& traceMutable() { return ensureDetail().trace; }
    void setCreated(const CmSrcLoc* value) {
        if (value) ensureDetail().created = value;
        else if (detail) detail->created = nullptr;
    }

    void ensureRoot() {
        if (exception && exception != g_cancelSentinel) {
            ErrorDetail& d = ensureDetail();
            if (!d.root && g_heap) d.root.reset(new Heap::Root(*g_heap, exception));
        }
    }
    void set(void* exc, const CmSrcLoc* loc = nullptr, std::vector<const CmSrcLoc*> tr = {}) {
        exception = exc;
        if (detail) {
            detail->origin = loc;
            detail->trace = std::move(tr);
        } else if (loc || !tr.empty()) {
            ErrorDetail& d = ensureDetail();
            d.origin = loc;
            d.trace = std::move(tr);
        }
        ensureRoot();
    }
    void copyFrom(const SingleError& other) {
        set(other.exception, other.origin(), other.trace());
        setCreated(other.created());
    }
    // 真正的移动：连同已有的 Root 一起搬走，不重新分配。
    // copyFrom 每次都 ensureRoot，会为一个短暂转移付一次 new；defer 与
    // catch 都在热路径上，不能这样。
    void moveFrom(SingleError& other) {
        exception = other.exception;
        detail = std::move(other.detail);
        other.exception = nullptr;
        other.detail.reset();
    }
    std::unique_ptr<SingleError> clone() const {
        std::unique_ptr<SingleError> out(new SingleError());
        out->copyFrom(*this);
        return out;
    }
    void clear() {
        exception = nullptr;
        detail.reset();
    }
};

struct PendingState {
    SingleError primary;
    std::unique_ptr<std::vector<std::unique_ptr<SingleError>>> secondary;

    bool hasRealError() const {
        return primary.exception && primary.exception != g_cancelSentinel;
    }
    bool empty() const {
        return !primary.exception && (!secondary || secondary->empty());
    }
    void clearSecondary() { secondary.reset(); }
    std::vector<std::unique_ptr<SingleError>>& ensureSecondary() {
        if (!secondary) secondary = std::make_unique<std::vector<std::unique_ptr<SingleError>>>();
        return *secondary;
    }
    void clearAll() {
        primary.clear();
        secondary.reset();
    }
    void moveFrom(PendingState& other) {
        primary.moveFrom(other.primary);
        secondary = std::move(other.secondary);
    }
    void addSecondaryFrom(const PendingState& other) {
        if (other.hasRealError()) ensureSecondary().push_back(other.primary.clone());
        if (other.secondary)
            for (const auto& s : *other.secondary)
                if (s && s->exception && s->exception != g_cancelSentinel)
                    ensureSecondary().push_back(s->clone());
    }
    void mergeIncoming(const PendingState& incoming) {
        if (!incoming.primary.exception) return;
        if (!hasRealError()) {
            // 当前无真实异常(为空或仅为取消哨兵)：传入的真实异常升格为主异常。
            if (incoming.hasRealError()) {
                primary.copyFrom(incoming.primary);
                if (incoming.secondary)
                    for (const auto& s : *incoming.secondary)
                        if (s && s->exception && s->exception != g_cancelSentinel)
                            ensureSecondary().push_back(s->clone());
            } else if (!primary.exception) {
                primary.copyFrom(incoming.primary);
            }
        } else {
            addSecondaryFrom(incoming);
        }
    }
};

// Most tasks have no unhandled child error. Keep even the remaining compact
// error state off the per-task allocation until an error crosses the group.
class LazyPendingState {
public:
    PendingState& ensure() {
        if (!state_) state_ = std::make_unique<PendingState>();
        return *state_;
    }
    bool hasRealError() const { return state_ && state_->hasRealError(); }
    void clearAll() {
        if (state_) state_->clearAll();
    }
    void moveFrom(PendingState& other) {
        if (other.empty()) return;
        ensure().moveFrom(other);
    }
    void mergeIncoming(const PendingState& other) {
        if (!other.primary.exception) return;
        ensure().mergeIncoming(other);
    }

private:
    std::unique_ptr<PendingState> state_;
};

struct TaskCtx;
struct GroupCtx;

// 每个 await 组通常只有少数几个子任务；把前 4 个引用直接放进 GroupCtx，
// 避免 GroupCtx 构造时固定 reserve 4 而每个组都多一次 64 字节堆分配。
struct GroupChildren {
    using Child = std::shared_ptr<TaskCtx>;
    static constexpr size_t kInline = 4;
    std::array<Child, kInline> inline_{};
    std::vector<Child> overflow_;
    size_t inlineCount_ = 0;

    size_t size() const {
        return overflow_.empty() ? inlineCount_ : overflow_.size();
    }
    const Child& at(size_t i) const {
        return overflow_.empty() ? inline_[i] : overflow_[i];
    }
    struct ConstIterator {
        const GroupChildren* owner = nullptr;
        size_t index = 0;
        const Child& operator*() const { return owner->at(index); }
        ConstIterator& operator++() {
            ++index;
            return *this;
        }
        bool operator!=(const ConstIterator& other) const {
            return index != other.index;
        }
    };
    ConstIterator begin() const { return ConstIterator{this, 0}; }
    ConstIterator end() const { return ConstIterator{this, size()}; }

    void push_back(Child child) {
        if (!overflow_.empty()) {
            overflow_.push_back(std::move(child));
            return;
        }
        if (inlineCount_ < kInline) {
            inline_[inlineCount_++] = std::move(child);
            return;
        }
        overflow_.reserve(kInline * 2);
        for (size_t i = 0; i < inlineCount_; ++i)
            overflow_.push_back(std::move(inline_[i]));
        inlineCount_ = 0;
        overflow_.push_back(std::move(child));
    }
    void clear() {
        for (size_t i = 0; i < inlineCount_; ++i) inline_[i].reset();
        inlineCount_ = 0;
        overflow_.clear();
    }
    void remove(const Child& child) {
        if (!overflow_.empty()) {
            overflow_.erase(std::remove(overflow_.begin(), overflow_.end(), child),
                            overflow_.end());
            return;
        }
        size_t out = 0;
        for (size_t i = 0; i < inlineCount_; ++i) {
            if (inline_[i] == child) continue;
            if (out != i) inline_[out] = std::move(inline_[i]);
            ++out;
        }
        for (size_t i = out; i < inlineCount_; ++i) inline_[i].reset();
        inlineCount_ = out;
    }
};

struct ActiveGroupList {
    using Item = std::shared_ptr<GroupCtx>;
    static constexpr size_t kInline = 2;
    std::array<Item, kInline> inline_{};
    std::vector<Item> overflow_;
    size_t inlineCount_ = 0;

    size_t size() const {
        return overflow_.empty() ? inlineCount_ : overflow_.size();
    }
    const Item& at(size_t i) const {
        return overflow_.empty() ? inline_[i] : overflow_[i];
    }
    struct ConstIterator {
        const ActiveGroupList* owner = nullptr;
        size_t index = 0;
        const Item& operator*() const { return owner->at(index); }
        ConstIterator& operator++() {
            ++index;
            return *this;
        }
        bool operator!=(const ConstIterator& other) const {
            return index != other.index;
        }
    };
    ConstIterator begin() const { return ConstIterator{this, 0}; }
    ConstIterator end() const { return ConstIterator{this, size()}; }

    void push_back(Item item) {
        if (!overflow_.empty()) {
            overflow_.push_back(std::move(item));
            return;
        }
        if (inlineCount_ < kInline) {
            inline_[inlineCount_++] = std::move(item);
            return;
        }
        overflow_.reserve(kInline * 2);
        for (size_t i = 0; i < inlineCount_; ++i)
            overflow_.push_back(std::move(inline_[i]));
        inlineCount_ = 0;
        overflow_.push_back(std::move(item));
    }
    void eraseValue(const Item& item) {
        if (!overflow_.empty()) {
            overflow_.erase(std::remove(overflow_.begin(), overflow_.end(), item),
                            overflow_.end());
            return;
        }
        size_t out = 0;
        for (size_t i = 0; i < inlineCount_; ++i) {
            if (inline_[i] == item) continue;
            if (out != i) inline_[out] = std::move(inline_[i]);
            ++out;
        }
        for (size_t i = out; i < inlineCount_; ++i) inline_[i].reset();
        inlineCount_ = out;
    }
};

struct AtomicPathStep {
    void** slotAddr = nullptr;
    void* observed = nullptr;
};

struct AtomicScalarPre {
    void* slotAddr = nullptr;
    uint32_t size = 0;
    std::array<uint64_t, 2> preBits{};
};

struct AtomicRegion {
    struct PinnedPtr {
        void* ptr = nullptr;
        std::unique_ptr<Heap::Root> root;
    };
    std::vector<std::unique_ptr<PinnedPtr>> pinned;
    std::vector<AtomicPathStep> paths;
    std::vector<AtomicScalarPre> preValues;
    std::vector<AtomicDomain::Target> targets;
    bool entered = false;

    void pin(void* p) {
        if (!p || !g_heap) return;
        std::unique_ptr<PinnedPtr> item(new PinnedPtr());
        item->ptr = p;
        item->root.reset(new Heap::Root(*g_heap, item->ptr));
        pinned.push_back(std::move(item));
    }
    void resetRecords() {
        paths.clear();
        preValues.clear();
        targets.clear();
        pinned.clear();
    }
};

struct DeferFrame {
    PendingState saved;
    std::shared_ptr<GroupCtx> shieldGroup;
};

// 只有使用 defer 或显式结构化组的任务才需要这三条链；把 72 字节的向量
// 头从每个 TaskCtx 里挪到按需分配的附属块。
struct TaskAux {
    ActiveGroupList activeGroups;
    std::vector<std::unique_ptr<DeferFrame>> deferStack;
    // 复用的 DeferFrame 空闲链：循环体里的 defer 每轮 enter/leave 一次，
    // 稳态不能碰堆。
    std::vector<std::unique_ptr<DeferFrame>> deferFree;
    // 仅非标量参数或 catch 接管需要；不占每个 fast TaskCtx 的空间。
    Heap::Root argRoot;
    std::unique_ptr<SingleError> held;
    // 单 await 的父任务才需要；叶任务不必为它保留 shared_ptr 空间。
    runtime::sync::SpinLock singleAwaitedLock;
    std::shared_ptr<TaskCtx> singleAwaited;
    static void* operator new(std::size_t size) {
        if (size != sizeof(TaskAux)) return ::operator new(size);
#if CMINUS_USE_FAST_TASK_POOL
        return FastTaskAllocator<TaskAux>().allocate(1);
#else
        return ::operator new(size);
#endif
    }
    static void operator delete(void* p) noexcept {
        if (!p) return;
#if CMINUS_USE_FAST_TASK_POOL
        FastTaskAllocator<TaskAux>().deallocate(static_cast<TaskAux*>(p), 1);
#else
        ::operator delete(p);
#endif
    }
};

struct GroupCtx {
    TaskCtx* owner = nullptr;
    bool shielded = false;
    std::atomic<bool> stopped{false};
    bool timedOut = false;
    bool closed = false;
    bool committed = false;
    void* canceller = nullptr;
    std::unique_ptr<Heap::Root> cancellerRoot;
    std::atomic<bool> hasDeadline{false};
    std::chrono::steady_clock::time_point deadline{};
    Scheduler::Handle timerHandle;
    runtime::sync::SpinLock childrenLock;
    GroupChildren children;
    PendingState failure;
};

static std::shared_ptr<GroupCtx> makeGroupCtx() {
#if CMINUS_USE_FAST_TASK_POOL
    return std::allocate_shared<GroupCtx>(FastTaskAllocator<GroupCtx>());
#else
    return std::make_shared<GroupCtx>();
#endif
}

struct TaskCtx {
    int ffiErrno = 0;
    CmTaskFn fn = nullptr;
    void* arg = nullptr;
    const CmSrcLoc* createdAt = nullptr;
    Scheduler::Handle handle;
    // 标量 fast path 的 TaskCtx 与 Scheduler::Task 共用控制块；这里只存
    // 裸 Task 指针，等待/取消需要 Handle 时从同一个 TaskCtx 控制块做
    // aliasing。避免“包含 TaskCtx 的控制块被 TaskCtx 自己强引用”成环，
    // 也省掉第二份弱引用。
    Scheduler::Task* fastTask = nullptr;
    // 由父组持有到调度器标记任务完成；失败/取消路径在完成回调内访问，
    // 不在任务结束后继续使用，因此无需 weak_ptr 的原子计数。
    GroupCtx* parentGroup = nullptr;
    bool atEntry = true;
    bool implicitJoined = false;
    bool joinShield = false;
    std::atomic<bool> done{false};
    bool observed = false;
    std::atomic<bool> cancelledEnded{false};
    PendingState pendingState;
    LazyPendingState unhandled;
    std::shared_ptr<GroupCtx> implicitGroup;
    // 常见的单个活动组直接放在 TaskCtx；只有嵌套组或 defer 需要第二条链时
    // 才分配 TaskAux。activeGroup 始终位于 aux->activeGroups 之前。
    std::shared_ptr<GroupCtx> activeGroup;
    std::unique_ptr<TaskAux> aux;
    // catch 接管期间的异常根放在按需分配的 TaskAux::held 中。
    std::unique_ptr<AtomicRegion> atomicRegion;
};

__attribute__((noinline)) static void releaseSingleAwaitedSlow(TaskCtx* task) {
    std::shared_ptr<TaskCtx> released;
    {
        std::lock_guard<runtime::sync::SpinLock> lock(task->aux->singleAwaitedLock);
        if (task->aux->singleAwaited &&
            task->aux->singleAwaited->done.load(std::memory_order_acquire))
            released = std::move(task->aux->singleAwaited);
    }
}

static inline void releaseSingleAwaited(TaskCtx* task) {
    if (task && task->aux && task->aux->singleAwaited)
        releaseSingleAwaitedSlow(task);
}

static constexpr size_t kScalarTaskInlineBytes = 64;
// 标量单 await/await 组的参数记录：复制到任务控制块内联区后，子任务不需要
// GC 参数对象或 argRoot；单 await 路径也省掉单独的任务句柄包装。
struct ScalarTaskCtx : TaskCtx {
    alignas(16) unsigned char inlineArg[kScalarTaskInlineBytes];
};

// fast path 原型：标量任务把 TaskCtx 和 Scheduler::Task 放在同一个受控
// 分配块里。TaskCtx 只存 Task 的弱句柄，父 group/await 的 TaskCtx 别名和
// 调度器的 live_ 共同保活整个块。
struct FastTaskBundle {
    ScalarTaskCtx ctx;
    Scheduler::Task task;
};

static Scheduler::Handle taskHandleOf(const std::shared_ptr<TaskCtx>& task) {
    if (!task) return {};
    if (task->handle) return task->handle;
    if (task->fastTask) return Scheduler::Handle(task, task->fastTask);
    return {};
}

static Scheduler::Task* taskRawOf(const std::shared_ptr<TaskCtx>& task) {
    if (!task) return nullptr;
    if (task->handle) return task->handle.get();
    return task->fastTask;
}

static TaskAux& taskAux(TaskCtx* task) {
    if (!task->aux) task->aux = std::make_unique<TaskAux>();
    return *task->aux;
}

static void addActiveGroup(TaskCtx* task, const std::shared_ptr<GroupCtx>& group) {
    if (!task || !group) return;
    if (!task->activeGroup &&
        (!task->aux || task->aux->activeGroups.size() == 0)) {
        task->activeGroup = group;
        return;
    }
    taskAux(task).activeGroups.push_back(group);
}

static void removeActiveGroup(TaskCtx* task, const std::shared_ptr<GroupCtx>& group) {
    if (!task) return;
    if (task->activeGroup == group) {
        task->activeGroup.reset();
        return;
    }
    if (task->aux) task->aux->activeGroups.eraseValue(group);
}

// Group/task graphs are independent per parent; cancellation and error paths
// need exclusive traversal, while normal spawn/wait paths scale with shared
// access. Keep the lock writer-preferring and use shared_lock on the hot path.
using GroupMutex = std::shared_timed_mutex;
GroupMutex g_groupMutex;

static TaskAux& taskAuxReady(TaskCtx* task) {
    if (!task->aux) {
        std::lock_guard<GroupMutex> lock(g_groupMutex);
        taskAux(task);
    }
    return *task->aux;
}
std::unordered_map<void*, std::weak_ptr<GroupCtx>> g_cancellers;

inline TaskCtx* currentTask() {
    return static_cast<TaskCtx*>(Scheduler::currentTaskContext());
}

PendingState& pending() {
    if (TaskCtx* task = currentTask()) return task->pendingState;
    static thread_local PendingState hostState;
    return hostState;
}

void raiseRuntimeError(const char* message, const CmSrcLoc* loc) {
    PendingState& state = pending();
    void* exc = makeLanguageError(g_clsRuntimeError, message);
    PendingState incoming;
    incoming.primary.set(exc, loc);
    state.mergeIncoming(incoming);
}

// 总是在 g0 上调用，而且不会向外抛异常。如果连错误对象都分配/登记不出来，
// 说明连安全报错这条路都走不通了——这是最后一道无法挽回的报错防线，只能直接终止进程。
void reportRuntimeFailure(PendingState& destination, const char* message, const CmSrcLoc* loc = nullptr) noexcept {
    try {
        PendingState incoming;
        incoming.primary.set(makeLanguageError(g_clsRuntimeError, message), loc);
        destination.mergeIncoming(incoming);
    } catch (...) { fatal("cannot construct language runtime error"); }
}

void reportCurrentRuntimeFailure(const char* message) noexcept {
    reportRuntimeFailure(pending(), message);
}

void raiseCancelledOrTimeout(bool timedOut, const CmSrcLoc* loc) {
    PendingState& state = pending();
    const CmClassInfo* cls = timedOut ? g_clsTimeoutError : g_clsCancelledError;
    const char* msg = timedOut ? "await timed out" : "task cancelled";
    void* exc = makeLanguageError(cls, msg);
    state.primary.set(exc, loc);
    state.clearSecondary();
}

// Canceller 布局：word 0 = CmClassInfo*, word 1 = int64 _state, word 2 = uint64 _timeout。
// _state 位：1 = 已请求取消, 2 = 已绑定到某个 await, 4 = 已关闭(所在 await 已结束)。
constexpr int64_t kCancelRequested = 1;
constexpr int64_t kCancelBound = 2;
constexpr int64_t kCancelClosed = 4;

inline int64_t& cancellerState(void* c) {
    return reinterpret_cast<int64_t*>(c)[1];
}
inline uint64_t cancellerTimeoutField(void* c) {
    return reinterpret_cast<uint64_t*>(c)[2];
}

void printLocation(FILE* out, const CmSrcLoc* loc) {
    if (!loc) { std::fprintf(out, "<unknown location>"); return; }
    std::fprintf(out, "%s:%u:%u", loc->file ? loc->file : "<unknown>", loc->line, loc->column);
    if (loc->function) std::fprintf(out, " in %s", loc->function);
}

const char* errorName(int kind) {
    switch (kind) {
        case CM_ERR_BOUNDS: return "array index out of range";
        case CM_ERR_DIV_ZERO: return "integer division by zero";
        case CM_ERR_NULL_REF: return "null reference";
        case CM_ERR_OVERFLOW: return "size overflow";
        case CM_ERR_BAD_CAST: return "invalid cast";
        case CM_ERR_NEGATIVE_SIZE: return "negative array length";
        case CM_ERR_VAR_TYPE: return "var 类型断言失败";
        case CM_ERR_BAD_CONVERSION: return "浮点数超出整数范围";
        case CM_ERR_BAD_SCALAR: return "整数不是合法的 Unicode 标量";
    }
    return "runtime error";
}

static int64_t untagStringLen(int64_t stored) {
    if (stored > 0) return stored;
    if (stored == 0) return 0;
    return stored & 0x7fffffffffffffffLL;
}

void describeException(FILE* out, void* exception, const char* prefix = "uncaught ") {
    const auto* info = *static_cast<const CmClassInfo* const*>(exception);
    const auto* words = static_cast<void* const*>(exception);
    std::fprintf(out, "%s%s", prefix, info && info->name ? info->name : "exception");
    const char* text = static_cast<const char*>(words[1]);
    auto length = untagStringLen(reinterpret_cast<intptr_t>(words[2]));
    if (text && length > 0) {
        std::fputs(": ", out);
        std::fwrite(text, 1, static_cast<size_t>(length), out);
    }
}

void reportSingleError(const SingleError& err, const char* prefix = "uncaught ") {
    if (!err.exception) return;
    if (err.exception == g_cancelSentinel) {
        std::fprintf(stderr, "uncaught cancellation\n");
        return;
    }
    describeException(stderr, err.exception, prefix);
    std::fprintf(stderr, "\n    thrown at ");
    printLocation(stderr, err.origin());
    std::fprintf(stderr, "\n");
    for (const CmSrcLoc* frame : err.trace()) {
        std::fprintf(stderr, "    at ");
        printLocation(stderr, frame);
        std::fprintf(stderr, "\n");
    }
    if (err.created()) {
        std::fprintf(stderr, "    created at ");
        printLocation(stderr, err.created());
        std::fprintf(stderr, "\n");
    }
}

void reportPendingBundle(const PendingState& bundle) {
    if (!bundle.primary.exception) return;
    std::fflush(stdout);
    reportSingleError(bundle.primary, "uncaught ");
    if (bundle.secondary)
        for (const auto& sec : *bundle.secondary)
            if (sec && sec->exception) reportSingleError(*sec, "suppressed ");
    std::fflush(stderr);
}

bool reportUncaught() {
    PendingState& state = pending();
    if (!state.primary.exception) return false;
    reportPendingBundle(state);
    state.clearAll();
    return true;
}

void cancelGroupLocked(const std::shared_ptr<GroupCtx>& group, std::vector<Scheduler::Handle>& toCancel);
void cancelGroupLocked(GroupCtx* group, std::vector<Scheduler::Handle>& toCancel);

void cancelTaskTreeLocked(const std::shared_ptr<TaskCtx>& task, std::vector<Scheduler::Handle>& toCancel) {
    if (!task || task->done) return;
    if (Scheduler::Handle handle = taskHandleOf(task))
        toCancel.push_back(std::move(handle));
    if (task->aux) {
        std::shared_ptr<TaskCtx> single;
        {
            std::lock_guard<runtime::sync::SpinLock> lock(task->aux->singleAwaitedLock);
            single = task->aux->singleAwaited;
        }
        if (single && !single->done) cancelTaskTreeLocked(single, toCancel);
    }
    if (task->implicitGroup && !task->implicitGroup->closed)
        cancelGroupLocked(task->implicitGroup, toCancel);
    bool shieldStopsCancel = false;
    if (task->activeGroup) {
        const auto& g = task->activeGroup;
        if (g && !g->closed) {
            if (g->shielded) shieldStopsCancel = true;
            else cancelGroupLocked(g, toCancel);
        }
    }
    if (!shieldStopsCancel && task->aux) {
        for (const auto& g : task->aux->activeGroups) {
            if (!g || g->closed) continue;
            if (g->shielded) break; // defer 清理保护区不承接外层取消
            cancelGroupLocked(g, toCancel);
        }
    }
}

void cancelGroupLocked(const std::shared_ptr<GroupCtx>& group, std::vector<Scheduler::Handle>& toCancel) {
    cancelGroupLocked(group.get(), toCancel);
}

void cancelGroupLocked(GroupCtx* group, std::vector<Scheduler::Handle>& toCancel) {
    if (!group || group->closed) return;
    group->stopped = true;
    std::lock_guard<runtime::sync::SpinLock> lock(group->childrenLock);
    for (const auto& child : group->children) {
        if (child && !child->done) cancelTaskTreeLocked(child, toCancel);
    }
}

void applyCancels(const std::vector<Scheduler::Handle>& toCancel) {
    if (!g_sched) return;
    for (const auto& h : toCancel) {
        if (h) g_sched->cancel(h);
    }
}

bool checkGroupDeadlineLocked(const std::shared_ptr<GroupCtx>& group, std::vector<Scheduler::Handle>& toCancel) {
    if (!group || group->closed) return false;
    if (group->hasDeadline && !group->stopped && std::chrono::steady_clock::now() >= group->deadline) {
        group->stopped = true;
        group->timedOut = true;
        cancelGroupLocked(group, toCancel);
    }
    return group->stopped;
}

void closeGroupLocked(const std::shared_ptr<GroupCtx>& group, std::vector<Scheduler::Handle>& toCancel) {
    if (!group || group->closed) return;
    group->closed = true;
    if (group->timerHandle) {
        toCancel.push_back(group->timerHandle);
        group->timerHandle = Scheduler::Handle{};
    }
    if (group->canceller) {
        int64_t& st = cancellerState(group->canceller);
        st |= kCancelClosed;
        if (group->stopped) st |= kCancelRequested;
        g_cancellers.erase(group->canceller);
        group->canceller = nullptr;
        group->cancellerRoot.reset();
    }
    if (group->owner) removeActiveGroup(group->owner, group);
    {
        std::lock_guard<runtime::sync::SpinLock> lock(group->childrenLock);
        group->children.clear();
    }
}

// 在语言栈上等待单个子任务完成；若调用方被取消，则先向子任务传播取消并屏蔽等待直到子任务清理完毕。
__attribute__((noinline))
bool taskFinished(const std::shared_ptr<TaskCtx>& child) {
    if (!child || !g_sched) return true;
    return child->handle ? g_sched->done(child->handle)
                         : child->done.load(std::memory_order_acquire);
}

void waitChildComplete(const std::shared_ptr<TaskCtx>& child, bool propagateCallerCancel,
                       bool firstCheckDone = false, bool callerCancellingFirst = false) {
    if (!child || !g_sched) return;
    bool skipFirstCheck = firstCheckDone;
    bool callerCancelling = callerCancellingFirst;
    for (;;) {
        // fast 子任务的 done 已是等待者可见的完成点；已完成后无需再切到
        // system 栈读取一次同一个状态。
        if (!child->handle && child->done.load(std::memory_order_acquire)) break;
        bool finished = false;
        if (skipFirstCheck) {
            skipFirstCheck = false;
        } else {
            callerCancelling = false;
            onSystem([&] {
                finished = taskFinished(child);
                if (!finished && propagateCallerCancel) {
                    PendingState& st = pending();
                    callerCancelling = (st.primary.exception != nullptr) || Scheduler::currentTaskCancelledNow();
                    if (callerCancelling) {
                        std::vector<Scheduler::Handle> toCancel;
                        {
                            std::lock_guard<GroupMutex> lock(g_groupMutex);
                            cancelTaskTreeLocked(child, toCancel);
                        }
                        applyCancels(toCancel);
                    }
                }
            });
            if (finished) break;
        }
        Scheduler::Action action{Scheduler::Action::AwaitRaw};
        action.delayOrRaw.raw = taskRawOf(child);
        if (callerCancelling || !propagateCallerCancel) {
            Scheduler::pushCancelShield();
            bool resumed = suspendLanguage(std::move(action));
            Scheduler::popCancelShield();
            if (!resumed) resumeFailure();
        } else {
            if (!suspendLanguage(std::move(action))) {
                resumeFailure();
                continue;
            }
        }
    }
}

// 在语言栈上等待 group 中所有已启动子任务完成。
__attribute__((noinline))
void waitGroupChildren(const std::shared_ptr<GroupCtx>& group) {
    if (!group || !g_sched) return;
    for (;;) {
        const std::shared_ptr<TaskCtx>* nextChildPtr = nullptr;
        bool shieldedWait = group->shielded;
        const bool needsExclusiveNow =
            group->hasDeadline.load(std::memory_order_acquire) ||
            group->stopped.load(std::memory_order_acquire) ||
            (!group->shielded &&
             (pending().primary.exception != nullptr ||
              Scheduler::currentTaskCancelledNow()));
        if (!needsExclusiveNow) {
            // 常见路径：没有取消或 deadline 时，组子任务列表只有当前 owner
            // 写入；直接扫描后挂起，省掉一次只读检查的 system 栈切换。
            for (const auto& c : group->children) {
                if (c && !taskFinished(c)) nextChildPtr = &c;
            }
            if (!nextChildPtr) break;
            std::shared_ptr<TaskCtx> nextChild = *nextChildPtr;
            Scheduler::Action action{Scheduler::Action::AwaitRaw};
            action.delayOrRaw.raw = taskRawOf(nextChild);
            if (shieldedWait) {
                Scheduler::pushCancelShield();
                bool resumed = suspendLanguage(std::move(action));
                Scheduler::popCancelShield();
                if (!resumed) resumeFailure();
            } else if (!suspendLanguage(std::move(action))) {
                resumeFailure();
            }
            continue;
        }
        onSystem([&] {
            const auto needsExclusive = [&] {
                return group->hasDeadline.load(std::memory_order_acquire) ||
                       group->stopped.load(std::memory_order_acquire) ||
                       (!group->shielded &&
                        (pending().primary.exception != nullptr ||
                         Scheduler::currentTaskCancelledNow()));
            };
            bool exclusive = needsExclusive();
            if (!exclusive) {
                // The owner task is the only producer of group children and it
                // has finished launching before entering this wait; external
                // cancellation only reads the list. The item handles are
                // published before the owner can get here, so the common
                // non-cancelling path can scan without taking g_groupMutex.
                // The exclusive path below still takes the lock before it
                // changes group state or starts cancellation.
                for (const auto& c : group->children) {
                    if (c && !taskFinished(c)) {
                        nextChildPtr = &c;
                    }
                }
            }
            if (exclusive) {
                std::vector<Scheduler::Handle> toCancel;
                {
                    std::lock_guard<GroupMutex> lock(g_groupMutex);
                    checkGroupDeadlineLocked(group, toCancel);
                    if (!group->shielded) {
                        PendingState& st = pending();
                        if (st.primary.exception != nullptr || Scheduler::currentTaskCancelledNow()) {
                            cancelGroupLocked(group, toCancel);
                        }
                    }
                    if (group->stopped) shieldedWait = true;
                    for (const auto& c : group->children) {
                        if (c && !taskFinished(c)) {
                            nextChildPtr = &c;
                        }
                    }
                }
                applyCancels(toCancel);
            }
        });
        if (!nextChildPtr) break;
        std::shared_ptr<TaskCtx> nextChild = *nextChildPtr;
        Scheduler::Action action{Scheduler::Action::AwaitRaw};
        action.delayOrRaw.raw = taskRawOf(nextChild);
        if (shieldedWait) {
            Scheduler::pushCancelShield();
            bool resumed = suspendLanguage(std::move(action));
            Scheduler::popCancelShield();
            if (!resumed) resumeFailure();
        } else {
            if (!suspendLanguage(std::move(action))) resumeFailure();
        }
    }
}

// 收束任务的隐式组(可在语言栈上挂起等待)。
// isRootMain 为 true 时对未被观察的子任务异常直接向 stderr 报告并返回 true；
// 为 false 时把子任务异常并入当前任务的待处理异常，使其作为父任务异常继续上传。
__attribute__((noinline))
bool joinTaskImplicitGroup(TaskCtx* task, bool isRootMain) {
    if (!task || task->implicitJoined) return false;
    task->implicitJoined = true;
    std::shared_ptr<GroupCtx> group = task->implicitGroup;
    if (!group) return false;

    for (;;) {
        const std::shared_ptr<TaskCtx>* nextChildPtr = nullptr;
        onSystem([&] {
            std::vector<Scheduler::Handle> toCancel;
            {
                std::lock_guard<GroupMutex> lock(g_groupMutex);
                if (task->pendingState.primary.exception != nullptr || Scheduler::currentTaskCancelledNow()) {
                    cancelGroupLocked(group, toCancel);
                }
                for (const auto& c : group->children) {
                    if (c && !taskFinished(c)) {
                        nextChildPtr = &c;
                    }
                }
            }
            applyCancels(toCancel);
        });
        if (!nextChildPtr) break;
        std::shared_ptr<TaskCtx> nextChild = *nextChildPtr;
        Scheduler::Action action{Scheduler::Action::AwaitRaw};
        action.delayOrRaw.raw = taskRawOf(nextChild);
        if (group->stopped || task->pendingState.primary.exception != nullptr || Scheduler::currentTaskCancelledNow()) {
            Scheduler::pushCancelShield();
            bool resumed = suspendLanguage(std::move(action));
            Scheduler::popCancelShield();
            if (!resumed) resumeFailure();
        } else {
            if (!suspendLanguage(std::move(action))) resumeFailure();
        }
    }

    bool reportedAny = false;
    onSystem([&] {
        std::vector<Scheduler::Handle> toCancel;
        PendingState collected;
        {
            std::lock_guard<GroupMutex> lock(g_groupMutex);
            for (const auto& c : group->children) {
                if (!c || c->observed) continue;
                c->observed = true;
                if (c->unhandled.hasRealError()) {
                    if (isRootMain) {
                        reportPendingBundle(c->unhandled.ensure());
                        reportedAny = true;
                    } else {
                        collected.mergeIncoming(c->unhandled.ensure());
                    }
                }
            }
            closeGroupLocked(group, toCancel);
        }
        if (!toCancel.empty()) applyCancels(toCancel);
        if (!isRootMain && collected.hasRealError()) {
            task->pendingState.mergeIncoming(collected);
        } else if (!isRootMain && !task->pendingState.primary.exception && Scheduler::currentTaskCancelledNow()) {
            task->pendingState.primary.set(g_cancelSentinel);
        }
    });
    return reportedAny;
}

// g0 上走一步隐式组等待。子任务还在跑就返回 Await；收尾完成返回 Done。
Scheduler::Action pollImplicitJoin(TaskCtx* task, bool isRootMain, bool* reportedAny) {
    if (reportedAny) *reportedAny = false;
    if (!task) return Scheduler::Action{Scheduler::Action::Done};
    if (task->joinShield) {
        Scheduler::popCancelShield();
        task->joinShield = false;
    }
    if (task->implicitJoined || !task->implicitGroup || !g_sched)
        return Scheduler::Action{Scheduler::Action::Done};
    std::shared_ptr<GroupCtx> group = task->implicitGroup;
    const std::shared_ptr<TaskCtx>* nextChildPtr = nullptr;
    bool shield = false;
    onSystem([&] {
        std::vector<Scheduler::Handle> toCancel;
        {
            std::lock_guard<GroupMutex> lock(g_groupMutex);
            if (task->pendingState.primary.exception != nullptr || Scheduler::currentTaskCancelledNow())
                cancelGroupLocked(group, toCancel);
            for (const auto& c : group->children) {
                if (c && !taskFinished(c)) {
                    nextChildPtr = &c;
                }
            }
        }
        applyCancels(toCancel);
    });
    if (nextChildPtr) {
        std::shared_ptr<TaskCtx> nextChild = *nextChildPtr;
        shield = group->stopped || task->pendingState.primary.exception != nullptr || Scheduler::currentTaskCancelledNow();
        Scheduler::Action action{Scheduler::Action::AwaitRaw};
        action.delayOrRaw.raw = taskRawOf(nextChild);
        if (shield) {
            Scheduler::pushCancelShield();
            task->joinShield = true;
        }
        return action;
    }
    task->implicitJoined = true;
    bool reported = false;
    onSystem([&] {
        std::vector<Scheduler::Handle> toCancel;
        PendingState collected;
        {
            std::lock_guard<GroupMutex> lock(g_groupMutex);
            for (const auto& c : group->children) {
                if (!c || c->observed) continue;
                c->observed = true;
                if (c->unhandled.hasRealError()) {
                    if (isRootMain) {
                        reportPendingBundle(c->unhandled.ensure());
                        reported = true;
                    } else {
                        collected.mergeIncoming(c->unhandled.ensure());
                    }
                }
            }
            closeGroupLocked(group, toCancel);
        }
        applyCancels(toCancel);
        if (!isRootMain && collected.hasRealError()) {
            task->pendingState.mergeIncoming(collected);
        } else if (!isRootMain && !task->pendingState.primary.exception && Scheduler::currentTaskCancelledNow()) {
            task->pendingState.primary.set(g_cancelSentinel);
        }
    });
    if (reportedAny) *reportedAny = reported;
    return Scheduler::Action{Scheduler::Action::Done};
}

static Scheduler::Action runSpawnedTask(TaskCtx* self) {
    Scheduler::setCurrentTaskContext(self);
    Scheduler::setCurrentPendingSlot(&self->pendingState.primary.exception);
    if (testFault("entry")) {
        Scheduler::Action failed{Scheduler::Action::Failed};
        failed.error = std::make_exception_ptr(std::runtime_error("native task entry failed"));
        return failed;
    }
    if (!Scheduler::languageReturned()) {
        self->atEntry = true;
        if (!Scheduler::currentTaskCancelledNow()) {
            // 生成代码在语言栈上。这个续体留在 g0，返回后再收尾。
            return Scheduler::callGenerated([self] {
                invokeGeneratedTask(self->fn, self->arg);
            }, languageEntryBudget());
        } else {
            self->pendingState.primary.set(g_cancelSentinel);
            Scheduler::markLanguageDone();
        }
    }
    Scheduler::Action wait = pollImplicitJoin(self, false, nullptr);
    if (wait.kind != Scheduler::Action::Done) return wait;
    onSystem([&] {
        releaseSingleAwaited(self);
        std::vector<Scheduler::Handle> toCancel;
        const bool failed = self->pendingState.hasRealError();
        const bool cancelled = !failed &&
            (self->pendingState.primary.exception == g_cancelSentinel ||
             Scheduler::currentTaskCancelledNow());
        // Normal completion only publishes local done/cancel flags.
        // The group mutex is needed for error propagation and group
        // cancellation, not for the common successful path.
        if (failed || cancelled) {
            std::lock_guard<GroupMutex> lock(g_groupMutex);
            if (failed) {
                self->unhandled.moveFrom(self->pendingState);
                if (!self->unhandled.ensure().primary.created())
                    self->unhandled.ensure().primary.setCreated(self->createdAt);
                if (GroupCtx* pg = self->parentGroup) {
                    pg->failure.mergeIncoming(self->unhandled.ensure());
                    cancelGroupLocked(pg, toCancel);
                }
            } else {
                self->cancelledEnded.store(true, std::memory_order_release);
                self->pendingState.clearAll();
            }
            self->done.store(true, std::memory_order_release);
        } else {
            self->done.store(true, std::memory_order_release);
        }
        if (!toCancel.empty()) applyCancels(toCancel);
    });
    Scheduler::setCurrentTaskContext(nullptr);
    Scheduler::setCurrentPendingSlot(nullptr);
    return Scheduler::Action{Scheduler::Action::Done};
}

static void completeSpawnedTask(TaskCtx* self,
                                std::exception_ptr nativeError, bool cancelled) {
    releaseSingleAwaited(self);
    if (self->aux) self->aux->argRoot.detach();
    std::vector<Scheduler::Handle> toCancel;
    if (nativeError) {
        reportRuntimeFailure(self->pendingState, "native coroutine operation failed", self->createdAt);
        std::lock_guard<GroupMutex> lock(g_groupMutex);
        self->unhandled.mergeIncoming(self->pendingState);
        self->pendingState.clearAll();
        self->unhandled.ensure().primary.setCreated(self->createdAt);
        if (GroupCtx* pg = self->parentGroup) {
            pg->failure.mergeIncoming(self->unhandled.ensure());
            cancelGroupLocked(pg, toCancel);
        }
        if (!self->done.load(std::memory_order_acquire))
            self->cancelledEnded.store(false, std::memory_order_release);
        self->done.store(true, std::memory_order_release);
    } else {
        if (!self->done.load(std::memory_order_acquire))
            self->cancelledEnded.store(cancelled, std::memory_order_release);
        self->done.store(true, std::memory_order_release);
    }
    if (!toCancel.empty()) applyCancels(toCancel);
}

static Scheduler::Action fastTaskResume(void* ctx) {
    return runSpawnedTask(static_cast<TaskCtx*>(ctx));
}

static void fastTaskCompleted(void* ctx, std::exception_ptr nativeError, bool cancelled) {
    completeSpawnedTask(static_cast<TaskCtx*>(ctx), std::move(nativeError), cancelled);
}

std::shared_ptr<TaskCtx> spawnTaskInternal(CmTaskFn fn, void* arg, const std::shared_ptr<GroupCtx>& group,
                                          bool singleAwait, const CmSrcLoc* createdAt, bool detached = false,
                                          const void* inlineArg = nullptr, uint64_t inlineArgBytes = 0,
                                          TaskCtx** ownedRaw = nullptr,
                                          TaskCtx* knownParent = nullptr) {
    if (ownedRaw) *ownedRaw = nullptr;
    std::shared_ptr<TaskCtx> child;
    std::shared_ptr<ScalarTaskCtx> scalarChild;
    std::shared_ptr<FastTaskBundle> fastBundle;
    Scheduler::Handle fastTaskHandle;
    const bool useFastBundle = inlineArg && !detached;
    if (useFastBundle) {
        if (inlineArgBytes == 0 || inlineArgBytes > kScalarTaskInlineBytes)
            throw std::invalid_argument("invalid scalar task argument");
#if CMINUS_USE_FAST_TASK_POOL
        fastBundle = std::allocate_shared<FastTaskBundle>(FastTaskAllocator<FastTaskBundle>());
#else
        fastBundle = std::make_shared<FastTaskBundle>();
#endif
        fastTaskHandle = Scheduler::Handle(fastBundle, &fastBundle->task);
        child = std::shared_ptr<TaskCtx>(fastBundle, &fastBundle->ctx);
        std::memcpy(fastBundle->ctx.inlineArg, inlineArg, static_cast<size_t>(inlineArgBytes));
        child->arg = fastBundle->ctx.inlineArg;
    } else if (inlineArg) {
        if (inlineArgBytes == 0 || inlineArgBytes > kScalarTaskInlineBytes)
            throw std::invalid_argument("invalid scalar task argument");
        scalarChild = std::make_shared<ScalarTaskCtx>();
        child = scalarChild;
        std::memcpy(scalarChild->inlineArg, inlineArg, static_cast<size_t>(inlineArgBytes));
        child->arg = scalarChild->inlineArg;
    } else {
        child = std::make_shared<TaskCtx>();
        child->arg = arg;
        taskAux(child.get()).argRoot.attach(*g_heap, child->arg);
    }
    child->fn = fn;
    child->createdAt = createdAt;
    if (group) child->parentGroup = group.get();

    bool preCancelled = false;
    TaskCtx* raw = child.get();
    // 分离任务没有外部 handle；由调度闭包自己持有 TaskCtx，并在提交后
    // 清掉 TaskCtx::handle 以避免「TaskCtx -> Scheduler::Task -> 闭包 -> TaskCtx」环。
    std::shared_ptr<TaskCtx> keep = detached ? child : std::shared_ptr<TaskCtx>();
    bool groupListed = false;
    if (group && group->children.size() >= GroupChildren::kInline) {
        // 超过内联容量的组可能需要分配 overflow 向量；把它放在提交前，
        // 保证提交成功后发布阶段只做不抛异常的指针/内联槽写入。
        std::shared_lock<GroupMutex> groupLock(g_groupMutex);
        std::lock_guard<runtime::sync::SpinLock> lock(group->childrenLock);
        group->children.push_back(child);
        groupListed = true;
        if (group->stopped) preCancelled = true;
    }
    TaskCtx* parentTask = singleAwait ? (knownParent ? knownParent : currentTask()) : nullptr;
    std::unique_ptr<TaskAux> pendingAux;
    if (parentTask && !parentTask->aux)
        pendingAux = std::make_unique<TaskAux>();
    std::exception_ptr submitError;
    Scheduler::Handle submitted;
    bool fastSubmitted = false;
    try {
#ifdef CMINUS_RUNTIME_TESTING
        if (testFault("spawn_alloc")) throw std::bad_alloc();
#endif
        if (!testFault("spawn")) {
            if (detached) {
                // 分离任务没有外部强引用，由回调自己持有 TaskCtx。
                submitted = g_sched->submit(
                    [keep]() -> Scheduler::Action { return runSpawnedTask(keep.get()); },
                    {},
                    [keep](std::exception_ptr nativeError, bool cancelled) {
                        completeSpawnedTask(keep.get(), std::move(nativeError), cancelled);
                    });
            } else {
                // 普通任务由父 group/await 持强引用，且父方只在该 Task 完成回调
                // 之后才释放 TaskCtx；回调直接用裸指针，避免每次 resume 都做
                // weak_ptr 原子计数。TaskCtx -> handle -> Task 的环不会被闭包
                // 反向强引用，因此不构成引用环。
                if (useFastBundle) {
                    fastTaskHandle->fastResume = &fastTaskResume;
                    fastTaskHandle->fastCompleted = &fastTaskCompleted;
                    fastTaskHandle->fastCtx = raw;
                    fastSubmitted = g_sched->submitFast(std::move(fastTaskHandle), singleAwait);
                } else {
                    submitted = g_sched->submit(
                        [raw]() -> Scheduler::Action { return runSpawnedTask(raw); },
                        {},
                        [raw](std::exception_ptr nativeError, bool cancelled) {
                            completeSpawnedTask(raw, std::move(nativeError), cancelled);
                        },
                        false, false, singleAwait);
                }
            }
        }
    } catch (...) { submitError = std::current_exception(); }
    if (!submitted && !fastSubmitted) {
        child->done.store(true, std::memory_order_release);
        if (child->aux) child->aux->argRoot.detach();
        if (group) {
            std::lock_guard<runtime::sync::SpinLock> lock(group->childrenLock);
            group->children.remove(child);
        }
        if (auto* parent = currentTask()) {
            if (parent->aux) {
                std::lock_guard<runtime::sync::SpinLock> lock(parent->aux->singleAwaitedLock);
                if (parent->aux->singleAwaited == child)
                    parent->aux->singleAwaited.reset();
            }
        }
        reportRuntimeFailure(pending(), submitError ? "coroutine creation failed" : "coroutine submission failed", createdAt);
        return {};
    }

    // Publish the scheduler handle and finish group/parent registration.
    // 组登记由组内 childrenLock 保护；单 await 的父登记由 TaskAux 的小锁保护。
    auto publish = [&] {
        std::shared_ptr<TaskCtx> previousChild;
        if (useFastBundle)
            child->fastTask = &fastBundle->task;
        else
            child->handle = std::move(submitted);
        if (group && !groupListed) {
            std::lock_guard<runtime::sync::SpinLock> lock(group->childrenLock);
            if (ownedRaw) {
                group->children.push_back(std::move(child));
                *ownedRaw = group->children.at(group->children.size() - 1).get();
            } else {
                group->children.push_back(child);
            }
        }
        if (parentTask) {
            if (!parentTask->aux) parentTask->aux = std::move(pendingAux);
            std::lock_guard<runtime::sync::SpinLock> lock(parentTask->aux->singleAwaitedLock);
            previousChild = std::move(parentTask->aux->singleAwaited);
            if (ownedRaw) {
                parentTask->aux->singleAwaited = std::move(child);
                *ownedRaw = parentTask->aux->singleAwaited.get();
            } else {
                parentTask->aux->singleAwaited = child;
            }
        }
    };
    if ((parentTask && !parentTask->aux) || groupListed) {
        std::shared_lock<GroupMutex> lock(g_groupMutex);
        publish();
    } else {
        publish();
    }

    // Submission may have taken long enough for the group or the parent task to
    // be cancelled after the group list was updated but before the handle was
    // published. Make the final decision after publication.
    if (group && group->stopped.load(std::memory_order_acquire)) preCancelled = true;
    if (singleAwait) {
        if (TaskCtx* parent = parentTask) {
            if (parent->pendingState.primary.exception != nullptr ||
                Scheduler::currentTaskCancelledNow())
                preCancelled = true;
        }
    }
    TaskCtx* publishedChild = child ? child.get()
                                    : (ownedRaw ? *ownedRaw : nullptr);
    if (preCancelled) {
        if (useFastBundle) {
            const std::shared_ptr<TaskCtx>& owner =
                child ? child
                      : (parentTask ? parentTask->aux->singleAwaited
                                    : group->children.at(group->children.size() - 1));
            g_sched->cancel(Scheduler::Handle(owner, &fastBundle->task));
        } else {
            g_sched->cancel(publishedChild->handle);
        }
    }
    if (detached) publishedChild->handle.reset();
    return child;
}

// 单标量 await 的专用快速 spawn：父 aux 已由调用方准备好，不需要组/分离/
// 通用提交分支。所有失败路径仍保持与原 spawnTaskInternal 相同的 done/上报语义。
static TaskCtx* spawnScalarAwait(CmTaskFn fn, const CmSrcLoc* createdAt,
                                 const void* inlineArg, uint64_t inlineArgBytes,
                                 TaskCtx* parent) {
    std::shared_ptr<TaskCtx> child;
    std::shared_ptr<FastTaskBundle> fastBundle;
    Scheduler::Handle fastTaskHandle;
#if CMINUS_USE_FAST_TASK_POOL
    fastBundle = std::allocate_shared<FastTaskBundle>(FastTaskAllocator<FastTaskBundle>());
#else
    fastBundle = std::make_shared<FastTaskBundle>();
#endif
    fastTaskHandle = Scheduler::Handle(fastBundle, &fastBundle->task);
    child = std::shared_ptr<TaskCtx>(fastBundle, &fastBundle->ctx);
    std::memcpy(fastBundle->ctx.inlineArg, inlineArg, static_cast<size_t>(inlineArgBytes));
    TaskCtx* raw = child.get();
    child->arg = fastBundle->ctx.inlineArg;
    child->fn = fn;
    child->createdAt = createdAt;

    std::exception_ptr submitError;
    bool submitted = false;
    try {
#ifdef CMINUS_RUNTIME_TESTING
        if (testFault("spawn_alloc")) throw std::bad_alloc();
#endif
        if (!testFault("spawn")) {
            fastTaskHandle->fastResume = &fastTaskResume;
            fastTaskHandle->fastCompleted = &fastTaskCompleted;
            fastTaskHandle->fastCtx = raw;
            submitted = g_sched->submitFast(std::move(fastTaskHandle), true);
        }
    } catch (...) {
        submitError = std::current_exception();
    }
    if (!submitted) {
        child->done.store(true, std::memory_order_release);
        reportRuntimeFailure(pending(),
                             submitError ? "coroutine creation failed"
                                         : "coroutine submission failed",
                             createdAt);
        return nullptr;
    }

    child->fastTask = &fastBundle->task;
    std::shared_ptr<TaskCtx> previousChild;
    {
        std::lock_guard<runtime::sync::SpinLock> lock(parent->aux->singleAwaitedLock);
        previousChild = std::move(parent->aux->singleAwaited);
        parent->aux->singleAwaited = std::move(child);
    }
    return parent->aux->singleAwaited.get();
}

// ---- Atomic 协调域与分片门锁 ----------------------------------------------

constexpr size_t kAtomicShards = 64;
struct alignas(64) AtomicShard {
    runtime::sync::SpinLock lock;
};

AtomicShard g_atomicShards[kAtomicShards];
AtomicDomain g_atomicDomain;
std::atomic<uint64_t> g_activeAtomicCount{0};

inline size_t atomicShardOf(uintptr_t target) {
    return static_cast<size_t>(((target >> 3) * 11400714819323198485ull) & (kAtomicShards - 1));
}

inline AtomicDomain::Owner currentAtomicOwner() {
    uintptr_t key = Scheduler::currentTaskKey();
    if (key) return static_cast<AtomicDomain::Owner>(key);
    return static_cast<AtomicDomain::Owner>(reinterpret_cast<uintptr_t>(&pending()));
}

uint64_t readScalarBits(const void* addr, uint32_t size) {
    uint64_t v = 0;
    switch (size) {
        case 1: v = *static_cast<const uint8_t*>(addr); break;
        case 2: std::memcpy(&v, addr, 2); break;
        case 4: std::memcpy(&v, addr, 4); break;
        case 8: std::memcpy(&v, addr, 8); break;
        default: break;
    }
    return v;
}

// Called on g0 while the scalar's shard is held, or after exclusive admission.
// var keeps the reference in a fixed third lane, independent of the type tag.
std::array<uint64_t, 2> readAtomicBits(const void* addr, uint32_t size) {
    std::array<uint64_t, 2> bits{};
    if (size == sizeof(CmVar)) {
        runtime::value::Value value = runtime::value::SlotAccess::load(static_cast<const runtime::value::Value*>(addr));
        bits[0] = value.meta; bits[1] = value.payload;
    } else {
        bits[0] = readScalarBits(addr, size);
    }
    return bits;
}

void rawReadSlot(const void* addr, void* outBuf, uint32_t size, int isRef) {
    if (isRef == 3) {
        auto value = runtime::value::SlotAccess::load(static_cast<const runtime::value::Value*>(addr));
        std::memcpy(outBuf,&value,sizeof(value));
    } else if (isRef == 2) {
        auto* src = static_cast<void* const*>(addr);
        auto* dst = static_cast<void**>(outBuf);
        dst[0] = g_heap ? g_heap->load(src[0]) : src[0];
        dst[1] = src[1];
    } else if (isRef == 1) {
        auto* src = static_cast<void* const*>(addr);
        *static_cast<void**>(outBuf) = g_heap ? g_heap->load(*src) : *src;
    } else {
        std::memcpy(outBuf, addr, size);
    }
}

void rawWriteSlot(void* addr, const void* inBuf, uint32_t size, int isRef) {
    if (isRef == 3) {
        runtime::value::Value value;
        std::memcpy(&value,inBuf,sizeof(value));
        if (g_heap) g_heap->storeValue(static_cast<runtime::value::Value*>(addr),value);
        else runtime::value::SlotAccess::publish(static_cast<runtime::value::Value*>(addr),value);
    } else if (isRef == 2) {
        auto* dst = static_cast<void**>(addr);
        auto* src = static_cast<void* const*>(inBuf);
        if (g_heap) g_heap->store(dst[0], src[0]);
        else dst[0] = src[0];
        dst[1] = src[1];
    } else if (isRef == 1) {
        auto* dst = static_cast<void**>(addr);
        void* val = *static_cast<void* const*>(inBuf);
        if (g_heap) g_heap->store(*dst, val);
        else *dst = val;
    } else {
        std::memcpy(addr, inBuf, size);
    }
}

// 在语言栈上等待 target 不再被其他任务的 atomic 持有，然后在分片锁保护下执行 op()。
// 返回 false 表示等待期间当前任务被取消(已写入取消哨兵)。
template <class OpFn>
bool runCoordinated(uintptr_t target, OpFn&& op) {
    // 分片锁保证这几件事不会同时发生：普通访问、新的 atomic 持有者
    // 执行的“排空”，以及活跃区数量从 0 开始变化的那一瞬间（包括 0→1 的切换）。
    AtomicDomain::Owner me = currentAtomicOwner();
    size_t shard = atomicShardOf(target);
    for (;;) {
        bool blocked = false;
        onSystem([&] {
            std::lock_guard<runtime::sync::SpinLock> guard(g_atomicShards[shard].lock);
            if (g_activeAtomicCount.load(std::memory_order_relaxed) > 0 &&
                g_atomicDomain.conflictsWithHeld(me, target)) {
                blocked = true;
                return;
            }
            op();
        });
        if (!blocked) return true;
        bool resumed = Scheduler::parkQuiet([me, target](std::function<void()> wake) {
            g_atomicDomain.watchTarget(me, target, std::move(wake));
        });
        if (!resumed) {
            onSystem([&] {
                g_atomicDomain.cancel(me);
                pending().primary.set(g_cancelSentinel);
            });
            return false;
        }
    }
}

// 快速普通访问的“试一次”版本：在目标分片锁内重新检查活跃 atomic 区，只有确认
// 不冲突才执行 op；冲突时立即返回 false，由调用方走带根和可挂起的慢路径。
// 它修复了“先读全局 active 计数、再完成写入”的 0→1 窗口：分片锁保证 atomic
// 入口排空时一定能等到这次短操作结束。
template <class OpFn>
bool tryCoordinated(uintptr_t target, OpFn&& op) {
    AtomicDomain::Owner me = currentAtomicOwner();
    const size_t shard = atomicShardOf(target);
    bool ran = false;
    onSystem([&] {
        std::lock_guard<runtime::sync::SpinLock> guard(g_atomicShards[shard].lock);
        if (g_activeAtomicCount.load(std::memory_order_relaxed) > 0 &&
            g_atomicDomain.conflictsWithHeld(me, target))
            return;
        op();
        ran = true;
    });
    return ran;
}

struct ArrayObject {
    void* data;
    int64_t length;
    int64_t capacity;
    uintptr_t identity; // 堆分配时清零。低 2 位为视图/定长标志，其余位为共享的 atomic 资源号。
};
static_assert(sizeof(ArrayObject) == 32, "array header layout");
constexpr uintptr_t kArrayView = 1;
constexpr uintptr_t kArrayFixed = 2;
constexpr uintptr_t kArrayFlags = kArrayView | kArrayFixed;

// 数组与所有子视图共用稳定的协调身份，扩容也不改变已持有的锁。
// 使用非地址编号，避免为了锁而保留原数组头及其扩容后的新缓冲。
uintptr_t arrayTarget(void* array) {
    if (!array) return 0;
    auto* a = static_cast<ArrayObject*>(array);
    uintptr_t id = __atomic_load_n(&a->identity, __ATOMIC_ACQUIRE);
    const uintptr_t flags = id & kArrayFlags;
    if ((id & ~kArrayFlags) == 0) {
        // 最高位区分用户空间的标量槽地址，步长 8 与 atomicShardOf 对齐。
        static std::atomic<uintptr_t> next{uintptr_t{1} << 63};
        uintptr_t fresh = next.fetch_add(8, std::memory_order_relaxed) | flags;
        if (__atomic_compare_exchange_n(&a->identity, &id, fresh, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED))
            id = fresh;
    }
    return id & ~kArrayFlags;
}

void copyElements(char* dst, const char* src, uint64_t elemSize, uint64_t count, const CmTypeDesc* elem) {
    if (count == 0 || elemSize == 0) return;
    if (!elem || elem->nbits == 0) {
        std::memcpy(dst, src, static_cast<size_t>(elemSize * count));
        return;
    }
    uint64_t words = elemSize / sizeof(void*);
    for (uint64_t i = 0; i < count; ++i) {
        for (uint64_t w = 0; w < words; ++w) {
            if ((elem->reserved & 1) && w < elem->nbits && bitSet(elem->bits+(elem->nbits+7)/8,static_cast<uint32_t>(w))) {
                auto value = g_heap->loadValue(reinterpret_cast<const runtime::value::Value*>(src+i*elemSize+w*8));
                g_heap->storeValue(reinterpret_cast<runtime::value::Value*>(dst+i*elemSize+w*8),value);
                ++w; continue;
            }
            auto* to = reinterpret_cast<void**>(dst + i * elemSize + w * sizeof(void*));
            auto* from = reinterpret_cast<void* const*>(src + i * elemSize + w * sizeof(void*));
            if (w < elem->nbits && bitSet(elem->bits, static_cast<uint32_t>(w)))
                g_heap->store(*to, g_heap->load(*from));
            else
                *reinterpret_cast<uint64_t*>(to) = *reinterpret_cast<const uint64_t*>(from);
        }
    }
}

// ---------------------------------------------------------------------------
// 根槽位池：替代每次数组操作新建的 Heap::Root / RootedSlots。
// GC：垃圾回收，自动查找并释放不再使用的对象。
// 每个槽位是 GC 可见的原生内存，占用与释放只用原子位图，不分配、不取堆锁；
// 写入走 Heap::store，因此标记期间的写屏障与 Heap::Root 的语义一致。
// 槽位位于永不释放的块中，与线程无关：操作即使挂起并迁移到其他工作线程，
// 持有的根依然有效。
// ---------------------------------------------------------------------------
struct RootChunk {
    static constexpr unsigned kCount = 64;
    std::atomic<uint64_t> used{0};
    std::atomic<RootChunk*> next{nullptr};
    void* slot[kCount] = {};
};
RootChunk g_rootFirst;
std::mutex g_rootGrowMu;
runtime::StackScanner g_rootScanner;

// 由 GC 在扫描栈根时调用，持有堆锁。
void scanRootPool(void*, void (*visit)(void*, void*), void* visitCtx) {
    for (RootChunk* c = &g_rootFirst; c; c = c->next.load(std::memory_order_acquire)) {
        for (unsigned i = 0; i < RootChunk::kCount; ++i) {
            void* p = __atomic_load_n(&c->slot[i], __ATOMIC_ACQUIRE);
            if (p) visit(visitCtx, p);
        }
    }
}

void attachRootPool(Heap& heap) {
    g_rootScanner.fn = &scanRootPool;
    g_rootScanner.ctx = nullptr;
    heap.addStackScanner(&g_rootScanner);
}

void detachRootPool(Heap& heap) {
    heap.removeStackScanner(&g_rootScanner);
}

struct RootRef {
    RootChunk* chunk;
    unsigned index;
};

// 无锁占用一个空闲槽位；池满时追加新块（仅此时取一次互斥锁）。
RootRef acquireRootSlot() {
    RootChunk* c = &g_rootFirst;
    for (;;) {
        uint64_t used = c->used.load(std::memory_order_relaxed);
        while (used != ~uint64_t(0)) {
            unsigned bit = static_cast<unsigned>(__builtin_ctzll(~used));
            if (c->used.compare_exchange_weak(used, used | (uint64_t(1) << bit),
                                              std::memory_order_acq_rel, std::memory_order_relaxed))
                return RootRef{c, bit};
        }
        RootChunk* next = c->next.load(std::memory_order_acquire);
        if (!next) {
            std::lock_guard<std::mutex> lock(g_rootGrowMu);
            next = c->next.load(std::memory_order_acquire);
            if (!next) {
                next = new RootChunk();
                c->next.store(next, std::memory_order_release);
            }
        }
        c = next;
    }
}

// 必须在系统栈上调用：先清空槽位（经写屏障着色被删除的引用），再归还位图。
void releaseRootSlot(RootRef ref) {
    if (__atomic_load_n(&ref.chunk->slot[ref.index], __ATOMIC_RELAXED) != nullptr)
        g_heap->store(ref.chunk->slot[ref.index], nullptr);
    ref.chunk->used.fetch_and(~(uint64_t(1) << ref.index), std::memory_order_release);
}

// 一次 C ABI 操作持有的根，最多 kMax 个。add/set/release 必须在系统栈上调用；
// 调用者须在每条返回路径上调用 release()。
class RootSet {
public:
    static constexpr unsigned kMax = 4;

    void add(void* value) {
        if (count_ >= kMax) fatal("root set overflow");
        RootRef ref = acquireRootSlot();
        refs_[count_++] = ref;
        if (value != nullptr) g_heap->store(ref.chunk->slot[ref.index], value);
    }
    void* get(unsigned i) const {
        return __atomic_load_n(&refs_[i].chunk->slot[refs_[i].index], __ATOMIC_ACQUIRE);
    }
    void*& slot(unsigned i) {
        return refs_[i].chunk->slot[refs_[i].index];
    }
    void set(unsigned i, void* value) {
        g_heap->store(refs_[i].chunk->slot[refs_[i].index], value);
    }
    void release() {
        while (count_ > 0) releaseRootSlot(refs_[--count_]);
    }

private:
    RootRef refs_[kMax] = {};
    unsigned count_ = 0;
};

void* buildArray(void* left, void* right, uint64_t elemSize, const CmTypeDesc* elem, const CmTypeDesc* arr) {
    if (!g_heap) fatal("allocation outside a running program");
    RootSet rs;   // 0: 左 1: 右 2: 新对象头 3: 新数据
    uint64_t na = 0;
    uint64_t nb = 0;
    onSystem([&] {
        rs.add(left);
        rs.add(right);
        auto* la = static_cast<ArrayObject*>(left);
        auto* lb = static_cast<ArrayObject*>(right);
        na = la ? static_cast<uint64_t>(la->length) : 0;
        nb = lb ? static_cast<uint64_t>(lb->length) : 0;
        if (na > UINT64_MAX - nb) cm_panic(CM_ERR_OVERFLOW, nullptr);
        uint64_t count = na + nb;
        if (elemSize != 0 && count > UINT64_MAX / elemSize) cm_panic(CM_ERR_OVERFLOW, nullptr);
        void* hdr = heapAllocateObject(sizeof(ArrayObject), arr);
        rs.add(hdr);
        uint64_t total = elemSize * count;
        void* data = heapAllocateArray(static_cast<size_t>(total), elemSize, count, elem);
        auto* out = static_cast<ArrayObject*>(hdr);
        g_heap->store(out->data, data);
        out->length = static_cast<int64_t>(count);
        out->capacity = static_cast<int64_t>(count);
        rs.add(data);
    });
    // 先尝试在分片锁内完成常见路径；任一源发生 atomic 冲突就回退到带根、
    // 可挂起的协调路径。输出缓冲始终由 rs 根住。
    bool copied = true;
    if (left && na > 0) {
        copied = tryCoordinated(arrayTarget(left), [&] {
            auto* la = static_cast<ArrayObject*>(rs.get(0));
            copyElements(static_cast<char*>(rs.get(3)), static_cast<char*>(la->data), elemSize, na, elem);
        });
    }
    if (copied && right && nb > 0) {
        copied = tryCoordinated(arrayTarget(right), [&] {
            auto* lb = static_cast<ArrayObject*>(rs.get(1));
            copyElements(static_cast<char*>(rs.get(3)) + na * elemSize,
                         static_cast<char*>(lb->data), elemSize, nb, elem);
        });
    }
    if (copied) {
        void* result = rs.get(2);
        onSystem([&] { rs.release(); });
        return result;
    }
    if (left && na > 0) {
        if (!runCoordinated(arrayTarget(left), [&] {
                auto* la = static_cast<ArrayObject*>(rs.get(0));
                copyElements(static_cast<char*>(rs.get(3)), static_cast<char*>(la->data), elemSize, na, elem);
            })) {
            onSystem([&] { rs.release(); });
            return nullptr;
        }
    }
    if (right && nb > 0) {
        if (!runCoordinated(arrayTarget(right), [&] {
                auto* lb = static_cast<ArrayObject*>(rs.get(1));
                copyElements(static_cast<char*>(rs.get(3)) + na * elemSize,
                             static_cast<char*>(lb->data), elemSize, nb, elem);
            })) {
            onSystem([&] { rs.release(); });
            return nullptr;
        }
    }
    void* result = rs.get(2);
    onSystem([&] { rs.release(); });
    return result;
}

// ---------------------------------------------------------------------------
// 数组：追加、扩容、切片
// ---------------------------------------------------------------------------

constexpr uint64_t kDefaultArrayCapacity = 32;

// 容量从当前值开始翻倍直到能放下 need 个元素；容量为 0 的数组从 32 开始。
// 返回 0 表示超过可表示范围。
uint64_t grownCapacity(uint64_t cap, uint64_t need, uint64_t elemSize) {
    if (cap == 0) cap = kDefaultArrayCapacity;
    while (cap < need) {
        if (cap > UINT64_MAX / 2) return 0;
        cap *= 2;
    }
    if (elemSize != 0 && cap > UINT64_MAX / elemSize) return 0;
    return cap;
}

// 发布新存储：先换 data 再换 capacity，读者先看容量后取数据，因此不会拿到新容量配旧存储。
void installData(ArrayObject* a, void* fresh, uint64_t freshCap, uint64_t elemSize, const CmTypeDesc* elem) {
    copyElements(static_cast<char*>(fresh), static_cast<char*>(a->data), elemSize,
                 static_cast<uint64_t>(a->length), elem);
    g_heap->store(a->data, fresh);
    std::atomic_thread_fence(std::memory_order_release);
    a->capacity = static_cast<int64_t>(freshCap);
}

// 把 [lo, hi) 截到 [0, length]：负数按 0，终点小于起点得到空区间。
void clampSlice(int64_t length, int64_t& lo, int64_t& hi) {
    if (lo < 0) lo = 0;
    if (hi < 0) hi = 0;
    if (lo > length) lo = length;
    if (hi > length) hi = length;
    if (hi < lo) hi = lo;
}

// 快路径：容量足够时直接追加，不分配、不取堆锁。
// 返回 false 表示没有任何修改，调用方应走慢路径。
bool appendIfRoom(void* arr, const unsigned char* value, uint32_t elemSize, int isRef) {
    auto* a = static_cast<ArrayObject*>(arr);
    if (a->length >= a->capacity) return false;
    char* dst = static_cast<char*>(a->data) + static_cast<uint64_t>(a->length) * elemSize;
    rawWriteSlot(dst, value, elemSize, isRef);
    a->length += 1;
    return true;
}

void arrayAppend(void* arr, const void* inBuf, uint32_t elemSize, int isRef, const CmTypeDesc* elem,
                 const CmSrcLoc* loc) {
    if (!g_heap) fatal("allocation outside a running program");
    const uintptr_t flags = __atomic_load_n(&static_cast<ArrayObject*>(arr)->identity, __ATOMIC_RELAXED);
    if (flags & kArrayView) {
        onSystem([&] { raiseRuntimeError("cannot append to an array slice", loc); });
        return;
    }
    if (flags & kArrayFixed) {
        onSystem([&] { raiseRuntimeError("cannot append to a fixed-length array", loc); });
        return;
    }
    alignas(8) unsigned char value[16] = {0};
    std::memcpy(value, inBuf, elemSize > sizeof(value) ? sizeof(value) : elemSize);
    // 快路径：在目标分片锁内重新检查 atomic 冲突，并同时完成容量检查与写入；
    // 只读全局 active 计数的旧路径会在 0→1 切换时绕过分片锁协议。
    bool done = false;
    tryCoordinated(arrayTarget(arr), [&] {
        done = appendIfRoom(arr, value, elemSize, isRef);
    });
    if (done) return;
    // 慢路径：需要扩容，或存在原子域活动。根：0 数组 1 待写入的引用 2 新数据。
    RootSet rs;
    onSystem([&] {
        rs.add(arr);
        void* ref = nullptr;
        if (isRef == 3) { runtime::value::Value v; std::memcpy(&v,value,16); ref = v.reference(); }
        else if (isRef != 0) std::memcpy(&ref,value,sizeof(void*));
        rs.add(ref);
        rs.add(nullptr);
    });
    uint64_t freshCap = 0;
    for (;;) {
        bool done = false, full = false;
        bool ok = runCoordinated(arrayTarget(arr), [&] {
            auto* a = static_cast<ArrayObject*>(rs.get(0));
            if (a->length >= a->capacity) {
                if (rs.get(2) && freshCap > static_cast<uint64_t>(a->capacity)) {
                    installData(a, rs.get(2), freshCap, elemSize, elem);
                    rs.set(2, nullptr);
                } else {
                    full = true;
                    return;
                }
            }
            if (isRef != 0) {
                void* ref = rs.get(1);
                if (isRef == 3) {
                    runtime::value::Value v; std::memcpy(&v,value,16);
                    if (v.hasReference()) std::memcpy(value+8,&ref,sizeof(void*));
                } else std::memcpy(value,&ref,sizeof(void*));
            }
            char* dst = static_cast<char*>(a->data) + static_cast<uint64_t>(a->length) * elemSize;
            rawWriteSlot(dst, value, elemSize, isRef);
            a->length += 1;
            done = true;
        });
        if (!ok || done) break;
        if (!full) continue;
        bool overflow = false;
        onSystem([&] {
            auto* a = static_cast<ArrayObject*>(rs.get(0));
            freshCap = grownCapacity(static_cast<uint64_t>(a->capacity), static_cast<uint64_t>(a->length) + 1, elemSize);
            if (freshCap == 0) { overflow = true; return; }
            rs.set(2, heapAllocateArray(static_cast<size_t>(freshCap * elemSize), elemSize, freshCap, elem));
        });
        if (overflow) {
            onSystem([&] { raiseRuntimeError("array capacity overflow", loc); });
            break;
        }
    }
    onSystem([&] { rs.release(); });
}

void* arraySlice(void* arr, int64_t lo, int64_t hi, uint64_t elemSize, const CmTypeDesc*,
                 const CmTypeDesc* arrDesc) {
    if (!g_heap) fatal("allocation outside a running program");
    RootSet roots;
    onSystem([&] {
        roots.add(arr);
        roots.add(heapAllocateObject(sizeof(ArrayObject), arrDesc));
    });
    const uintptr_t target = arrayTarget(arr);
    bool ok = runCoordinated(target, [&] {
        auto* src = static_cast<ArrayObject*>(roots.get(0));
        auto* view = static_cast<ArrayObject*>(roots.get(1));
        clampSlice(src->length, lo, hi);
        view->length = view->capacity = hi - lo;
        view->identity = target | kArrayView;
        // 非空视图的内部指针由 Heap::headerOf 定位到原分配，沿用其元素扫描器。
        // 空视图不保存尾后指针，也不延长底层缓冲的生命期。
        if (hi > lo) {
            auto* base = static_cast<char*>(g_heap->load(src->data));
            g_heap->store(view->data, base + static_cast<uint64_t>(lo) * elemSize);
        }
    });
    void* result = ok ? roots.get(1) : nullptr;
    onSystem([&] { roots.release(); });
    return result;
}

void arraySliceAssign(void* dst, int64_t lo, int64_t hi, void* srcArr, uint64_t elemSize, const CmTypeDesc* elem) {
    if (!g_heap) fatal("allocation outside a running program");
    RootSet rs;   // 0: 目标 1: 源 2: 临时副本
    uint64_t count = 0;
    bool mismatch = false;
    onSystem([&] {
        rs.add(dst);
        rs.add(srcArr);
        rs.add(nullptr);
        auto* d = static_cast<ArrayObject*>(dst);
        auto* s = static_cast<ArrayObject*>(srcArr);
        clampSlice(d->length, lo, hi);
        count = static_cast<uint64_t>(hi - lo);
        if (static_cast<uint64_t>(s->length) != count) { mismatch = true; return; }
        rs.set(2, heapAllocateArray(static_cast<size_t>(elemSize * count), elemSize, count, elem));
    });
    if (mismatch) {
        onSystem([&] { raiseRuntimeError("slice assignment length mismatch", nullptr); rs.release(); });
        return;
    }
    if (count > 0) {
        // 先把右侧复制到临时存储，两边区间重叠时也不会边写边覆盖待读数据。
        if (!runCoordinated(arrayTarget(srcArr), [&] {
                auto* s = static_cast<ArrayObject*>(rs.get(1));
                copyElements(static_cast<char*>(rs.get(2)), static_cast<char*>(s->data), elemSize, count, elem);
            })) {
            onSystem([&] { rs.release(); });
            return;
        }
        if (!runCoordinated(arrayTarget(dst), [&] {
                auto* d = static_cast<ArrayObject*>(rs.get(0));
                copyElements(static_cast<char*>(d->data) + static_cast<uint64_t>(lo) * elemSize,
                             static_cast<char*>(rs.get(2)), elemSize, count, elem);
            })) {
            onSystem([&] { rs.release(); });
            return;
        }
    }
    onSystem([&] { rs.release(); });
}

void fillRuntimeStats(CmRuntimeStats& out) {
    out = CmRuntimeStats{};
    if (g_heap) {
        Heap::MemStats heap = g_heap->memStats();
        out.liveObjects = heap.liveObjects;
        out.liveBytes = heap.liveBytes;
        out.targetBytes = heap.targetBytes;
        out.allocatedBytes = heap.allocatedBytes;
        out.markedObjects = heap.markedObjects;
        out.markedBytes = heap.markedBytes;
        out.sweepBacklog = heap.sweepBacklog;
        out.spanCount = heap.spanCount;
        out.spanBytes = heap.spanBytes;
        out.slotBytes = heap.slotBytes;
        out.freeSlotBytes = heap.freeSlotBytes;
        out.emptySpanBytes = heap.emptySpanBytes;
        out.cacheFreeSlots = heap.cacheFreeSlots;
        out.cacheFreeBytes = heap.cacheFreeBytes;
        out.pageMapBytes = heap.pageMapBytes;
        out.roots = heap.roots;
        out.barrierWrites = heap.barrierWrites;
        out.assistSteps = heap.assistSteps;
        out.epoch = heap.epoch;
        out.phase = static_cast<uint64_t>(heap.phase);
        out.growthPercent = heap.growthPercent;
        out.gcCycles = heap.gcCycles;
        out.markStartStws = heap.markStartStws;
        out.markStartStwFallbacks = heap.markStartStwFallbacks;
        out.markFinishStws = heap.markFinishStws;
        out.markFinishStwFallbacks = heap.markFinishStwFallbacks;
        out.markNanos = heap.markNanos;
        out.sweepNanos = heap.sweepNanos;
        out.minorCycles = heap.minorCycles;
        out.majorCycles = heap.majorCycles;
        out.rememberedRecorded = heap.rememberedRecorded;
        out.rememberedDrained = heap.rememberedDrained;
        out.rememberedOverflowEvents = heap.rememberedOverflowEvents;
        out.rememberedForcedMajors = heap.rememberedForcedMajors;
        out.rememberedCurrent = heap.rememberedCurrent;
        out.majorFirstCycles = heap.majorFirstCycles;
        out.majorExplicitCycles = heap.majorExplicitCycles;
        out.majorMinorLimitCycles = heap.majorMinorLimitCycles;
        out.majorMemoryLimitCycles = heap.majorMemoryLimitCycles;
        out.majorRememberedOverflowCycles = heap.majorRememberedOverflowCycles;
        out.lastMinorPromotedObjects = heap.lastMinorPromotedObjects;
        out.lastMinorCollectedObjects = heap.lastMinorCollectedObjects;
        out.youngPromotedTotal = heap.youngPromotedTotal;
        out.youngCollectedTotal = heap.youngCollectedTotal;
        out.gcCpuNanos = heap.gcCpuNanos;
        out.gcWorkerCpuNanos = heap.gcWorkerCpuNanos;
        out.gcAssistCpuNanos = heap.gcAssistCpuNanos;
        out.gcParallelCpuNanos = heap.gcParallelCpuNanos;
        out.gcMonitorCpuNanos = heap.gcMonitorCpuNanos;
        out.gcOtherCpuNanos = heap.gcOtherCpuNanos;
        out.processCpuNanos = heap.processCpuNanos;
        out.markStartStwWaitNanos = heap.markStartStwWaitNanos;
        out.markStartStwPauseNanos = heap.markStartStwPauseNanos;
        out.markStartStwMaxPauseNanos = heap.markStartStwMaxPauseNanos;
        out.markFinishStwWaitNanos = heap.markFinishStwWaitNanos;
        out.markFinishStwPauseNanos = heap.markFinishStwPauseNanos;
        out.markFinishStwMaxPauseNanos = heap.markFinishStwMaxPauseNanos;
    }
    if (g_sched) {
        Scheduler::MemoryPools pools = g_sched->memoryPools();
        out.stackSpans = pools.stackSpans;
        out.stackReservedBytes = pools.stackReservedBytes;
        out.stackLiveBytes = pools.stackLiveBytes;
        out.stackFreeBytes = pools.stackFreeBytes;
        out.poolChunks = pools.poolChunks;
        out.poolReservedBytes = pools.poolReservedBytes;
        out.poolFreeBytes = pools.poolFreeBytes;
        out.tasksLive = pools.tasksLive;
    }
}

// 诊断：SIGUSR1 置位打印堆快照；SIGUSR2 请求一次 cm_gc_collect。
std::atomic<bool> g_memTraceWanted{false};
std::atomic<bool> g_gcCollectWanted{false};

void dumpRuntimeMemTrace(const char* tag) {
    CmRuntimeStats s{};
    fillRuntimeStats(s);
    auto mb = [](uint64_t b) { return double(b) / (1024.0 * 1024.0); };
    std::fprintf(stderr,
        "MEMTRACE %s liveObjs=%llu live=%.1fMB target=%.1fMB span=%.1fMB freeSlot=%.1fMB emptySpan=%.1fMB "
        "cacheFree=%.1fMB stackRes=%.1fMB stackLive=%.1fMB stackFree=%.1fMB poolRes=%.1fMB tasks=%llu epoch=%llu phase=%llu\n",
        tag ? tag : "?",
        static_cast<unsigned long long>(s.liveObjects),
        mb(s.liveBytes), mb(s.targetBytes), mb(s.spanBytes), mb(s.freeSlotBytes), mb(s.emptySpanBytes),
        mb(s.cacheFreeBytes), mb(s.stackReservedBytes), mb(s.stackLiveBytes), mb(s.stackFreeBytes),
        mb(s.poolReservedBytes),
        static_cast<unsigned long long>(s.tasksLive),
        static_cast<unsigned long long>(s.epoch),
        static_cast<unsigned long long>(s.phase));
}

void maybeDumpMemTrace(const char* tag) {
    // 普通分配路径没有诊断请求。先做一次普通装载，避免每次分配都执行
    // 一个全序的原子交换；请求由信号或其它线程写入，下一次分配再处理。
    if (!g_memTraceWanted.load(std::memory_order_acquire)) return;
    if (!g_memTraceWanted.exchange(false, std::memory_order_acq_rel)) return;
    dumpRuntimeMemTrace(tag);
}

void rememberLanguageFp() {
    runtime::StackThread& thread = runtime::stackThread();
    thread.gcWalkFp = 0;
    if (!thread.onLanguage || !thread.stack) return;
    const uintptr_t fp = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
    if (fp >= thread.stack->lo && fp + 16 <= thread.stack->hi)
        thread.gcWalkFp = fp;
}

void maybeRunRequestedCollect() {
    if (!g_gcCollectWanted.load(std::memory_order_acquire)) return;
    if (!g_gcCollectWanted.exchange(false, std::memory_order_acq_rel)) return;
    if (!g_heap) return;
    rememberLanguageFp();
    onSystem([&] {
        if (g_sched) g_sched->collect();
        else g_heap->collect();
    });
    dumpRuntimeMemTrace("after-collect");
}

#if !defined(_WIN32)
void onMemTraceSignal(int) {
    g_memTraceWanted.store(true, std::memory_order_release);
}
void onGcCollectSignal(int) {
    g_gcCollectWanted.store(true, std::memory_order_release);
}
#endif

} // 结束匿名命名空间

extern "C" {

// ---------------------------------------------------------------------------
// 生命周期
// ---------------------------------------------------------------------------

int cm_rt_run(int (*entry)(void)) {
    return cm_rt_run_with_async_sites(entry, nullptr);
}

int cm_rt_run_with_async_sites(int (*entry)(void), const CmAsyncPreemptSite* sites) {
    return cm_rt_run_with_policy(entry, sites, 0);
}

int cm_rt_run_with_policy(int (*entry)(void), const CmAsyncPreemptSite* sites, uint64_t asyncRequired) {
    int result = 0;
    try {
        size_t procs = defaultProcessorCount();
        const char* env = std::getenv("CMINUS_WORKERS");
        if (env && *env) {
            char* end = nullptr;
            const long value = std::strtol(env, &end, 10);
            if (end && *end == '\0' && value >= 1 && value <= 256) {
                procs = static_cast<size_t>(value);
            } else {
                std::fprintf(stderr,
                             "warning: CMINUS_WORKERS=%s 无效（要求 1..256 的整数），使用默认并发度 %zu\n",
                             env, procs);
            }
        }
        bool mainExclusive = false;
        if (const char* flag = std::getenv("CMINUS_MAIN_EXCLUSIVE")) {
            if (flag[0] == '\0' || (flag[0] == '0' && flag[1] == '\0')) mainExclusive = false;
            else if (flag[0] == '1' && flag[1] == '\0') mainExclusive = true;
            else {
                std::fprintf(stderr,
                             "warning: CMINUS_MAIN_EXCLUSIVE=%s 无效（要求 0 或 1），main 不独占线程\n",
                             flag);
            }
        }
        runtime::platform::setStdioBinary();
        if (const char* lineBuffered = std::getenv("CMINUS_STDIO_LINE_BUFFERED")) {
            if (lineBuffered[0] == '1' && lineBuffered[1] == '\0')
                std::setvbuf(stdout, nullptr, _IOLBF, 0);
        }
        Heap heap;
        {
            std::lock_guard<std::mutex> runtimeGc(g_runtimeGcMutex);
            g_heap = &heap;
        }
        attachRootPool(heap);
        bool cooperativePreemption = true;
#ifdef CMINUS_RUNTIME_TESTING
        cooperativePreemption = std::getenv("CMINUS_TEST_ASYNC_ONLY") == nullptr;
        g_asyncPreempted.store(false, std::memory_order_relaxed);
#endif
#if CM_ASYNC_PREEMPT
        // 生成代码若带异步安全区间，就不能在 SIGURG 被宿主占用时静默运行：
        // 入口/分配/循环探针已经移除，缺少信号抢占会让纯计算循环无法交帧或让出。
        if (runtime::cm_async_func_count && !runtime::installAsyncPreemptSignal()) {
            std::fprintf(stderr,
                         "错误: 该程序依赖异步抢占，但宿主已占用 SIGURG 信号；"
                         "请释放该信号或改用不支持异步抢占的目标构建。\n");
            return 1;
        }
#endif
        // 非独占 main 把第一台 M 放在进程线程上，短程序不必先付一次工人线程创建。
        // TSan 构建由调度器改在工人线程上跑第一台 M，避免在进程主线程上切换语言栈。
        Scheduler scheduler(procs ? procs : 1, cooperativePreemption, mainExclusive);
        // sites / asyncRequired 仅保留旧 ABI；当前异步抢占使用 cm$async$funcs
        // 区间表和运行时 SIGURG 落地区。
        (void)sites;
        (void)asyncRequired;
        {
            std::lock_guard<std::mutex> runtimeGc(g_runtimeGcMutex);
            g_sched = &scheduler;
            scheduler.setCancelSentinel(g_cancelSentinel);
            scheduler.attach(heap);
        }
        startRuntimeWatchdog(&scheduler);
#if !defined(_WIN32)
        // 临时诊断钩子：USR1=MEMTRACE，USR2=强制 GC
        std::signal(SIGUSR1, onMemTraceSignal);
        std::signal(SIGUSR2, onGcCollectSignal);
#endif
        g_cancellers.clear();
        g_activeAtomicCount.store(0, std::memory_order_relaxed);

        auto mainCtx = std::make_shared<TaskCtx>();
        mainCtx->implicitGroup = makeGroupCtx();
        mainCtx->implicitGroup->owner = mainCtx.get();

        auto submitMain = [&](auto resume) {
            return mainExclusive ? scheduler.submitExclusive(std::move(resume))
                                 : scheduler.submit(std::move(resume));
        };
        auto task = submitMain([&]() -> Scheduler::Action {
            Scheduler::setCurrentTaskContext(mainCtx.get());
            Scheduler::setCurrentPendingSlot(&mainCtx->pendingState.primary.exception);
            if (!Scheduler::languageReturned()) {
                mainCtx->atEntry = true;
                return Scheduler::callGenerated([entry, &result] {
#if defined(__aarch64__) && !defined(_WIN32)
                    // AArch64 POSIX 的生成入口桥同时安装上下文/固定生成任务；
                    // Windows 由执行器固定，x86-64 的上下文寄存器原本就在
                    // 语言入口处建立，直接调用保持原有 ABI/栈形状。
                    result = callGeneratedMain(entry, languageContextForCurrentTask());
#else
                    result = entry();
#endif
                }, languageEntryBudget());
            }
            if (testFault("main")) return Scheduler::Action{Scheduler::Action::Failed};
            // main 返回即结束程序：不等待未 await 的 go 任务，也不执行它们的 defer(见 program-exit.md)。
            // 退出码是 main 的返回值；未处理异常时为 1。
            bool uncaught = false;
            onSystem([&] {
                releaseSingleAwaited(mainCtx.get());
                uncaught = reportUncaught();
#ifdef CMINUS_RUNTIME_TESTING
                (void)cooperativePreemption;
                (void)g_asyncPreempted;
#endif
                mainCtx->unhandled.clearAll();
                std::fflush(stdout);
                std::fflush(stderr);
                std::_Exit(uncaught ? 1 : result);
            });
            Scheduler::setCurrentTaskContext(nullptr);
            Scheduler::setCurrentPendingSlot(nullptr);
            return Scheduler::Action{Scheduler::Action::Done};
        });
        if (mainExclusive) scheduler.runExclusive(task);
        else scheduler.runCaller(task);
        auto outcome = scheduler.join(task);
        if (outcome.status == Scheduler::ResumeStatus::Failed ||
            outcome.status == Scheduler::ResumeStatus::InvalidContext)
        {
            if (g_clsRuntimeError) {
                reportRuntimeFailure(mainCtx->pendingState, "main coroutine operation failed");
                reportPendingBundle(mainCtx->pendingState);
            } else {
                std::fprintf(stderr, "uncaught RuntimeError: main coroutine creation failed\n");
            }
            std::_Exit(1);
        }
        mainCtx.reset();
        {
            std::lock_guard<std::mutex> runtimeGc(g_runtimeGcMutex);
            scheduler.stop();
            g_sched = nullptr;
            detachRootPool(heap);
            g_heap = nullptr;
        }
        stopRuntimeWatchdog();
        g_clsRuntimeError = nullptr;
        g_clsCancelledError = nullptr;
        g_clsTimeoutError = nullptr;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "uncaught RuntimeError: runtime startup failed: %s\n", e.what());
        std::fflush(stderr);
        std::_Exit(1);
    } catch (...) {
        std::fprintf(stderr, "uncaught RuntimeError: runtime startup failed\n");
        std::fflush(stderr);
        std::_Exit(1);
    }
    std::fflush(stdout);
    return result;
}

void cm_rt_set_exceptions(const CmClassInfo* runtimeErr,
                          const CmClassInfo* cancelledErr,
                          const CmClassInfo* timeoutErr) {
    g_clsRuntimeError = runtimeErr;
    g_clsCancelledError = cancelledErr;
    g_clsTimeoutError = timeoutErr;
}

void cm_exit(int status) {
    std::fflush(stdout);
    std::fflush(stderr);
    std::_Exit(status);
}

// ---------------------------------------------------------------------------
// 栈
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// 语言栈入口跳板
//
// 生成代码在函数入口调用 cm_function_enter(frameBytes)。栈搬迁需要两个只有
// 汇编才知道的量：调用处的语言栈 sp（返回地址就在那里）和生成帧的帧指针。
// 因此真正的入口是下面这个裸函数。
//
// x86-64 的常见路径在跳板自身里完成：直接从 R15 上下文读取栈块、pollEpoch
// 指针和入口预算，三项都满足就直接返回，不保存寄存器，也不调用 C++。慢路径
// 才压被调用者保存寄存器并调用实现（见 CM_ENTER_SAVE）。AArch64 仍调用
// cm_enter_probe；x86-64 的 C++ 探针保留给其他调用者与栈检查路径。
// 搬迁发生在实现内部：它的 C++ 帧分配在 sp 之下，随旧栈整块丢弃，
// cm_stack_relocated_return 只恢复 rsp/rbp。生成代码跨调用依赖 rbx/r12-r15
// 被子调用者保存（ABI），若不在跳板里保存，搬迁后它们就是运行时的残留值，
// 调用者的循环变量、常量、栈槽地址全部错乱 —— 轻则算错，重则无限递归直到
// 「stack overflow」。保存区紧贴返回地址下方并随 [sp, hi) 一起复制，搬迁路径
// 用 add $N,%rsp; ret 把它跳过。
// ---------------------------------------------------------------------------

// C++ 内联汇编里必须写目标平台的真实符号名。
#if defined(__APPLE__)
#define CM_ASM_SYM(name) "_" name
#else
#define CM_ASM_SYM(name) name
#endif

extern "C" void* cm_function_enter_impl(uint64_t frameBytes, uintptr_t sp, uintptr_t fp,
                                        uintptr_t entry);
extern "C" void cm_stack_check_impl(uint64_t frameBytes, uintptr_t sp, uintptr_t fp,
                                    uintptr_t entry);
// 返回 nullptr：这次入口什么都不用做。返回 (void*)1：栈可能不够，或该交帧/让出/响应取消，
// 调用方必须保存被调用者寄存器再进 cm_function_enter_impl。探针本身不扩栈、不挂起。
extern "C" void* cm_enter_probe(uint64_t frameBytes, uintptr_t sp, void* context, uintptr_t entry);
extern "C" void* cm_stack_probe(uint64_t frameBytes, uintptr_t sp, void* context, uintptr_t entry);
extern "C" void* cm_function_enter(uint64_t frameBytes);

#if defined(__x86_64__)
#if CM_ASYNC_PREEMPT
static_assert(runtime::kStackGuard + runtime::kGrowReserve == 0x23a0,
              "entry stack reserve changed; update cm_function_enter fast path");
#else
static_assert(runtime::kStackGuard + runtime::kGrowReserve == 0xba0,
              "fallback entry stack reserve changed; update fast path");
#endif
#if CM_ASYNC_PREEMPT
// 异步模式下入口只留下一次栈余量比较。取消/GC/时间片不再在这里轮询：
// 取消通过把 entryLimit 改成 UINTPTR_MAX 强制落到慢路径，其余由监控信号处理。
#define CM_ENTER_FAST_X86 \
    "testq %r15, %r15\n\t" \
    "je .Lcm_enter_slow\n\t" \
    "movq 48(%r15), %rdx\n\t" \
    "movq %rsp, %rsi\n\t" \
    "subq %rdx, %rsi\n\t" \
    "jb .Lcm_enter_slow\n\t" \
    "cmpq %rdi, %rsi\n\t" \
    "jb .Lcm_enter_slow\n\t" \
    "xorl %eax, %eax\n\t" \
    "ret\n\t" \
    ".Lcm_enter_slow:\n\t"
#else
// 从 R15 的 LanguageFastContext 读取 Task::stack、pollEpoch、seenPollEpoch
// 和 enterBudget。字段偏移由 Stack.h 的 static_assert 固定；slow 标签后面接
// 现有保存区与 C++ 慢路径。
#define CM_ENTER_FAST_X86 \
    "testq %r15, %r15\n\t" \
    "je .Lcm_enter_slow\n\t" \
    "movq 16(%r15), %rax\n\t" \
    "testq %rax, %rax\n\t" \
    "je .Lcm_enter_slow\n\t" \
    "movq (%rax), %rcx\n\t" \
    "testq %rcx, %rcx\n\t" \
    "je .Lcm_enter_slow\n\t" \
    "movq (%rcx), %rdx\n\t" \
    "addq $0xba0, %rdx\n\t" \
    "movq %rsp, %rsi\n\t" \
    "subq %rdx, %rsi\n\t" \
    "jb .Lcm_enter_slow\n\t" \
    "cmpq %rdi, %rsi\n\t" \
    "jb .Lcm_enter_slow\n\t" \
    "movq 24(%r15), %rax\n\t" \
    "movq (%rax), %rcx\n\t" \
    "movq 32(%r15), %rax\n\t" \
    "cmpq (%rax), %rcx\n\t" \
    "jne .Lcm_enter_slow\n\t" \
    "movq 40(%r15), %rax\n\t" \
    "movl (%rax), %edx\n\t" \
    "testl %edx, %edx\n\t" \
    "je .Lcm_enter_slow\n\t" \
    "subl $1, %edx\n\t" \
    "movl %edx, (%rax)\n\t" \
    "xorl %eax, %eax\n\t" \
    "ret\n\t" \
    ".Lcm_enter_slow:\n\t"
#endif
#endif

#if defined(__x86_64__) && defined(_WIN32)
// SysV 入口的 rdi 转为 Win64 实现的 rcx，并为实现预留影子空间。
#define CM_ENTER_SAVE "pushq %rbx\n\t" "pushq %r12\n\t" "pushq %r13\n\t" "pushq %r14\n\t" "pushq %r15\n\t"
#define CM_ENTER_ARGS "movq %rdi, %rcx\n\tsubq $32, %rsp\n\t" "leaq 32(%rsp), %rdx\n\t" "movq %rbp, %r8\n\t" "movq 72(%rsp), %r9\n\t"
#define CM_ENTER_FINISH "addq $32, %rsp\n\t"
#define CM_ENTER_RESTORE "popq %r15\n\t" "popq %r14\n\t" "popq %r13\n\t" "popq %r12\n\t" "popq %rbx\n\t"
#define CM_ENTER_CALL(target) "call " target "\n\t"
#define CM_ENTER_FAST CM_ENTER_FAST_X86
#define CM_ENTER_FAST_RET ""
#define CM_CHECK_FAST \
    "pushq %rdi\n\t" "subq $8, %rsp\n\t" \
    "movq 8(%rsp), %rcx\n\t" "leaq 16(%rsp), %rdx\n\t" "movq %r15, %r8\n\t" "movq 16(%rsp), %r9\n\t" \
    "subq $40, %rsp\n\t" "call " CM_ASM_SYM("cm_stack_probe") "\n\t" "addq $40, %rsp\n\t" \
    "addq $8, %rsp\n\t" "popq %rdi\n\t" "cmpq $1, %rax\n\t" "jne .Lcm_check_fast_ret\n\t"
#define CM_CHECK_FAST_RET ".Lcm_check_fast_ret:\n\t" "ret\n\t"
#elif defined(__x86_64__)
// SysV：rdi=frameBytes 已在位；保存区 40 字节紧贴返回地址下方。
#define CM_ENTER_SAVE "pushq %rbx\n\t" "pushq %r12\n\t" "pushq %r13\n\t" "pushq %r14\n\t" "pushq %r15\n\t"
#define CM_ENTER_ARGS "movq %rsp, %rsi\n\t" "movq %rbp, %rdx\n\t" "movq 40(%rsp), %rcx\n\t"
#define CM_ENTER_FINISH ""
#define CM_ENTER_RESTORE "popq %r15\n\t" "popq %r14\n\t" "popq %r13\n\t" "popq %r12\n\t" "popq %rbx\n\t"
#define CM_ENTER_CALL(target) "call " target "\n\t"
#define CM_ENTER_FAST CM_ENTER_FAST_X86
#define CM_ENTER_FAST_RET ""
#define CM_CHECK_FAST \
    "pushq %rdi\n\t" "subq $8, %rsp\n\t" \
    "movq 16(%rsp), %rcx\n\t" "leaq 16(%rsp), %rsi\n\t" "movq %r15, %rdx\n\t" "movq 8(%rsp), %rdi\n\t" \
    "call " CM_ASM_SYM("cm_stack_probe") "\n\t" \
    "addq $8, %rsp\n\t" "popq %rdi\n\t" "cmpq $1, %rax\n\t" "jne .Lcm_check_fast_ret\n\t"
#define CM_CHECK_FAST_RET ".Lcm_check_fast_ret:\n\t" "ret\n\t"
#elif defined(__aarch64__)
// AAPCS64：x0=frameBytes 已在位；保存 x19-x28 与 x30（96 字节，保持 16 对齐）。
#define CM_ENTER_SAVE \
    "sub sp, sp, #96\n\t" \
    "stp x19, x20, [sp, #0]\n\t" "stp x21, x22, [sp, #16]\n\t" \
    "stp x23, x24, [sp, #32]\n\t" "stp x25, x26, [sp, #48]\n\t" \
    "stp x27, x28, [sp, #64]\n\t" "str x30, [sp, #80]\n\t"
#define CM_ENTER_ARGS "mov x1, sp\n\t" "mov x2, x29\n\t" "mov x3, x30\n\t"
#define CM_ENTER_FINISH ""
#define CM_ENTER_RESTORE \
    "ldp x19, x20, [sp, #0]\n\t" "ldp x21, x22, [sp, #16]\n\t" \
    "ldp x23, x24, [sp, #32]\n\t" "ldp x25, x26, [sp, #48]\n\t" \
    "ldp x27, x28, [sp, #64]\n\t" "ldr x30, [sp, #80]\n\t" "add sp, sp, #96\n\t"
#define CM_ENTER_CALL(target) "bl " target "\n\t"
#define CM_ENTER_FAST \
    "stp x0, x30, [sp, #-16]!\n\t" \
    "add x1, sp, #16\n\t" "mov x2, xzr\n\t" "ldr x3, [sp, #8]\n\t" "ldr x0, [sp]\n\t" \
    "bl " CM_ASM_SYM("cm_enter_probe") "\n\t" \
    "mov x1, x0\n\t" "ldp x0, x30, [sp], #16\n\t" "cmp x1, #1\n\t" "b.ne 9f\n\t"
#define CM_ENTER_FAST_RET "9:\n\t" "mov x0, x1\n\t" "ret\n\t"
#define CM_CHECK_FAST \
    "stp x0, x30, [sp, #-16]!\n\t" \
    "add x1, sp, #16\n\t" "mov x2, xzr\n\t" "ldr x3, [sp, #8]\n\t" "ldr x0, [sp]\n\t" \
    "bl " CM_ASM_SYM("cm_stack_probe") "\n\t" \
    "mov x1, x0\n\t" "ldp x0, x30, [sp], #16\n\t" "cmp x1, #1\n\t" "b.ne 9f\n\t"
#define CM_CHECK_FAST_RET "9:\n\t" "ret\n\t"
#endif
#if defined(CM_ENTER_SAVE)
#define CM_ENTER_SHIM_BODY CM_ENTER_FAST CM_ENTER_SAVE CM_ENTER_ARGS \
    CM_ENTER_CALL(CM_ASM_SYM("cm_function_enter_impl")) CM_ENTER_FINISH CM_ENTER_RESTORE \
    "ret\n\t" CM_ENTER_FAST_RET
#define CM_CHECK_SHIM_BODY CM_CHECK_FAST CM_ENTER_SAVE CM_ENTER_ARGS \
    CM_ENTER_CALL(CM_ASM_SYM("cm_stack_check_impl")) CM_ENTER_FINISH CM_ENTER_RESTORE \
    "ret\n\t" CM_CHECK_FAST_RET
#endif

#if defined(CM_ENTER_SHIM_BODY)
// arm64 GCC 与 Windows MinGW 都会丢掉/拒绝 naked：改为真正的汇编符号入口。
#if (defined(__aarch64__) && !defined(__clang__)) || (defined(_WIN32) && defined(__GNUC__))
#if defined(_WIN32)
#define CM_ENTER_SYMBOL "cm_function_enter"
#define CM_ENTER_HEADER ".globl " CM_ENTER_SYMBOL "\n"
#define CM_CHECK_SYMBOL "cm_stack_check"
#define CM_CHECK_HEADER ".globl " CM_CHECK_SYMBOL "\n"
#elif defined(__APPLE__)
#define CM_ENTER_SYMBOL "_cm_function_enter"
#define CM_ENTER_HEADER ".globl " CM_ENTER_SYMBOL "\n"
#define CM_CHECK_SYMBOL "_cm_stack_check"
#define CM_CHECK_HEADER ".globl " CM_CHECK_SYMBOL "\n"
#else
#define CM_ENTER_SYMBOL "cm_function_enter"
#define CM_ENTER_HEADER ".globl " CM_ENTER_SYMBOL "\n.type " CM_ENTER_SYMBOL ", %function\n"
#define CM_CHECK_SYMBOL "cm_stack_check"
#define CM_CHECK_HEADER ".globl " CM_CHECK_SYMBOL "\n.type " CM_CHECK_SYMBOL ", %function\n"
#endif
asm(".text\n.p2align 4\n" CM_ENTER_HEADER CM_ENTER_SYMBOL ":\n" CM_ENTER_SHIM_BODY);
asm(".text\n.p2align 4\n" CM_CHECK_HEADER CM_CHECK_SYMBOL ":\n" CM_CHECK_SHIM_BODY);
#else
extern "C" __attribute__((naked, noinline, used)) void* cm_function_enter(uint64_t) {
    __asm__ __volatile__(CM_ENTER_SHIM_BODY);
}
extern "C" __attribute__((naked, noinline, used)) void cm_stack_check(uint64_t) {
    __asm__ __volatile__(CM_CHECK_SHIM_BODY);
}
#endif
#endif

// 交帧和让出共用的跳过次数。取消、独占门闩靠 pollEpoch，不走这个计数。
constexpr uint32_t kEnterBudget = 32;
constexpr uintptr_t kEnterSlow = 1;

static bool entryHasRoom(runtime::StackThread& thread, uint64_t frameBytes, uintptr_t sp) {
    if (!thread.stack || !thread.onLanguage) return true;
    const uintptr_t limit = thread.stackLimit ? thread.stackLimit
                                              : thread.stack->lo + runtime::kStackGuard;
    return sp >= limit && frameBytes + runtime::kGrowReserve <= sp - limit;
}

// 栈够、pollEpoch 没变、预算还在：这次入口直接返回。预算只在这里减。
static bool enterFastSkip(runtime::StackThread& thread) {
    if (!thread.onLanguage) return false;
    auto* task = static_cast<Scheduler::Task*>(thread.task);
    if (!task) return false;
    const uint64_t epoch = task->pollEpoch.load(std::memory_order_acquire);
    if (epoch != task->seenPollEpoch || task->enterBudget == 0) return false;
    --task->enterBudget;
    return true;
}

static void enterAck() {
    runtime::StackThread& thread = runtime::stackThread();
    auto* task = static_cast<Scheduler::Task*>(thread.task);
    if (!task) return;
    task->seenPollEpoch = task->pollEpoch.load(std::memory_order_acquire);
    task->enterBudget = kEnterBudget;
}

// 生成代码入口的栈检查。sp/fp/entry 来自入口跳板；不足时扩窗，再不够就搬迁
// （搬迁从这里长跳出去，不会返回）。
static void ensureEntryRoom(uint64_t frameBytes, uintptr_t sp, uintptr_t fp, uintptr_t entry) {
    runtime::StackThread& thread = runtime::stackThread();
    if (!thread.stack || !thread.onLanguage) return;
    const uintptr_t limit = thread.stackLimit ? thread.stackLimit
                                              : thread.stack->lo + runtime::kStackGuard;
    if (sp >= limit && frameBytes + runtime::kGrowReserve <= sp - limit) return;
    if (!Scheduler::growAtEntry(static_cast<size_t>(frameBytes), sp, fp, entry))
        onSystem([] { fatal("stack overflow"); });
}

void cm_stack_check_impl(uint64_t frameBytes, uintptr_t sp, uintptr_t fp, uintptr_t entry) {
    ensureEntryRoom(frameBytes, sp, fp, entry);
}

void* cm_enter_probe(uint64_t frameBytes, uintptr_t sp, void* contextPtr, uintptr_t /*entry*/) {
    if (contextPtr) {
        auto* context = static_cast<runtime::LanguageFastContext*>(contextPtr);
        auto* task = static_cast<Scheduler::Task*>(context->task);
        if (task && task->stack) {
            const uintptr_t limit = task->stack->lo + runtime::kStackGuard;
            if (sp < limit || frameBytes + runtime::kGrowReserve > sp - limit)
                return reinterpret_cast<void*>(kEnterSlow);
            const uint64_t epoch = task->pollEpoch.load(std::memory_order_acquire);
            if (epoch != task->seenPollEpoch || task->enterBudget == 0)
                return reinterpret_cast<void*>(kEnterSlow);
            --task->enterBudget;
            return nullptr;
        }
    }
    runtime::StackThread& thread = runtime::stackThread();
    if (!entryHasRoom(thread, frameBytes, sp) || !enterFastSkip(thread))
        return reinterpret_cast<void*>(kEnterSlow);
    return nullptr;
}

void* cm_stack_probe(uint64_t frameBytes, uintptr_t sp, void* contextPtr, uintptr_t /*entry*/) {
    if (contextPtr) {
        auto* context = static_cast<runtime::LanguageFastContext*>(contextPtr);
        auto* task = static_cast<Scheduler::Task*>(context->task);
        if (task && task->stack) {
            const uintptr_t limit = task->stack->lo + runtime::kStackGuard;
            if (sp < limit || frameBytes + runtime::kGrowReserve > sp - limit)
                return reinterpret_cast<void*>(kEnterSlow);
            return nullptr;
        }
    }
    runtime::StackThread& thread = runtime::stackThread();
    if (!entryHasRoom(thread, frameBytes, sp))
        return reinterpret_cast<void*>(kEnterSlow);
    return nullptr;
}

static void* finishEnter() {
#if CM_ASYNC_PREEMPT
    // 异步模式下入口不再做 GC 交帧、时间片让出和轮询代号检查。
    // 取消仍必须在函数入口可见：requestCancel 通过 entryLimit 哨兵把入口送到这里。
    if (!Scheduler::currentTaskCancelledNow()) return nullptr;
    PendingState& state = pending();
    if (!state.hasRealError()) state.primary.set(g_cancelSentinel);
    return cm_exc_pending();
#else
    Scheduler::checkpointGateIfNeeded();
    Scheduler::cooperateGcAtCall();
    {
        runtime::StackThread& thread = runtime::stackThread();
        if (thread.scheduler)
            static_cast<Scheduler*>(thread.scheduler)->tryFinishMark();
    }
    Scheduler::yieldIfSliceExpired();
    if (!Scheduler::currentTaskCancelledNow()) {
        enterAck();
        return nullptr;
    }
    PendingState& state = pending();
    if (!state.hasRealError()) state.primary.set(g_cancelSentinel);
    return cm_exc_pending();
#endif
}

// 生成代码函数入口：检查语言栈余量，必要时扩窗或搬迁。
void* cm_function_enter_impl(uint64_t frameBytes, uintptr_t sp, uintptr_t fp, uintptr_t entry) {
    ensureEntryRoom(frameBytes, sp, fp, entry);
    return finishEnter();
}

void* cm_cancel_enter(void) {
#if CM_ASYNC_PREEMPT
    runtime::StackThread& thread = runtime::stackThread();
    auto* task = static_cast<Scheduler::Task*>(thread.task);
    // 无取消时入口只读一次任务字段；取消后 entryLimit 为 UINTPTR_MAX，走慢路径。
    if (!task ||
        __atomic_load_n(&task->fastContext.entryLimit, __ATOMIC_ACQUIRE) !=
            ~uintptr_t(0))
        return nullptr;
    return finishEnter();
#else
    runtime::StackThread& thread = runtime::stackThread();
    if (enterFastSkip(thread)) return nullptr;
    return finishEnter();
#endif
}

void cm_stack_grow(uint64_t frameBytes, uintptr_t base, uint32_t nbits, const uint8_t* bits) {
    if (!Scheduler::stackCheckLanguage(static_cast<size_t>(frameBytes), StackMap{base, nbits, bits}))
        onSystem([&] { fatal("stack growth failed"); });
}

// 没有编译器表时按空表。用户目标文件里的同名强符号会盖掉它。
extern "C" __attribute__((weak)) const runtime::CmGcFrameInfo cm_gc_frames[1]
    __asm__(CM_GC_FRAMES_ASM) = {};
extern "C" __attribute__((weak)) const uint32_t cm_gc_frame_count
    __asm__(CM_GC_FRAME_COUNT_ASM) = 0;
// 编译器生成的异步安全函数区间表；没有生成代码的独立运行时测试用空表。
extern "C" __attribute__((weak)) const CmAsyncRange cm_async_funcs[1]
    __asm__(CM_ASYNC_RANGES_ASM) = {};
extern "C" __attribute__((weak)) const uint32_t cm_async_func_count
    __asm__(CM_ASYNC_RANGE_COUNT_ASM) = 0;
// 没有编译器生成的逐 PC 根表时按空表，运行时回退全寄存器保守扫描。
extern "C" __attribute__((weak)) const CmGcRootFunc cm_gc_rootfuncs[1]
    __asm__(CM_GC_ROOTFUNCS_ASM) = {};
extern "C" __attribute__((weak)) const uint32_t cm_gc_rootfunc_count
    __asm__(CM_GC_ROOTFUNC_COUNT_ASM) = 0;
// 没有编译器生成的逐 PC 指针溢出槽表时按空表。
extern "C" __attribute__((weak)) const CmGcStackRootFunc cm_gc_stackroots[1]
    __asm__(CM_GC_STACKROOTS_ASM) = {};
extern "C" __attribute__((weak)) const uint32_t cm_gc_stackroot_count
    __asm__(CM_GC_STACKROOT_COUNT_ASM) = 0;
extern "C" __attribute__((weak)) const runtime::CmGcFrameInfo cm_gc_precise_frames[1]
    __asm__(CM_GC_PRECISE_FRAMES_ASM) = {};
extern "C" __attribute__((weak)) const uint32_t cm_gc_precise_frame_count
    __asm__(CM_GC_PRECISE_FRAME_COUNT_ASM) = 0;

void* cm_frame_push(uintptr_t base, uint32_t nbits, const uint8_t* bits) {
    auto* frame = Scheduler::publishFrameFast(base, nbits, bits);
    if (!frame && nbits && bits)
        onSystem([] { fatal("cannot publish GC frame"); });
    return frame;
}

void* cm_frame_push_values(uintptr_t base, uint32_t nbits, const uint8_t* bits, const uint8_t* values) {
    auto* frame = Scheduler::publishFrameFast(base,nbits,bits,values);
    if (!frame && nbits && bits) onSystem([] { fatal("cannot publish tagged GC frame"); });
    return frame;
}

void cm_frame_pop(void* frame) {
    // 交帧改在入口预算、挂起前和分配点做。返回时只摘掉这一帧，不补扫。
    Scheduler::unpublishFrameFast(static_cast<runtime::StackFrame*>(frame));
}

// 旧逐指令异步落地回调的链接兼容空桩；新异步路径不使用该回调。
void* cm_async_preempt(int /*deliverCancellation*/) { return nullptr; }
extern "C" void cm_async_note_spill(uintptr_t, uintptr_t) {}
extern "C" void cm_async_clear_spill(void) {}

void* cm_poll_address(void) {
    auto* task = static_cast<Scheduler::Task*>(runtime::stackThread().task);
    return task ? static_cast<void*>(&task->pollEpoch) : static_cast<void*>(&cm_poll_epoch);
}

void cm_gc_point(const CmStatepointDesc* /*desc*/) {
    // 阶段 1：desc 细项尚未由编译器发射；整帧位图发布与 shadeFrame 链等价。
    Scheduler::publishCurrentStatepoint();
}

void cm_gc_stack_dirty(void) {
    Scheduler::markStackRootsDirty();
}

void cm_safepoint(void) {
    // 显式安全点：先发布当前根，再进入协作（取消 / 让出 / 收尾）。
    Scheduler::publishCurrentStatepoint();
    if (!Scheduler::safepointQuiet()) {
        PendingState& state = pending();
        if (!state.hasRealError()) state.primary.set(g_cancelSentinel);
    }
}

// ---------------------------------------------------------------------------
// 堆
// ---------------------------------------------------------------------------

void* cm_alloc(uint64_t size, const CmTypeDesc* desc) {
    if (!g_heap) fatal("allocation outside a running program");
    if (size > UINT32_MAX) cm_panic(CM_ERR_OVERFLOW, nullptr);
#if !CM_ASYNC_PREEMPT
    // safepoint.md：分配是 GC 点；调用前必须发布当前活跃根（阶段 1=整帧）。
    Scheduler::publishCurrentStatepoint();
#endif
    maybeRunRequestedCollect();
    maybeDumpMemTrace("alloc");
    void* result = nullptr;
#if CM_ASYNC_PREEMPT
    // 常见的小对象在分配缓存命中时不切到 g0；未命中或描述符非法再走完整路径。
    if (!desc || !desc->nbits ||
        static_cast<uint64_t>(desc->nbits) * sizeof(void*) <= size) {
        result = g_heap->tryAllocateCachedFast(
            static_cast<size_t>(size),
            (desc && desc->nbits) ? &scanTypedObject : nullptr,
            (desc && desc->nbits) ? const_cast<CmTypeDesc*>(desc) : nullptr);
    }
#endif
    if (!result) {
        onSystem([&] {
            if (desc && desc->nbits && static_cast<uint64_t>(desc->nbits) * sizeof(void*) > size)
                throw std::logic_error("type descriptor larger than object");
            result = heapAllocateObject(static_cast<size_t>(size), desc);
        });
    }
    // 界面循环不回到调度器，标记收尾得在分配时做完，否则大数组会一直堆到内存耗尽。
    if (g_sched) g_sched->tryFinishMark();
    return result;
}

void* cm_alloc_array_loc(uint64_t elemSize, uint64_t count, const CmTypeDesc* elem,
                         const CmSrcLoc* loc) {
    if (!g_heap) fatal("allocation outside a running program");
    if (elemSize != 0 && count > UINT64_MAX / elemSize) {
        cm_panic(CM_ERR_OVERFLOW, loc);
    }
    // 单个堆对象上限为 UINT32_MAX 字节（与 Heap::allocate 一致）。
    if (elemSize != 0 && count > UINT32_MAX / elemSize) cm_panic(CM_ERR_OVERFLOW, loc);
#if !CM_ASYNC_PREEMPT
    Scheduler::publishCurrentStatepoint();
#endif
    void* result = nullptr;
#if CM_ASYNC_PREEMPT
    {
        uint64_t total = elemSize * count;
        size_t bytes = total ? static_cast<size_t>(total) : size_t(1);
        bool fast = true;
        Heap::ScanFn fn = nullptr;
        void* ctx = nullptr;
        uint32_t n = 0, es = 0;
        if (elem && elem->nbits && count) {
            if (elemSize == 0 || count > UINT32_MAX || elemSize > UINT32_MAX) {
                fast = false;
            } else {
                fn = &scanTypedArray;
                ctx = const_cast<CmTypeDesc*>(elem);
                n = static_cast<uint32_t>(count);
                es = static_cast<uint32_t>(elemSize);
            }
        }
        if (fast) {
            result = g_heap->tryAllocateCachedFast(bytes, fn, ctx, n, es);
        }
    }
#endif
    if (!result) {
        onSystem([&] {
            uint64_t total = elemSize * count;
            result = heapAllocateArray(static_cast<size_t>(total), elemSize, count, elem);
        });
    }
    if (g_sched) g_sched->tryFinishMark();
    return result;
}

void* cm_alloc_array(uint64_t elemSize, uint64_t count, const CmTypeDesc* elem) {
    return cm_alloc_array_loc(elemSize, count, elem, nullptr);
}

void* cm_array_dup(void* array, uint64_t elemSize, const CmTypeDesc* elem, const CmTypeDesc* arr) {
    return buildArray(array, nullptr, elemSize, elem, arr);
}

void* cm_array_concat(void* left, void* right, uint64_t elemSize, const CmTypeDesc* elem, const CmTypeDesc* arr) {
    return buildArray(left, right, elemSize, elem, arr);
}

void cm_array_append(void* array, const void* value, uint32_t elemSize, int isRef, const CmTypeDesc* elem,
                     const CmSrcLoc* loc) {
    arrayAppend(array, value, elemSize, isRef, elem, loc);
}

void* cm_array_slice(void* array, int64_t lo, int64_t hi, uint64_t elemSize, const CmTypeDesc* elem,
                     const CmTypeDesc* arr) {
    return arraySlice(array, lo, hi, elemSize, elem, arr);
}

void cm_array_slice_assign(void* dst, int64_t lo, int64_t hi, void* src, uint64_t elemSize, const CmTypeDesc* elem) {
    arraySliceAssign(dst, lo, hi, src, elemSize, elem);
}

void cm_store_ref(void** slot, void* value) {
    if (!g_heap) { *slot = value; return; }
    // 堆门关闭：写屏障未武装，在语言栈走空闲 burst（旗帜留到 call/flush）。
    if (!g_heap->writeBarrierArmed()) {
        g_heap->storeBurst(*slot, value);
        return;
    }
    onSystem([&] { g_heap->store(*slot, value); });
}

void* cm_load_ref(void** slot) {
    return __atomic_load_n(slot, __ATOMIC_ACQUIRE);
}

void cm_root_register(void** slot) {
    if (!g_heap) fatal("root registration outside a running program");
    onSystem([&] { new Heap::Root(*g_heap, *slot); });
}

// 终结器 holder 的扫描器：第 0 个字持有目标对象。
static void finalizerHolderScan(void* payload, const Heap::Visitor& visit) {
    void* target = *static_cast<void**>(payload);
    if (target) visit(target);
}

// holder 的终结器回调运行在 GC/监控线程，只负责把 finalize 任务派发出去；
// 真正的方法调用在调度器任务和语言栈上完成。
static void finalizerTaskSpawn(void* holder, void* ctx) {
    if (!g_sched || !g_heap) return;
    CmTaskFn fn = reinterpret_cast<CmTaskFn>(ctx);
    if (!fn) return;
    spawnTaskInternal(fn, holder, std::shared_ptr<GroupCtx>(), false, nullptr, true);
}

void cm_finalizer_attach(void* target, CmTaskFn fn) {
    if (!g_heap || !g_sched || !target || !fn) return;
    onSystem([&] {
        void* targetSlot = target;
        Heap::Root targetRoot(*g_heap, targetSlot);
        void* holderSlot = nullptr;
        Heap::Root holderRoot(*g_heap, holderSlot);
        g_heap->allocateInto(holderSlot, sizeof(void*), finalizerHolderScan);
        if (!holderSlot) return;
        void** field = static_cast<void**>(holderSlot);
        g_heap->store(*field, targetSlot);
        if (!g_heap->bindFinalizerHolder(holderSlot, targetSlot)) return;
        g_heap->addFinalizer(holderSlot, finalizerTaskSpawn,
                             reinterpret_cast<void*>(fn));
    });
}

uint64_t cm_weak_create(void* target) {
    if (!g_heap) return 0;
    uint64_t handle = 0;
    onSystem([&] { handle = g_heap->addWeak(target); });
    return handle;
}

void* cm_weak_get(uint64_t handle) {
    if (!g_heap) return nullptr;
    void* target = nullptr;
    onSystem([&] { target = g_heap->getWeak(handle); });
    return target;
}

uint64_t cm_weak_create_var(const CmVar* source) {
    if (!source || !g_heap) return 0;
    runtime::value::Value value;
    value.meta = source->tag;
    value.payload = source->payload;
    const uint8_t kind = static_cast<uint8_t>(value.meta & 0xff);
    const uint8_t rep = static_cast<uint8_t>((value.meta >> 8) & 0xf);
    void* target = nullptr;
    if (kind == static_cast<uint8_t>(runtime::value::Kind::Object) ||
        kind == static_cast<uint8_t>(runtime::value::Kind::Array)) {
        // 生成代码的 var 类/数组标签现在与 runtime::value::Representation::Reference
        // 一致（2）；这里仍对非零表示位按载荷接受，以兼容旧目标产物。
        if (rep == 0 || !value.payload) return 0;
        target = reinterpret_cast<void*>(static_cast<uintptr_t>(value.payload));
    } else if (kind == static_cast<uint8_t>(runtime::value::Kind::String)) {
        if (!value.hasReference() || !value.payload) return 0;
        target = reinterpret_cast<void*>(static_cast<uintptr_t>(value.payload));
    } else {
        return 0;
    }
    uint64_t handle = 0;
    onSystem([&] { handle = g_heap->addWeakValue(target, source->tag); });
    return handle;
}

void cm_weak_get_var(CmVar* out, uint64_t handle) {
    assertNativeOutput(out, "cm_weak_get_var");
    if (!out) return;
    CmVar zero{0, 0};
    std::memcpy(out, &zero, sizeof(zero));
    uint64_t tag = 0;
    void* target = nullptr;
    if (g_heap) onSystem([&] { target = g_heap->acquireWeak(handle, tag); });
    CmVar value{0, 0};
    if (target) {
        value.tag = tag;
        value.payload = reinterpret_cast<uint64_t>(target);
    }
    // 与 cm_var_box_string 的输出协议一致：直接写调用方的 var 根槽，
    // 目标在写入期间由 acquireWeak 临时钉住；调用方随后标记根槽脏。
    std::memcpy(out, &value, sizeof(value));
    if (target && g_heap) onSystem([&] { g_heap->releaseWeakPin(target); });
}

void cm_weak_remove(uint64_t handle) {
    if (!g_heap) return;
    onSystem([&] { g_heap->removeWeak(handle); });
}

void cm_gc_collect(void) {
    std::lock_guard<std::mutex> runtimeGc(g_runtimeGcMutex);
    if (!g_heap) return;
    // 请求推进一次协作回收；shutdown 必须等待本次请求退出后才清除全局对象。
    // 先在语言栈上记下帧指针。collect 在系统栈上开标，不能用那边的帧指针。
    rememberLanguageFp();
    onSystem([&] {
        if (g_sched) g_sched->collect();
        else g_heap->collect();
    });
}

void cm_runtime_stats(CmRuntimeStats* out) {
    if (!out) return;
    fillRuntimeStats(*out);
}

int64_t cm_runtime_stat(int64_t which) {
    CmRuntimeStats s{};
    fillRuntimeStats(s);
    switch (which) {
        case CM_STAT_LIVE_OBJECTS: return static_cast<int64_t>(s.liveObjects);
        case CM_STAT_LIVE_BYTES: return static_cast<int64_t>(s.liveBytes);
        case CM_STAT_TARGET_BYTES: return static_cast<int64_t>(s.targetBytes);
        case CM_STAT_ALLOCATED_BYTES: return static_cast<int64_t>(s.allocatedBytes);
        case CM_STAT_MARKED_OBJECTS: return static_cast<int64_t>(s.markedObjects);
        case CM_STAT_MARKED_BYTES: return static_cast<int64_t>(s.markedBytes);
        case CM_STAT_SWEEP_BACKLOG: return static_cast<int64_t>(s.sweepBacklog);
        case CM_STAT_SPAN_COUNT: return static_cast<int64_t>(s.spanCount);
        case CM_STAT_SPAN_BYTES: return static_cast<int64_t>(s.spanBytes);
        case CM_STAT_SLOT_BYTES: return static_cast<int64_t>(s.slotBytes);
        case CM_STAT_FREE_SLOT_BYTES: return static_cast<int64_t>(s.freeSlotBytes);
        case CM_STAT_EMPTY_SPAN_BYTES: return static_cast<int64_t>(s.emptySpanBytes);
        case CM_STAT_CACHE_FREE_SLOTS: return static_cast<int64_t>(s.cacheFreeSlots);
        case CM_STAT_CACHE_FREE_BYTES: return static_cast<int64_t>(s.cacheFreeBytes);
        case CM_STAT_PAGE_MAP_BYTES: return static_cast<int64_t>(s.pageMapBytes);
        case CM_STAT_ROOTS: return static_cast<int64_t>(s.roots);
        case CM_STAT_BARRIER_WRITES: return static_cast<int64_t>(s.barrierWrites);
        case CM_STAT_ASSIST_STEPS: return static_cast<int64_t>(s.assistSteps);
        case CM_STAT_EPOCH: return static_cast<int64_t>(s.epoch);
        case CM_STAT_PHASE: return static_cast<int64_t>(s.phase);
        case CM_STAT_GROWTH_PERCENT: return static_cast<int64_t>(s.growthPercent);
        case CM_STAT_STACK_SPANS: return static_cast<int64_t>(s.stackSpans);
        case CM_STAT_STACK_RESERVED_BYTES: return static_cast<int64_t>(s.stackReservedBytes);
        case CM_STAT_STACK_LIVE_BYTES: return static_cast<int64_t>(s.stackLiveBytes);
        case CM_STAT_STACK_FREE_BYTES: return static_cast<int64_t>(s.stackFreeBytes);
        case CM_STAT_POOL_CHUNKS: return static_cast<int64_t>(s.poolChunks);
        case CM_STAT_POOL_RESERVED_BYTES: return static_cast<int64_t>(s.poolReservedBytes);
        case CM_STAT_POOL_FREE_BYTES: return static_cast<int64_t>(s.poolFreeBytes);
        case CM_STAT_TASKS_LIVE: return static_cast<int64_t>(s.tasksLive);
        case CM_STAT_GC_CYCLES: return static_cast<int64_t>(s.gcCycles);
        case CM_STAT_MARK_START_STWS: return static_cast<int64_t>(s.markStartStws);
        case CM_STAT_MARK_START_STW_FALLBACKS: return static_cast<int64_t>(s.markStartStwFallbacks);
        case CM_STAT_MARK_FINISH_STWS: return static_cast<int64_t>(s.markFinishStws);
        case CM_STAT_MARK_FINISH_STW_FALLBACKS: return static_cast<int64_t>(s.markFinishStwFallbacks);
        case CM_STAT_MARK_NANOS: return static_cast<int64_t>(s.markNanos);
        case CM_STAT_SWEEP_NANOS: return static_cast<int64_t>(s.sweepNanos);
        case CM_STAT_MINOR_CYCLES: return static_cast<int64_t>(s.minorCycles);
        case CM_STAT_MAJOR_CYCLES: return static_cast<int64_t>(s.majorCycles);
        case CM_STAT_REMEMBERED_RECORDED: return static_cast<int64_t>(s.rememberedRecorded);
        case CM_STAT_REMEMBERED_DRAINED: return static_cast<int64_t>(s.rememberedDrained);
        case CM_STAT_REMEMBERED_OVERFLOW_EVENTS: return static_cast<int64_t>(s.rememberedOverflowEvents);
        case CM_STAT_REMEMBERED_FORCED_MAJORS: return static_cast<int64_t>(s.rememberedForcedMajors);
        case CM_STAT_REMEMBERED_CURRENT: return static_cast<int64_t>(s.rememberedCurrent);
        case CM_STAT_MAJOR_FIRST_CYCLES: return static_cast<int64_t>(s.majorFirstCycles);
        case CM_STAT_MAJOR_EXPLICIT_CYCLES: return static_cast<int64_t>(s.majorExplicitCycles);
        case CM_STAT_MAJOR_MINOR_LIMIT_CYCLES: return static_cast<int64_t>(s.majorMinorLimitCycles);
        case CM_STAT_MAJOR_MEMORY_LIMIT_CYCLES: return static_cast<int64_t>(s.majorMemoryLimitCycles);
        case CM_STAT_MAJOR_REMEMBERED_OVERFLOW_CYCLES: return static_cast<int64_t>(s.majorRememberedOverflowCycles);
        case CM_STAT_LAST_MINOR_PROMOTED_OBJECTS: return static_cast<int64_t>(s.lastMinorPromotedObjects);
        case CM_STAT_LAST_MINOR_COLLECTED_OBJECTS: return static_cast<int64_t>(s.lastMinorCollectedObjects);
        case CM_STAT_YOUNG_PROMOTED_TOTAL: return static_cast<int64_t>(s.youngPromotedTotal);
        case CM_STAT_YOUNG_COLLECTED_TOTAL: return static_cast<int64_t>(s.youngCollectedTotal);
        case CM_STAT_GC_CPU_NANOS: return static_cast<int64_t>(s.gcCpuNanos);
        case CM_STAT_GC_WORKER_CPU_NANOS: return static_cast<int64_t>(s.gcWorkerCpuNanos);
        case CM_STAT_GC_ASSIST_CPU_NANOS: return static_cast<int64_t>(s.gcAssistCpuNanos);
        case CM_STAT_GC_PARALLEL_CPU_NANOS: return static_cast<int64_t>(s.gcParallelCpuNanos);
        case CM_STAT_GC_MONITOR_CPU_NANOS: return static_cast<int64_t>(s.gcMonitorCpuNanos);
        case CM_STAT_GC_OTHER_CPU_NANOS: return static_cast<int64_t>(s.gcOtherCpuNanos);
        case CM_STAT_PROCESS_CPU_NANOS: return static_cast<int64_t>(s.processCpuNanos);
        case CM_STAT_MARK_START_STW_WAIT_NANOS: return static_cast<int64_t>(s.markStartStwWaitNanos);
        case CM_STAT_MARK_START_STW_PAUSE_NANOS: return static_cast<int64_t>(s.markStartStwPauseNanos);
        case CM_STAT_MARK_START_STW_MAX_PAUSE_NANOS: return static_cast<int64_t>(s.markStartStwMaxPauseNanos);
        case CM_STAT_MARK_FINISH_STW_WAIT_NANOS: return static_cast<int64_t>(s.markFinishStwWaitNanos);
        case CM_STAT_MARK_FINISH_STW_PAUSE_NANOS: return static_cast<int64_t>(s.markFinishStwPauseNanos);
        case CM_STAT_MARK_FINISH_STW_MAX_PAUSE_NANOS: return static_cast<int64_t>(s.markFinishStwMaxPauseNanos);
        default: return -1;
    }
}

// ---------------------------------------------------------------------------
// 错误、异常与 defer 保护区
// ---------------------------------------------------------------------------

void cm_panic(int kind, const CmSrcLoc* loc) {
    // 整个函数体在系统栈上执行：语言栈余量不足以支撑 stdio。
    onSystem([&] {
        if (kind != CM_ERR_OVERFLOW && g_clsRuntimeError && g_heap) {
            raiseRuntimeError(errorName(kind), loc);
            return;
        }
        std::fflush(stdout);
        std::fprintf(stderr, "runtime error: %s at ", errorName(kind));
        printLocation(stderr, loc);
        std::fprintf(stderr, "\n");
        std::fflush(stderr);
        std::_Exit(1);
    });
}

void cm_throw(void* exception, const CmSrcLoc* loc) {
    onSystem([&] {
        PendingState& state = pending();
        if (!exception) {
            void* err = g_clsRuntimeError ? makeLanguageError(g_clsRuntimeError, "null exception") : g_cancelSentinel;
            state.primary.set(err, loc);
        } else {
            state.primary.set(exception, loc);
        }
        state.clearSecondary();
    });
}

void* cm_exc_pending(void) {
    runtime::StackThread& thread = runtime::stackThread();
    if (thread.pendingSlot) return *thread.pendingSlot;
    if (thread.task) {
        auto* task = static_cast<Scheduler::Task*>(thread.task);
        if (task->pendingSlot) return *task->pendingSlot;
    }
    return pending().primary.exception;
}

#if defined(__x86_64__)
// 生成代码调用点检查。入口上下文桥保证了 R15 指向 LanguageFastContext，
// pendingSlot 固定放在首字段；这里只做两次装载，不查 TLS。
extern "C" CM_LANG_ABI __attribute__((naked, noinline, used))
void* cm_exc_pending_fast(void) {
    __asm__ __volatile__(
        "movq (%r15), %rax\n\t"
        "movq (%rax), %rax\n\t"
        "retq\n\t");
}
#else
extern "C" void* cm_exc_pending_fast(void) {
    return cm_exc_pending();
}
#endif

void* cm_exc_take(void) {
    PendingState& state = pending();
    void* taken = state.primary.exception;
    state.primary.exception = nullptr;
    return taken;
}

void cm_exc_restore(void* exception) {
    if (!exception) return;
    onSystem([&] {
        PendingState& state = pending();
        state.primary.exception = exception;
        state.primary.ensureRoot();
    });
}

void cm_exc_trace(const CmSrcLoc* loc) {
    onSystem([&] { pending().primary.traceMutable().push_back(loc); });
}

void cm_exc_caught(void) {
    onSystem([&] { pending().clearSecondary(); });
}

// catch 接管：把待处理槽里的主异常连同它的 Root 一起移到任务的 held 槽，
// 返回同一个指针。移动不分配。此后 cm_exc_pending() 为空——异常已被接管，
// 不应该再触发展开；catch 体内的分配由 held 槽持根，不依赖栈位图。
void* cm_exc_hold(void) {
    void* held = nullptr;
    onSystem([&] {
        TaskCtx* task = currentTask();
        if (!task) return;
        TaskAux& aux = taskAuxReady(task);
        if (!aux.held) aux.held = std::make_unique<SingleError>();
        aux.held->moveFrom(task->pendingState.primary);
        held = aux.held->exception;
    });
    return held;
}

// 释放 held 槽。catch 正常结束、或被 break/continue/return 跳过时都要调用。
void cm_exc_release(void) {
    onSystem([&] {
        TaskCtx* task = currentTask();
        if (task && task->aux && task->aux->held) {
            task->aux->held->clear();
            task->aux->held.reset();
        }
    });
}

int cm_catch_match(void* exception, const CmClassInfo* type) {
    if (!exception || exception == g_cancelSentinel) return 0;
    const auto* actual = *static_cast<const CmClassInfo* const*>(exception);
    for (const CmClassInfo* c = actual; c; c = c->base) {
        if (c == type) return 1;
    }
    return 0;
}

// defer 可以出现在循环体里，每轮都执行 enter/leave，所以这两条路径必须
// 「稳态零分配」：
//   - DeferFrame 从任务的空闲链取，用完还回去。每个 defer 嵌套深度只在
//     第一次执行时分配一次，之后不再碰堆。
//   - 取消屏蔽组惰性创建：defer 体不 go 子任务就根本不建组。组只用于
//     收集 defer 期间启动的子任务（见 cm_go），没有子任务时毫无意义。
void cm_defer_enter(void) {
    Scheduler::pushCancelShield();
    bool entered = false;
    onSystem([&] {
        TaskCtx* task = currentTask();
        if (!task) return;
        TaskAux& aux = taskAuxReady(task);
        std::unique_ptr<DeferFrame> frame;
        if (!aux.deferFree.empty()) {
            frame = std::move(aux.deferFree.back());
            aux.deferFree.pop_back();
        } else {
            frame.reset(new DeferFrame());
        }
        frame->saved.moveFrom(task->pendingState);
        aux.deferStack.push_back(std::move(frame));
        entered = true;
    });
    if (!entered) Scheduler::popCancelShield();
}

// defer 期间启动的子任务归入该 defer 的保护组。组长在第一次需要时才建。
static std::shared_ptr<GroupCtx> deferShieldGroupLocked(TaskCtx* task) {
    if (!task->aux || task->aux->deferStack.empty()) return nullptr;
    TaskAux& aux = *task->aux;
    DeferFrame* frame = aux.deferStack.back().get();
    if (!frame->shieldGroup) {
        frame->shieldGroup = makeGroupCtx();
        frame->shieldGroup->owner = task;
        frame->shieldGroup->shielded = true;
        addActiveGroup(task, frame->shieldGroup);
    }
    return frame->shieldGroup;
}

void cm_defer_leave(void) {
    std::shared_ptr<GroupCtx> shieldGroup;
    onSystem([&] {
        TaskCtx* task = currentTask();
        if (task && task->aux && !task->aux->deferStack.empty()) {
            shieldGroup = task->aux->deferStack.back()->shieldGroup;
        }
    });
    if (shieldGroup) waitGroupChildren(shieldGroup);
    onSystem([&] {
        TaskCtx* task = currentTask();
        if (!task || !task->aux || task->aux->deferStack.empty()) return;
        TaskAux& aux = *task->aux;
        std::unique_ptr<DeferFrame> frame = std::move(aux.deferStack.back());
        aux.deferStack.pop_back();

        PendingState cleanupErr;
        cleanupErr.moveFrom(task->pendingState);

        if (frame->shieldGroup) {
            std::vector<Scheduler::Handle> toCancel;
            {
                std::lock_guard<GroupMutex> lock(g_groupMutex);
                for (const auto& c : frame->shieldGroup->children) {
                    if (!c || c->observed) continue;
                    c->observed = true;
                    if (c->unhandled.hasRealError())
                        cleanupErr.mergeIncoming(c->unhandled.ensure());
                }
                closeGroupLocked(frame->shieldGroup, toCancel);
            }
            applyCancels(toCancel);
        }

        // 合并规则：已有的真实主异常优先，清理期的异常作为次要异常保留；
        // 若进入 defer 前只是取消通知(或正常退出)，清理期的真实异常升格为主异常。
        task->pendingState.moveFrom(frame->saved);
        task->pendingState.mergeIncoming(cleanupErr);

        // 还回空闲链，供下一轮（循环体里的 defer）复用。
        frame->saved.clearAll();
        frame->shieldGroup.reset();
        if (aux.deferFree.size() < 32) aux.deferFree.push_back(std::move(frame));
    });
    Scheduler::popCancelShield();
}

// ---------------------------------------------------------------------------
// 协程、结构化并发组与 Canceller
// ---------------------------------------------------------------------------

int cm_task_claim_entry(void) {
    TaskCtx* task = currentTask();
    if (!task || !task->atEntry) return 0;
    task->atEntry = false;
    return 1;
}

void cm_task_join_implicit(void) {
    TaskCtx* task = currentTask();
    if (!task) return;
    bool isRootMain = !task->fn;
    bool childFailed = joinTaskImplicitGroup(task, isRootMain);
    if (isRootMain && childFailed && !task->pendingState.hasRealError()) {
        // 根任务：隐式组已有未处理子任务错误报告，退出码须置非零。
        // 用取消哨兵标记? 不：cm_rt_run 里 joinTaskImplicitGroup 幂等跳过，所以把标志记在 unhandled 上！
        onSystem([&] { task->unhandled.ensure().primary.set(g_cancelSentinel); });
    }
}

void* cm_go(CmTaskFn fn, void* arg, const CmSrcLoc* createdAt) {
    if (!g_sched || !g_heap) fatal("go outside a running program");
    void* handle = nullptr;
    onSystem([&] {
        TaskCtx* parent = currentTask();
        if (parent) parent->atEntry = false;
        std::shared_ptr<GroupCtx> targetGroup;
        if (parent) {
            // 若当前处于 defer 清理保护区，go 出的子任务归入该 defer 的保护组；否则归入本任务的隐式组。
            if (parent->aux && !parent->aux->deferStack.empty()) {
                std::lock_guard<GroupMutex> lock(g_groupMutex);
                targetGroup = deferShieldGroupLocked(parent);
            } else {
                targetGroup = parent->implicitGroup;
                if (!targetGroup) {
                    // Leaf tasks never need an implicit group. Create it only
                    // when the task actually starts children; the owner task is
                    // the only writer, so the optimistic read above is safe.
                    std::lock_guard<GroupMutex> lock(g_groupMutex);
                    if (!parent->implicitGroup) {
                        auto created = makeGroupCtx();
                        created->owner = parent;
                        if (Scheduler::currentTaskCancelledNow() ||
                            parent->pendingState.primary.exception != nullptr)
                            created->stopped = true;
                        parent->implicitGroup = std::move(created);
                    }
                    targetGroup = parent->implicitGroup;
                }
            }
        }
        std::unique_ptr<std::shared_ptr<TaskCtx>> holder(new std::shared_ptr<TaskCtx>());
        *holder = spawnTaskInternal(fn, arg, targetGroup, false, createdAt);
        if (*holder) handle = holder.release();
    });
    return handle;
}

void* cm_go_awaited(CmTaskFn fn, void* arg, const CmSrcLoc* createdAt) {
    if (!g_sched || !g_heap) fatal("await outside a running program");
    void* handle = nullptr;
    onSystem([&] {
        TaskCtx* parent = currentTask();
        if (parent) parent->atEntry = false;
        std::unique_ptr<std::shared_ptr<TaskCtx>> holder(new std::shared_ptr<TaskCtx>());
        *holder = spawnTaskInternal(fn, arg, nullptr, true, createdAt,
                                    false, nullptr, 0, nullptr, parent);
        if (*holder) handle = holder.release();
    });
    return handle;
}

int cm_await(void* task) {
    if (!task || !g_sched) {
        if (!pending().primary.exception)
            onSystem([] { raiseRuntimeError("await on invalid task", nullptr); });
        return 1;
    }
    const std::shared_ptr<TaskCtx>& child = *static_cast<std::shared_ptr<TaskCtx>*>(task);
    waitChildComplete(child, true);
    int failed = 0;
    onSystem([&] {
        TaskCtx* parent = currentTask();
        if (parent && parent->aux) {
            std::lock_guard<runtime::sync::SpinLock> lock(parent->aux->singleAwaitedLock);
            if (parent->aux->singleAwaited == child)
                parent->aux->singleAwaited.reset();
        }
        child->observed = true;
        if (child->unhandled.hasRealError()) {
            pending().mergeIncoming(child->unhandled.ensure());
            failed = 1;
        } else if (child->cancelledEnded || Scheduler::currentTaskCancelledNow() ||
                   pending().primary.exception != nullptr) {
            if (!pending().primary.exception) pending().primary.set(g_cancelSentinel);
            failed = 1;
        }
    });
    return failed;
}

uint64_t cm_await_call_scalar(CmTaskFn fn, void* argRecord, uint64_t argBytes,
                              uint64_t resultOffset, uint64_t resultSize,
                              const CmSrcLoc* loc) {
    if (!g_sched || !g_heap) fatal("await outside a running program");
    if (!argRecord || argBytes == 0 || argBytes > kScalarTaskInlineBytes ||
        (resultSize && (resultSize > sizeof(uint64_t) || resultOffset > argBytes ||
                        resultSize > argBytes - resultOffset)))
        fatal("invalid scalar await argument layout");
    if (resultSize)
        std::memset(static_cast<unsigned char*>(argRecord) + resultOffset, 0,
                    static_cast<size_t>(resultSize));

    std::shared_ptr<TaskCtx> child;
    TaskCtx* parent = currentTask();
    TaskCtx* rawChild = nullptr;
    bool waitPrechecked = false;
    bool waitCallerCancelling = false;
    onSystem([&] {
        TaskCtx* task = parent ? parent : currentTask();
        if (task) task->atEntry = false;
        if (parent) {
            taskAuxReady(parent);
            rawChild = spawnScalarAwait(fn, loc, argRecord, argBytes, parent);
        } else {
            child = spawnTaskInternal(fn, nullptr, nullptr, true, loc, false,
                                      argRecord, argBytes, nullptr, nullptr);
        }
        if (parent && rawChild) {
            PendingState& st = pending();
            waitCallerCancelling =
                (st.primary.exception != nullptr) ||
                Scheduler::currentTaskCancelledNow();
            if (waitCallerCancelling) {
                std::vector<Scheduler::Handle> toCancel;
                {
                    std::lock_guard<GroupMutex> lock(g_groupMutex);
                    cancelTaskTreeLocked(parent->aux->singleAwaited, toCancel);
                }
                applyCancels(toCancel);
            }
            waitPrechecked = true;
        }
    });
    if (parent) {
        if (!rawChild || !parent->aux) return 0;
    } else if (!child) {
        return 0;
    }
    std::shared_ptr<TaskCtx>* childSlot =
        parent ? &parent->aux->singleAwaited : &child;

    waitChildComplete(*childSlot, true, waitPrechecked, waitCallerCancelling);
    uint64_t bits = 0;
    if (parent) {
        TaskCtx* childPtr = childSlot->get();
        if (childPtr) {
            const bool failed = childPtr->unhandled.hasRealError() ||
                                childPtr->cancelledEnded ||
                                Scheduler::currentTaskCancelledNow() ||
                                pending().primary.exception != nullptr;
            if (!failed) {
                childPtr->observed = true;
                if (resultSize)
                    std::memcpy(&bits,
                                static_cast<unsigned char*>(childPtr->arg) + resultOffset,
                                static_cast<size_t>(resultSize));
                // 正常路径的读取和 observed 标记可在语言栈完成；已完成的子任务
                // 留在父 aux 中，由下一次 spawn 或任务完成的 onSystem 释放。
                return bits;
            }
        }
    }
    onSystem([&] {
        TaskCtx* childPtr = childSlot->get();
        TaskCtx* task = currentTask();
        if (!childPtr) return;
        childPtr->observed = true;
        if (resultSize)
            std::memcpy(&bits, static_cast<unsigned char*>(childPtr->arg) + resultOffset,
                        static_cast<size_t>(resultSize));
        if (childPtr->unhandled.hasRealError()) {
            pending().mergeIncoming(childPtr->unhandled.ensure());
        } else if (childPtr->cancelledEnded || Scheduler::currentTaskCancelledNow() ||
                   pending().primary.exception != nullptr) {
            if (!pending().primary.exception) pending().primary.set(g_cancelSentinel);
        }
        if (task && task->aux) {
            std::shared_ptr<TaskCtx> released;
            {
                std::lock_guard<runtime::sync::SpinLock> lock(task->aux->singleAwaitedLock);
                if (task->aux->singleAwaited.get() == childPtr)
                    released = std::move(task->aux->singleAwaited);
            }
        } else if (childSlot == &child) {
            child.reset();
        }
    });
    return bits;
}

void cm_task_cancel(void* task) {
    if (!task || !g_sched) return;
    std::shared_ptr<TaskCtx> child = *static_cast<std::shared_ptr<TaskCtx>*>(task);
    onSystem([&] {
        std::vector<Scheduler::Handle> toCancel;
        {
            std::lock_guard<GroupMutex> lock(g_groupMutex);
            cancelTaskTreeLocked(child, toCancel);
        }
        applyCancels(toCancel);
    });
}

void cm_task_release(void* task) {
    if (!task) return;
    onSystem([&] { delete static_cast<std::shared_ptr<TaskCtx>*>(task); });
}

void* cm_group_begin(void* canceller, const CmSrcLoc* loc) {
    if (!g_sched || !g_heap) fatal("await group outside a running program");
    void* out = nullptr;
    onSystem([&] {
        TaskCtx* owner = currentTask();
        if (owner) owner->atEntry = false;
        releaseSingleAwaited(owner);

        // 若没有传 canceller，但源代码显式写了 await (c) 且 c 为空?
        // 注意：无取消器语法 await { ... } 传入特殊的哨兵指针 (void*)1 区分“未提供取消器”与“取消器表达式求值为 null”！
        bool hasExplicitCanceller = (canceller != reinterpret_cast<void*>(1));
        void* cancObj = hasExplicitCanceller ? canceller : nullptr;
        if (hasExplicitCanceller && !cancObj) {
            raiseRuntimeError("null canceller", loc);
            return;
        }

        auto group = makeGroupCtx();
        group->owner = owner;
        if (owner && owner->aux && !owner->aux->deferStack.empty()) group->shielded = true;

        if (cancObj) {
            std::lock_guard<GroupMutex> lock(g_groupMutex);
            int64_t& st = cancellerState(cancObj);
            if (st & (kCancelBound | kCancelClosed)) {
                raiseRuntimeError("canceller already bound", loc);
                return;
            }
            if (st & kCancelRequested) {
                st |= (kCancelBound | kCancelClosed);
                raiseCancelledOrTimeout(false, loc);
                return;
            }
            uint64_t tf = cancellerTimeoutField(cancObj);
            if (tf == 1) {
                // withTimeout(0)：截止时间在进入时已到期，不启动任何任务。
                st |= (kCancelRequested | kCancelBound | kCancelClosed);
                raiseCancelledOrTimeout(true, loc);
                return;
            }
            st |= kCancelBound;
            group->canceller = cancObj;
            group->cancellerRoot.reset(new Heap::Root(*g_heap, group->canceller));
            g_cancellers[cancObj] = group;
            if (tf > 1) {
                uint64_t ms = tf - 1;
                group->hasDeadline = true;
                group->deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
                std::weak_ptr<GroupCtx> weakGroup = group;
                auto slept = std::make_shared<bool>(false);
                try {
                if (!testFault("timer")) group->timerHandle = g_sched->submit([weakGroup, ms, slept]() -> Scheduler::Action {
                    if (!*slept) {
                        *slept = true;
                        return Scheduler::Action{Scheduler::Action::Sleep, std::chrono::milliseconds(ms)};
                    }
                    std::vector<Scheduler::Handle> toCancel;
                    {
                        std::lock_guard<GroupMutex> gLock(g_groupMutex);
                        if (auto g = weakGroup.lock()) {
                            if (!g->closed && !g->stopped) {
                                g->stopped = true;
                                g->timedOut = true;
                                if (g->canceller) cancellerState(g->canceller) |= kCancelRequested;
                                cancelGroupLocked(g, toCancel);
                            }
                        }
                    }
                    applyCancels(toCancel);
                    return Scheduler::Action{Scheduler::Action::Done};
                });
                } catch (...) { /* 先不管：等下面撤销完绑定，再统一上报错误 */ }
                if (!group->timerHandle) {
                    st &= ~kCancelBound;
                    g_cancellers.erase(cancObj);
                    group->cancellerRoot.reset();
                    group->canceller = nullptr;
                    reportRuntimeFailure(pending(), "deadline timer creation failed", loc);
                    return;
                }
            }
        }

        {
            std::shared_lock<GroupMutex> lock(g_groupMutex);
            if (owner) {
                addActiveGroup(owner, group);
                if (!group->shielded && Scheduler::currentTaskCancelledNow()) {
                    group->stopped = true;
                }
            }
        }
        out = new std::shared_ptr<GroupCtx>(std::move(group));
    });
    return out;
}

int cm_group_check(void* groupHandle) {
    if (!groupHandle) return 1;
    int stopped = 0;
    onSystem([&] {
        auto& group = *static_cast<std::shared_ptr<GroupCtx>*>(groupHandle);
        if (group->closed) {
            stopped = 0;
            return;
        }
        if (!group->hasDeadline.load(std::memory_order_acquire) &&
            !(!group->shielded && Scheduler::currentTaskCancelledNow())) {
            stopped = group->stopped.load(std::memory_order_acquire) ? 1 : 0;
            return;
        }
        std::vector<Scheduler::Handle> toCancel;
        {
            std::lock_guard<GroupMutex> lock(g_groupMutex);
            if (!group->shielded && Scheduler::currentTaskCancelledNow()) {
                cancelGroupLocked(group, toCancel);
            }
            stopped = checkGroupDeadlineLocked(group, toCancel) ? 1 : 0;
        }
        applyCancels(toCancel);
    });
    return stopped;
}

void cm_group_go(void* groupHandle, CmTaskFn fn, void* arg, const CmSrcLoc* createdAt) {
    if (!groupHandle) return;
    onSystem([&] {
        auto& group = *static_cast<std::shared_ptr<GroupCtx>*>(groupHandle);
        if (group->hasDeadline.load(std::memory_order_acquire)) {
            std::vector<Scheduler::Handle> toCancel;
            bool skip = false;
            {
                std::lock_guard<GroupMutex> lock(g_groupMutex);
                skip = checkGroupDeadlineLocked(group, toCancel);
            }
            applyCancels(toCancel);
            if (skip) return;
        } else if (group->stopped.load(std::memory_order_acquire)) {
            return;
        }
        spawnTaskInternal(fn, arg, group, false, createdAt);
    });
}

void* cm_group_go_scalar(void* groupHandle, CmTaskFn fn, void* argRecord,
                         uint64_t argBytes, const CmSrcLoc* createdAt) {
    if (!groupHandle) return nullptr;
    if (!argRecord || argBytes == 0 || argBytes > kScalarTaskInlineBytes)
        fatal("invalid scalar group task argument");
    void* token = nullptr;
    onSystem([&] {
        auto& group = *static_cast<std::shared_ptr<GroupCtx>*>(groupHandle);
        if (group->hasDeadline.load(std::memory_order_acquire)) {
            std::vector<Scheduler::Handle> toCancel;
            bool skip = false;
            {
                std::lock_guard<GroupMutex> lock(g_groupMutex);
                skip = checkGroupDeadlineLocked(group, toCancel);
            }
            applyCancels(toCancel);
            if (skip) return;
        } else if (group->stopped.load(std::memory_order_acquire)) {
            return;
        }
        TaskCtx* rawChild = nullptr;
        auto child = spawnTaskInternal(fn, nullptr, group, false, createdAt, false,
                                       argRecord, argBytes, &rawChild);
        token = rawChild ? rawChild : child.get();
    });
    return token;
}

uint64_t cm_group_result_scalar(void* token, uint64_t resultOffset, uint64_t resultSize) {
    if (!token || resultSize == 0) return 0;
    if (resultSize > sizeof(uint64_t)) fatal("invalid scalar group result size");
    TaskCtx* child = static_cast<TaskCtx*>(token);
    uint64_t bits = 0;
    std::memcpy(&bits, static_cast<unsigned char*>(child->arg) + resultOffset,
                static_cast<size_t>(resultSize));
    return bits;
}

void cm_group_wait(void* groupHandle) {
    if (!groupHandle) return;
    const std::shared_ptr<GroupCtx>& group = *static_cast<std::shared_ptr<GroupCtx>*>(groupHandle);
    waitGroupChildren(group);
    if (group->failure.empty() && !group->hasDeadline.load(std::memory_order_acquire) &&
        !group->canceller)
        return;
    onSystem([&] {
        std::vector<Scheduler::Handle> toCancel;
        PendingState groupFailure;
        const auto finish = [&] {
            checkGroupDeadlineLocked(group, toCancel);
            groupFailure.moveFrom(group->failure);
            if (groupFailure.hasRealError()) {
                closeGroupLocked(group, toCancel);
            }
        };
        if (group->hasDeadline.load(std::memory_order_acquire) || group->canceller) {
            std::lock_guard<GroupMutex> lock(g_groupMutex);
            finish();
        } else {
            std::shared_lock<GroupMutex> lock(g_groupMutex);
            finish();
        }
        applyCancels(toCancel);
        if (groupFailure.hasRealError()) {
            pending().mergeIncoming(groupFailure);
        }
    });
}

void cm_group_commit(void* groupHandle, const CmSrcLoc* loc) {
    if (!groupHandle) return;
    onSystem([&] {
        std::unique_ptr<std::shared_ptr<GroupCtx>> holder(
            static_cast<std::shared_ptr<GroupCtx>*>(groupHandle));
        std::shared_ptr<GroupCtx>& group = *holder;
        std::vector<Scheduler::Handle> toCancel;
        bool stopped = false;
        bool timedOut = false;
        bool outerCancelled = (!group->shielded && Scheduler::currentTaskCancelledNow());
        PendingState groupFailure;
        const auto finish = [&] {
            checkGroupDeadlineLocked(group, toCancel);
            groupFailure.moveFrom(group->failure);
            stopped = group->stopped;
            timedOut = group->timedOut;
            if (!stopped && !outerCancelled && !groupFailure.hasRealError()) {
                group->committed = true;
            }
            closeGroupLocked(group, toCancel);
        };
        if (group->hasDeadline.load(std::memory_order_acquire) || group->canceller) {
            std::lock_guard<GroupMutex> lock(g_groupMutex);
            finish();
        } else {
            std::shared_lock<GroupMutex> lock(g_groupMutex);
            finish();
        }
        applyCancels(toCancel);

        if (groupFailure.hasRealError()) {
            pending().mergeIncoming(groupFailure);
        } else if (outerCancelled && !group->canceller) {
            // 外层任务自身被取消，继续向外传播取消哨兵，由外层 await 边界产出异常。
            if (!pending().primary.exception) pending().primary.set(g_cancelSentinel);
        } else if (stopped || outerCancelled) {
            raiseCancelledOrTimeout(timedOut, loc);
        }
    });
}

void cm_group_abort(void* groupHandle) {
    if (!groupHandle) return;
    std::unique_ptr<std::shared_ptr<GroupCtx>> holder(
        static_cast<std::shared_ptr<GroupCtx>*>(groupHandle));
    std::shared_ptr<GroupCtx>& group = *holder;
    bool alreadyClosed = false;
    onSystem([&] {
        std::vector<Scheduler::Handle> toCancel;
        {
            std::lock_guard<GroupMutex> lock(g_groupMutex);
            alreadyClosed = group->closed;
            if (!alreadyClosed) cancelGroupLocked(group, toCancel);
        }
        applyCancels(toCancel);
    });
    if (!alreadyClosed && group) {
        waitGroupChildren(group);
    }
    onSystem([&] {
        std::vector<Scheduler::Handle> toCancel;
        PendingState groupFailure;
        {
            std::lock_guard<GroupMutex> lock(g_groupMutex);
            if (!group->closed) {
                groupFailure.moveFrom(group->failure);
                closeGroupLocked(group, toCancel);
            }
        }
        applyCancels(toCancel);
        if (groupFailure.hasRealError()) {
            pending().mergeIncoming(groupFailure);
        }
    });
}

void cm_canceller_cancel(void* canceller, const CmSrcLoc* loc) {
    onSystem([&] {
        if (!canceller) {
            raiseRuntimeError("null canceller", loc);
            return;
        }
        std::vector<Scheduler::Handle> toCancel;
        {
            std::lock_guard<GroupMutex> lock(g_groupMutex);
            int64_t& st = cancellerState(canceller);
            if (st & kCancelClosed) return; // 所绑定的 await 已结束：无操作
            st |= kCancelRequested;
            auto it = g_cancellers.find(canceller);
            if (it != g_cancellers.end()) {
                if (auto group = it->second.lock()) {
                    if (!group->closed && !group->stopped) {
                        group->stopped = true;
                        group->timedOut = false;
                        cancelGroupLocked(group, toCancel);
                    }
                }
            }
        }
        applyCancels(toCancel);
    });
}

// ---------------------------------------------------------------------------
// atomic 临界区与普通共享访问协调
// ---------------------------------------------------------------------------

void cm_atomic_begin(void) {
    onSystem([&] {
        TaskCtx* task = currentTask();
        if (!task) return;
        task->atEntry = false;
        if (!task->atomicRegion) task->atomicRegion.reset(new AtomicRegion());
        task->atomicRegion->resetRecords();
        task->atomicRegion->entered = false;
    });
}

void* cm_atomic_check_obj(void* obj, const CmSrcLoc* loc) {
    if (!obj) {
        onSystem([&] {
            if (TaskCtx* t = currentTask()) {
                if (t->atomicRegion) t->atomicRegion->resetRecords();
            }
            raiseRuntimeError("null atomic target", loc);
        });
        return nullptr;
    }
    onSystem([&] {
        if (TaskCtx* t = currentTask()) {
            if (t->atomicRegion) t->atomicRegion->pin(obj);
        }
    });
    return obj;
}

void* cm_atomic_load_path(void** slotAddr, const CmSrcLoc* loc) {
    void* val = nullptr;
    bool ok = runCoordinated(reinterpret_cast<uintptr_t>(slotAddr), [&] {
        val = g_heap ? g_heap->load(*slotAddr) : *slotAddr;
    });
    if (!ok) {
        onSystem([&] {
            if (TaskCtx* t = currentTask()) {
                if (t->atomicRegion) t->atomicRegion->resetRecords();
            }
        });
        return nullptr;
    }
    if (!val) {
        onSystem([&] {
            if (TaskCtx* t = currentTask()) {
                if (t->atomicRegion) t->atomicRegion->resetRecords();
            }
            raiseRuntimeError("null atomic target", loc);
        });
        return nullptr;
    }
    onSystem([&] {
        if (TaskCtx* t = currentTask()) {
            if (t->atomicRegion) {
                t->atomicRegion->paths.push_back({slotAddr, val});
                t->atomicRegion->pin(val);
            }
        }
    });
    return val;
}

void cm_atomic_target_scalar(void* slotAddr, uint32_t size) {
    size_t shard = atomicShardOf(reinterpret_cast<uintptr_t>(slotAddr));
    onSystem([&] {
        TaskCtx* t = currentTask();
        if (t && t->atomicRegion) {
            auto* reg = t->atomicRegion.get();
            std::array<uint64_t, 2> bits;
            {
                std::lock_guard<runtime::sync::SpinLock> guard(g_atomicShards[shard].lock);
                bits = readAtomicBits(slotAddr, size);
                if (size == sizeof(CmVar)) reg->pin(runtime::value::Value{bits[0],bits[1]}.reference());
            }
            {
                t->atomicRegion->preValues.push_back({slotAddr, size, bits});
                t->atomicRegion->targets.push_back(reinterpret_cast<AtomicDomain::Target>(slotAddr));
            }
        }
    });
}

void cm_atomic_target_array(void* arr, const CmSrcLoc* loc) {
    if (!arr) {
        onSystem([&] {
            if (TaskCtx* t = currentTask()) {
                if (t->atomicRegion) t->atomicRegion->resetRecords();
            }
            raiseRuntimeError("null atomic array target", loc);
        });
        return;
    }
    onSystem([&] {
        if (TaskCtx* t = currentTask()) {
            if (t->atomicRegion) {
                t->atomicRegion->pin(arr);
                t->atomicRegion->targets.push_back(arrayTarget(arr));
            }
        }
    });
}

void cm_atomic_target_array_slot(void** slotAddr, const CmSrcLoc* loc) {
    void* arr = cm_atomic_load_path(slotAddr, loc);
    if (!arr) return;
    onSystem([&] {
        if (TaskCtx* t = currentTask()) {
            if (t->atomicRegion) {
                t->atomicRegion->targets.push_back(arrayTarget(arr));
            }
        }
    });
}

int cm_atomic_enter(const CmSrcLoc* loc) {
    (void)loc;
    if (Scheduler::currentTaskCancelledNow()) {
        onSystem([&] {
            if (TaskCtx* t = currentTask()) {
                if (t->atomicRegion) t->atomicRegion->resetRecords();
            }
            pending().primary.set(g_cancelSentinel);
        });
        return -1;
    }

    AtomicDomain::Owner me = currentAtomicOwner();
    bool hasTargets = false;
    onSystem([&] {
        TaskCtx* t = currentTask();
        hasTargets = t && t->atomicRegion && !t->atomicRegion->targets.empty();
        if (hasTargets) g_activeAtomicCount.fetch_add(1, std::memory_order_release);
    });

    if (!hasTargets) {
        onSystem([&] {
            if (TaskCtx* t = currentTask()) {
                if (t->atomicRegion) t->atomicRegion->entered = true;
            }
        });
        return 1;
    }

    for (;;) {
        bool acquired = false;
        onSystem([&] {
            TaskCtx* t = currentTask();
            acquired = g_atomicDomain.acquire(me, t->atomicRegion->targets);
        });
        if (acquired) break;

        bool resumed = Scheduler::parkQuiet([me](std::function<void()> wake) {
            g_atomicDomain.watch(me, std::move(wake));
        });
        if (!resumed) {
            onSystem([&] {
                g_atomicDomain.cancel(me);
                g_atomicDomain.release(me);
                g_activeAtomicCount.fetch_sub(1, std::memory_order_release);
                if (TaskCtx* t = currentTask()) {
                    if (t->atomicRegion) t->atomicRegion->resetRecords();
                }
                pending().primary.set(g_cancelSentinel);
            });
            return -1;
        }
    }

    // 已取得全部目标独占权：排空对应分片上正在执行的极短普通读写，随后重验路径与标量前置值。
    int outcome = 1;
    onSystem([&] {
        TaskCtx* t = currentTask();
        AtomicRegion* reg = t ? t->atomicRegion.get() : nullptr;
        if (!reg) return;

        uint64_t shardMask = 0;
        for (auto target : reg->targets) shardMask |= (uint64_t{1} << atomicShardOf(target));
        for (const auto& p : reg->paths) shardMask |= (uint64_t{1} << atomicShardOf(reinterpret_cast<uintptr_t>(p.slotAddr)));
        const auto drainShards = [shardMask] {
            for (size_t s = 0; s < kAtomicShards; ++s) {
                if ((shardMask >> s) & 1) {
                    std::lock_guard<runtime::sync::SpinLock> drain(g_atomicShards[s].lock);
                }
            }
        };
        const auto scalarValuesMatch = [reg] {
            for (const auto& pv : reg->preValues) {
                if (readAtomicBits(pv.slotAddr, pv.size) != pv.preBits) return false;
            }
            return true;
        };
        drainShards();

        bool valid = true;
        for (const auto& p : reg->paths) {
            void* cur = g_heap ? g_heap->load(*p.slotAddr) : *p.slotAddr;
            if (cur != p.observed) { valid = false; break; }
        }
        valid = valid && scalarValuesMatch();
        if (!valid && reg->paths.empty()) {
            // 这个 G 挂起期间，直接槽位和任务私有数组的身份（指向）不会变，
            // 可能变的只有标量值。所以可以放心释放所有权、重新读一遍值，
            // 再凭保留的位置在各队列里原地重新占位。
            try {
                g_atomicDomain.release(me, true);
                for (auto& pv : reg->preValues) {
                    const size_t shard = atomicShardOf(reinterpret_cast<uintptr_t>(pv.slotAddr));
                    std::lock_guard<runtime::sync::SpinLock> guard(g_atomicShards[shard].lock);
                    pv.preBits = readAtomicBits(pv.slotAddr, pv.size);
                    if (pv.size == sizeof(CmVar)) reg->pin(runtime::value::Value{pv.preBits[0],pv.preBits[1]}.reference());
                }
                if (!g_atomicDomain.acquire(me, reg->targets))
                    throw std::logic_error("atomic retry lost its reserved position");
            } catch (...) {
                g_atomicDomain.cancel(me);
                g_atomicDomain.release(me);
                g_activeAtomicCount.fetch_sub(1, std::memory_order_release);
                reg->resetRecords();
                throw;
            }
            drainShards();
            valid = scalarValuesMatch();
        }
        if (!valid) {
            g_atomicDomain.release(me);
            g_activeAtomicCount.fetch_sub(1, std::memory_order_release);
            reg->resetRecords();
            outcome = 0;
            return;
        }
        reg->entered = true;
    });
    return outcome;
}

void cm_atomic_leave(void) {
    onSystem([&] {
        TaskCtx* t = currentTask();
        if (!t || !t->atomicRegion) return;
        AtomicRegion* reg = t->atomicRegion.get();
        if (reg->entered && !reg->targets.empty()) {
            g_atomicDomain.release(currentAtomicOwner());
            g_activeAtomicCount.fetch_sub(1, std::memory_order_release);
        }
        reg->entered = false;
        reg->resetRecords();
    });
}

void cm_shared_read(const void* addr, void* outBuf, uint32_t size, int isRef) {
    runCoordinated(reinterpret_cast<uintptr_t>(addr), [&] {
        rawReadSlot(addr, outBuf, size, isRef);
    });
}

void cm_shared_write(void* addr, const void* inBuf, uint32_t size, int isRef, const CmSrcLoc* loc) {
    bool illegalPathWrite = false;
    onSystem([&] {
        TaskCtx* t = currentTask();
        if (t && t->atomicRegion && t->atomicRegion->entered) {
            for (const auto& p : t->atomicRegion->paths) {
                if (reinterpret_cast<void*>(p.slotAddr) == addr) {
                    illegalPathWrite = true;
                    raiseRuntimeError("cannot modify atomic target path", loc);
                    break;
                }
            }
        }
    });
    if (illegalPathWrite) return;

    runCoordinated(reinterpret_cast<uintptr_t>(addr), [&] {
        rawWriteSlot(addr, inBuf, size, isRef);
    });
}

int64_t cm_shared_array_len(void* arr, int isCap, const CmSrcLoc* loc) {
    if (!arr) { cm_panic(CM_ERR_NULL_REF, loc); return 0; }
    int64_t out = 0;
    runCoordinated(arrayTarget(arr), [&] {
        auto* a = static_cast<ArrayObject*>(arr);
        out = isCap ? a->capacity : a->length;
    });
    return out;
}

// 下标读直接取 data[index]，不按 length 合成零值。
void cm_shared_array_read(void* arr, int64_t index, void* outBuf, uint32_t elemSize, int isRef, const CmSrcLoc* loc) {
    if (!arr) { cm_panic(CM_ERR_NULL_REF, loc); return; }
    runCoordinated(arrayTarget(arr), [&] {
        auto* a = static_cast<ArrayObject*>(arr);
        const char* elemPtr = static_cast<const char*>(a->data) + static_cast<uint64_t>(index) * elemSize;
        rawReadSlot(elemPtr, outBuf, elemSize, isRef);
    });
}

// 写入必须在容量以内；写到长度及之后会把长度扩到 index + 1。
void cm_shared_array_write(void* arr, int64_t index, const void* inBuf, uint32_t elemSize, int isRef, const CmSrcLoc* loc) {
    if (!arr) { cm_panic(CM_ERR_NULL_REF, loc); return; }
    bool oob = false;
    bool ok = runCoordinated(arrayTarget(arr), [&] {
        auto* a = static_cast<ArrayObject*>(arr);
        if (index < 0 || index >= a->capacity) { oob = true; return; }
        const bool fixed = (__atomic_load_n(&a->identity, __ATOMIC_RELAXED) & kArrayFixed) != 0;
        if (fixed && index >= a->length) { oob = true; return; }
        char* elemPtr = static_cast<char*>(a->data) + static_cast<uint64_t>(index) * elemSize;
        rawWriteSlot(elemPtr, inBuf, elemSize, isRef);
        if (!fixed && index >= a->length) a->length = index + 1;
    });
    if (ok && oob) cm_panic(CM_ERR_BOUNDS, loc);
}

// Synchronous foreign calls use native temporary buffers, never expose managed
// array headers/storage to C, and retain atomic ownership until copy-back.
int64_t cm_ffi_errno(void) {
    if (auto* task = currentTask()) return task->ffiErrno;
    return 0;
}

void cm_ffi_call(CmFfiThunk thunk, uint64_t* packed,
                 int count, uint64_t arrayMask, const CmSrcLoc* loc) {
    struct CallState {
        std::vector<uint64_t> slots;
        std::vector<ArrayObject*> arrays;
        std::vector<void*> buffers;
        std::vector<size_t> lengths;
        int savedErrno = 0;
        ~CallState() { for (void* buffer : buffers) std::free(buffer); }
    };
    CallState* state = nullptr;
    onSystem([&] {
        auto* task = currentTask();
        if (!task || count < 0 || count > 32 || !thunk || !packed) {
            raiseRuntimeError("invalid foreign call", loc); return;
        }
        if (arrayMask && task->atomicRegion && task->atomicRegion->entered) {
            raiseRuntimeError("extern char[] cannot be borrowed inside atomic", loc); return;
        }
        std::unique_ptr<CallState> created(new CallState());
        created->slots.assign(packed, packed + count + 1);
        for (int i = 0; i < count; ++i) {
            if (!(arrayMask & (uint64_t{1} << i))) continue;
            auto* arr = reinterpret_cast<ArrayObject*>(packed[i + 1]);
            if (!arr) { raiseRuntimeError("null extern array; use an empty char[]", loc); return; }
            if (std::find(created->arrays.begin(), created->arrays.end(), arr) != created->arrays.end()) {
                raiseRuntimeError("overlapping extern array arguments", loc); return;
            }
            created->arrays.push_back(arr);
        }
        state = created.release();
    });
    if (!state) return;
    bool entered = false;
    if (arrayMask) {
        cm_atomic_begin();
        for (auto* arr : state->arrays) cm_atomic_target_array(arr, loc);
        if (!pending().primary.exception) entered = cm_atomic_enter(loc) == 1;
        if (!entered) {
            cm_atomic_leave();
            onSystem([&] { delete state; });
            return;
        }
    }
    onSystem([&] {
        // atomic admission drained ordinary accesses; all array readers/writers
        // use the shared access path in programs containing extern declarations.
        size_t index = 0;
        for (int i = 0; i < count; ++i) {
            if (!(arrayMask & (uint64_t{1} << i))) continue;
            auto* arr = state->arrays[index++];
            if (arr->length < 0 || arr->capacity < arr->length || (arr->length && !arr->data))
                throw std::runtime_error("invalid extern array storage");
            size_t length = static_cast<size_t>(arr->length);
            for (size_t previous = 0; previous + 1 < index; ++previous) {
                auto* other = state->arrays[previous];
                uintptr_t a = reinterpret_cast<uintptr_t>(arr->data);
                uintptr_t b = reinterpret_cast<uintptr_t>(other->data);
                if (length && other->length && (a <= b ? b - a < length : a - b < static_cast<size_t>(other->length)))
                    throw std::runtime_error("overlapping extern array storage");
            }
            void* buffer = length ? std::malloc(length) : nullptr;
            if (length && !buffer) throw std::bad_alloc();
            try { state->buffers.push_back(buffer); }
            catch (...) { std::free(buffer); throw; }
            state->lengths.push_back(length);
            if (length) std::memcpy(buffer, arr->data, length);
            state->slots[i + 1] = reinterpret_cast<uintptr_t>(buffer);
        }
        invokeGeneratedFfiThunk(thunk, state->slots.data());
        state->savedErrno = errno; // before copy-back, allocation or scheduling
        currentTask()->ffiErrno = state->savedErrno;
        for (size_t i = 0; i < state->arrays.size(); ++i) {
            if (state->lengths[i]) std::memcpy(state->arrays[i]->data, state->buffers[i], state->lengths[i]);
        }
        packed[0] = state->slots[0];
    });
    if (entered) cm_atomic_leave();
    onSystem([&] { delete state; });
}

void cm_var_root_register(CmVar* slot) {
    onSystem([&] { g_heap->registerValueRoot(reinterpret_cast<runtime::value::Value*>(slot)); });
}
void cm_var_load(CmVar* out, const CmVar* slot) {
    assertNativeOutput(out, "cm_var_load");
    runCoordinated(reinterpret_cast<uintptr_t>(slot),[&] { rawReadSlot(slot,out,sizeof(CmVar),3); });
}
void cm_var_store(CmVar* slot, uint64_t tag, uint64_t payload) {
    CmVar value{tag,payload};
    cm_shared_write(slot,&value,sizeof(CmVar),3,nullptr);
}
// 整程序没有 atomic/extern 时，var 槽不可能参与 atomic 目标协调；仍保留 GC
// 写屏障和 16 字节槽的 SlotAccess 一致性，只跳过 shared_write 的分片锁和
// atomic 域检查。
void cm_var_store_noatomic(CmVar* slot, uint64_t tag, uint64_t payload) {
    runtime::value::Value next{tag,payload};
    if (runtime::value::SlotAccess::exchangeIfNoReferences(
            reinterpret_cast<runtime::value::Value*>(slot), next))
        return;
    CmVar value{tag,payload};
    onSystem([&] { rawWriteSlot(slot,&value,sizeof(CmVar),3); });
}
// 长度词的符号位表示「整段都是 ASCII」。空串保持 0。调用方传来的长度是去掉标记后的字节数。
static int64_t tagStringLen(const uint8_t* data, int64_t n) {
    if (n <= 0) return 0;
    for (int64_t i = 0; i < n; ++i) if (data[i] >= 0x80) return n;
    return n | (int64_t(1) << 63);
}

void cm_var_box_string(CmVar* out, const uint8_t* data, int64_t length) {
    assertNativeOutput(out, "cm_var_box_string");
    onSystem([&] {
        runtime::value::Value value;
        if (length <= 14) value = runtime::value::Value::shortString(data,static_cast<size_t>(length));
        else {
            static const uint8_t refs[] = {1};
            static const CmTypeDesc descriptor{2,0,refs};
            void* object = cm_alloc(sizeof(CmStr),&descriptor);
            if (pending().hasRealError()) return;
            auto* text = static_cast<CmStr*>(object);
            cm_store_ref(reinterpret_cast<void**>(const_cast<uint8_t**>(&text->data)),const_cast<uint8_t*>(data));
            text->length = tagStringLen(data, length);
            value = runtime::value::Value::reference(runtime::value::Kind::String,object);
        }
        std::memcpy(out,&value,sizeof(value));
    });
}
void cm_var_unbox_string(CmStr* out, uint64_t tag, uint64_t payload, const CmSrcLoc* loc) {
    assertNativeOutput(out, "cm_var_unbox_string");
    onSystem([&] {
    runtime::value::Value value{tag,payload};
    if (value.kind() != runtime::value::Kind::String) { cm_panic(CM_ERR_VAR_TYPE,loc); return; }
    if (value.hasReference()) {
        auto* text = static_cast<const CmStr*>(value.reference());
        *out = *text;
    } else {
        uint8_t bytes[14];
        size_t length = value.copyShortString(bytes);
        cm_str_dup(out,bytes,static_cast<int64_t>(length));
    }
    });
}

namespace {

// 动态对象：插入序向量 + 线性查找。字段值为完整 CmVar（引用类需 GC 扫描）。
struct DynEntry {
    uint8_t* key = nullptr;
    int64_t keyLen = 0;
    CmVar value{};
};
struct DynObject {
    DynEntry* entries = nullptr;
    int64_t length = 0;
    int64_t capacity = 0;
};

bool dynKeyEq(const DynEntry& e, const uint8_t* key, int64_t keyLen) {
    return e.key && e.keyLen == keyLen &&
           (keyLen == 0 || std::memcmp(e.key, key, static_cast<size_t>(keyLen)) == 0);
}

void scanDynObject(void* obj, void*, uint32_t, uint32_t, uint32_t,
                   void* visitCtx, Heap::RawVisitor visit) {
    auto* d = static_cast<DynObject*>(obj);
    if (!d || !d->entries) return;
    visit(visitCtx, d->entries);
    for (int64_t i = 0; i < d->length; ++i) {
        DynEntry& e = d->entries[i];
        if (e.key) visit(visitCtx, e.key);
        runtime::value::Value v{e.value.tag, e.value.payload};
        if (v.hasReference() && v.reference()) visit(visitCtx, v.reference());
    }
}

int64_t dynFind(DynObject* d, const uint8_t* key, int64_t keyLen) {
    for (int64_t i = 0; i < d->length; ++i)
        if (dynKeyEq(d->entries[i], key, keyLen)) return i;
    return -1;
}

void dynEnsure(DynObject* d, int64_t need) {
    if (d->capacity >= need) return;
    int64_t cap = d->capacity ? d->capacity * 2 : 4;
    while (cap < need) cap *= 2;
    RootSet freshRoot;
    freshRoot.add(nullptr);
    g_heap->allocateIntoSpec(freshRoot.slot(0),
                             static_cast<size_t>(cap) * sizeof(DynEntry), nullptr);
    auto* fresh = static_cast<DynEntry*>(freshRoot.get(0));
    if (d->entries && d->length)
        std::memcpy(fresh, d->entries, static_cast<size_t>(d->length) * sizeof(DynEntry));
    // entries 是堆引用槽；新块可能替代旧块，必须经过写屏障。
    g_heap->store(reinterpret_cast<void*&>(d->entries), fresh);
    d->capacity = cap;
    freshRoot.release();
}

// 整数标签的载荷已经是位型，直接取，不经 double。
// 有符号与无符号都按二进制补码解释，和装箱时写入的 64 位载荷一致。
bool integerPayload(const runtime::value::Value& v, int64_t& bits) {
    using K = runtime::value::Kind;
    switch (v.kind()) {
        case K::Bool: case K::Char: case K::Wchar:
        case K::I8: case K::U8: case K::I16: case K::U16:
        case K::I32: case K::U32: case K::I64: case K::U64:
            bits = static_cast<int64_t>(v.payload);
            return true;
        default:
            return false;
    }
}

double varAsNumber(const runtime::value::Value& v, bool& ok) {
    ok = true;
    using K = runtime::value::Kind;
    switch (v.kind()) {
        case K::Bool: case K::Char: case K::Wchar:
        case K::I8: case K::U8: case K::I16: case K::U16:
        case K::I32: case K::U32: case K::I64: case K::U64:
            return static_cast<double>(static_cast<int64_t>(v.payload));
        case K::F32: {
            uint32_t bits = static_cast<uint32_t>(v.payload);
            float f;
            std::memcpy(&f, &bits, sizeof(f));
            return static_cast<double>(f);
        }
        case K::F64: {
            double d;
            std::memcpy(&d, &v.payload, sizeof(d));
            return d;
        }
        default:
            ok = false;
            return 0;
    }
}

} // namespace

void* cm_dyn_new(void) {
    void* out = nullptr;
    onSystem([&] {
        out = g_heap->allocateLean(sizeof(DynObject), &scanDynObject, nullptr);
    });
    return out;
}

void cm_dyn_set(void* obj, const uint8_t* key, int64_t keyLen, uint64_t tag, uint64_t payload) {
    RootSet roots;
    onSystem([&] {
        auto* d = static_cast<DynObject*>(obj);
        if (!d || !key || keyLen < 0) return;
        runtime::value::Value incoming;
        incoming.meta = tag;
        incoming.payload = payload;
        roots.add(obj);
        roots.add(incoming.hasReference() ? incoming.reference() : nullptr);
        roots.add(nullptr); // 新 key 内存
        int64_t at = dynFind(d, key, keyLen);
        if (at >= 0) {
            g_heap->storeValue(reinterpret_cast<runtime::value::Value*>(&d->entries[at].value),
                               incoming);
            return;
        }
        dynEnsure(d, d->length + 1);
        g_heap->allocateIntoSpec(roots.slot(2),
                                 static_cast<size_t>(keyLen ? keyLen : 1), nullptr);
        void* keyMemory = roots.get(2);
        if (keyLen) std::memcpy(keyMemory, key, static_cast<size_t>(keyLen));
        // 长度最后才增加，避免并发 GC 把半初始化的 entry 当成完整字段扫描。
        DynEntry& e = d->entries[d->length];
        g_heap->store(reinterpret_cast<void*&>(e.key), keyMemory);
        e.keyLen = keyLen;
        g_heap->storeValue(reinterpret_cast<runtime::value::Value*>(&e.value), incoming);
        ++d->length;
    });
    onSystem([&] { roots.release(); });
}

void cm_dyn_get(CmVar* out, void* obj, const uint8_t* key, int64_t keyLen, const CmSrcLoc* loc) {
    assertNativeOutput(out, "cm_dyn_get");
    onSystem([&] {
        auto* d = static_cast<DynObject*>(obj);
        if (!d || !out) { cm_panic(CM_ERR_NULL_REF, loc); return; }
        int64_t at = dynFind(d, key, keyLen);
        if (at < 0) { cm_panic(CM_ERR_VAR_TYPE, loc); return; } // 缺失字段
        *out = d->entries[at].value;
    });
}

void cm_dyn_remove(void* obj, const uint8_t* key, int64_t keyLen) {
    onSystem([&] {
        auto* d = static_cast<DynObject*>(obj);
        if (!d) return;
        int64_t at = dynFind(d, key, keyLen);
        if (at < 0) return;
        for (int64_t i = at + 1; i < d->length; ++i) {
            DynEntry& src = d->entries[i];
            DynEntry& dst = d->entries[i - 1];
            g_heap->store(reinterpret_cast<void*&>(dst.key), src.key);
            dst.keyLen = src.keyLen;
            runtime::value::Value v{src.value.tag, src.value.payload};
            g_heap->storeValue(reinterpret_cast<runtime::value::Value*>(&dst.value), v);
        }
        --d->length;
    });
}

void* cm_dyn_keys(void* obj) {
    void* result = nullptr;
    onSystem([&] {
        auto* d = static_cast<DynObject*>(obj);
        static const uint8_t strBits[] = {1};
        static const CmTypeDesc strElem{1, 0, strBits}; // CmStr：word0 是指针
        static const uint8_t arrBits[] = {1};
        static const CmTypeDesc arrDesc{4, 0, arrBits};
        const int64_t n = d ? d->length : 0;
        const uint64_t count = static_cast<uint64_t>(n > 0 ? n : 1);
        RootSet roots;
        roots.add(d);
        roots.add(nullptr); // 新 ArrayObject 头
        roots.add(nullptr); // 新 CmStr 数组数据
        heapAllocateObjectInto(roots.slot(1), sizeof(ArrayObject), &arrDesc);
        heapAllocateArrayInto(roots.slot(2), static_cast<size_t>(count * sizeof(CmStr)),
                              sizeof(CmStr), count, &strElem);
        auto* a = static_cast<ArrayObject*>(roots.get(1));
        void* hdr = roots.get(1);
        void* data = roots.get(2);
        g_heap->store(reinterpret_cast<void*&>(a->data), data);
        a->length = n;
        a->capacity = n;
        auto* slots = static_cast<CmStr*>(data);
        for (int64_t i = 0; i < n; ++i) {
            CmStr tmp{};
            cm_str_dup(&tmp, d->entries[i].key, d->entries[i].keyLen);
            g_heap->storeRaw(const_cast<void*>(static_cast<const void*>(&slots[i].data)),
                             const_cast<uint8_t*>(tmp.data));
            slots[i].length = tmp.length;
        }
        result = hdr;
        roots.release();
    });
    return result;
}

void* cm_dyn_values(void* obj) {
    void* result = nullptr;
    onSystem([&] {
        auto* d = static_cast<DynObject*>(obj);
        // var 元素：两个字。reserved 最低位表示后面还有条件引用位图，
        // 位图第 0 位标在 tag 字上，引用类载荷才进 GC。
        static const uint8_t varBits[] = {0, 1};
        static const CmTypeDesc varElem{2, 1, varBits};
        static const uint8_t arrBits[] = {1};
        static const CmTypeDesc arrDesc{4, 0, arrBits};
        const int64_t n = d ? d->length : 0;
        const uint64_t count = static_cast<uint64_t>(n > 0 ? n : 1);
        RootSet roots;
        roots.add(d);
        roots.add(nullptr); // 新 ArrayObject 头
        roots.add(nullptr); // 新 CmVar 数组数据
        heapAllocateObjectInto(roots.slot(1), sizeof(ArrayObject), &arrDesc);
        heapAllocateArrayInto(roots.slot(2), static_cast<size_t>(count * sizeof(CmVar)),
                              sizeof(CmVar), count, &varElem);
        auto* a = static_cast<ArrayObject*>(roots.get(1));
        void* hdr = roots.get(1);
        void* data = roots.get(2);
        g_heap->store(reinterpret_cast<void*&>(a->data), data);
        a->length = n;
        a->capacity = n;
        auto* slots = static_cast<CmVar*>(data);
        for (int64_t i = 0; i < n; ++i) {
            runtime::value::Value v{d->entries[i].value.tag, d->entries[i].value.payload};
            g_heap->storeValue(reinterpret_cast<runtime::value::Value*>(&slots[i]), v);
        }
        result = hdr;
        roots.release();
    });
    return result;
}

void cm_var_binop(CmVar* out, uint64_t ltag, uint64_t lpay, uint64_t rtag, uint64_t rpay,
                  int32_t op, const CmSrcLoc* loc) {
    assertNativeOutput(out, "cm_var_binop");
    // 不切系统栈：这里只有标签判断、数值运算和字符串比较，没有分配、锁或 stdio。
    // 类型错误仍由 cm_panic 自己切到系统栈再报告。
    if (!out) return;
    runtime::value::Value L{ltag, lpay}, R{rtag, rpay};
    if (op >= 10 && op <= 15) {
        using K = runtime::value::Kind;
        const K lk = L.kind();
        const K rk = R.kind();
        const bool equality = op == 14 || op == 15;
        auto storeBool = [&](bool bit) {
            *out = CmVar{static_cast<uint64_t>(CM_VAR_BOOL), bit ? 1ull : 0ull};
        };
        auto stringView = [](const runtime::value::Value& v, const uint8_t*& data, int64_t& length,
                             uint8_t buf[14]) {
            using Rep = runtime::value::Representation;
            if (v.representation() == Rep::ShortString) {
                length = static_cast<int64_t>(v.copyShortString(buf));
                data = length > 0 ? buf : nullptr;
                return true;
            }
            if (v.hasReference()) {
                auto* text = static_cast<const CmStr*>(v.reference());
                const int64_t n = text ? untagStringLen(text->length) : 0;
                if (n <= 0) {
                    data = nullptr;
                    length = 0;
                    return true;
                }
                data = text->data;
                length = n;
                return true;
            }
            data = nullptr;
            length = 0;
            return false;
        };
        if (lk == K::String && rk == K::String) {
            uint8_t lb[14], rb[14];
            const uint8_t *ld = nullptr, *rd = nullptr;
            int64_t ln = 0, rn = 0;
            if (!stringView(L, ld, ln, lb) || !stringView(R, rd, rn, rb)) {
                cm_panic(CM_ERR_VAR_TYPE, loc);
                return;
            }
            const int cmp = cm_str_cmp(ld, ln, rd, rn);
            bool bit = false;
            switch (op) {
                case 10: bit = cmp < 0; break;
                case 11: bit = cmp <= 0; break;
                case 12: bit = cmp > 0; break;
                case 13: bit = cmp >= 0; break;
                case 14: bit = cmp == 0; break;
                default: bit = cmp != 0; break;
            }
            storeBool(bit);
            return;
        }
        if (equality && lk == rk && (lk == K::Null || lk == K::Object || lk == K::Array)) {
            const bool same = lk == K::Null || L.payload == R.payload;
            storeBool(op == 14 ? same : !same);
            return;
        }
        // null 字面量装进 var 后是 Null。空对象、空数组引用标签不同，但同样没有指向。
        if (equality) {
            auto nullRef = [](const runtime::value::Value& v, K k) {
                return k == K::Null ||
                       ((k == K::Object || k == K::Array) && v.payload == 0);
            };
            if (nullRef(L, lk) && nullRef(R, rk)) {
                storeBool(op == 14);
                return;
            }
        }
        const auto kn = [](K k) {
            const auto n = static_cast<uint8_t>(k);
            return n >= static_cast<uint8_t>(K::Bool) && n <= static_cast<uint8_t>(K::F64);
        };
        if (!kn(lk) || !kn(rk)) {
            // 种类对不上：相等比较为假，大小比较没有顺序。
            if (equality) {
                storeBool(op == 15);
                return;
            }
            cm_panic(CM_ERR_VAR_TYPE, loc);
            return;
        }
    }
    // 原始宽度只用来读出数值。真正的运算类型在后面按 C 的整数提升再选。
    struct VarInt {
        int bits = 0;
        bool uns = false;
        uint8_t tag = 0;
        bool ok = false;
    };
    auto asInt = [](runtime::value::Kind k) -> VarInt {
        using K = runtime::value::Kind;
        switch (k) {
            case K::Bool: case K::Char: case K::I8: return {8, false, CM_VAR_I8, true};
            case K::U8: return {8, true, CM_VAR_U8, true};
            case K::I16: return {16, false, CM_VAR_I16, true};
            case K::U16: return {16, true, CM_VAR_U16, true};
            case K::I32: return {32, false, CM_VAR_I32, true};
            case K::U32: return {32, true, CM_VAR_U32, true};
            case K::I64: return {64, false, CM_VAR_I64, true};
            case K::U64: return {64, true, CM_VAR_U64, true};
            default: return {};
        }
    };
    // bool、char、int8、uint8、int16、uint16 先提升成 int。int 及以上保持原类型。
    auto promote = [](runtime::value::Kind k) -> VarInt {
        using K = runtime::value::Kind;
        switch (k) {
            case K::Bool: case K::Char:
            case K::I8: case K::U8: case K::I16: case K::U16:
            case K::I32:
                return {32, false, CM_VAR_I32, true};
            case K::U32: return {32, true, CM_VAR_U32, true};
            case K::I64: return {64, false, CM_VAR_I64, true};
            case K::U64: return {64, true, CM_VAR_U64, true};
            default: return {};
        }
    };
    // 提升之后的通常算术转换。无符号等级不低于有符号时用无符号；
    // int64 装得下全部 uint，所以 int64 配 uint 仍是 int64。
    auto usual = [](VarInt a, VarInt b) -> VarInt {
        if (a.bits == b.bits && a.uns == b.uns) return a;
        if (a.uns == b.uns) return a.bits >= b.bits ? a : b;
        const VarInt u = a.uns ? a : b;
        const VarInt s = a.uns ? b : a;
        if (u.bits >= s.bits) return u;
        if (s.bits == 64 && u.bits <= 32) return s;
        return {64, true, CM_VAR_U64, true};
    };
    const VarInt ls = asInt(L.kind());
    const VarInt rs = asInt(R.kind());
    const bool useFloat = L.kind() == runtime::value::Kind::F32 ||
                          L.kind() == runtime::value::Kind::F64 ||
                          R.kind() == runtime::value::Kind::F32 ||
                          R.kind() == runtime::value::Kind::F64;
    if (useFloat) {
        if (!ls.ok && L.kind() != runtime::value::Kind::F32 && L.kind() != runtime::value::Kind::F64) {
            cm_panic(CM_ERR_VAR_TYPE, loc);
            return;
        }
        if (!rs.ok && R.kind() != runtime::value::Kind::F32 && R.kind() != runtime::value::Kind::F64) {
            cm_panic(CM_ERR_VAR_TYPE, loc);
            return;
        }
        const bool asDouble = L.kind() == runtime::value::Kind::F64 ||
                              R.kind() == runtime::value::Kind::F64;
        auto asFloat = [](const runtime::value::Value& v, const VarInt& spec, bool wide, bool& ok) -> double {
            using K = runtime::value::Kind;
            ok = true;
            if (v.kind() == K::F64) {
                double d;
                std::memcpy(&d, &v.payload, sizeof(d));
                return d;
            }
            if (v.kind() == K::F32) {
                uint32_t bits = static_cast<uint32_t>(v.payload);
                float f;
                std::memcpy(&f, &bits, sizeof(f));
                return wide ? static_cast<double>(f) : f;
            }
            if (!spec.ok) { ok = false; return 0; }
            if (wide) {
                return spec.uns ? static_cast<double>(v.payload)
                                : static_cast<double>(static_cast<int64_t>(v.payload));
            }
            return spec.uns ? static_cast<float>(v.payload)
                            : static_cast<float>(static_cast<int64_t>(v.payload));
        };
        bool lok = false, rok = false;
        const double ld = asFloat(L, ls, true, lok);
        const double rd = asFloat(R, rs, true, rok);
        if (!lok || !rok) { cm_panic(CM_ERR_VAR_TYPE, loc); return; }
        const float lf = static_cast<float>(asFloat(L, ls, false, lok));
        const float rf = static_cast<float>(asFloat(R, rs, false, rok));
        if (op >= 10 && op <= 15) {
            bool bit = false;
            if (asDouble) {
                switch (op) {
                    case 10: bit = ld < rd; break;
                    case 11: bit = ld <= rd; break;
                    case 12: bit = ld > rd; break;
                    case 13: bit = ld >= rd; break;
                    case 14: bit = ld == rd; break;
                    default: bit = ld != rd; break;
                }
            } else {
                switch (op) {
                    case 10: bit = lf < rf; break;
                    case 11: bit = lf <= rf; break;
                    case 12: bit = lf > rf; break;
                    case 13: bit = lf >= rf; break;
                    case 14: bit = lf == rf; break;
                    default: bit = lf != rf; break;
                }
            }
            *out = CmVar{static_cast<uint64_t>(CM_VAR_BOOL), bit ? 1ull : 0ull};
            return;
        }
        if (asDouble) {
            double r = 0;
            switch (op) {
                case 0: r = ld + rd; break;
                case 1: r = ld - rd; break;
                case 2: r = ld * rd; break;
                case 3: r = rd == 0.0 ? 0.0 : ld / rd; break;
                default: cm_panic(CM_ERR_VAR_TYPE, loc); return;
            }
            uint64_t bits = 0;
            std::memcpy(&bits, &r, sizeof(bits));
            *out = CmVar{static_cast<uint64_t>(CM_VAR_F64), bits};
            return;
        }
        float r = 0;
        switch (op) {
            case 0: r = lf + rf; break;
            case 1: r = lf - rf; break;
            case 2: r = lf * rf; break;
            case 3: r = rf == 0.f ? 0.f : lf / rf; break;
            default: cm_panic(CM_ERR_VAR_TYPE, loc); return;
        }
        uint32_t bits = 0;
        std::memcpy(&bits, &r, sizeof(bits));
        *out = CmVar{static_cast<uint64_t>(CM_VAR_F32), bits};
        return;
    }
    if (L.kind() == runtime::value::Kind::Wchar || R.kind() == runtime::value::Kind::Wchar) {
        // wchar 不参与算术和移位。比较只接受 wchar 与 wchar、char。
        if (op < 10 || op > 15) {
            cm_panic(CM_ERR_VAR_TYPE, loc);
            return;
        }
        const auto charish = [](runtime::value::Kind k) {
            return k == runtime::value::Kind::Wchar || k == runtime::value::Kind::Char;
        };
        if (!charish(L.kind()) || !charish(R.kind())) {
            cm_panic(CM_ERR_VAR_TYPE, loc);
            return;
        }
        const auto low32 = [](const runtime::value::Value& v) -> uint32_t {
            if (v.kind() == runtime::value::Kind::Char) {
                return static_cast<uint32_t>(static_cast<int32_t>(
                    static_cast<int8_t>(static_cast<uint8_t>(v.payload))));
            }
            return static_cast<uint32_t>(v.payload);
        };
        const uint32_t luw = low32(L);
        const uint32_t ruw = low32(R);
        const bool bothWchar = L.kind() == runtime::value::Kind::Wchar &&
                               R.kind() == runtime::value::Kind::Wchar;
        bool bit = false;
        if (bothWchar) {
            switch (op) {
                case 10: bit = luw < ruw; break;
                case 11: bit = luw <= ruw; break;
                case 12: bit = luw > ruw; break;
                case 13: bit = luw >= ruw; break;
                case 14: bit = luw == ruw; break;
                default: bit = luw != ruw; break;
            }
        } else {
            const int32_t a = static_cast<int32_t>(luw);
            const int32_t b = static_cast<int32_t>(ruw);
            switch (op) {
                case 10: bit = a < b; break;
                case 11: bit = a <= b; break;
                case 12: bit = a > b; break;
                case 13: bit = a >= b; break;
                case 14: bit = a == b; break;
                default: bit = a != b; break;
            }
        }
        *out = CmVar{static_cast<uint64_t>(CM_VAR_BOOL), bit ? 1ull : 0ull};
        return;
    }
    if (!ls.ok || !rs.ok) {
        cm_panic(CM_ERR_VAR_TYPE, loc);
        return;
    }
    const VarInt lp = promote(L.kind());
    const VarInt rp = promote(R.kind());
    if (!lp.ok || !rp.ok) {
        cm_panic(CM_ERR_VAR_TYPE, loc);
        return;
    }
    // 移位结果只看提升后的左边。其余运算做通常算术转换。
    const VarInt spec = (op == 8 || op == 9) ? lp : usual(lp, rp);
    const int64_t li = static_cast<int64_t>(L.payload);
    const int64_t ri = static_cast<int64_t>(R.payload);
    auto widthMask = [](int bits) -> uint64_t {
        return bits >= 64 ? ~uint64_t{0} : (uint64_t{1} << bits) - 1;
    };
    auto signExtend = [&](uint64_t v, int bits) -> int64_t {
        v &= widthMask(bits);
        if (bits >= 64) return static_cast<int64_t>(v);
        if (v & (uint64_t{1} << (bits - 1))) v |= ~widthMask(bits);
        return static_cast<int64_t>(v);
    };
    auto valueBits = [&](int64_t payload, const VarInt& from) -> uint64_t {
        if (from.uns) return static_cast<uint64_t>(payload) & widthMask(from.bits);
        return static_cast<uint64_t>(signExtend(static_cast<uint64_t>(payload), from.bits));
    };
    const uint64_t mask = widthMask(spec.bits);
    const uint64_t lu = valueBits(li, ls) & mask;
    const uint64_t ru = valueBits(ri, rs) & mask;
    auto storeInt = [&](uint64_t bits) {
        bits &= mask;
        if (!spec.uns) bits = static_cast<uint64_t>(signExtend(bits, spec.bits));
        *out = CmVar{spec.tag, bits};
    };
    if (op >= 10 && op <= 15) {
        bool bit = false;
        if (spec.uns) {
            switch (op) {
                case 10: bit = lu < ru; break;
                case 11: bit = lu <= ru; break;
                case 12: bit = lu > ru; break;
                case 13: bit = lu >= ru; break;
                case 14: bit = lu == ru; break;
                default: bit = lu != ru; break;
            }
        } else {
            const int64_t a = signExtend(lu, spec.bits);
            const int64_t b = signExtend(ru, spec.bits);
            switch (op) {
                case 10: bit = a < b; break;
                case 11: bit = a <= b; break;
                case 12: bit = a > b; break;
                case 13: bit = a >= b; break;
                case 14: bit = a == b; break;
                default: bit = a != b; break;
            }
        }
        *out = CmVar{static_cast<uint64_t>(CM_VAR_BOOL), bit ? 1ull : 0ull};
        return;
    }
    const int64_t signedMin = spec.bits >= 64 ? INT64_MIN : -(int64_t{1} << (spec.bits - 1));
    const int64_t a = signExtend(lu, spec.bits);
    const int64_t b = signExtend(ru, spec.bits);
    uint64_t r = 0;
    switch (op) {
        case 0: r = lu + ru; break;
        case 1: r = lu - ru; break;
        case 2: r = lu * ru; break;
        case 3:
            if (ru == 0) r = 0;
            else if (!spec.uns && a == signedMin && b == -1) r = static_cast<uint64_t>(a);
            else if (spec.uns) r = lu / ru;
            else r = static_cast<uint64_t>(a / b);
            break;
        case 4:
            if (ru == 0 || (!spec.uns && a == signedMin && b == -1)) r = 0;
            else if (spec.uns) r = lu % ru;
            else r = static_cast<uint64_t>(a % b);
            break;
        case 5: r = lu & ru; break;
        case 6: r = lu | ru; break;
        case 7: r = lu ^ ru; break;
        case 8: r = lu << (ru & static_cast<uint64_t>(spec.bits - 1)); break;
        case 9:
            if (spec.uns) r = lu >> (ru & static_cast<uint64_t>(spec.bits - 1));
            else r = static_cast<uint64_t>(a >> (ru & static_cast<uint64_t>(spec.bits - 1)));
            break;
        default: cm_panic(CM_ERR_VAR_TYPE, loc); return;
    }
    storeInt(r);
}

// ---------------------------------------------------------------------------
// 输出与字符串
// ---------------------------------------------------------------------------

void cm_print_i64(int64_t value) { onCheapNative([&] { std::printf("%" PRId64, value); }); }
void cm_print_u64(uint64_t value) { onCheapNative([&] { std::printf("%" PRIu64, value); }); }
void cm_print_f64(double value) { onCheapNative([&] { std::printf("%.17g", value); }); }
void cm_print_bool(int value) { onCheapNative([&] { std::fputs(value ? "true" : "false", stdout); }); }
void cm_print_str(const uint8_t* data, int64_t length) {
    if (length <= 0) return;
    onCheapNative([&] { std::fwrite(data, 1, static_cast<size_t>(length), stdout); });
}
void cm_print_nl(void) { onCheapNative([&] { std::fputc('\n', stdout); }); }

static uint64_t reservedStringBytes(uint64_t need) {
    uint64_t cap = 32;
    while (cap < need) {
        if (cap > UINT64_MAX / 2) return 0;
        cap *= 2;
    }
    if (cap > UINT32_MAX) return 0;
    return cap;
}

static void publishStringUsed(uint8_t* buffer, uint32_t used) {
    if (g_heap && buffer) g_heap->setStringUsed(buffer, used);
}

// 短字符串反复构造时，相同字节共用一份不可变缓冲，避免热循环里反复分配。
constexpr uint32_t kInternMaxLen = 32;
constexpr size_t kInternMaxEntries = 4096;

struct InternEntry {
    void* ptr = nullptr;
    uint32_t len = 0;
    std::unique_ptr<Heap::Root> root;
};

std::mutex g_internMutex;
std::vector<InternEntry> g_internTable;

const uint8_t* findInternLocked(const uint8_t* data, uint32_t len) {
    for (const InternEntry& entry : g_internTable) {
        if (entry.len == len && entry.ptr &&
            std::memcmp(entry.ptr, data, len) == 0)
            return static_cast<const uint8_t*>(entry.ptr);
    }
    return nullptr;
}

const uint8_t* internShortString(const uint8_t* data, uint32_t len) {
    if (!data || len == 0 || len > kInternMaxLen || !g_heap) return nullptr;
    {
        std::lock_guard<std::mutex> lock(g_internMutex);
        if (g_internTable.capacity() < kInternMaxEntries)
            g_internTable.reserve(kInternMaxEntries);
        if (const uint8_t* hit = findInternLocked(data, len)) return hit;
        if (g_internTable.size() >= kInternMaxEntries) return nullptr;
    }
    auto* buffer = static_cast<uint8_t*>(cm_alloc(len, nullptr));
    if (!buffer) return nullptr;
    const uint8_t* published = nullptr;
    onSystem([&] {
        void* slot = buffer;
        Heap::Root guard(*g_heap, slot);
        std::memcpy(buffer, data, len);
        publishStringUsed(buffer, len);
        std::lock_guard<std::mutex> lock(g_internMutex);
        if (const uint8_t* hit = findInternLocked(data, len)) {
            published = hit;
            return;
        }
        if (g_internTable.size() >= kInternMaxEntries) return;
        InternEntry entry;
        entry.ptr = buffer;
        entry.len = len;
        g_internTable.push_back(std::move(entry));
        InternEntry& stored = g_internTable.back();
        stored.root.reset(new Heap::Root(*g_heap, stored.ptr));
        published = buffer;
    });
    return published;
}

bool tryInternOut(CmStr* out, const uint8_t* data, int64_t len) {
    if (!out || len <= 0 || len > static_cast<int64_t>(kInternMaxLen)) return false;
    const uint8_t* interned = internShortString(data, static_cast<uint32_t>(len));
    if (!interned) return false;
    out->data = interned;
    out->length = tagStringLen(interned, len);
    return true;
}

struct ShortStringCache {
    const uint8_t* p0 = nullptr;
    const uint8_t* p1 = nullptr;
    int64_t n0 = 0;
    int64_t n1 = 0;
    const uint8_t* out = nullptr;
    int64_t outLen = 0;
};

thread_local ShortStringCache g_shortConcatCache;
thread_local ShortStringCache g_shortAppendCache;

bool hitShortCache(const ShortStringCache& cache, const uint8_t* p0, int64_t n0,
                   const uint8_t* p1, int64_t n1, CmStr* out) {
    if (!out || !cache.out || cache.p0 != p0 || cache.p1 != p1 || cache.n0 != n0 || cache.n1 != n1)
        return false;
    out->data = cache.out;
    out->length = cache.outLen;
    return true;
}

void storeShortCache(ShortStringCache& cache, const uint8_t* p0, int64_t n0,
                     const uint8_t* p1, int64_t n1, const CmStr& out) {
    cache.p0 = p0;
    cache.p1 = p1;
    cache.n0 = n0;
    cache.n1 = n1;
    cache.out = out.data;
    cache.outLen = out.length;
}

void cm_str_concat(CmStr* out, const uint8_t* a, int64_t alen, const uint8_t* b, int64_t blen) {
    assertNativeOutput(out, "cm_str_concat");
    if (alen <= 0) { out->data = b; out->length = tagStringLen(b, blen); return; }
    if (blen <= 0) { out->data = a; out->length = tagStringLen(a, alen); return; }
    if (alen > INT64_MAX - blen) cm_panic(CM_ERR_OVERFLOW, nullptr);
    if (hitShortCache(g_shortConcatCache, a, alen, b, blen, out)) return;
    const uint64_t total = static_cast<uint64_t>(alen + blen);
    if (total <= kInternMaxLen) {
        uint8_t tmp[kInternMaxLen];
        std::memcpy(tmp, a, static_cast<size_t>(alen));
        std::memcpy(tmp + alen, b, static_cast<size_t>(blen));
        if (tryInternOut(out, tmp, static_cast<int64_t>(total))) {
            storeShortCache(g_shortConcatCache, a, alen, b, blen, *out);
            return;
        }
    }
    const uint64_t want = reservedStringBytes(total);
    if (want == 0) cm_panic(CM_ERR_OVERFLOW, nullptr);
    auto* buffer = static_cast<uint8_t*>(cm_alloc(want, nullptr));
    std::memcpy(buffer, a, static_cast<size_t>(alen));
    std::memcpy(buffer + alen, b, static_cast<size_t>(blen));
    publishStringUsed(buffer, static_cast<uint32_t>(total));
    out->data = buffer;
    out->length = tagStringLen(buffer, alen + blen);
}

int cm_str_eq(const uint8_t* a, int64_t alen, const uint8_t* b, int64_t blen) {
    if (alen != blen) return 0;
    if (alen <= 0) return 1;
    return std::memcmp(a, b, static_cast<size_t>(alen)) == 0;
}

void cm_str_from_i64(CmStr* out, int64_t value) {
    assertNativeOutput(out, "cm_str_from_i64");
    char text[32];
    int length = 0;
    onCheapNative([&] { length = std::snprintf(text, sizeof(text), "%" PRId64, value); });
    if (length <= 0) { out->data = nullptr; out->length = 0; return; }
    auto* buffer = static_cast<uint8_t*>(cm_alloc(static_cast<uint64_t>(length), nullptr));
    std::memcpy(buffer, text, static_cast<size_t>(length));
    out->data = buffer;
    out->length = tagStringLen(buffer, length);
}

// ---------------------------------------------------------------------------
// 字符串扩展与类型转换
// ---------------------------------------------------------------------------

namespace {
void makeText(CmStr* out, const char* text, size_t length) {
    assertNativeOutput(out, "makeText");
    if (length == 0) { out->data = nullptr; out->length = 0; return; }
    auto* buffer = static_cast<uint8_t*>(cm_alloc(length, nullptr));
    std::memcpy(buffer, text, length);
    out->data = buffer;
    out->length = tagStringLen(buffer, static_cast<int64_t>(length));
}

size_t encodeWchar(uint32_t cp, char text[4]) {
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0;
    if (cp < 0x80) { text[0] = static_cast<char>(cp); return 1; }
    if (cp < 0x800) {
        text[0] = static_cast<char>(0xC0 | (cp >> 6));
        text[1] = static_cast<char>(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        text[0] = static_cast<char>(0xE0 | (cp >> 12));
        text[1] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        text[2] = static_cast<char>(0x80 | (cp & 0x3F));
        return 3;
    }
    text[0] = static_cast<char>(0xF0 | (cp >> 18));
    text[1] = static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
    text[2] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    text[3] = static_cast<char>(0x80 | (cp & 0x3F));
    return 4;
}

// 把标量格式化进 tmp。文本与 cm_str_from_* 一致。返回字节数，失败返回 -1。
int formatScalar(int64_t kind, uint64_t bits, char* tmp, size_t cap) {
    int n = 0;
    switch (kind) {
        case CM_STR_PIECE_I64:
            n = std::snprintf(tmp, cap, "%" PRId64, static_cast<int64_t>(bits));
            break;
        case CM_STR_PIECE_U64:
            n = std::snprintf(tmp, cap, "%" PRIu64, bits);
            break;
        case CM_STR_PIECE_F64: {
            double value;
            std::memcpy(&value, &bits, sizeof(value));
            n = std::snprintf(tmp, cap, "%.17g", value);
            break;
        }
        case CM_STR_PIECE_BOOL:
            if (bits) { std::memcpy(tmp, "true", 4); return 4; }
            std::memcpy(tmp, "false", 5); return 5;
        case CM_STR_PIECE_WCHAR:
            return static_cast<int>(encodeWchar(static_cast<uint32_t>(bits), tmp));
        default:
            return -1;
    }
    if (n < 0 || static_cast<size_t>(n) >= cap) return -1;
    return n;
}
} // 结束匿名命名空间

void cm_str_from_u64(CmStr* out, uint64_t value) {
    assertNativeOutput(out, "cm_str_from_u64");
    char text[32];
    int length = 0;
    onCheapNative([&] { length = std::snprintf(text, sizeof(text), "%" PRIu64, value); });
    makeText(out, text, static_cast<size_t>(length));
}

void cm_str_from_f64(CmStr* out, double value) {
    assertNativeOutput(out, "cm_str_from_f64");
    char text[64];
    int length = 0;
    onCheapNative([&] { length = std::snprintf(text, sizeof(text), "%.17g", value); });
    makeText(out, text, static_cast<size_t>(length));
}

void cm_str_from_bool(CmStr* out, int value) {
    assertNativeOutput(out, "cm_str_from_bool");
    const char* word = value ? "true" : "false";
    out->data = reinterpret_cast<const uint8_t*>(word);
    out->length = tagStringLen(out->data, value ? 4 : 5);
}

void cm_str_from_wchar(CmStr* out, uint32_t cp) {
    assertNativeOutput(out, "cm_str_from_wchar");
    char text[4];
    makeText(out, text, encodeWchar(cp, text));
}

void cm_str_build(CmStr* out, const uint64_t* words, int64_t n, const CmSrcLoc* loc) {
    assertNativeOutput(out, "cm_str_build");
    if (!out) return;
    if (n <= 0 || !words) { out->data = nullptr; out->length = 0; return; }
    int64_t total = 0;
    int64_t contributors = 0;
    int64_t only = -1;
    bool badKind = false;
    bool overflow = false;
    bool onlyStrings = true;
    for (int64_t i = 0; i < n; ++i) {
        if (static_cast<int64_t>(words[i * 4 + 2]) != CM_STR_PIECE_STR) {
            onlyStrings = false;
            break;
        }
    }
    auto measure = [&] {
        for (int64_t i = 0; i < n; ++i) {
            const uint64_t* w = words + i * 4;
            const int64_t kind = static_cast<int64_t>(w[2]);
            int64_t add = 0;
            if (kind == CM_STR_PIECE_STR) {
                const int64_t len = static_cast<int64_t>(w[1]);
                if (len <= 0 || w[0] == 0) continue;
                add = len;
            } else {
                char tmp[64];
                const int got = formatScalar(kind, w[3], tmp, sizeof(tmp));
                if (got < 0) { badKind = true; return; }
                if (got == 0) continue;
                add = got;
            }
            if (total > INT64_MAX - add) { overflow = true; return; }
            total += add;
            only = contributors == 0 ? i : -1;
            ++contributors;
        }
    };
    if (onlyStrings) measure();
    else onCheapNative(measure);
    if (badKind) { cm_panic(CM_ERR_VAR_TYPE, loc); return; }
    if (overflow || total > static_cast<int64_t>(UINT32_MAX)) {
        cm_panic(CM_ERR_OVERFLOW, loc);
        return;
    }
    if (contributors == 0) { out->data = nullptr; out->length = 0; return; }
    if (contributors == 1 && only >= 0) {
        const uint64_t* w = words + only * 4;
        const int64_t kind = static_cast<int64_t>(w[2]);
        if (kind == CM_STR_PIECE_STR) {
            out->data = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(w[0]));
            out->length = tagStringLen(out->data, static_cast<int64_t>(w[1]));
            return;
        }
        if (kind == CM_STR_PIECE_BOOL) {
            cm_str_from_bool(out, w[3] ? 1 : 0);
            return;
        }
    }
    if (onlyStrings && total > 0 && total <= static_cast<int64_t>(kInternMaxLen)) {
        const uint8_t* p0 = nullptr;
        const uint8_t* p1 = nullptr;
        int64_t n0 = 0;
        int64_t n1 = 0;
        int seen = 0;
        uint8_t tmp[kInternMaxLen];
        int64_t at = 0;
        for (int64_t i = 0; i < n; ++i) {
            const uint64_t* w = words + i * 4;
            const int64_t len = static_cast<int64_t>(w[1]);
            if (len <= 0 || w[0] == 0) continue;
            const uint8_t* piece = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(w[0]));
            if (seen == 0) { p0 = piece; n0 = len; }
            else if (seen == 1) { p1 = piece; n1 = len; }
            ++seen;
            std::memcpy(tmp + at, piece, static_cast<size_t>(len));
            at += len;
        }
        if (seen == 2 && hitShortCache(g_shortConcatCache, p0, n0, p1, n1, out)) return;
        if (tryInternOut(out, tmp, total)) {
            if (seen == 2) storeShortCache(g_shortConcatCache, p0, n0, p1, n1, *out);
            return;
        }
    }
    const uint64_t want = reservedStringBytes(static_cast<uint64_t>(total));
    if (want == 0) {
        cm_panic(CM_ERR_OVERFLOW, loc);
        return;
    }
    auto* buffer = static_cast<uint8_t*>(cm_alloc(want, nullptr));
    auto copy = [&] {
        int64_t at = 0;
        for (int64_t i = 0; i < n; ++i) {
            const uint64_t* w = words + i * 4;
            const int64_t kind = static_cast<int64_t>(w[2]);
            if (kind == CM_STR_PIECE_STR) {
                const int64_t len = static_cast<int64_t>(w[1]);
                if (len <= 0 || w[0] == 0) continue;
                std::memcpy(buffer + at, reinterpret_cast<const void*>(static_cast<uintptr_t>(w[0])),
                            static_cast<size_t>(len));
                at += len;
            } else {
                char tmp[64];
                const int got = formatScalar(kind, w[3], tmp, sizeof(tmp));
                if (got > 0) {
                    std::memcpy(buffer + at, tmp, static_cast<size_t>(got));
                    at += got;
                }
            }
        }
    };
    if (onlyStrings) copy();
    else onCheapNative(copy);
    publishStringUsed(buffer, static_cast<uint32_t>(total));
    out->data = buffer;
    out->length = tagStringLen(buffer, total);
}

namespace {
constexpr uint64_t kDefaultStringCapacity = 32;

uint64_t grownStringCapacity(uint64_t cap, uint64_t need) {
    if (cap < kDefaultStringCapacity) cap = kDefaultStringCapacity;
    while (cap < need) {
        if (cap > UINT64_MAX / 2) return 0;
        cap *= 2;
    }
    if (cap > UINT32_MAX) return 0;
    return cap;
}

bool piecesAreStrings(const uint64_t* words, int64_t n) {
    if (n <= 0 || !words) return true;
    for (int64_t i = 0; i < n; ++i) {
        if (static_cast<int64_t>(words[i * 4 + 2]) != CM_STR_PIECE_STR) return false;
    }
    return true;
}

bool measurePiecesBody(const uint64_t* words, int64_t n, int64_t& total, bool& badKind, bool& overflow) {
    for (int64_t i = 0; i < n; ++i) {
        const uint64_t* w = words + i * 4;
        const int64_t kind = static_cast<int64_t>(w[2]);
        int64_t add = 0;
        if (kind == CM_STR_PIECE_STR) {
            const int64_t len = static_cast<int64_t>(w[1]);
            if (len <= 0 || w[0] == 0) continue;
            add = len;
        } else {
            char tmp[64];
            const int got = formatScalar(kind, w[3], tmp, sizeof(tmp));
            if (got < 0) { badKind = true; return false; }
            if (got == 0) continue;
            add = got;
        }
        if (total > INT64_MAX - add) { overflow = true; return false; }
        total += add;
    }
    return true;
}

void copyPiecesBody(uint8_t* buffer, int64_t at, const uint64_t* words, int64_t n) {
    for (int64_t i = 0; i < n; ++i) {
        const uint64_t* w = words + i * 4;
        const int64_t kind = static_cast<int64_t>(w[2]);
        if (kind == CM_STR_PIECE_STR) {
            const int64_t len = static_cast<int64_t>(w[1]);
            if (len <= 0 || w[0] == 0) continue;
            std::memcpy(buffer + at, reinterpret_cast<const void*>(static_cast<uintptr_t>(w[0])),
                        static_cast<size_t>(len));
            at += len;
        } else {
            char tmp[64];
            const int got = formatScalar(kind, w[3], tmp, sizeof(tmp));
            if (got > 0) {
                std::memcpy(buffer + at, tmp, static_cast<size_t>(got));
                at += got;
            }
        }
    }
}

bool measurePieces(const uint64_t* words, int64_t n, int64_t& total, bool& badKind, bool& overflow) {
    total = 0;
    badKind = false;
    overflow = false;
    if (n <= 0 || !words) return true;
    // 纯字符串片段只读长度词，语言栈上就能完成。
    if (piecesAreStrings(words, n))
        return measurePiecesBody(words, n, total, badKind, overflow);
    onCheapNative([&] { measurePiecesBody(words, n, total, badKind, overflow); });
    return !badKind && !overflow;
}

void copyPieces(uint8_t* buffer, int64_t at, const uint64_t* words, int64_t n) {
    if (n <= 0 || !words) return;
    if (piecesAreStrings(words, n)) {
        copyPiecesBody(buffer, at, words, n);
        return;
    }
    onCheapNative([&] { copyPiecesBody(buffer, at, words, n); });
}

int64_t tagAppendedLen(const uint8_t* data, int64_t oldLen, int64_t newLen, bool oldAscii,
                       bool addAscii = false) {
    if (newLen <= 0) return 0;
    if (!oldAscii) return newLen;
    if (addAscii) return newLen | (int64_t(1) << 63);
    for (int64_t i = oldLen; i < newLen; ++i)
        if (data[i] >= 0x80) return newLen;
    return newLen | (int64_t(1) << 63);
}
} // 结束字符串追加辅助

void cm_str_append(CmStr* out, const uint8_t* base, int64_t baseLen, const uint64_t* words,
                   int64_t n, const CmSrcLoc* loc) {
    assertNativeOutput(out, "cm_str_append");
    if (!out) return;
    const int64_t oldLen = untagStringLen(baseLen);
    const bool baseAscii = oldLen == 0 || baseLen < 0;
    if (oldLen <= 0) base = nullptr;
    int64_t add = 0;
    bool badKind = false;
    bool overflow = false;
    measurePieces(words, n, add, badKind, overflow);
    if (badKind) { cm_panic(CM_ERR_VAR_TYPE, loc); return; }
    if (overflow || oldLen > INT64_MAX - add) {
        cm_panic(CM_ERR_OVERFLOW, loc);
        return;
    }
    const int64_t total = oldLen + add;
    if (total > static_cast<int64_t>(UINT32_MAX)) {
        cm_panic(CM_ERR_OVERFLOW, loc);
        return;
    }
    if (total <= 0) { out->data = nullptr; out->length = 0; return; }
    if (add <= 0) {
        out->data = base;
        out->length = baseLen < 0 ? baseLen : tagStringLen(base, oldLen);
        return;
    }

    uint64_t cap = 0;
    if (base && g_heap) cap = g_heap->payloadBytes(const_cast<uint8_t*>(base));
    // 只有当前缓冲的已发布最长长度等于本次前缀时，才能原地往后写。
    // 更短的快照再追加必须另分配，否则会盖住别人已经写上的尾部。
    if (base && g_heap &&
        oldLen >= 0 && oldLen <= static_cast<int64_t>(UINT32_MAX) &&
        total <= static_cast<int64_t>(UINT32_MAX) &&
        g_heap->claimStringAppend(const_cast<uint8_t*>(base),
                                  static_cast<uint32_t>(oldLen),
                                  static_cast<uint32_t>(total))) {
        copyPieces(const_cast<uint8_t*>(base), oldLen, words, n);
        out->data = base;
        out->length = tagAppendedLen(base, oldLen, total, baseAscii);
        return;
    }
    if (total <= static_cast<int64_t>(kInternMaxLen) && piecesAreStrings(words, n)) {
        uint8_t tmp[kInternMaxLen];
        if (oldLen > 0 && base) std::memcpy(tmp, base, static_cast<size_t>(oldLen));
        copyPieces(tmp, oldLen, words, n);
        if (tryInternOut(out, tmp, total)) return;
    }

    const uint64_t want = grownStringCapacity(cap, static_cast<uint64_t>(total));
    if (want == 0) {
        cm_panic(CM_ERR_OVERFLOW, loc);
        return;
    }
    auto* buffer = static_cast<uint8_t*>(cm_alloc(want, nullptr));
    if (oldLen > 0 && base)
        std::memcpy(buffer, base, static_cast<size_t>(oldLen));
    copyPieces(buffer, oldLen, words, n);
    if (g_heap) g_heap->setStringUsed(buffer, static_cast<uint32_t>(total));
    out->data = buffer;
    out->length = tagAppendedLen(buffer, oldLen, total, baseAscii);
}

int cm_str_try_append(CmStr* out, const uint8_t* base, int64_t baseLen,
                      const uint8_t* add, int64_t addLen) {
    assertNativeOutput(out, "cm_str_try_append");
    if (!out) return 0;
    const int64_t oldLen = untagStringLen(baseLen);
    const int64_t extra = untagStringLen(addLen);
    const bool baseAscii = oldLen == 0 || baseLen < 0;
    const bool addAscii = extra == 0 || addLen < 0;
    if (extra <= 0) {
        out->data = oldLen <= 0 ? nullptr : base;
        out->length = oldLen <= 0 ? 0 : (baseLen < 0 ? baseLen : tagStringLen(base, oldLen));
        return 1;
    }
    if (!add || !g_heap) return 0;
    if (oldLen <= 0 || !base) {
        const uint64_t want = reservedStringBytes(static_cast<uint64_t>(extra));
        if (want == 0) return 0;
        auto* buffer = static_cast<uint8_t*>(cm_alloc(want, nullptr));
        if (!buffer) return 0;
        if (extra == 1) buffer[0] = add[0];
        else std::memcpy(buffer, add, static_cast<size_t>(extra));
        publishStringUsed(buffer, static_cast<uint32_t>(extra));
        out->data = buffer;
        out->length = addAscii ? (extra | (int64_t(1) << 63)) : tagStringLen(buffer, extra);
        return 1;
    }
    if (hitShortCache(g_shortAppendCache, base, oldLen, add, extra, out)) return 1;
    if (oldLen > INT64_MAX - extra) return 0;
    const int64_t total = oldLen + extra;
    if (total > static_cast<int64_t>(UINT32_MAX)) return 0;
    if (!g_heap->claimStringAppend(const_cast<uint8_t*>(base),
                                   static_cast<uint32_t>(oldLen),
                                   static_cast<uint32_t>(total))) {
        if (total <= static_cast<int64_t>(kInternMaxLen)) {
            uint8_t tmp[kInternMaxLen];
            std::memcpy(tmp, base, static_cast<size_t>(oldLen));
            if (extra == 1) tmp[oldLen] = add[0];
            else std::memcpy(tmp + oldLen, add, static_cast<size_t>(extra));
            if (tryInternOut(out, tmp, total)) {
                storeShortCache(g_shortAppendCache, base, oldLen, add, extra, *out);
                return 1;
            }
        }
        return 0;
    }
    if (extra == 1) const_cast<uint8_t*>(base)[oldLen] = add[0];
    else std::memcpy(const_cast<uint8_t*>(base) + oldLen, add, static_cast<size_t>(extra));
    out->data = base;
    out->length = tagAppendedLen(base, oldLen, total, baseAscii, addAscii);
    return 1;
}

void cm_str_from_var(CmStr* out, uint64_t tag, uint64_t payload, const CmSrcLoc* loc) {
    assertNativeOutput(out, "cm_str_from_var");
    onSystem([&] {
        if (!out) return;
        runtime::value::Value value{tag, payload};
        using K = runtime::value::Kind;
        switch (value.kind()) {
            case K::Bool:
                cm_str_from_bool(out, payload ? 1 : 0);
                return;
            case K::Wchar:
                cm_str_from_wchar(out, static_cast<uint32_t>(payload));
                return;
            case K::I8:
            case K::I16:
            case K::I32:
            case K::I64: {
                char text[32];
                int length = std::snprintf(text, sizeof(text), "%" PRId64, static_cast<int64_t>(payload));
                makeText(out, text, static_cast<size_t>(length > 0 ? length : 0));
                return;
            }
            case K::U8:
            case K::U16:
            case K::U32:
            case K::U64: {
                char text[32];
                int length = std::snprintf(text, sizeof(text), "%" PRIu64, payload);
                makeText(out, text, static_cast<size_t>(length > 0 ? length : 0));
                return;
            }
            case K::F32: {
                uint32_t bits = static_cast<uint32_t>(payload);
                float f;
                std::memcpy(&f, &bits, sizeof(f));
                char text[64];
                int length = std::snprintf(text, sizeof(text), "%.17g", static_cast<double>(f));
                makeText(out, text, static_cast<size_t>(length > 0 ? length : 0));
                return;
            }
            case K::F64: {
                double d;
                std::memcpy(&d, &payload, sizeof(d));
                char text[64];
                int length = std::snprintf(text, sizeof(text), "%.17g", d);
                makeText(out, text, static_cast<size_t>(length > 0 ? length : 0));
                return;
            }
            case K::String:
                if (value.hasReference()) {
                    auto* text = static_cast<const CmStr*>(value.reference());
                    *out = text ? *text : CmStr{};
                } else {
                    uint8_t bytes[14];
                    size_t n = value.copyShortString(bytes);
                    cm_str_dup(out, bytes, static_cast<int64_t>(n));
                }
                return;
            default:
                // char、null、对象、数组没有约定的文本形式。
                cm_panic(CM_ERR_VAR_TYPE, loc);
                return;
        }
    });
}

void cm_str_dup(CmStr* out, const uint8_t* data, int64_t length) {
    assertNativeOutput(out, "cm_str_dup");
    if (length <= 0) { out->data = nullptr; out->length = 0; return; }
    makeText(out, reinterpret_cast<const char*>(data), static_cast<size_t>(length));
}

void cm_str_slice(CmStr* out, const uint8_t* data, int64_t length, int64_t lo, int64_t hi) {
    assertNativeOutput(out, "cm_str_slice");
    out->data = nullptr;
    out->length = 0;
    if (length <= 0) return;
    if (lo < 0) lo = 0;
    if (hi < 0) hi = 0;
    if (hi <= lo) return;
    // 码点下标 -> 字节偏移；超过末尾就停在末尾。
    int64_t startByte = length, endByte = length, index = 0;
    for (int64_t i = 0; i < length; ++i) {
        if ((data[i] & 0xC0) == 0x80) continue;
        if (index == lo) startByte = i;
        if (index == hi) { endByte = i; break; }
        ++index;
    }
    if (lo >= index && startByte == length) return;
    if (endByte <= startByte) return;
    out->data = data + startByte;
    out->length = tagStringLen(out->data, endByte - startByte);
}

int64_t cm_str_length(const uint8_t* data, int64_t length) {
    int64_t count = 0;
    for (int64_t i = 0; i < length; ++i) if ((data[i] & 0xC0) != 0x80) ++count;
    return count;
}

uint32_t cm_str_at(const uint8_t* data, int64_t length, int64_t index) {
    if (index < 0) return 0;
    int64_t seen = -1;
    for (int64_t i = 0; i < length; ++i) {
        if ((data[i] & 0xC0) == 0x80) continue;
        if (++seen != index) continue;
        uint8_t lead = data[i];
        int extra = lead >= 0xF0 ? 3 : lead >= 0xE0 ? 2 : lead >= 0xC0 ? 1 : 0;
        uint32_t cp = extra == 0 ? lead : (lead & (0x3F >> extra));
        for (int k = 1; k <= extra && i + k < length; ++k) cp = (cp << 6) | (data[i + k] & 0x3F);
        return cp;
    }
    return 0;
}

int64_t cm_str_next(const uint8_t* data, int64_t length, int64_t offset, int64_t* cp, int64_t* next) {
    if (!cp || !next) return 0;
    if (offset < 0) offset = 0;
    if (!data || length <= 0) { *cp = 0; *next = 0; return 0; }
    while (offset < length && (data[offset] & 0xC0) == 0x80) ++offset;
    if (offset >= length) { *cp = 0; *next = length; return 0; }
    uint8_t lead = data[offset];
    int extra = lead >= 0xF0 ? 3 : lead >= 0xE0 ? 2 : lead >= 0xC0 ? 1 : 0;
    uint32_t value = extra == 0 ? lead : (lead & (0x3F >> extra));
    for (int k = 1; k <= extra && offset + k < length; ++k)
        value = (value << 6) | (data[offset + k] & 0x3F);
    *cp = value;
    *next = offset + 1;
    return 1;
}

// ---------------------------------------------------------------------------
// NFC：Unicode 规范合成，把等价的字符序列整理成统一形式。
// @std.string 和 @std.array：UTF-8 校验/解码与 NFC 规范化
// ---------------------------------------------------------------------------

namespace {
#include "unicode_nfc_data.inc"

// 严格 UTF-8：返回位置 i 处合法序列的字节数，非法返回 0(拒绝过长编码、代理项和超出 U+10FFFF)。
int utf8Sequence(const uint8_t* p, int64_t n, int64_t i, uint32_t* cp) {
    uint8_t lead = p[i];
    if (lead < 0x80) { *cp = lead; return 1; }
    int extra;
    uint8_t lo = 0x80, hi = 0xBF;
    if (lead >= 0xC2 && lead <= 0xDF) extra = 1;
    else if (lead >= 0xE0 && lead <= 0xEF) {
        extra = 2;
        if (lead == 0xE0) lo = 0xA0;
        if (lead == 0xED) hi = 0x9F;
    } else if (lead >= 0xF0 && lead <= 0xF4) {
        extra = 3;
        if (lead == 0xF0) lo = 0x90;
        if (lead == 0xF4) hi = 0x8F;
    } else return 0;
    if (i + extra >= n) return 0;
    uint32_t value = lead & (0x3F >> extra);
    for (int k = 1; k <= extra; ++k) {
        uint8_t c = p[i + k];
        uint8_t l = k == 1 ? lo : 0x80, h = k == 1 ? hi : 0xBF;
        if (c < l || c > h) return 0;
        value = (value << 6) | (c & 0x3F);
    }
    *cp = value;
    return extra + 1;
}

void appendUtf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) out.push_back(static_cast<char>(cp));
    else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

// 数组对象是 {data, length, capacity, identity}；空引用按空数组处理。
const uint8_t* byteArrayView(void* array, int64_t* length) {
    *length = 0;
    if (!array) return nullptr;
    auto* words = static_cast<int64_t*>(array);
    if (words[1] <= 0 || !words[0]) return nullptr;
    *length = words[1];
    return reinterpret_cast<const uint8_t*>(words[0]);
}

constexpr uint32_t kSBase = 0xAC00, kLBase = 0x1100, kVBase = 0x1161, kTBase = 0x11A7;
constexpr uint32_t kLCount = 19, kVCount = 21, kTCount = 28, kNCount = kVCount * kTCount, kSCount = kLCount * kNCount;

uint8_t cccOf(uint32_t cp) {
    if (cp < 0x300) return 0;
    size_t lo = 0, hi = sizeof(kNfcCcc) / sizeof(kNfcCcc[0]);
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (cp < kNfcCcc[mid].first) hi = mid;
        else if (cp > kNfcCcc[mid].last) lo = mid + 1;
        else return kNfcCcc[mid].ccc;
    }
    return 0;
}

void decomposeInto(uint32_t cp, std::vector<uint32_t>& out) {
    if (cp >= kSBase && cp < kSBase + kSCount) {
        uint32_t index = cp - kSBase;
        out.push_back(kLBase + index / kNCount);
        out.push_back(kVBase + (index % kNCount) / kTCount);
        if (index % kTCount) out.push_back(kTBase + index % kTCount);
        return;
    }
    if (cp >= 0xC0) {
        size_t lo = 0, hi = sizeof(kNfcDecomp) / sizeof(kNfcDecomp[0]);
        while (lo < hi) {
            size_t mid = (lo + hi) / 2;
            if (cp < kNfcDecomp[mid].cp) hi = mid;
            else if (cp > kNfcDecomp[mid].cp) lo = mid + 1;
            else {
                for (uint32_t k = 0; k < kNfcDecomp[mid].length; ++k) out.push_back(kNfcPool[kNfcDecomp[mid].offset + k]);
                return;
            }
        }
    }
    out.push_back(cp);
}

// 返回 first+second 的主合成字符，没有则返回 0。
uint32_t composePair(uint32_t first, uint32_t second) {
    if (first >= kLBase && first < kLBase + kLCount && second >= kVBase && second < kVBase + kVCount)
        return kSBase + ((first - kLBase) * kVCount + (second - kVBase)) * kTCount;
    if (first >= kSBase && first < kSBase + kSCount && (first - kSBase) % kTCount == 0 &&
        second > kTBase && second < kTBase + kTCount)
        return first + (second - kTBase);
    size_t lo = 0, hi = sizeof(kNfcPairs) / sizeof(kNfcPairs[0]);
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        const NfcPair& e = kNfcPairs[mid];
        if (first < e.first || (first == e.first && second < e.second)) hi = mid;
        else if (first > e.first || second > e.second) lo = mid + 1;
        else return e.composite;
    }
    return 0;
}
} // 结束匿名命名空间

// 返回第一个非法字节的下标，全部合法返回 -1。
int64_t cm_text_check(void* array) {
    int64_t n;
    const uint8_t* p = byteArrayView(array, &n);
    for (int64_t i = 0; i < n;) {
        uint32_t cp;
        int len = utf8Sequence(p, n, i, &cp);
        if (!len) return i;
        i += len;
    }
    return -1;
}

void cm_text_slice_valid(CmStr* out, void* array, int64_t start, int64_t end) {
    assertNativeOutput(out, "cm_text_slice_valid");
    out->data = nullptr;
    out->length = 0;
    if (!array) return;
    auto* words = static_cast<int64_t*>(array);
    int64_t n = words[1];
    if (n <= 0 || !words[0]) return;
    if (start < 0 || end < start || end > n) return;
    int64_t len = end - start;
    if (len <= 0) return;
    const uint8_t* src = reinterpret_cast<const uint8_t*>(words[0]);
    bool ascii = true;
    for (int64_t i = start; i < end; ++i) {
        if (src[i] >= 0x80) { ascii = false; break; }
    }
    uint8_t* buf = static_cast<uint8_t*>(cm_alloc(static_cast<uint64_t>(len), nullptr));
    std::memcpy(buf, src + start, static_cast<size_t>(len));
    out->data = buf;
    out->length = ascii ? (len | (int64_t(1) << 63)) : len;
}

int64_t cm_bytes_index_of(void* array, int64_t begin, int64_t byte) {
    // 调用方可能只把数组引用放在寄存器里；并发 Mark 时必须有精确根，
    // 否则 data 缓冲会被误回收，memchr 读到复用后的堆内容（常见为 'x' 填充）。
    RootSet rs;
    if (g_heap) onSystem([&] { rs.add(array); });
    int64_t n;
    const uint8_t* p = byteArrayView(g_heap ? rs.get(0) : array, &n);
    if (begin < 0) begin = 0;
    int64_t result = -1;
    if (p && begin < n) {
        const void* hit =
            std::memchr(p + begin, static_cast<int>(byte & 0xFF), static_cast<size_t>(n - begin));
        result = hit ? static_cast<const uint8_t*>(hit) - p : -1;
    }
    if (g_heap) onSystem([&] { rs.release(); });
    return result;
}

// ignore 非零：跳过非法字节(逐字节)；否则假定已通过 cm_text_check，原样复制。
void cm_text_decode(CmStr* out, void* array, int64_t ignore) {
    assertNativeOutput(out, "cm_text_decode");
    out->data = nullptr;
    out->length = 0;
    int64_t n;
    const uint8_t* p = byteArrayView(array, &n);
    if (n <= 0) return;
    std::string text;
    text.reserve(static_cast<size_t>(n));
    for (int64_t i = 0; i < n;) {
        uint32_t cp;
        int len = utf8Sequence(p, n, i, &cp);
        if (!len) {
            if (!ignore) { text.push_back(static_cast<char>(p[i])); ++i; continue; }
            ++i;
            continue;
        }
        text.append(reinterpret_cast<const char*>(p + i), static_cast<size_t>(len));
        i += len;
    }
    makeText(out, text.data(), text.size());
}

int64_t cm_text_byte_length(const uint8_t*, int64_t length) { return length > 0 ? length : 0; }

int64_t cm_text_byte_at(const uint8_t* data, int64_t length, int64_t index) {
    if (index < 0 || index >= length) return 0;
    return data[index];
}

void cm_copy_utf8_bytes(uint8_t* dst, const uint8_t* src, uint64_t length) {
    // 常见的短文本只需首尾两次定长复制，允许两个写入区间重叠。
    if (length >= 8 && length <= 16) {
        std::memcpy(dst, src, 8);
        std::memcpy(dst + length - 8, src + length - 8, 8);
    } else if (length >= 4 && length < 8) {
        std::memcpy(dst, src, 4);
        std::memcpy(dst + length - 4, src + length - 4, 4);
    } else {
        std::memcpy(dst, src, length);
    }
}

void cm_bytes_append(void* src, void* dst, int64_t at, int64_t start, int64_t count, const CmSrcLoc* loc) {
    auto* from = static_cast<const ArrayObject*>(src);
    auto* to = static_cast<ArrayObject*>(dst);
    if (!from || !to) { cm_panic(CM_ERR_NULL_REF, loc); return; }
    // 先检查偏移，再用剩余长度比较，避免 start + count 或 at + count 溢出。
    if (start < 0 || at < 0 || count < 0 || start > from->length || at > to->capacity ||
        count > from->length - start || count > to->capacity - at) {
        cm_panic(CM_ERR_BOUNDS, loc);
        return;
    }
    const bool fixed = (__atomic_load_n(&to->identity, __ATOMIC_RELAXED) & kArrayFixed) != 0;
    if (fixed && (at > to->length || count > to->length - at)) {
        cm_panic(CM_ERR_BOUNDS, loc);
        return;
    }
    if (!count) return;
    // 调用方已持根。成功路径不分配、不挂起，不能在取出缓冲区后插入 GC 协作点。
    std::memmove(static_cast<uint8_t*>(to->data) + at,
                 static_cast<const uint8_t*>(from->data) + start, static_cast<size_t>(count));
    if (!fixed && at + count > to->length) to->length = at + count;
}

void cm_text_append_bytes(const uint8_t* data, int64_t length, void* array, int64_t at, const CmSrcLoc* loc) {
    if (!array) { cm_panic(CM_ERR_NULL_REF, loc); return; }
    if (at < 0) { cm_panic(CM_ERR_BOUNDS, loc); return; }
    if (length <= 0) return;
    if (!data) { cm_panic(CM_ERR_NULL_REF, loc); return; }
    // 并发标记期间数组对象必须挂在精确根上，否则 data 缓冲可能被回收。
    RootSet rs;
    bool rooted = false;
    if (g_heap) {
        onSystem([&] { rs.add(array); });
        rooted = true;
        array = rs.get(0);
    }
    auto* a = static_cast<ArrayObject*>(array);
    const bool fixed = a && (__atomic_load_n(&a->identity, __ATOMIC_RELAXED) & kArrayFixed) != 0;
    const bool oob = !a || a->capacity < at || length > a->capacity - at || !a->data ||
                     (fixed && (a->length < at || length > a->length - at));
    if (oob) {
        if (rooted) onSystem([&] { rs.release(); });
        cm_panic(CM_ERR_BOUNDS, loc);
        return;
    }
    std::memcpy(static_cast<uint8_t*>(a->data) + at, data, static_cast<size_t>(length));
    const int64_t end = at + length;
    if (!fixed && end > a->length) a->length = end;
    if (rooted) onSystem([&] { rs.release(); });
}

void cm_text_nfc(CmStr* out, const uint8_t* data, int64_t length) {
    assertNativeOutput(out, "cm_text_nfc");
    out->data = data;
    out->length = length > 0 ? length : 0;
    if (length <= 0) { out->data = nullptr; return; }
    bool ascii = true;
    for (int64_t i = 0; i < length; ++i) if (data[i] >= 0x80) { ascii = false; break; }
    if (ascii) { out->length = tagStringLen(data, length); return; }

    std::vector<uint32_t> chars;
    chars.reserve(static_cast<size_t>(length));
    for (int64_t i = 0; i < length;) {
        uint32_t cp;
        int len = utf8Sequence(data, length, i, &cp);
        if (!len) return;                       // 不是合法文本：原样返回
        decomposeInto(cp, chars);
        i += len;
    }
    // 规范排序：每段连续的非零 ccc 字符按 ccc 稳定排序。
    for (size_t i = 0; i < chars.size();) {
        if (cccOf(chars[i]) == 0) { ++i; continue; }
        size_t j = i;
        while (j < chars.size() && cccOf(chars[j]) != 0) ++j;
        std::stable_sort(chars.begin() + static_cast<std::ptrdiff_t>(i), chars.begin() + static_cast<std::ptrdiff_t>(j),
                         [](uint32_t a, uint32_t b) { return cccOf(a) < cccOf(b); });
        i = j;
    }
    // 规范合成。
    std::vector<uint32_t> composed;
    composed.reserve(chars.size());
    size_t starter = 0;
    int lastClass = 0;
    for (size_t i = 0; i < chars.size(); ++i) {
        uint32_t ch = chars[i];
        int chClass = cccOf(ch);
        if (i == 0) {
            composed.push_back(ch);
            lastClass = chClass == 0 ? 0 : 256;
            continue;
        }
        uint32_t pair = (cccOf(composed[starter]) == 0) ? composePair(composed[starter], ch) : 0;
        if (pair && (lastClass < chClass || lastClass == 0)) {
            composed[starter] = pair;
        } else {
            if (chClass == 0) starter = composed.size();
            lastClass = chClass;
            composed.push_back(ch);
        }
    }
    std::string text;
    for (uint32_t cp : composed) appendUtf8(text, cp);
    makeText(out, text.data(), text.size());
}

int cm_str_cmp(const uint8_t* a, int64_t alen, const uint8_t* b, int64_t blen) {
    int64_t ca = cm_str_length(a, alen), cb = cm_str_length(b, blen);
    if (ca != cb) return ca < cb ? -1 : 1;
    int64_t common = alen < blen ? alen : blen;
    int result = common > 0 ? std::memcmp(a, b, static_cast<size_t>(common)) : 0;
    if (result != 0) return result < 0 ? -1 : 1;
    return alen == blen ? 0 : (alen < blen ? -1 : 1);
}

void* cm_cast_check(void* obj, const CmClassInfo* target, const CmSrcLoc* loc) {
    if (!obj) return obj;
    const CmClassInfo* actual = *static_cast<const CmClassInfo* const*>(obj);
    for (const CmClassInfo* c = actual; c; c = c->base) {
        if (c == target) return obj;
    }
    cm_panic(CM_ERR_BAD_CAST, loc);
    return nullptr;
}

int64_t cm_is_instance(void* obj, const CmClassInfo* target) {
    if (!obj || !target) return 0;
    const CmClassInfo* actual = *static_cast<const CmClassInfo* const*>(obj);
    for (const CmClassInfo* c = actual; c; c = c->base) {
        if (c == target) return 1;
    }
    return 0;
}

} // 结束 extern "C" 链接块

// ---------------------------------------------------------------------------
// 流式 IO
//
// 语言只看到整数句柄(0/1/2 是标准流)；描述符、读缓冲和错误都留在运行时里。
// 约定：成功返回非负数，失败返回 -errno，被取消返回 -ECANCELED 并留下取消状态，
// 生成代码在调用后检查待处理异常，由标准库把负数翻译成 RuntimeError。
// 所有实际工作在系统栈上做；挂起等待(waitFd/sleep)必须在语言栈上调用，
// 与 cm_await 相同。同一个流同一时刻只允许一个任务使用，否则返回 -EBUSY。
// ---------------------------------------------------------------------------

namespace {

struct Stream {
    int fd = -1;
    bool standard = false;   // 0/1/2：不会被关闭
    bool regular = false;    // 普通文件：读写不会无限期阻塞，也不需要先 poll
    bool eof = false;
    bool closed = false;
    // 同流串行：争用时排队等待（对齐 Go 对同一 *File 的写锁），不再返回 -EBUSY。
    // 等待必须经 blockingCall 交出 P，避免持锁者在 leaveNative 时与持 P 的等待者死锁。
    std::atomic<bool> busy{false};
    std::mutex waitMu;
    std::condition_variable waitCv;
    std::string buffer;      // 已读入但尚未消费的字节
    size_t pos = 0;          // buffer 中下一个未消费字节
    size_t scanned = 0;      // 换行查找已经扫描到的位置
    std::string result;      // 最近一次读取的文本，由 cm_io_take 取走
};

std::mutex g_streamMutex;
std::vector<std::shared_ptr<Stream>> g_streams;

std::shared_ptr<Stream> findStream(int64_t handle) {
    std::lock_guard<std::mutex> lock(g_streamMutex);
    if (g_streams.empty()) {
        runtime::platform::setStdioBinary();
        for (int fd = 0; fd < 3; ++fd) {
            auto stream = std::make_shared<Stream>();
            stream->fd = fd;
            stream->standard = true;
            struct stat info;
            stream->regular = ::fstat(fd, &info) == 0 && S_ISREG(info.st_mode);
            g_streams.push_back(stream);
        }
    }
    if (handle < 0 || static_cast<uint64_t>(handle) >= g_streams.size()) return nullptr;
    return g_streams[static_cast<size_t>(handle)];
}

int64_t addStream(int fd) {
    findStream(0); // 保证标准流先占据 0/1/2
    auto stream = std::make_shared<Stream>();
    stream->fd = fd;
    struct stat info;
    stream->regular = ::fstat(fd, &info) == 0 && S_ISREG(info.st_mode);
    std::lock_guard<std::mutex> lock(g_streamMutex);
    g_streams.push_back(stream);
    return static_cast<int64_t>(g_streams.size() - 1);
}

// 独占使用一个流；析构时释放并唤醒一个等待者。
struct Use {
    std::shared_ptr<Stream> stream;
    bool owned = false;
    int error = 0;
    void acquire(int64_t handle) {
        stream = findStream(handle);
        if (!stream || stream->closed) { error = -EBADF; return; }
        for (;;) {
            if (!stream->busy.exchange(true, std::memory_order_acq_rel)) {
                owned = true;
                return;
            }
            auto wait = [&] {
                std::unique_lock<std::mutex> lock(stream->waitMu);
                stream->waitCv.wait(lock, [&] {
                    return !stream->busy.load(std::memory_order_acquire);
                });
            };
            if (!g_sched) {
                wait();
                continue;
            }
            // 等锁期间交出 P；阻塞接口以错误数据返回，不展开语言栈。
            if (g_sched->blockingCall(wait)) {
                auto status = Scheduler::lastResumeStatus();
                error = status == Scheduler::ResumeStatus::Cancelled ? -ECANCELED : -EIO;
                if (error == -EIO) onSystem([] { raiseRuntimeError("native stream wait failed", nullptr); });
                return;
            }
        }
    }
    void release() {
        if (!owned) return;
        {
            std::lock_guard<std::mutex> lock(stream->waitMu);
            stream->busy.store(false, std::memory_order_release);
        }
        stream->waitCv.notify_one();
    }
    explicit Use(int64_t handle) { onSystem([&] { acquire(handle); }); }
    ~Use() { onSystem([&] { release(); stream.reset(); }); }
    Use(const Use&) = delete;
    Use& operator=(const Use&) = delete;
};

void cancelPending() {
    onSystem([&] {
        PendingState& state = pending();
        if (!state.hasRealError()) state.primary.set(g_cancelSentinel);
    });
}

// 把调度器的等待结果翻译成语言层现有的“待处理异常”。
int resumeFailure() {
    auto status = Scheduler::lastResumeStatus();
    if (status == Scheduler::ResumeStatus::Cancelled) {
        cancelPending();
        return -ECANCELED;
    }
    onSystem([&] { raiseRuntimeError("scheduler wait failed", nullptr); });
    return -EIO;
}

// 等待 fd 就绪(语言栈上调用)。返回 0 或明确的错误码。
int waitFor(int fd, short events) {
    if (!g_sched) { // 宿主线程(测试)：没有调度器可挂起
        struct pollfd pfd = {runtime::platform::pollFd(fd), events, 0};
        runtime::platform::poll(&pfd, 1, -1);
        return 0;
    }
    if (fd < 0) return -EBADF;
    Scheduler::Action action;
    action.kind = Scheduler::Action::Poll;
    action.fd = fd;
    action.events = events ? events : static_cast<short>(POLLIN);
    action.delayOrRaw.delay = std::chrono::milliseconds(-1);
    if (!suspendLanguage(std::move(action))) return resumeFailure();
    return 0;
}

// 在系统栈上调用。会长时间阻塞的系统调用经 blockingCall 交出执行资格。
// 返回 false 表示等待期间任务被取消。
template <class F>
bool blocking(F&& fn) {
    if (!g_sched) { fn(); return true; }
    auto error = g_sched->blockingCall(fn);
    if (!error) return true;
    auto status = Scheduler::lastResumeStatus();
    if (status != Scheduler::ResumeStatus::Cancelled) {
        if (!g_heap || !g_clsRuntimeError) fatal("native blocking operation failed");
        onSystem([] { raiseRuntimeError("native blocking operation failed", nullptr); });
    }
    return false;
}

const int64_t kWouldBlock = INT64_MIN;

// 反复在系统栈上执行 step，直到它不再要求等待。step(wait) 返回结果，
// 需要等待 fd 时把 wait 置位。
template <class Step>
int64_t drive(int fd, short events, Step&& step) {
    for (;;) {
        int64_t result = 0;
        bool wait = false;
        onSystem([&] { result = step(wait); });
        if (!wait) {
            if (result == -ECANCELED) cancelPending();
            return result;
        }
        int rc = waitFor(fd, events);
        if (rc != 0) return rc;
    }
}

// 严格的 UTF-8 校验：拒绝过长编码、代理区和超出 U+10FFFF 的值。
bool validUtf8(const char* data, size_t length) {
    size_t i = 0;
    while (i < length) {
        uint8_t c = static_cast<uint8_t>(data[i]);
        if (c < 0x80) { ++i; continue; }
        size_t extra;
        uint32_t cp;
        if (c >= 0xC2 && c <= 0xDF) { extra = 1; cp = c & 0x1F; }
        else if (c >= 0xE0 && c <= 0xEF) { extra = 2; cp = c & 0x0F; }
        else if (c >= 0xF0 && c <= 0xF4) { extra = 3; cp = c & 0x07; }
        else return false;
        if (i + extra >= length) return false;   // 序列被截断
        for (size_t k = 1; k <= extra; ++k) {
            uint8_t cc = static_cast<uint8_t>(data[i + k]);
            if ((cc & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (extra == 2 && (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF))) return false;
        if (extra == 3 && (cp < 0x10000 || cp > 0x10FFFF)) return false;
        i += extra + 1;
    }
    return true;
}

// 末尾若是不完整的多字节序列，返回还缺几个字节；否则 0。
size_t utf8Missing(const char* data, size_t length) {
    size_t limit = length < 3 ? length : 3;
    for (size_t k = 1; k <= limit; ++k) {
        uint8_t b = static_cast<uint8_t>(data[length - k]);
        if ((b & 0xC0) == 0x80) continue;
        size_t need = b >= 0xF0 ? 4 : b >= 0xE0 ? 3 : b >= 0xC0 ? 2 : 1;
        return need > k ? need - k : 0;
    }
    return 0;
}

// 向读缓冲追加最多 want 个字节(系统栈上)。返回读到的字节数，0 表示 EOF，
// 负数是 -errno，kWouldBlock 表示需要等待可读。
int64_t fillOnce(Stream& s, size_t want) {
    if (s.pos == s.buffer.size()) { s.buffer.clear(); s.pos = 0; s.scanned = 0; }
    if (!s.regular) {
        struct pollfd pfd = {runtime::platform::pollFd(s.fd), POLLIN, 0};
        int ready = runtime::platform::poll(&pfd, 1, 0);
        if (ready == 0) return kWouldBlock;
    }
    size_t old = s.buffer.size();
    s.buffer.resize(old + want);
    ssize_t got = 0;
    int err = 0;
    bool finished = blocking([&] {
        do {
            got = ::read(s.fd, &s.buffer[old], want);
        } while (got < 0 && errno == EINTR);
        if (got < 0) err = errno;
    });
    if (!finished) { s.buffer.resize(old); return -ECANCELED; }
    if (got < 0) {
        s.buffer.resize(old);
        return err == EAGAIN ? kWouldBlock : -err;
    }
    s.buffer.resize(old + static_cast<size_t>(got));
    return got;
}

void dropReadBuffer(Stream& s) {
    size_t unread = s.buffer.size() - s.pos;
    if (unread > 0 && s.regular) ::lseek(s.fd, -static_cast<off_t>(unread), SEEK_CUR);
    s.buffer.clear();
    s.pos = 0;
    s.scanned = 0;
}

int64_t finishText(Stream& s, std::string&& text) {
    if (!validUtf8(text.data(), text.size())) return -EILSEQ;
    s.result = std::move(text);
    return 1;
}

int64_t stepReadLine(Stream& s, bool& wait) {
    for (;;) {
        size_t from = s.scanned > s.pos ? s.scanned : s.pos;
        size_t nl = from < s.buffer.size() ? s.buffer.find('\n', from) : std::string::npos;
        if (nl != std::string::npos) {
            size_t end = nl;
            if (end > s.pos && s.buffer[end - 1] == '\r') --end;
            std::string line(s.buffer, s.pos, end - s.pos);
            s.pos = nl + 1;
            s.scanned = s.pos;
            return finishText(s, std::move(line));
        }
        s.scanned = s.buffer.size();
        if (s.eof) {
            if (s.pos < s.buffer.size()) {
                std::string line(s.buffer, s.pos);
                s.pos = s.buffer.size();
                return finishText(s, std::move(line));
            }
            s.result.clear();
            return 0;
        }
        int64_t got = fillOnce(s, 4096);
        if (got == kWouldBlock) { wait = true; return 0; }
        if (got < 0) return got;
        if (got == 0) s.eof = true;
    }
}

int64_t stepReadAll(Stream& s, bool& wait) {
    while (!s.eof) {
        int64_t got = fillOnce(s, 65536);
        if (got == kWouldBlock) { wait = true; return 0; }
        if (got < 0) return got;
        if (got == 0) s.eof = true;
    }
    if (s.pos > 0) s.buffer.erase(0, s.pos);
    s.pos = 0;
    s.scanned = 0;
    // 校验成功后直接把缓冲移交给结果，避免读完整个文件后再复制一份。
    if (!validUtf8(s.buffer.data(), s.buffer.size())) {
        s.buffer.clear();
        return -EILSEQ;
    }
    s.result = std::move(s.buffer);
    s.buffer.clear();
    return static_cast<int64_t>(s.result.size());
}

int64_t stepRead(Stream& s, size_t count, bool& wait) {
    for (;;) {
        size_t avail = s.buffer.size() - s.pos;
        if (avail == 0) {
            if (s.eof) { s.result.clear(); return 0; }
            int64_t got = fillOnce(s, count > 4096 ? count : 4096);
            if (got == kWouldBlock) { wait = true; return 0; }
            if (got < 0) return got;
            if (got == 0) s.eof = true;
            continue;
        }
        size_t n = avail < count ? avail : count;
        size_t missing = utf8Missing(s.buffer.data() + s.pos, n);
        if (missing > 0) {
            if (avail >= n + missing) {
                n += missing;
            } else if (!s.eof) {
                int64_t got = fillOnce(s, 4096);
                if (got == kWouldBlock) { wait = true; return 0; }
                if (got < 0) return got;
                if (got == 0) s.eof = true;
                continue;
            }
        }
        std::string text(s.buffer, s.pos, n);
        int64_t rc = finishText(s, std::move(text));
        if (rc < 0) return rc;
        s.pos += n;
        s.scanned = s.pos;
        return static_cast<int64_t>(n);
    }
}

} // 结束匿名命名空间

extern "C" {

int64_t cm_io_open(const uint8_t* path, int64_t pathLength, const uint8_t* mode, int64_t modeLength) {
    int64_t result = 0;
    onSystem([&] {
        std::string name(reinterpret_cast<const char*>(path), pathLength > 0 ? static_cast<size_t>(pathLength) : 0);
        std::string how(reinterpret_cast<const char*>(mode), modeLength > 0 ? static_cast<size_t>(modeLength) : 0);
        if (name.empty() || name.find('\0') != std::string::npos) { result = -EINVAL; return; }
        int flags;
        if (how == "r") flags = O_RDONLY;
        else if (how == "w") flags = O_WRONLY | O_CREAT | O_TRUNC;
        else if (how == "a") flags = O_WRONLY | O_CREAT | O_APPEND;
        else if (how == "r+") flags = O_RDWR;
        else if (how == "w+") flags = O_RDWR | O_CREAT | O_TRUNC;
        else if (how == "a+") flags = O_RDWR | O_CREAT | O_APPEND;
        else { result = -EINVAL; return; }
        int fd = -1;
        int err = 0;
        bool finished = blocking([&] {
            do {
#if defined(_WIN32)
                // UTF-8 路径 + FILE_SHARE_DELETE：打开中的文件仍可 unlink（贴近 POSIX）。
                // O_BINARY 在 openFileUtf8→_open_osfhandle 中设置，避免 \n↔\r\n 改写。
                fd = runtime::platform::openFileUtf8(name.c_str(), flags, 0666);
#else
                fd = ::open(name.c_str(), flags | O_CLOEXEC, 0666);
#endif
            } while (fd < 0 && errno == EINTR);
            if (fd < 0) err = errno;
        });
        if (!finished) { if (fd >= 0) ::close(fd); result = -ECANCELED; return; }
        result = fd < 0 ? -err : addStream(fd);
    });
    if (result == -ECANCELED) cancelPending();
    return result;
}

int64_t cm_io_close(int64_t handle) {
    Use use(handle);
    if (use.error) return use.error;
    Stream& s = *use.stream;
    if (s.standard) return 0;
    int64_t result = 0;
    onSystem([&] {
        s.closed = true;
        int err = 0;
        blocking([&] { if (::close(s.fd) != 0) err = errno; });
        s.buffer = std::string();
        s.result = std::string();
        result = err ? -err : 0;
    });
    return result;
}

int64_t cm_io_read_line(int64_t handle) {
    Use use(handle);
    if (use.error) return use.error;
    Stream& s = *use.stream;
    return drive(s.fd, POLLIN, [&](bool& wait) { return stepReadLine(s, wait); });
}

int64_t cm_io_read_all(int64_t handle) {
    Use use(handle);
    if (use.error) return use.error;
    Stream& s = *use.stream;
    return drive(s.fd, POLLIN, [&](bool& wait) { return stepReadAll(s, wait); });
}

int64_t cm_io_read(int64_t handle, int64_t count) {
    if (count <= 0) return -EINVAL;
    // 一次读取按 count 扩缓冲；没有上限时，恶意或误用的超大 count 会直接耗尽内存。
    constexpr int64_t kMaxRead = 64LL * 1024 * 1024;
    if (count > kMaxRead) return -EINVAL;
    Use use(handle);
    if (use.error) return use.error;
    Stream& s = *use.stream;
    size_t want = static_cast<size_t>(count);
    return drive(s.fd, POLLIN, [&](bool& wait) { return stepRead(s, want, wait); });
}

void cm_io_take(CmStr* out, int64_t handle) {
    assertNativeOutput(out, "cm_io_take");
    out->data = nullptr;
    out->length = 0;
    std::shared_ptr<Stream> stream = findStream(handle);
    if (!stream) return;
    std::string text;
    onSystem([&] { text = std::move(stream->result); stream->result = std::string(); });
    makeText(out, text.data(), text.size());
}

int64_t cm_io_write(int64_t handle, const uint8_t* data, int64_t length) {
    if (length < 0) return -EINVAL;
    Use use(handle);
    if (use.error) return use.error;
    Stream& s = *use.stream;
    int64_t result = length;
    onSystem([&] {
        if (length == 0) return;
        if (s.standard && s.fd == 1) { // 与 print/println 共用 stdio 缓冲，保持输出顺序
            if (std::fwrite(data, 1, static_cast<size_t>(length), stdout) != static_cast<size_t>(length)) result = -EIO;
            return;
        }
        if (s.standard && s.fd == 2) std::fflush(stdout);
        dropReadBuffer(s);
        int err = 0;
        blocking([&] {
            size_t offset = 0;
            while (offset < static_cast<size_t>(length)) {
                ssize_t put = ::write(s.fd, data + offset, static_cast<size_t>(length) - offset);
                if (put < 0) {
                    if (errno == EINTR) continue;
                    if (errno == EAGAIN) {
                        struct pollfd pfd = {runtime::platform::pollFd(s.fd), POLLOUT, 0};
                        runtime::platform::poll(&pfd, 1, -1);
                        continue;
                    }
                    err = errno;
                    return;
                }
                offset += static_cast<size_t>(put);
            }
        });
        if (err) result = -err;
    });
    return result;
}

int64_t cm_io_flush(int64_t handle) {
    Use use(handle);
    if (use.error) return use.error;
    if (use.stream->fd == 1) onSystem([&] { std::fflush(stdout); });
    return 0;
}

int64_t cm_io_seek(int64_t handle, int64_t offset, int64_t whence) {
    int origin;
    switch (whence) {
        case 0: origin = SEEK_SET; break;
        case 1: origin = SEEK_CUR; break;
        case 2: origin = SEEK_END; break;
        default: return -EINVAL;
    }
    Use use(handle);
    if (use.error) return use.error;
    Stream& s = *use.stream;
    int64_t result = 0;
    onSystem([&] {
        if (origin == SEEK_CUR) offset -= static_cast<int64_t>(s.buffer.size() - s.pos);
        s.buffer.clear();
        s.pos = 0;
        s.scanned = 0;
        s.eof = false;
        off_t at = ::lseek(s.fd, static_cast<off_t>(offset), origin);
        result = at < 0 ? -errno : static_cast<int64_t>(at);
    });
    return result;
}

int64_t cm_io_eof(int64_t handle) {
    Use use(handle);
    if (use.error) return use.error;
    Stream& s = *use.stream;
    return drive(s.fd, POLLIN, [&](bool& wait) -> int64_t {
        if (s.pos < s.buffer.size()) return 0;
        if (s.eof) return 1;
        int64_t got = fillOnce(s, 4096);
        if (got == kWouldBlock) { wait = true; return 0; }
        if (got < 0) return got;
        if (got == 0) { s.eof = true; return 1; }
        return 0;
    });
}

int64_t cm_io_exists(const uint8_t* path, int64_t pathLength) {
    int64_t result = 0;
    onSystem([&] {
#ifdef CMINUS_RUNTIME_TESTING
        if (testFault("native")) throw std::runtime_error("native operation failed");
        if (testFault("native_alloc")) throw std::bad_alloc();
#endif
        std::string name(reinterpret_cast<const char*>(path), pathLength > 0 ? static_cast<size_t>(pathLength) : 0);
        struct stat info;
        result = !name.empty() && name.find('\0') == std::string::npos && ::stat(name.c_str(), &info) == 0;
    });
    return result;
}

int64_t cm_io_remove(const uint8_t* path, int64_t pathLength) {
    int64_t result = 0;
    onSystem([&] {
        std::string name(reinterpret_cast<const char*>(path), pathLength > 0 ? static_cast<size_t>(pathLength) : 0);
        if (name.empty() || name.find('\0') != std::string::npos) { result = -EINVAL; return; }
        result = ::unlink(name.c_str()) == 0 ? 0 : -errno;
    });
    return result;
}

int64_t cm_io_sleep(int64_t milliseconds) {
    if (milliseconds < 0) return -EINVAL;
    if (!g_sched) {
        onSystem([&] { std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds)); });
        return 0;
    }
    bool resumed = milliseconds == 0
        ? Scheduler::safepointQuiet()
        : suspendLanguage(Scheduler::Action{Scheduler::Action::Sleep, std::chrono::milliseconds(milliseconds)});
    if (!resumed) return resumeFailure();
    return 0;
}

void cm_io_strerror(CmStr* out, int64_t code) {
    assertNativeOutput(out, "cm_io_strerror");
    std::string text;
    onSystem([&] {
        int number = static_cast<int>(code < 0 ? -code : code);
        if (number == ECANCELED) text = "operation cancelled";
        else if (number == EILSEQ) text = "invalid UTF-8";
        else if (number == EBUSY) text = "stream is in use by another task";
        else {
            static std::mutex lock;
            std::lock_guard<std::mutex> guard(lock);
            text = std::strerror(number);
        }
    });
    makeText(out, text.data(), text.size());
}

} // 结束 extern "C" 链接块

// ---------------------------------------------------------------------------
// TCP / UDP 网络（@std.net）
//
// 句柄是整数，由运行时表管理。每个操作持有套接字的租约(shared_ptr)，关闭只删除表项、
// 标记并唤醒等待者；fd 在最后一个租约释放时才关闭，避免 fd 复用后误唤醒其他连接。
// 读与写各有一个串行化的方向锁：排队时挂起，不占用工作线程。
// 挂起等待复用 fd 轮询器(Action::Poll)，期限即该等待的超时。
// 失败时在待处理槽留下 RuntimeError / TimeoutError，或响应取消；返回值 -1 或 NULL 只表示失败。
//
// 栈约束：C ABI 函数直接在语言栈上运行时，只能使用保护区以下约 1 KB（-O0 下更敏感）。
// 因此系统调用、地址解析、错误文本组装、sockaddr/addrinfo 等大型局部都放在 onSystem 中执行；
// 语言栈上只保留指针与数字、挂起等待（waitNet / acquireDir）以及租约释放。
// ---------------------------------------------------------------------------

namespace {

constexpr int64_t kNoDeadline = -1;          // 期限是 monotonicMilliseconds() 的值；-1 表示无期限

// 毫秒绝对期限 → 纳秒绝对期限。用户可传接近 INT64_MAX 的毫秒值；
// 饱和而不是做有符号乘法溢出，超过上限等价于“很远的未来”。
int64_t deadlineMillisToNanos(int64_t deadline) {
    if (deadline == kNoDeadline || deadline < 0) return 0;
    constexpr int64_t kNsPerMs = 1000000LL;
    constexpr int64_t kMaxMs = INT64_MAX / kNsPerMs;
    if (deadline > kMaxMs) return INT64_MAX;
    return deadline * kNsPerMs;
}
constexpr size_t kMaxReadChunk = 1u << 20;   // 单次 TCP 读取的上限，更大的请求由调用方循环读取
constexpr size_t kMaxUdpPayload = 65507;     // IPv4 UDP 载荷上限，IPv6 也采用同一上限
constexpr size_t kUdpBufferBytes = 65536;    // 接收缓冲，大于任何合法报文

#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;                // macOS 改用 SO_NOSIGPIPE，见 openSocket
#endif

// 监听/绑定/关联的动作种类。
enum NetAction { kActListen, kActBind, kActConnect };

int64_t monotonicNowMs() {
    return runtime::fastSteadyNs() / 1000000LL;
}

std::string errnoText(int number) {
    static std::mutex lock;
    std::lock_guard<std::mutex> guard(lock);
    return std::strerror(number);
}

// 字节数组的存储描述：对象头 {data, length, capacity, identity}，data 是引用，元素是不含引用的字节。
const uint8_t kByteArrayRefBits[1] = {0x01};
const CmTypeDesc kByteArrayDesc = {4, 0, kByteArrayRefBits};

// 由运行时数据构造新的 char[]。必须已在系统栈上。
void* newByteArray(const char* data, size_t length) {
    void* header = heapAllocateObject(sizeof(ArrayObject), &kByteArrayDesc);
    RootSet rs;
    rs.add(header);
    void* buffer = g_heap->allocateLean(length ? length : 1, nullptr);
    if (length) std::memcpy(buffer, data, length);
    auto* a = static_cast<ArrayObject*>(header);
    g_heap->store(a->data, buffer);
    a->length = static_cast<int64_t>(length);
    a->capacity = static_cast<int64_t>(length);
    rs.release();
    return header;
}

// 同上，可在语言栈上调用。
void* makeByteArray(const char* data, size_t length) {
    void* result = nullptr;
    onSystem([&] { result = newByteArray(data, length); });
    return result;
}

// 复制数组的字节内容。返回 false 表示等待期间被取消（取消哨兵已写入）。
bool snapshotBytes(void* array, std::string& out) {
    if (!array) return true;
    return runCoordinated(arrayTarget(array), [&] {
        auto* a = static_cast<ArrayObject*>(array);
        if (a->length > 0 && a->data) out.assign(static_cast<const char*>(a->data), static_cast<size_t>(a->length));
    });
}

// 方向锁：同一时间只有一个协程在该方向做系统调用。
// CAS：原子比较并交换，只有旧值符合预期时才写入新值。
// 无竞争路径通过 state (0 空闲, 1 独享无等待者, 2 有等待者) 在语言栈上一次 CAS 完成，无需切换系统栈。
struct DirLock {
    std::atomic<uint32_t> state{0};
    std::mutex mu;
    std::vector<std::function<void()>> waiters;
};

// UDP 接收缓冲按套接字复用。读方向锁保证同一时刻只有一个接收者使用它；
// 缓冲跨挂起和换线程都跟着 NetSocket 存活，不需要每包分配并清零 64 KiB。
struct UdpReceiveState {
    std::unique_ptr<char[]> buffer;
    sockaddr_storage from{};
    UdpReceiveState() : buffer(new char[kUdpBufferBytes]) {}
};

struct NetSocket {
    enum Kind { Stream, Listener, Datagram };
    std::atomic<uint32_t> refs{1};
    Kind kind = Stream;
    int family = AF_UNSPEC;
    bool connected = false;                    // UDP 关联模式
    int fd = -1;
    std::atomic<Scheduler::PollDesc*> pd{nullptr};
    std::atomic<bool> closed{false};
    std::atomic<int64_t> readDeadline{kNoDeadline};
    std::atomic<int64_t> writeDeadline{kNoDeadline};
    DirLock readLock;
    DirLock writeLock;
    std::unique_ptr<UdpReceiveState> udpReceive;

    NetSocket() = default;
    NetSocket(const NetSocket&) = delete;
    NetSocket& operator=(const NetSocket&) = delete;
    void retain() { refs.fetch_add(1, std::memory_order_relaxed); }
    ~NetSocket() {
        if (Scheduler::PollDesc* p = pd.exchange(nullptr, std::memory_order_acq_rel)) {
            if (g_sched && p->owner == g_sched) g_sched->closePoll(p);
        }
        if (fd >= 0) cm_os_close(fd);
    }
};

// 套接字租约：持有侵入式引用计数；非最后一次释放仅做一次原子减一，最后一个释放者在系统栈上销毁套接字。
class Lease {
public:
    explicit Lease(NetSocket* s = nullptr) : s_(s) {}
    Lease(Lease&& other) noexcept : s_(other.s_) { other.s_ = nullptr; }
    Lease& operator=(Lease&& other) noexcept {
        if (this != &other) { reset(); s_ = other.s_; other.s_ = nullptr; }
        return *this;
    }
    Lease(const Lease&) = delete;
    Lease& operator=(const Lease&) = delete;
    ~Lease() { reset(); }
    void reset() {
        NetSocket* s = s_;
        s_ = nullptr;
        if (!s) return;
        if (s->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            onSystem([s] { delete s; });
        }
    }
    explicit operator bool() const { return s_ != nullptr; }
    NetSocket& operator*() const { return *s_; }
    NetSocket* operator->() const { return s_; }
    NetSocket* get() const { return s_; }
private:
    NetSocket* s_ = nullptr;
};

// 分块网络句柄表：查找路径仅在目标槽位上做极短自旋，不触碰全局互斥锁或哈希表。
struct alignas(64) NetSlot {
    runtime::sync::SpinLock lock;
    uint32_t gen = 1;
    NetSocket* sock = nullptr;
};

constexpr uint32_t kNetChunkBits = 10;
constexpr uint32_t kNetChunkSize = 1u << kNetChunkBits; // 1024
constexpr uint32_t kNetMaxChunks = 1024;                // 最多 1,048,576 个并发套接字槽位

struct NetTable {
    std::atomic<NetSlot*> chunks[kNetMaxChunks]{};
    std::atomic<uint32_t> highWater{0};
    std::mutex allocMu;
    std::vector<uint32_t> freeSlots;
} g_netTable;

void attachNetPoll(NetSocket* s) {
    if (!s || s->fd < 0 || !g_sched) return;
    if (s->pd.load(std::memory_order_relaxed) != nullptr) return;
    short ev = (s->kind == NetSocket::Listener)
        ? static_cast<short>(POLLIN)
        : static_cast<short>(POLLIN | POLLOUT);
    s->pd.store(g_sched->openPoll(s->fd, ev, false), std::memory_order_release);
}

// 接管 s 的一个初始引用（s->refs >= 1），返回带世代号的 64 位正句柄。须在系统栈上调用。
int64_t registerNet(NetSocket* s) {
    attachNetPoll(s);
    uint32_t idx = 0;
    NetSlot* chunk = nullptr;
    {
        std::lock_guard<std::mutex> guard(g_netTable.allocMu);
        if (!g_netTable.freeSlots.empty()) {
            idx = g_netTable.freeSlots.back();
            g_netTable.freeSlots.pop_back();
            chunk = g_netTable.chunks[idx >> kNetChunkBits].load(std::memory_order_relaxed);
        } else {
            idx = g_netTable.highWater.load(std::memory_order_relaxed);
            uint32_t chunkIdx = idx >> kNetChunkBits;
            if (chunkIdx >= kNetMaxChunks) {
                delete s;
                return -1;
            }
            chunk = g_netTable.chunks[chunkIdx].load(std::memory_order_relaxed);
            if (!chunk) {
                chunk = new NetSlot[kNetChunkSize];
                g_netTable.chunks[chunkIdx].store(chunk, std::memory_order_release);
            }
            g_netTable.highWater.store(idx + 1, std::memory_order_release);
        }
    }
    NetSlot& slot = chunk[idx & (kNetChunkSize - 1)];
    uint32_t gen = 0;
    {
        std::lock_guard<runtime::sync::SpinLock> sl(slot.lock);
        gen = ++slot.gen;
        if (gen == 0 || gen >= 0x7fffffffU) {
            slot.gen = 1;
            gen = 1;
        }
        slot.sock = s;
    }
    return static_cast<int64_t>((static_cast<uint64_t>(gen) << 32) | static_cast<uint64_t>(idx + 1));
}

Lease findNet(int64_t handle) {
    if (handle <= 0) return Lease{};
    uint64_t raw = static_cast<uint64_t>(handle);
    uint32_t rawIdx = static_cast<uint32_t>(raw & 0xffffffffULL);
    uint32_t gen = static_cast<uint32_t>(raw >> 32);
    if (rawIdx == 0) return Lease{};
    uint32_t idx = rawIdx - 1;
    if (idx >= g_netTable.highWater.load(std::memory_order_acquire)) return Lease{};
    NetSlot* chunk = g_netTable.chunks[idx >> kNetChunkBits].load(std::memory_order_acquire);
    if (!chunk) return Lease{};
    NetSlot& slot = chunk[idx & (kNetChunkSize - 1)];
    NetSocket* found = nullptr;
    {
        std::lock_guard<runtime::sync::SpinLock> sl(slot.lock);
        if (slot.gen == gen && slot.sock) {
            found = slot.sock;
            found->retain();
        }
    }
    return Lease(found);
}

Lease takeNet(int64_t handle) {
    if (handle <= 0) return Lease{};
    uint64_t raw = static_cast<uint64_t>(handle);
    uint32_t rawIdx = static_cast<uint32_t>(raw & 0xffffffffULL);
    uint32_t gen = static_cast<uint32_t>(raw >> 32);
    if (rawIdx == 0) return Lease{};
    uint32_t idx = rawIdx - 1;
    if (idx >= g_netTable.highWater.load(std::memory_order_acquire)) return Lease{};
    NetSlot* chunk = g_netTable.chunks[idx >> kNetChunkBits].load(std::memory_order_acquire);
    if (!chunk) return Lease{};
    NetSlot& slot = chunk[idx & (kNetChunkSize - 1)];
    NetSocket* removed = nullptr;
    {
        std::lock_guard<runtime::sync::SpinLock> sl(slot.lock);
        if (slot.gen == gen && slot.sock) {
            removed = slot.sock;
            slot.sock = nullptr;
            ++slot.gen;
        }
    }
    if (removed) {
        onSystem([idx] {
            std::lock_guard<std::mutex> guard(g_netTable.allocMu);
            g_netTable.freeSlots.push_back(idx);
        });
    }
    return Lease(removed);
}

// 待处理的网络错误。消息在系统栈上组装为 what[suffix][: detail | : errno]。返回 -1 便于调用方直接返回。
int64_t failNet(bool timedOut, const char* what, const char* suffix = nullptr, int err = 0, const char* detail = nullptr) {
    onSystem([&] {
        std::string message = what;
        if (suffix) message += suffix;
        if (detail) message += std::string(": ") + detail;
        else if (err) message += ": " + errnoText(err);
        PendingState& state = pending();
        const CmClassInfo* cls = timedOut ? g_clsTimeoutError : g_clsRuntimeError;
        void* exc = makeLanguageError(cls, message.c_str());
        state.primary.set(exc, nullptr);
        state.clearSecondary();
    });
    return -1;
}

// 唤醒方向锁上的全部等待者（无等待者时不切栈）。
void wakeDirWaiters(DirLock& d) {
    if (d.state.load(std::memory_order_seq_cst) != 2) return;
    onSystem([&] {
        std::vector<std::function<void()>> woken;
        {
            std::lock_guard<std::mutex> lock(d.mu);
            woken.swap(d.waiters);
        }
        for (auto& wake : woken) wake();
    });
}

// 获得方向锁。返回 false 表示关闭或取消（错误已写入待处理槽）。
bool acquireDir(NetSocket& s, DirLock& d) {
    if (!s.closed.load(std::memory_order_acquire)) {
        uint32_t expected = 0;
        if (d.state.compare_exchange_strong(expected, 1,
                                            std::memory_order_acquire, std::memory_order_relaxed)) {
            if (!s.closed.load(std::memory_order_acquire)) return true;
            uint32_t one = 1;
            if (!d.state.compare_exchange_strong(one, 0,
                                                 std::memory_order_release, std::memory_order_relaxed)) {
                onSystem([&] {
                    std::vector<std::function<void()>> woken;
                    {
                        std::lock_guard<std::mutex> lock(d.mu);
                        d.state.store(0, std::memory_order_release);
                        woken.swap(d.waiters);
                    }
                    for (auto& wake : woken) wake();
                });
            }
            failNet(false, "套接字已关闭");
            return false;
        }
    }
    for (;;) {
        if (s.closed.load(std::memory_order_acquire)) {
            failNet(false, "套接字已关闭");
            return false;
        }
        uint32_t expected = 0;
        if (d.state.compare_exchange_strong(expected, 1,
                                            std::memory_order_acquire, std::memory_order_relaxed)) {
            if (!s.closed.load(std::memory_order_acquire)) return true;
        }
        bool closedNow = false;
        bool acquiredSlow = false;
        bool resumed = Scheduler::parkQuiet([&](std::function<void()> wake) {
            bool ready = false;
            {
                std::lock_guard<std::mutex> lock(d.mu);
                if (s.closed.load(std::memory_order_seq_cst)) {
                    closedNow = true;
                    ready = true;
                } else {
                    uint32_t cur = d.state.load(std::memory_order_acquire);
                    if (cur == 0) {
                        uint32_t zero = 0;
                        if (d.state.compare_exchange_strong(zero, 1,
                                                            std::memory_order_acquire, std::memory_order_relaxed)) {
                            acquiredSlow = true;
                            ready = true;
                        }
                    }
                    if (!ready) {
                        d.state.store(2, std::memory_order_seq_cst);
                        if (s.closed.load(std::memory_order_seq_cst)) {
                            closedNow = true;
                            ready = true;
                        } else {
                            d.waiters.push_back(wake);
                        }
                    }
                }
            }
            if (ready) wake();
        });
        if (!resumed) {
            if (acquiredSlow) {
                uint32_t one = 1;
                if (!d.state.compare_exchange_strong(one, 0,
                                                     std::memory_order_release, std::memory_order_relaxed)) {
                    onSystem([&] {
                        std::vector<std::function<void()>> woken;
                        {
                            std::lock_guard<std::mutex> lock(d.mu);
                            d.state.store(0, std::memory_order_release);
                            woken.swap(d.waiters);
                        }
                        for (auto& wake : woken) wake();
                    });
                }
            }
            cancelPending();
            return false;
        }
        if (closedNow) {
            failNet(false, "套接字已关闭");
            return false;
        }
        if (acquiredSlow) return true;
    }
}

void releaseDir(DirLock& d) {
    uint32_t expected = 1;
    if (d.state.compare_exchange_strong(expected, 0,
                                        std::memory_order_release, std::memory_order_relaxed)) {
        return;
    }
    onSystem([&] {
        std::vector<std::function<void()>> woken;
        {
            std::lock_guard<std::mutex> lock(d.mu);
            d.state.store(0, std::memory_order_release);
            woken.swap(d.waiters);
        }
        for (auto& wake : woken) wake();
    });
}

// RAII：利用对象生命周期管理资源，离开作用域时自动释放。
// RAII 持有方向锁。
class DirHold {
public:
    DirHold(NetSocket& s, DirLock& d) : s_(s), d_(d) {}
    DirHold(const DirHold&) = delete;
    DirHold& operator=(const DirHold&) = delete;
    ~DirHold() { release(); }
    bool acquire() {
        if (!acquireDir(s_, d_)) return false;
        held_ = true;
        return true;
    }
    void release() {
        if (!held_) return;
        held_ = false;
        releaseDir(d_);
    }
private:
    NetSocket& s_;
    DirLock& d_;
    bool held_ = false;
};

enum class Wait { Ready, Closed, Cancelled, Failed };

// 宿主线程(测试)没有调度器：直接在系统栈上阻塞等待。
Wait waitHost(NetSocket& s, short events, int64_t deadline) {
    onSystem([&] {
        for (;;) {
            int timeout = -1;
            if (deadline != kNoDeadline) {
                const int64_t now = monotonicNowMs();
                const int64_t left = deadline > now ? deadline - now : 0;
                if (left > INT_MAX) timeout = INT_MAX;
                else timeout = static_cast<int>(left);
            }
            struct pollfd pfd{};
#if defined(_WIN32)
            pfd.fd = static_cast<SOCKET>(s.fd);
#else
            pfd.fd = s.fd;
#endif
            pfd.events = events;
            pfd.revents = 0;
            const int rc = runtime::platform::poll(&pfd, 1, timeout);
            if (rc > 0) break;
            if (rc < 0 && errno == EINTR) continue;
            // 超过宿主单次 poll 上限时分段等待，避免把极远期期限截成负数。
            if (rc == 0 && deadline != kNoDeadline && monotonicNowMs() < deadline) continue;
            break;
        }
    });
    return s.closed.load(std::memory_order_acquire) ? Wait::Closed : Wait::Ready;
}

// 调度器挂起-唤醒等待：POSIX 的主路径。Windows 上经 CMINUS_WIN_POLLER=park
// 启用同一路径（绕过 waitNet 里 poll(0)+Sleep 的忙轮询），默认仍走 legacy。
Wait waitParked(NetSocket& s, short events, int64_t deadline) {
    Scheduler::PollDesc* pd = s.pd.load(std::memory_order_acquire);
    if (!pd) return s.closed.load(std::memory_order_acquire) ? Wait::Closed : Wait::Ready;
    int64_t deadlineNs = deadlineMillisToNanos(deadline);
    runtime::netMile(5, static_cast<uintptr_t>(events), static_cast<uintptr_t>(s.fd),
                     static_cast<uintptr_t>(deadlineNs));
    if (runtime::netTraceEnabled()) {
        std::fprintf(stderr, "[cab] waitParked enter fd=%d ev=%04x deadlineNs=%lld pd=%p\n",
                     s.fd, static_cast<unsigned>(events), static_cast<long long>(deadlineNs),
                     static_cast<void*>(pd));
        std::fflush(stderr);
    }
    bool ok = Scheduler::waitPollQuiet(pd, events, deadlineNs);
    runtime::netMile(6, static_cast<uintptr_t>(ok ? 1 : 0), static_cast<uintptr_t>(s.fd),
                     static_cast<uintptr_t>(static_cast<int>(Scheduler::lastResumeStatus())));
    if (runtime::netTraceEnabled()) {
        std::fprintf(stderr, "[cab] waitParked fd=%d ev=%04x ok=%d closed=%d resume=%d\n",
                     s.fd, static_cast<unsigned>(events), ok ? 1 : 0,
                     s.closed.load(std::memory_order_acquire) ? 1 : 0,
                     static_cast<int>(Scheduler::lastResumeStatus()));
        std::fflush(stderr);
    }
    if (ok) {
        return s.closed.load(std::memory_order_acquire) ? Wait::Closed : Wait::Ready;
    }
    if (s.closed.load(std::memory_order_acquire)) return Wait::Closed;
    auto status = Scheduler::lastResumeStatus();
    return status == Scheduler::ResumeStatus::Cancelled
        ? Wait::Cancelled : Wait::Failed;
}

#if defined(_WIN32)
// Windows 网络等待策略：legacy（默认）为 poll(0)+Sleep(1ms)，已在 Win11 验证；
// park 走与 POSIX 相同的挂起-唤醒路径，待虚拟机实测 AV 遗留问题后决定默认值。
bool winParkNetPoll() {
    static const bool park = [] {
        const char* mode = std::getenv("CMINUS_WIN_POLLER");
        return mode && std::strcmp(mode, "park") == 0;
    }();
    return park;
}
#endif

// 挂起直到 fd 满足 events、期限到达、套接字关闭或任务取消。语言栈帧仅含标量寄存器参数，零堆分配。
Wait waitNet(NetSocket& s, short events, int64_t deadline) {
    if (!g_sched) return waitHost(s, events, deadline);
#if defined(_WIN32)
    if (winParkNetPoll()) return waitParked(s, events, deadline);
    // Win64：waitPollQuiet(park Poll) 返回后再 systemCall 会 AV；Sleep park 则正常。
    // WSAPoll 的 events 不能带 POLLERR/HUP/NVAL（否则 WSAEINVAL）；那些只出现在 revents。
    // 用 poll(0) + Sleep(1ms) 协作等待，单 M 下也能让对端 go 前进。
    for (;;) {
        if (s.closed.load(std::memory_order_acquire)) return Wait::Closed;
        if (deadline != kNoDeadline && monotonicNowMs() >= deadline) return Wait::Ready;
        int pr = 0;
        onSystem([&] {
            struct pollfd pfd{};
            pfd.fd = static_cast<SOCKET>(s.fd);
            pfd.events = events;
            pfd.revents = 0;
            pr = runtime::platform::poll(&pfd, 1, 0);
        });
        if (pr > 0) return Wait::Ready;
        if (deadline != kNoDeadline) {
            int64_t left = deadline - monotonicNowMs();
            if (left <= 0) return Wait::Ready;
        }
        if (!suspendLanguage(Scheduler::Action{Scheduler::Action::Sleep, std::chrono::milliseconds(1)}))
            return Scheduler::lastResumeStatus() == Scheduler::ResumeStatus::Cancelled ? Wait::Cancelled : Wait::Failed;
    }
#else
    return waitParked(s, events, deadline);
#endif
}

// 反复在系统栈上执行 step，直到成功、出错、超时或取消。
// 在发起非阻塞系统调用前先清除该方向的旧就绪位，使随后的边沿事件不会丢失也不会空转重试。
template <class Step>
int64_t runNet(NetSocket& s, bool writing, short events, const char* what, Step&& step) {
    int64_t deadline = (writing ? s.writeDeadline : s.readDeadline).load(std::memory_order_acquire);
    for (;;) {
        if (s.closed.load(std::memory_order_acquire)) return failNet(false, "套接字已关闭");
        if (deadline != kNoDeadline && monotonicNowMs() >= deadline)
            return failNet(true, what, "超时");
        if (Scheduler::PollDesc* pd = s.pd.load(std::memory_order_acquire))
            pd->clearReady(events);
        int64_t result = 0;
        bool wouldBlock = false;
        onSystem([&] { result = step(wouldBlock); });
        if (!wouldBlock) {
            if (result < 0) return failNet(false, what, "失败", static_cast<int>(-result));
            return result;
        }
        // PollDesc 在通知先到时保存 kReady，登记先完成时直接唤醒等待者。
        // 无需再用 poll(0) 检查就绪状态。
        Wait w = waitNet(s, events, deadline);
        if (w == Wait::Cancelled) { cancelPending(); return -1; }
        if (w == Wait::Failed) return failNet(false, what, "等待失败", EIO);
    }
}

// 解析地址：数字地址在系统栈上直接解析；名称走阻塞通道上的 getaddrinfo。
// 语言栈上只保留 gai 返回码与结果链表的指针。
struct AddrList {
    addrinfo* head = nullptr;
    AddrList() = default;
    AddrList(const AddrList&) = delete;
    AddrList& operator=(const AddrList&) = delete;
    ~AddrList() {
        addrinfo* h = head;
        head = nullptr;
        if (h) onSystem([&] { freeaddrinfo(h); });
    }
};

// 在系统栈上调用 getaddrinfo；addrinfo 与服务名都是这里的局部。
int lookupAddress(const std::string& host, int64_t port, int socktype, int flags, addrinfo** head) {
    std::string service = std::to_string(port);
    const char* node = host.empty() ? nullptr : host.c_str();
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = socktype;
    hints.ai_flags = flags;
    return ::getaddrinfo(node, service.c_str(), &hints, head);
}

// 返回 false 表示等待期间被取消。gai 为 getaddrinfo 的返回码。
bool resolveAddress(const std::string& host, int64_t port, int socktype, int flags, AddrList& out, int& gai) {
    onSystem([&] { gai = lookupAddress(host, port, socktype, flags | AI_NUMERICHOST, &out.head); });
    if (gai == 0) return true;
    onSystem([&] { if (out.head) { freeaddrinfo(out.head); out.head = nullptr; } });
    bool finished = blocking([&] { gai = lookupAddress(host, port, socktype, flags, &out.head); });
    if (!finished) {
        cancelPending();
        return false;
    }
    return true;
}

std::string textOf(const uint8_t* data, int64_t length) {
    return length > 0 ? std::string(reinterpret_cast<const char*>(data), static_cast<size_t>(length)) : std::string();
}

// 创建非阻塞、带 close-on-exec 的套接字。失败返回 -errno。
int openSocket(int family, int socktype, int protocol) {
    runtime::platform::ensureWinsock();
    int fd = static_cast<int>(::socket(family, socktype, protocol));
#if defined(_WIN32)
    if (fd == static_cast<int>(INVALID_SOCKET)) {
        runtime::platform::setErrnoFromWsa();
        return -errno;
    }
#else
    if (fd < 0) return -errno;
    ::fcntl(fd, F_SETFD, FD_CLOEXEC);
#endif
    if (runtime::platform::setNonBlocking(fd) != 0) {
        int err = errno;
        cm_os_close(fd);
        return -err;
    }
#ifdef SO_NOSIGPIPE
    int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    return fd;
}

// 把地址格式化为数值 IP 与端口。
bool formatAddress(const sockaddr_storage& ss, std::string& host, int64_t& port) {
    char buf[INET6_ADDRSTRLEN] = {0};
    if (ss.ss_family == AF_INET) {
        auto* in = reinterpret_cast<const sockaddr_in*>(&ss);
        if (!::inet_ntop(AF_INET, &in->sin_addr, buf, sizeof(buf))) return false;
        port = ntohs(in->sin_port);
    } else if (ss.ss_family == AF_INET6) {
        auto* in6 = reinterpret_cast<const sockaddr_in6*>(&ss);
        if (!::inet_ntop(AF_INET6, &in6->sin6_addr, buf, sizeof(buf))) return false;
        port = ntohs(in6->sin6_port);
    } else {
        return false;
    }
    host = buf;
    return true;
}

// 在系统栈上读取端点地址：peer 为真时查询对端。文本形式为 "IP:端口" 或 "[IP]:端口"。
// 失败时 err 为 errno；err 为 0 表示地址族未知。
bool socketEndpoint(int fd, bool peer, std::string& text, int64_t& port, int& err) {
    sockaddr_storage ss{};
    socklen_t len = sizeof(ss);
    int rc = peer ? runtime::platform::getpeernameSocket(fd, reinterpret_cast<sockaddr*>(&ss), &len)
                  : runtime::platform::getsocknameSocket(fd, reinterpret_cast<sockaddr*>(&ss), &len);
    if (rc != 0) { err = errno; return false; }
    std::string host;
    if (!formatAddress(ss, host, port)) { err = 0; return false; }
    text = ss.ss_family == AF_INET6 ? "[" + host + "]:" + std::to_string(port)
                                    : host + ":" + std::to_string(port);
    return true;
}

// 在系统栈上打开套接字并按动作设置：TCP 监听、UDP 绑定或 UDP 关联。
// 依次尝试地址列表。成功时登记句柄并返回；失败返回 -1，lastError 为最后一个 errno。
int64_t openFirst(const addrinfo* list, int socktype, NetAction action, int& lastError) {
    lastError = 0;
    for (const addrinfo* ai = list; ai; ai = ai->ai_next) {
        int fd = openSocket(ai->ai_family, socktype, ai->ai_protocol);
        if (fd < 0) { lastError = -fd; continue; }
        int rc = 0, err = 0;
        if (action == kActListen) {
            int one = 1;
            runtime::platform::setsockoptInt(fd, SOL_SOCKET, SO_REUSEADDR, one);
            rc = runtime::platform::bindSocket(fd, ai->ai_addr, ai->ai_addrlen);
            if (rc == 0) rc = runtime::platform::listenSocket(fd, SOMAXCONN);
        } else if (action == kActBind) {
            rc = runtime::platform::bindSocket(fd, ai->ai_addr, ai->ai_addrlen);
        } else {
            rc = runtime::platform::connectSocket(fd, ai->ai_addr, ai->ai_addrlen);
        }
        if (rc != 0) err = errno;
        if (rc == 0) {
            auto* s = new NetSocket();
            s->kind = socktype == SOCK_STREAM ? NetSocket::Listener : NetSocket::Datagram;
            s->family = ai->ai_family;
            s->connected = action == kActConnect;
            s->fd = fd;
            int64_t handle = registerNet(s);
            if (handle < 0) lastError = ENOMEM;
            return handle;
        }
        cm_os_close(fd);
        lastError = err;
    }
    return -1;
}

// 在系统栈上构造与销毁堆对象，语言栈上仅占一个指针槽位。
template <class T>
class SysBox {
public:
    SysBox() = default;
    SysBox(const SysBox&) = delete;
    SysBox& operator=(const SysBox&) = delete;
    ~SysBox() { reset(); }
    void adopt(T* raw) {
        if (p_ == raw) return;
        reset();
        p_ = raw;
    }
    void reset() {
        T* p = p_;
        p_ = nullptr;
        if (p) onSystem([p] { delete p; });
    }
    explicit operator bool() const { return p_ != nullptr; }
    T& operator*() const { return *p_; }
    T* operator->() const { return p_; }
    T* get() const { return p_; }
private:
    T* p_ = nullptr;
};

struct EndpointOp {
    std::string name;
    AddrList list;
};

// 地址解析加 openFirst：TCP 监听与 UDP 绑定/关联共用。
int64_t openEndpoint(const uint8_t* host, int64_t hostLength, int64_t port, int socktype, NetAction action, const char* what) {
    if (port < 0 || port > 65535) return failNet(false, "端口超出范围");
    SysBox<EndpointOp> op;
    onSystem([&] {
        auto* raw = new EndpointOp();
        raw->name = textOf(host, hostLength);
        op.adopt(raw);
    });
    int gai = 0;
    int flags = action == kActConnect ? 0 : AI_PASSIVE;   // 监听与绑定使用通配地址
    if (!resolveAddress(op->name, port, socktype, flags, op->list, gai)) return -1;
    if (gai != 0) return failNet(false, what, nullptr, 0, ::gai_strerror(gai));
    int64_t handle = -1;
    int lastError = 0;
    onSystem([&] { handle = openFirst(op->list.head, socktype, action, lastError); });
    if (handle < 0) return failNet(false, what, nullptr, lastError);
    return handle;
}

// 发送到指定地址的状态（数据、地址名与解析结果），放在堆上以免占用语言栈。
struct SendToOp {
    std::string data;
    std::string name;
    AddrList list;
    addrinfo* target = nullptr;
};

// 解析目标地址并选出与套接字地址族一致的一个。返回 false 表示错误或取消（待处理槽已写入）。
bool prepareSendTo(SendToOp& op, int family, int64_t port) {
    int gai = 0;
    if (!resolveAddress(op.name, port, SOCK_DGRAM, 0, op.list, gai)) return false;
    if (gai != 0) { failNet(false, "发送失败", nullptr, 0, ::gai_strerror(gai)); return false; }
    onSystem([&] {
        for (addrinfo* ai = op.list.head; ai; ai = ai->ai_next) {
            if (ai->ai_family == family) { op.target = ai; break; }
        }
    });
    if (!op.target) { failNet(false, "目标地址族与套接字不一致"); return false; }
    return true;
}

// UDP 接收结果：由 cm_net_udp_receive 产生，经 cm_net_packet_* 取出，取出完毕后释放。
struct PacketRec {
    std::string data;
    std::string host;
    int64_t port = 0;
};
std::mutex g_packetMutex;
std::unordered_map<int64_t, PacketRec> g_packets;
int64_t g_packetNext = 1;

} // 结束匿名命名空间

extern "C" {

// ---- 时钟 ----------------------------------------------------------------

int64_t cm_time_monotonic_ms(void) {
    return monotonicNowMs();
}

// ---- 安全随机数 ----------------------------------------------------------------

namespace {
bool fillOsRandom(unsigned char* buf, size_t len) {
#if defined(_WIN32)
    HCRYPTPROV prov = 0;
    if (!CryptAcquireContextW(&prov, nullptr, nullptr, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT)) return false;
    BOOL ok = CryptGenRandom(prov, static_cast<DWORD>(len), buf);
    CryptReleaseContext(prov, 0);
    return ok == TRUE;
#else
#if defined(__APPLE__) && TARGET_OS_IPHONE
    ::arc4random_buf(buf, len);
    return true;
#elif (defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__linux__)) && !defined(__ANDROID__)
    // Android API 24 的 bionic 没有 getentropy，下面用 /dev/urandom。
    if (::getentropy(buf, len) == 0) return true;
#endif
    int fd = ::open("/dev/urandom", O_RDONLY);
    if (fd < 0) return false;
    size_t off = 0;
    while (off < len) {
        ssize_t n = ::read(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            return false;
        }
        if (n == 0) {
            ::close(fd);
            return false;
        }
        off += static_cast<size_t>(n);
    }
    ::close(fd);
    return true;
#endif
}
} // 结束匿名命名空间。

void* cm_random_bytes(int64_t n) {
    if (n < 0) {
        onSystem([&] { raiseRuntimeError("random: 长度不能为负", nullptr); });
        return nullptr;
    }
    if (n == 0) return makeByteArray(nullptr, 0);
    if (n > 16 * 1024 * 1024) {
        onSystem([&] { raiseRuntimeError("random: 单次最多 16 MiB", nullptr); });
        return nullptr;
    }
    void* result = nullptr;
    bool ok = false;
    onSystem([&] {
        std::unique_ptr<unsigned char[]> buf(new unsigned char[static_cast<size_t>(n)]);
        size_t off = 0;
        while (off < static_cast<size_t>(n)) {
            size_t chunk = static_cast<size_t>(n) - off;
            if (chunk > 256) chunk = 256; // getentropy 单次上限
            if (!fillOsRandom(buf.get() + off, chunk)) {
                raiseRuntimeError("random: 无法读取系统熵源", nullptr);
                return;
            }
            off += chunk;
        }
        result = newByteArray(reinterpret_cast<const char*>(buf.get()), static_cast<size_t>(n));
        ok = true;
    });
    return ok ? result : nullptr;
}

// ---- TCP 网络接口 ----------------------------------------------------------------

// 主动连接：依次尝试地址。非阻塞连接的完成等待在语言栈上挂起，其余步骤都在系统栈上。
int64_t cm_net_tcp_connect(const uint8_t* host, int64_t hostLength, int64_t port) {
    if (port < 0 || port > 65535) return failNet(false, "端口超出范围");
    struct Attempt {
        std::string name;
        AddrList list;
        Lease sock;
        int gai = 0;
        int lastError = 0;
    };
    SysBox<Attempt> op;
    onSystem([&] {
        auto* raw = new Attempt();
        raw->name = textOf(host, hostLength);
        op.adopt(raw);
    });
    if (!resolveAddress(op->name, port, SOCK_STREAM, 0, op->list, op->gai)) return -1;
    if (op->gai != 0) return failNet(false, "连接失败", nullptr, 0, ::gai_strerror(op->gai));

    for (addrinfo* ai = op->list.head; ai; ai = ai->ai_next) {
        int state = 0;   // 0 已连接，1 进行中，<0 为 -errno
        onSystem([&] {
            op->sock.reset();
            int fd = openSocket(ai->ai_family, SOCK_STREAM, ai->ai_protocol);
            if (fd < 0) { state = fd; return; }
            auto* raw = new NetSocket();
            raw->kind = NetSocket::Stream;
            raw->family = ai->ai_family;
            raw->fd = fd;
            op->sock = Lease(raw);
            if (runtime::platform::connectSocket(fd, ai->ai_addr, ai->ai_addrlen) == 0) {
                state = 0;
            } else if (errno == EINPROGRESS || errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                // Windows 非阻塞 connect 返回 WSAEWOULDBLOCK（映射为 EAGAIN）。
                attachNetPoll(raw);
                state = 1;
            } else {
                state = -errno;
            }
        });
        while (state == 1) {
            Wait w = waitNet(*op->sock, POLLOUT, kNoDeadline);
            if (w == Wait::Cancelled) { cancelPending(); return -1; }
            if (w != Wait::Ready) return failNet(false, "连接等待失败", nullptr, EIO);
            onSystem([&] {
                if (Scheduler::PollDesc* pd = op->sock->pd.load(std::memory_order_acquire))
                    pd->clearReady(POLLOUT);
                int err = 0;
                socklen_t len = sizeof(err);
                runtime::platform::getsockoptInt(op->sock->fd, SOL_SOCKET, SO_ERROR, &err, &len);
                if (err != 0) {
                    state = -err;
                    return;
                }
                sockaddr_storage peer{};
                socklen_t plen = sizeof(peer);
                if (runtime::platform::getpeernameSocket(op->sock->fd, reinterpret_cast<sockaddr*>(&peer), &plen) == 0) {
                    state = 0;
                } else if (errno == ENOTCONN) {
                    struct pollfd pfd{};
#if defined(_WIN32)
                    pfd.fd = static_cast<SOCKET>(op->sock->fd);
                    pfd.events = POLLOUT; // POLLERR/HUP 仅作 revents
#else
                    pfd.fd = op->sock->fd;
                    pfd.events = static_cast<short>(POLLOUT | POLLERR | POLLHUP);
#endif
                    pfd.revents = 0;
                    if (runtime::platform::poll(&pfd, 1, 0) > 0 && (pfd.revents & (POLLERR | POLLHUP)))
                        state = -ECONNREFUSED;
                    else
                        state = 1;
                } else {
                    state = -errno;
                }
            });
        }
        if (state == 0) {
            int64_t handle = -1;
            onSystem([&] {
                NetSocket* raw = op->sock.get();
                raw->retain();
                op->sock.reset();
                handle = registerNet(raw);
            });
            if (handle < 0) return failNet(false, "连接失败", nullptr, ENOMEM);
            return handle;
        }
        op->lastError = -state;
        op->sock.reset();
    }
    return failNet(false, "连接失败", nullptr, op->lastError);
}

int64_t cm_net_tcp_listen(const uint8_t* host, int64_t hostLength, int64_t port) {
    return openEndpoint(host, hostLength, port, SOCK_STREAM, kActListen, "监听失败");
}

int64_t cm_net_tcp_accept(int64_t listener) {
    Lease lease = findNet(listener);
    if (!lease || lease->kind != NetSocket::Listener) {
        return failNet(false, "套接字已关闭或不是监听套接字");
    }
    DirHold hold(*lease, lease->readLock);
    if (!hold.acquire()) return -1;
    int64_t fd = runNet(*lease, false, POLLIN, "接受连接", [&](bool& wouldBlock) -> int64_t {
        for (;;) {
            int child = runtime::platform::acceptSocket(lease->fd, nullptr, nullptr);
            if (child >= 0) {
#if !defined(_WIN32)
                ::fcntl(child, F_SETFD, FD_CLOEXEC);
#endif
                runtime::platform::setNonBlocking(child);
#ifdef SO_NOSIGPIPE
                int one = 1;
                ::setsockopt(child, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
                return child;
            }
            if (errno == EINTR || errno == ECONNABORTED) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) { wouldBlock = true; return 0; }
            return -errno;
        }
    });
    hold.release();
    if (fd < 0) return -1;
    int family = lease->family;
    int64_t handle = -1;
    onSystem([&] {
        auto* s = new NetSocket();
        s->kind = NetSocket::Stream;
        s->family = family;
        s->fd = static_cast<int>(fd);
        handle = registerNet(s);
    });
    if (handle < 0) return failNet(false, "接受连接失败", nullptr, ENOMEM);
    return handle;
}

int64_t cm_net_tcp_read_into(int64_t handle, void* bytes, int64_t offset, int64_t count) {
    auto* array = static_cast<ArrayObject*>(bytes);
    if (!array || offset < 0 || count < 0 || offset > array->length || count > array->length - offset)
        return failNet(false, "readInto: 缓冲区范围非法");
    if (!count) return 0;
    Lease lease = findNet(handle);
    if (!lease || lease->kind != NetSocket::Stream) return failNet(false, "套接字已关闭或不是 TCP 流");
    DirHold hold(*lease, lease->readLock);
    if (!hold.acquire()) return -1;
    RootSet roots;
    onSystem([&] { roots.add(bytes); });
    int64_t got = runNet(*lease, false, POLLIN, "读取", [&](bool& wouldBlock) -> int64_t {
        {
            std::lock_guard<runtime::sync::SpinLock> guard(g_atomicShards[atomicShardOf(arrayTarget(bytes))].lock);
            auto* target = static_cast<ArrayObject*>(roots.get(0));
            for (;;) {
                ssize_t n = runtime::platform::recvSocket(lease->fd,
                    static_cast<char*>(target->data) + offset,
                    static_cast<size_t>(count) > kMaxReadChunk ? kMaxReadChunk : static_cast<size_t>(count), 0);
                if (n >= 0) { return n; }
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) { wouldBlock = true; return 0; }
                return -errno;
            }
        }
    });
    onSystem([&] { roots.release(); });
    return got;
}

void* cm_net_tcp_read(int64_t handle, int64_t count) {
    if (count < 0) { failNet(false, "read: count 不能为负数"); return nullptr; }
    if (count == 0) return makeByteArray(nullptr, 0);
    Lease lease = findNet(handle);
    if (!lease || lease->kind != NetSocket::Stream) { failNet(false, "套接字已关闭或不是 TCP 流"); return nullptr; }
    DirHold hold(*lease, lease->readLock);
    if (!hold.acquire()) return nullptr;
    size_t want = static_cast<size_t>(count) > kMaxReadChunk ? kMaxReadChunk : static_cast<size_t>(count);
    void* result = nullptr;
    RootSet roots;
    onSystem([&] {
        void* header = heapAllocateObject(sizeof(ArrayObject), &kByteArrayDesc);
        roots.add(header);
        void* data = g_heap->allocateLean(want, nullptr);
        auto* array = static_cast<ArrayObject*>(header);
        g_heap->store(array->data, data);
        array->length = 0;
        array->capacity = static_cast<int64_t>(want);
    });
    int64_t got = runNet(*lease, false, POLLIN, "读取", [&](bool& wouldBlock) -> int64_t {
        auto* array = static_cast<ArrayObject*>(roots.get(0));
        for (;;) {
            ssize_t n = runtime::platform::recvSocket(lease->fd, array->data, want, 0);
            if (n >= 0) {
                array->length = static_cast<int64_t>(n);
                result = array;
                return static_cast<int64_t>(n);
            }
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) { wouldBlock = true; return 0; }
            return -errno;
        }
    });
    onSystem([&] { roots.release(); });
    hold.release();
    if (got < 0) return nullptr;
    return result;
}

int64_t cm_net_tcp_write(int64_t handle, void* bytes) {
    Lease lease = findNet(handle);
    if (!lease || lease->kind != NetSocket::Stream) return failNet(false, "套接字已关闭或不是 TCP 流");
    if (!bytes) return 0;
    DirHold hold(*lease, lease->writeLock);
    if (!hold.acquire()) return -1;

    // 直接从数组缓冲尝试非阻塞 send。只有 EAGAIN 或短写才为剩余字节做堆快照。
    // 发送读取数组总是经过目标分片锁：atomic 入口会排空该锁，因而不能在
    // active 计数 0→1 的窗口里持有数组做普通发送。
    int64_t fastSent = 0;
    int fastErr = 0;
    bool fastTimedOut = false;
    bool fastClosed = false;
    SysBox<std::string> remData;
    int64_t totalLen = 0;
    int64_t deadline = lease->writeDeadline.load(std::memory_order_acquire);
    auto attemptSend = [&] {
        if (lease->closed.load(std::memory_order_acquire)) { fastClosed = true; return; }
        auto* a = static_cast<ArrayObject*>(bytes);
        if (!a || a->length <= 0 || !a->data) { totalLen = 0; return; }
        totalLen = a->length;
        if (deadline != kNoDeadline && monotonicNowMs() >= deadline) { fastTimedOut = true; return; }
        if (Scheduler::PollDesc* pd = lease->pd.load(std::memory_order_acquire))
            pd->clearReady(POLLOUT);
        const char* ptr = static_cast<const char*>(a->data);
        size_t len = static_cast<size_t>(totalLen);
        for (;;) {
            ssize_t r = runtime::platform::sendSocket(lease->fd, ptr, len, kSendFlags);
            if (r >= 0) {
                fastSent = static_cast<int64_t>(r);
                if (static_cast<size_t>(r) < len)
                    remData.adopt(new std::string(ptr + r, len - static_cast<size_t>(r)));
                return;
            }
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                remData.adopt(new std::string(ptr, len));
                return;
            }
            fastErr = errno;
            return;
        }
    };
    if (!runCoordinated(arrayTarget(bytes), attemptSend)) return -1;
    if (fastClosed) return failNet(false, "套接字已关闭");
    if (fastTimedOut) return failNet(true, "写入", "超时");
    if (fastErr != 0) return failNet(false, "写入", "失败", fastErr);
    if (!remData) return totalLen;

    // 首次 send 未能一次性写完（EAGAIN 或部分写）：先等待可写或继续发送剩余尾部。
    if (fastSent == 0) {
        if (deadline != kNoDeadline && monotonicNowMs() >= deadline)
            return failNet(true, "写入", "超时");
        Wait w = waitNet(*lease, POLLOUT, deadline);
        if (w == Wait::Cancelled) { cancelPending(); return -1; }
        if (w == Wait::Failed) return failNet(false, "写入等待失败", nullptr, EIO);
    }
    std::string* out = remData.get();
    int64_t remTotal = static_cast<int64_t>(out->size());
    int64_t remSent = 0;
    while (remSent < remTotal) {
        int64_t n = runNet(*lease, true, POLLOUT, "写入", [&](bool& wouldBlock) -> int64_t {
            for (;;) {
                ssize_t r = runtime::platform::sendSocket(lease->fd, out->data() + remSent,
                                                         static_cast<size_t>(remTotal - remSent), kSendFlags);
                if (r >= 0) return static_cast<int64_t>(r);
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) { wouldBlock = true; return 0; }
                return -errno;
            }
        });
        if (n < 0) return -1;
        remSent += n;
    }
    return fastSent + remSent;
}

int64_t cm_net_tcp_close_write(int64_t handle) {
    Lease lease = findNet(handle);
    if (!lease || lease->kind != NetSocket::Stream) return failNet(false, "套接字已关闭或不是 TCP 流");
    int rc = 0, err = 0;
    onSystem([&] {
        rc = runtime::platform::shutdownSocket(lease->fd, SHUT_WR);
        if (rc != 0) err = errno;
    });
    if (rc != 0) return failNet(false, "关闭写方向失败", nullptr, err);
    return 0;
}

// ---- 通用 ----------------------------------------------------------------

int64_t cm_net_close(int64_t handle) {
    Lease lease = takeNet(handle);
    if (!lease) return 0;   // 重复关闭是空操作
    lease->closed.store(true, std::memory_order_seq_cst);
    // 取消期限，避免关闭后仍按旧 deadline 空等。
    lease->readDeadline.store(kNoDeadline, std::memory_order_release);
    lease->writeDeadline.store(kNoDeadline, std::memory_order_release);
    wakeDirWaiters(lease->readLock);
    wakeDirWaiters(lease->writeLock);
    if (Scheduler::PollDesc* pd = lease->pd.exchange(nullptr, std::memory_order_acq_rel)) {
        if (g_sched && pd->owner == g_sched) {
            onSystem([pd] { g_sched->closePoll(pd); });
        }
    }
    return 0;
}

int64_t cm_net_local_port(int64_t handle) {
    Lease lease = findNet(handle);
    if (!lease) return failNet(false, "套接字已关闭");
    std::string text;
    int64_t port = 0;
    int err = 0;
    bool ok = false;
    onSystem([&] { ok = socketEndpoint(lease->fd, false, text, port, err); });
    if (!ok) return failNet(false, "查询本地地址失败", nullptr, err);
    return port;
}

void cm_net_remote_address(CmStr* out, int64_t handle) {
    assertNativeOutput(out, "cm_net_remote_address");
    out->data = nullptr;
    out->length = 0;
    Lease lease = findNet(handle);
    if (!lease) { failNet(false, "套接字已关闭"); return; }
    std::string text;
    int64_t port = 0;
    int err = 0;
    bool ok = false;
    onSystem([&] { ok = socketEndpoint(lease->fd, true, text, port, err); });
    if (!ok) { failNet(false, "查询对端地址失败", nullptr, err); return; }
    makeText(out, text.data(), text.size());
}

// which: 0 读期限，1 写期限。milliseconds 为负数时清除期限。
int64_t cm_net_set_deadline(int64_t handle, int64_t which, int64_t milliseconds) {
    Lease lease = findNet(handle);
    if (!lease) return failNet(false, "套接字已关闭");
    int64_t value = milliseconds < 0 ? kNoDeadline : milliseconds;
    if (which == 0) lease->readDeadline.store(value, std::memory_order_release);
    else lease->writeDeadline.store(value, std::memory_order_release);
    return 0;
}

// ---- UDP 网络接口 -----------------------------------------------------------------

int64_t cm_net_udp_listen(const uint8_t* host, int64_t hostLength, int64_t port) {
    return openEndpoint(host, hostLength, port, SOCK_DGRAM, kActBind, "监听失败");
}

int64_t cm_net_udp_connect(const uint8_t* host, int64_t hostLength, int64_t port) {
    return openEndpoint(host, hostLength, port, SOCK_DGRAM, kActConnect, "连接失败");
}

int64_t cm_net_udp_send_to(int64_t handle, const uint8_t* host, int64_t hostLength, int64_t port, void* bytes) {
    Lease lease = findNet(handle);
    if (!lease || lease->kind != NetSocket::Datagram) return failNet(false, "套接字已关闭或不是 UDP 套接字");
    if (lease->connected) return failNet(false, "关联套接字请使用 send");
    if (port < 0 || port > 65535) return failNet(false, "端口超出范围");
    SysBox<SendToOp> op;
    onSystem([&] {
        auto* raw = new SendToOp();
        raw->name = textOf(host, hostLength);
        op.adopt(raw);
    });
    if (!snapshotBytes(bytes, op->data)) return -1;
    if (op->data.size() > kMaxUdpPayload) return failNet(false, "报文超过 65507 字节上限");
    if (!prepareSendTo(*op, lease->family, port)) return -1;

    DirHold hold(*lease, lease->writeLock);
    if (!hold.acquire()) return -1;
    SendToOp* o = op.get();
    int64_t total = static_cast<int64_t>(o->data.size());
    int64_t n = runNet(*lease, true, POLLOUT, "发送", [&](bool& wouldBlock) -> int64_t {
        for (;;) {
            ssize_t r = runtime::platform::sendtoSocket(lease->fd, o->data.data(), o->data.size(), kSendFlags,
                                                       o->target->ai_addr, o->target->ai_addrlen);
            if (r >= 0) return static_cast<int64_t>(r);
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) { wouldBlock = true; return 0; }
            return -errno;
        }
    });
    hold.release();
    if (n < 0) return -1;
    return total;
}

int64_t cm_net_udp_send(int64_t handle, void* bytes) {
    Lease lease = findNet(handle);
    if (!lease || lease->kind != NetSocket::Datagram) return failNet(false, "套接字已关闭或不是 UDP 套接字");
    if (!lease->connected) return failNet(false, "未关联的套接字请使用 sendTo");
    SysBox<std::string> data;
    onSystem([&] { data.adopt(new std::string()); });
    if (!snapshotBytes(bytes, *data)) return -1;
    if (data->size() > kMaxUdpPayload) return failNet(false, "报文超过 65507 字节上限");
    DirHold hold(*lease, lease->writeLock);
    if (!hold.acquire()) return -1;
    std::string* out = data.get();
    int64_t total = static_cast<int64_t>(out->size());
    int64_t n = runNet(*lease, true, POLLOUT, "发送", [&](bool& wouldBlock) -> int64_t {
        for (;;) {
            ssize_t r = runtime::platform::sendSocket(lease->fd, out->data(), out->size(), kSendFlags);
            if (r >= 0) return static_cast<int64_t>(r);
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) { wouldBlock = true; return 0; }
            return -errno;
        }
    });
    hold.release();
    if (n < 0) return -1;
    return total;
}

// 接收一个报文，返回包句柄。报文长于 maxBytes 时丢弃该报文并报错。
int64_t cm_net_udp_receive(int64_t handle, int64_t maxBytes) {
    Lease lease = findNet(handle);
    if (!lease || lease->kind != NetSocket::Datagram) return failNet(false, "套接字已关闭或不是 UDP 套接字");
    if (maxBytes < 0 || maxBytes > static_cast<int64_t>(kUdpBufferBytes - 1))
        return failNet(false, "receive: maxBytes 超出 0 到 65535 的范围");
    DirHold hold(*lease, lease->readLock);
    if (!hold.acquire()) return -1;
    // 读方向锁排除并发接收，后续包可以直接在语言栈上读缓存指针，
    // 只有第一次接收才切到系统栈分配复用缓冲。
    if (!lease->udpReceive) {
        bool bufferReady = false;
        onSystem([&] {
            if (!lease->udpReceive) lease->udpReceive.reset(new UdpReceiveState());
            bufferReady = lease->udpReceive && lease->udpReceive->buffer;
        });
        if (!bufferReady) return -1;
    }
    UdpReceiveState& rx = *lease->udpReceive;
    int64_t got = runNet(*lease, false, POLLIN, "接收", [&](bool& wouldBlock) -> int64_t {
        for (;;) {
            socklen_t len = sizeof(rx.from);
            std::memset(&rx.from, 0, sizeof(rx.from));
            ssize_t n = runtime::platform::recvfromSocket(lease->fd, rx.buffer.get(), kUdpBufferBytes, 0,
                                                         reinterpret_cast<sockaddr*>(&rx.from), &len);
            if (n >= 0) return static_cast<int64_t>(n);
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) { wouldBlock = true; return 0; }
            return -errno;
        }
    });
    if (got < 0) return -1;
    if (got > maxBytes) return failNet(false, "接收的报文超过 maxBytes，已丢弃");
    int64_t token = 0;
    bool ok = false;
    onSystem([&] {
        PacketRec rec;
        rec.data.assign(rx.buffer.get(), static_cast<size_t>(got));
        ok = formatAddress(rx.from, rec.host, rec.port);
        if (!ok) return;
        std::lock_guard<std::mutex> lock(g_packetMutex);
        token = g_packetNext++;
        g_packets[token] = std::move(rec);
    });
    if (!ok) return failNet(false, "接收失败", nullptr, 0, "未知来源地址族");
    return token;
}

void* cm_net_packet_data(int64_t packet) {
    std::string data;
    {
        std::lock_guard<std::mutex> lock(g_packetMutex);
        auto it = g_packets.find(packet);
        if (it != g_packets.end()) data = it->second.data;
    }
    return makeByteArray(data.data(), data.size());
}

void cm_net_packet_host(CmStr* out, int64_t packet) {
    assertNativeOutput(out, "cm_net_packet_host");
    std::string host;
    {
        std::lock_guard<std::mutex> lock(g_packetMutex);
        auto it = g_packets.find(packet);
        if (it != g_packets.end()) host = it->second.host;
    }
    makeText(out, host.data(), host.size());
}

int64_t cm_net_packet_port(int64_t packet) {
    std::lock_guard<std::mutex> lock(g_packetMutex);
    auto it = g_packets.find(packet);
    return it == g_packets.end() ? 0 : it->second.port;
}

void cm_net_packet_free(int64_t packet) {
    std::lock_guard<std::mutex> lock(g_packetMutex);
    g_packets.erase(packet);
}

} // 结束 extern "C" 链接块

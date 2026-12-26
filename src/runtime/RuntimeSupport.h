#pragma once
// 运行时基础支撑：标准库依赖、跨挂起点 TLS 访问规则、轮询代号、
// 时间基准、G0 系统栈线程、可重入执行门闩与自旋工具。
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <deque>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>
#include <csignal>
#include <ctime>
#include "AsyncPreempt.h"
#include "VarSlot.h"
#if defined(__linux__)
#include <ucontext.h>
#endif
#include "Platform.h"
#if defined(__APPLE__)
#include <mach/mach_time.h>
#if defined(__x86_64__) || defined(__aarch64__)
#include <sys/ucontext.h>
#endif
#endif

#include "EventPoller.h"

// 线程局部状态通过不透明的访问器读取。任务可能在任一挂起点之后
// 在另一个 OS 线程上恢复，因此编译器不得复用调用前算出的线程局部地址。
// noinline 加上汇编屏障，使每次调用都重新读取。
#define CM_OPAQUE_TLS __attribute__((noinline))
#define CM_TLS_FENCE() asm volatile("" ::: "memory")

// Read directly by generated Poll instructions (x64 MOV / arm64 LDAR).
// Published after request state, acknowledged before servicing it: a request
// racing with the slow path must remain visible at the next loop boundary.
extern "C" {
#if defined(_WIN32)
__declspec(selectany) alignas(64) std::atomic<uint64_t> cm_poll_epoch{1};
#else
alignas(64) __attribute__((weak)) std::atomic<uint64_t> cm_poll_epoch{1};
#endif
}
static_assert(__atomic_always_lock_free(sizeof(uint64_t), nullptr), "poll epoch must be lock-free");

namespace runtime {
// 仍给 Poll / 取消 / 独占门闩抬任务代际；GC 收尾本身走 call 上的 markOn_/shouldFinishMark。
struct PollSubscriber {
    void* context = nullptr;
    void (*notify)(void*, const void*) = nullptr;
    PollSubscriber* next = nullptr;
};
inline std::mutex& pollSubscribersMutex() { static std::mutex lock; return lock; }
inline PollSubscriber*& pollSubscribers() { static PollSubscriber* head = nullptr; return head; }
inline void publishPollRequest(const void* source = nullptr) {
    cm_poll_epoch.fetch_add(1, std::memory_order_release);
    std::lock_guard<std::mutex> lock(pollSubscribersMutex());
    for (auto* s = pollSubscribers(); s; s = s->next) s->notify(s->context, source);
}


// One shared OS/g0 stack per scheduling worker, never one per language task.
class G0Thread {
    pthread_t thread_{};
    bool joined_ = true;
public:
    static constexpr size_t stackBytes = 1024 * 1024;
    G0Thread() = default;
    G0Thread(const G0Thread&) = delete;
    G0Thread& operator=(const G0Thread&) = delete;
    ~G0Thread() { if (joinable()) std::terminate(); }
    template<class F> void start(F&& fn) {
        std::unique_ptr<std::function<void()>> body(new std::function<void()>(std::forward<F>(fn)));
        pthread_attr_t attr;
        int error = pthread_attr_init(&attr);
        if (error) throw std::system_error(error, std::generic_category());
        error = pthread_attr_setstacksize(&attr, stackBytes);
        if (!error) error = pthread_create(&thread_, &attr, [](void* arg) -> void* {
            std::unique_ptr<std::function<void()>> callback(static_cast<std::function<void()>*>(arg));
            try { (*callback)(); } catch (...) { std::terminate(); }
            return nullptr;
        }, body.get());
        pthread_attr_destroy(&attr);
        if (error) throw std::system_error(error, std::generic_category());
        body.release();
        joined_ = false;
    }
    bool joinable() const { return !joined_; }
    pthread_t native_handle() { return thread_; }
    void join() {
        int error = pthread_join(thread_, nullptr);
        if (error) throw std::system_error(error, std::generic_category());
        joined_ = true;
    }
};

inline bool netTraceEnabled() {
    static const bool enabled = [] {
        const char* setting = std::getenv("CMINUS_NET_TRACE");
        return setting && *setting && std::strcmp(setting, "0") != 0;
    }();
    return enabled;
}
inline void netMile(unsigned stage, uintptr_t a, uintptr_t b, uintptr_t c) {
    if (netTraceEnabled())
        std::fprintf(stderr, "[net] stage=%u a=%llu b=%llu c=%llu\n", stage,
            static_cast<unsigned long long>(a), static_cast<unsigned long long>(b),
            static_cast<unsigned long long>(c));
}

inline int64_t fastSteadyNs() {
#if defined(__APPLE__)
    static const mach_timebase_info_data_t tb = [] {
        mach_timebase_info_data_t info{};
        mach_timebase_info(&info);
        return info;
    }();
    uint64_t t = mach_absolute_time();
    if (tb.numer == tb.denom) return static_cast<int64_t>(t);
    return static_cast<int64_t>((__uint128_t(t) * tb.numer) / tb.denom);
#elif defined(CLOCK_MONOTONIC)
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
#else
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
#endif
}
#if defined(_WIN32)
inline uint64_t fileTimeNs(const FILETIME& t) {
    return ((uint64_t(t.dwHighDateTime) << 32) | uint64_t(t.dwLowDateTime)) * 100ULL;
}
inline int64_t threadCpuNs() {
    FILETIME creation{}, exit{}, kernel{}, user{};
    if (!GetThreadTimes(GetCurrentThread(), &creation, &exit, &kernel, &user)) return 0;
    return static_cast<int64_t>(fileTimeNs(kernel) + fileTimeNs(user));
}
inline int64_t processCpuNs() {
    FILETIME creation{}, exit{}, kernel{}, user{};
    if (!GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel, &user)) return 0;
    return static_cast<int64_t>(fileTimeNs(kernel) + fileTimeNs(user));
}
#else
inline int64_t clockCpuNs(clockid_t clock) {
    struct timespec ts {};
    if (clock_gettime(clock, &ts) != 0) return 0;
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}
inline int64_t threadCpuNs() {
#if defined(CLOCK_THREAD_CPUTIME_ID)
    return clockCpuNs(CLOCK_THREAD_CPUTIME_ID);
#else
    return 0;
#endif
}
inline int64_t processCpuNs() {
#if defined(CLOCK_PROCESS_CPUTIME_ID)
    return clockCpuNs(CLOCK_PROCESS_CPUTIME_ID);
#else
    return 0;
#endif
}
#endif

// 可重入的读者门闩。语言帧持有一个共享租约；分配不获取该门闩。
// 栈帧搬迁和诊断式独占栈操作可获取写者租约；GC 收尾本身不要求全局暂停。
// 每个 OS 线程拥有独占缓存行的原子读者槽位，因此常规 lock_shared / unlock_shared /
// dropShared / restoreShared 全部无互斥锁、无跨核缓存行写争用；只有独占栈操作等待期间走 mutex_。
class ExecutionGate {
    struct alignas(64) ReaderSlot {
        std::atomic<uint32_t> active{0};
    };
    struct SlotChunk {
        static constexpr size_t N = 32;
        ReaderSlot slots[N];
        std::atomic<SlotChunk*> next{nullptr};
    };
    struct Local {
        uint64_t id = 0;
        ReaderSlot* slot = nullptr;
        size_t reads = 0;
        size_t writes = 0;
    };
    std::mutex mutex_;
    std::condition_variable changed_;
    size_t pending_ = 0;
    bool writer_ = false;
    std::atomic<int> stop_{0};
    uint64_t gateId_ = 0;
    std::atomic<SlotChunk*> head_{nullptr};
    std::atomic<size_t> slotCount_{0};
    std::mutex slotAllocMu_;

    static uint64_t nextGateId() {
        static std::atomic<uint64_t> seq{1};
        return seq.fetch_add(1, std::memory_order_relaxed);
    }
    ReaderSlot* allocateSlot() {
        size_t idx = slotCount_.fetch_add(1, std::memory_order_acq_rel);
        std::lock_guard<std::mutex> guard(slotAllocMu_);
        if (!head_.load(std::memory_order_relaxed)) {
            head_.store(new SlotChunk(), std::memory_order_release);
        }
        SlotChunk* chunk = head_.load(std::memory_order_relaxed);
        while (idx >= SlotChunk::N) {
            idx -= SlotChunk::N;
            SlotChunk* nxt = chunk->next.load(std::memory_order_relaxed);
            if (!nxt) {
                nxt = new SlotChunk();
                chunk->next.store(nxt, std::memory_order_release);
            }
            chunk = nxt;
        }
        return &chunk->slots[idx];
    }
    CM_OPAQUE_TLS static Local& localFor(ExecutionGate* gate) {
        CM_TLS_FENCE();
        static thread_local ExecutionGate* cachedGate = nullptr;
        static thread_local uint64_t cachedId = 0;
        static thread_local Local* cachedLocal = nullptr;
        if (cachedGate == gate && cachedId == gate->gateId_) return *cachedLocal;
        static thread_local std::map<ExecutionGate*, Local> state;
        Local& found = state[gate];
        if (found.id != gate->gateId_) {
            found.id = gate->gateId_;
            found.slot = gate->allocateSlot();
            found.reads = 0;
            found.writes = 0;
        }
        cachedGate = gate;
        cachedId = gate->gateId_;
        cachedLocal = &found;
        return found;
    }
    bool otherReadersActive(const ReaderSlot* ignore, std::memory_order order) const {
        size_t total = slotCount_.load(std::memory_order_acquire);
        size_t seen = 0;
        for (SlotChunk* c = head_.load(std::memory_order_acquire); c && seen < total;
             c = c->next.load(std::memory_order_acquire)) {
            for (size_t i = 0; i < SlotChunk::N && seen < total; ++i, ++seen) {
                const ReaderSlot* s = &c->slots[i];
                if (s != ignore && s->active.load(order) != 0) return true;
            }
        }
        return false;
    }
    void publishStop(bool on) {
        stop_.store(on ? 1 : 0, std::memory_order_seq_cst);
        publishPollRequest(this);
    }
    __attribute__((noinline)) void enterSharedSlow(Local& local, size_t addReads) {
        local.slot->active.store(0, std::memory_order_seq_cst);
        std::unique_lock<std::mutex> lock(mutex_);
        // 仅当写者排队时唤醒，避免每个进入慢路径的线程都打扰其他等待者。
        if (pending_ != 0) changed_.notify_all();
        for (;;) {
            changed_.wait(lock, [&] { return !writer_ && pending_ == 0; });
            local.slot->active.store(1, std::memory_order_seq_cst);
            if (!writer_ && pending_ == 0 && stop_.load(std::memory_order_seq_cst) == 0) {
                local.reads = addReads;
                return;
            }
            local.slot->active.store(0, std::memory_order_seq_cst);
        }
    }
    __attribute__((noinline)) void notifyStopWaiters() {
        std::lock_guard<std::mutex> lock(mutex_);
        changed_.notify_all();
    }
public:
    ExecutionGate() : gateId_(nextGateId()) {}
    ~ExecutionGate() {
        SlotChunk* cur = head_.load(std::memory_order_relaxed);
        while (cur) {
            SlotChunk* nxt = cur->next.load(std::memory_order_relaxed);
            delete cur;
            cur = nxt;
        }
    }
    ExecutionGate(const ExecutionGate&) = delete;
    ExecutionGate& operator=(const ExecutionGate&) = delete;

    bool exclusivePending() const { return stop_.load(std::memory_order_acquire) != 0; }
    void lock_shared() {
        auto& local = localFor(this);
        if (local.reads || local.writes) { ++local.reads; return; }
        local.slot->active.store(1, std::memory_order_seq_cst);
        if (__builtin_expect(stop_.load(std::memory_order_seq_cst) == 0, 1)) {
            local.reads = 1;
            return;
        }
        enterSharedSlow(local, 1);
    }
    void unlock_shared() {
        auto& local = localFor(this);
        if (local.reads > 1 || local.writes) { --local.reads; return; }
        local.reads = 0;
        local.slot->active.store(0, std::memory_order_seq_cst);
        if (__builtin_expect(stop_.load(std::memory_order_seq_cst) != 0, 0))
            notifyStopWaiters();
    }
    void lock() {
        auto& local = localFor(this);
        if (local.writes) { ++local.writes; return; }
        std::unique_lock<std::mutex> lock(mutex_);
        if (local.reads) local.slot->active.store(0, std::memory_order_seq_cst);
        ++pending_;
        publishStop(true);
        changed_.notify_all();
        changed_.wait(lock, [&] { return !writer_ && !otherReadersActive(local.slot, std::memory_order_seq_cst); });
        --pending_;
        writer_ = true;
        local.writes = 1;
    }
    void unlock() {
        auto& local = localFor(this);
        if (--local.writes) return;
        std::unique_lock<std::mutex> lock(mutex_);
        writer_ = false;
        if (local.reads) {
            if (pending_ != 0) {
                changed_.notify_all();
                changed_.wait(lock, [&] { return !writer_ && pending_ == 0; });
            }
            local.slot->active.store(1, std::memory_order_seq_cst);
        }
        if (pending_ == 0) publishStop(false);
        changed_.notify_all();
    }
    // 不等待即成为写者；若仍有其他帧在运行则失败。
    bool try_lock() {
        auto& local = localFor(this);
        if (local.writes) { ++local.writes; return true; }
        if (stop_.load(std::memory_order_relaxed) != 0) return false;
        if (otherReadersActive(local.slot, std::memory_order_relaxed)) return false;
        std::lock_guard<std::mutex> lock(mutex_);
        if (writer_ || pending_) return false;
        publishStop(true);
        if (otherReadersActive(local.slot, std::memory_order_seq_cst)) {
            publishStop(false);
            changed_.notify_all();
            return false;
        }
        if (local.reads) local.slot->active.store(0, std::memory_order_seq_cst);
        writer_ = true;
        local.writes = 1;
        return true;
    }
    void checkpoint() {
        if (!exclusivePending()) return;
        auto& local = localFor(this);
        if (!local.reads || local.writes) return;
        std::unique_lock<std::mutex> lock(mutex_);
        if (!pending_ && !writer_) return;
        local.slot->active.store(0, std::memory_order_seq_cst);
        // 只有写者排队等待本线程离开时才需要唤醒；否则避免全员 notify 的惊群。
        if (pending_ != 0) changed_.notify_all();
        changed_.wait(lock, [&] { return !writer_ && pending_ == 0; });
        local.slot->active.store(1, std::memory_order_seq_cst);
    }
    // 分离本线程的共享租约，使协程挂起或阻塞于原生调用期间，
    // 栈扫描可以继续。restoreShared 会等待进行中的扫描结束，
    // 再按精确的租约数重新附加。
    size_t dropShared() {
        auto& local = localFor(this);
        if (local.writes || !local.reads) return 0;
        size_t dropped = local.reads;
        local.reads = 0;
        local.slot->active.store(0, std::memory_order_seq_cst);
        if (__builtin_expect(stop_.load(std::memory_order_seq_cst) != 0, 0))
            notifyStopWaiters();
        return dropped;
    }
    void restoreShared(size_t dropped) {
        if (!dropped) return;
        auto& local = localFor(this);
        if (local.reads || local.writes) {
            local.reads += dropped;
            return;
        }
        local.slot->active.store(1, std::memory_order_seq_cst);
        if (__builtin_expect(stop_.load(std::memory_order_seq_cst) == 0, 1)) {
            local.reads = dropped;
            return;
        }
        enterSharedSlow(local, dropped);
    }
    struct Read {
        ExecutionGate& gate;
        explicit Read(ExecutionGate& g):gate(g){gate.lock_shared();}
        ~Read(){gate.unlock_shared();}
    };
};

inline void preemptPoint();

inline bool languageStackAddress(const void* address);

// 由调度器发布，使回收可以读取协程栈映射。
struct StackScanner {
    void (*fn)(void* ctx, void (*visit)(void* visitCtx, void* ptr), void* visitCtx) = nullptr;
    void (*collect)(void* ctx) = nullptr;
    // 为真表示这次没能读完所有任务的栈。调用方不能因为工作栈为空就直接清扫。
    bool (*incomplete)(void* ctx) = nullptr;
    void* ctx = nullptr;
    StackScanner* next = nullptr;
};
namespace sync {
inline void relax() {
#if defined(__aarch64__)
    asm volatile("yield" ::: "memory");
#elif defined(__i386__) || defined(__x86_64__)
    asm volatile("pause" ::: "memory");
#else
    std::this_thread::yield();
#endif
}
inline void prefetch(const void* ptr) {
#if defined(__aarch64__)
    asm volatile("prfm pldl1keep, [%0]" :: "r"(ptr));
#elif defined(__i386__) || defined(__x86_64__)
    asm volatile("prefetcht0 (%0)" :: "r"(ptr));
#endif
}
// 用于堆与原子短临界区的无竞争锁。
class SpinLock {
    std::atomic<bool> held{false};
public:
    void lock() {
        while (held.exchange(true, std::memory_order_acquire))
            while (held.load(std::memory_order_relaxed)) relax();
    }
    bool try_lock() {
        return !held.exchange(true, std::memory_order_acquire);
    }
    void unlock() { held.store(false, std::memory_order_release); }
};
}

}  // namespace runtime

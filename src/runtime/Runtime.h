#pragma once
#include "VarSlot.h"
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
#include "Platform.h"
#if defined(__APPLE__)
#include <mach/mach_time.h>
#if defined(__x86_64__)
#include <sys/ucontext.h>
#endif
#elif defined(__linux__) && defined(__x86_64__)
#include <ucontext.h>
#endif
#if defined(_WIN32)
#include <timeapi.h>
#endif
#if defined(_WIN32) && defined(__x86_64__)
#include <winternl.h>
#endif

#include "EventPoller.h"

// ARM64 栈桥接中的 blr 对编译器不可见，调用点需显式声明 LR 和 SIMD clobber。
// 线程局部状态通过不透明的访问器读取。任务可能在任一挂起点之后
// 在另一个 OS 线程上恢复，因此编译器不得复用调用前算出的线程局部地址。
// noinline 加上汇编屏障，使每次调用都重新读取。
#define CM_OPAQUE_TLS __attribute__((noinline))
#define CM_TLS_FENCE() asm volatile("" ::: "memory")
// Linux AAPCS64 的 x18 可被普通 C++ 调用改写；Apple/Windows 保留它。
#if defined(__aarch64__) && defined(__linux__)
#define CM_ARM64_PLATFORM_CLOBBER "x18",
#else
#define CM_ARM64_PLATFORM_CLOBBER
#endif

namespace runtime {

// 每个调度工作线程共用一条 OS 栈（也就是 g0 栈），而不是每个语言任务各占一条。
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

// 可重入的读者门闩。语言帧持有一个共享租约；分配不获取该门闩。
// 栈扫描以独占方式获取它，并等待每个租约都在安全点挂起。
// 每个 OS 线程拥有独占缓存行的原子读者槽位，因此常规 lock_shared / unlock_shared /
// dropShared / restoreShared 全部无互斥锁、无跨核缓存行写争用；仅在 STW 写者等待期间走 mutex_。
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
    void publishStop(bool on) { stop_.store(on ? 1 : 0, std::memory_order_seq_cst); }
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

inline bool movableStackAddress(const void* address);

// 由调度器发布，使回收可以读取协程栈映射。
struct StackScanner {
    void (*fn)(void* ctx, void (*visit)(void* visitCtx, void* ptr), void* visitCtx) = nullptr;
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
    void unlock() { held.store(false, std::memory_order_release); }
};
}

// 不移动的精确堆。标记与清扫分阶段推进；标记期间出生的新对象
// 视为存活。混合写屏障同时对被覆盖的旧槽和新存入的值进行着色。
// 内部指针会保留其所在的整个块。
// P 本地屏障缓冲区在回收结束前的安全点刷新。
// 小对象从按尺寸分类的 span 中回收；页表用于找到
// 包含内部指针的块。
class Heap {
public:
    using Scanner = std::function<void(void*, const std::function<void(void*)>&)>;
    enum class Phase { Idle, Mark, Sweep };
    struct Stats {
        size_t liveBytes = 0, targetBytes = 0, allocatedBytes = 0, scannedBytes = 0;
        size_t barrierWrites = 0, bufferedBarriers = 0, assistSteps = 0, sweepBacklog = 0;
        unsigned growthPercent = 100;
        bool overBudget = false;
        Phase phase = Phase::Idle;
    };
    static constexpr int kSmallClasses = 10;
    struct alignas(64) AllocCache {
        static constexpr size_t kRefillBatch = 32;
        static constexpr size_t kFlushBytes = 16 * 1024;
        struct Bin {
            void* head = nullptr;
            size_t count = 0;
        };
        mutable sync::SpinLock lock;
        const Heap* owner = nullptr;
        uint8_t markColor = 0;
        Bin bins[kSmallClasses];
        size_t liveAdded = 0;
        size_t markedAdded = 0;
        size_t markedBytesAdded = 0;
        size_t accountedAdded = 0;
        size_t allocatedAdded = 0;
    };
private:
    struct Span;
    // 扫描器定义在头文件中，使标记只触及一条缓存行，
    // 清扫一百万个死对象时不必单独释放一百万次分配。
    struct alignas(16) Hdr {
        uint8_t color = 0, live = 0;
        uint16_t pad = 0;
        uint32_t size = 0;
        Scanner scan;
        unsigned char* payload() { return reinterpret_cast<unsigned char*>(this + 1); }
    };
    static void construct(Hdr* h) { new (&h->scan) Scanner(); }
    struct Span {
        void* block = nullptr;
        Span* nextAll = nullptr;
        Span* nextClass = nullptr;
        Hdr* freelist = nullptr;
        uintptr_t slotBase = 0, limit = 0;
        size_t stride = 0, capacity = 0, blockBytes = 0, elem = 0;
        size_t lives = 0, sweepAt = 0;
        int cls = -1;
        bool large = false, onList = false;
    };
    struct PageMap {
        struct Ent { uintptr_t page = 0; Span* span = nullptr; bool tomb = false; };
        std::vector<Ent> tab;
        size_t used = 0;
        static size_t hash(uintptr_t page) {
            page ^= page >> 33;
            page *= static_cast<uintptr_t>(0xff51afd7ed558ccdULL);
            page ^= page >> 33;
            return static_cast<size_t>(page);
        }
        void place(uintptr_t page, Span* span) {
            size_t mask = tab.size() - 1;
            size_t i = hash(page) & mask;
            while ((tab[i].span || tab[i].tomb) && tab[i].page != page) i = (i + 1) & mask;
            if (!tab[i].span && !tab[i].tomb) ++used;
            tab[i].tomb = false;
            tab[i].page = page;
            tab[i].span = span;
        }
        void rehash() {
            std::vector<Ent> old(std::move(tab));
            tab.assign(old.empty() ? 1024 : old.size() * 2, Ent{});
            used = 0;
            for (auto& entry : old) if (entry.span) place(entry.page, entry.span);
        }
        void insert(uintptr_t page, Span* span) {
            if (tab.empty() || (used + 1) * 2 > tab.size()) rehash();
            place(page, span);
        }
        Span* find(uintptr_t page) const {
            if (tab.empty()) return nullptr;
            size_t mask = tab.size() - 1;
            size_t i = hash(page) & mask;
            while (tab[i].span || tab[i].tomb) {
                if (tab[i].span && tab[i].page == page) return tab[i].span;
                i = (i + 1) & mask;
            }
            return nullptr;
        }
        void erase(uintptr_t page) {
            if (tab.empty()) return;
            size_t mask = tab.size() - 1;
            size_t i = hash(page) & mask;
            while (tab[i].span || tab[i].tomb) {
                if (tab[i].span && tab[i].page == page) {
                    tab[i].span = nullptr;
                    tab[i].tomb = true;
                    return;
                }
                i = (i + 1) & mask;
            }
        }
    };
    static constexpr int kClasses = 10;
    static constexpr size_t kPage = 4096;
    static constexpr size_t kSpanBytes = 64 * 1024;
    static size_t classBytes(int cls) {
        static const size_t table[] = {8, 16, 32, 64, 128, 256, 512, 1024, 2048, 4096};
        return table[cls];
    }
    static int classOf(size_t size) {
        for (int cls = 0; cls < kClasses; ++cls) if (size <= classBytes(cls)) return cls;
        return -1;
    }

    mutable ExecutionGate executionGate_;
    mutable sync::SpinLock mutex_;
    // 仅涉及堆元数据。栈扫描使用执行门闩，因此分配
    // 不必等待语言帧到达安全点。
    struct Hold {
        const Heap& heap;
        explicit Hold(const Heap& h) : heap(h) { heap.lockHeap(); }
        ~Hold() { heap.mutex_.unlock(); }
    };
    PageMap pages_;
    std::map<void**, size_t> roots_;
    std::map<value::Value*, size_t> valueRoots_;
    StackScanner* stackScanners_ = nullptr;
    std::vector<Hdr*> work_;
    // 每个 P 拥有一个屏障缓冲区，由其自身的互斥锁保护。回收时加锁
    // 排空缓冲区；修改者记录时从不获取堆锁。
    struct BarrierBuffer { std::vector<void*>* buffer; std::mutex* lock; };
    std::vector<BarrierBuffer> barriers_;
    mutable std::vector<AllocCache*> caches_;
    // 仅在 beginLocked 与 enterSweep 之间为真。此时存储会记录到
    // 调用者的 P 缓冲区中（仅当该标志为真时）。
    std::atomic<bool> markOn_{false};
    std::atomic<size_t> bufferedBarriers_{0};
    // 调用线程与其 P 缓冲区的绑定。所有者检查确保
    // 为一个堆建立的绑定不会记录到另一个堆中。
    struct Sink { const Heap* owner; std::vector<void*>* buffer; std::mutex* lock; AllocCache* cache; };
    CM_OPAQUE_TLS static Sink& sink() { CM_TLS_FENCE(); static thread_local Sink state{nullptr, nullptr, nullptr, nullptr}; return state; }
    std::function<void(void*)> visitor_;
    Span* all_ = nullptr;
    Span* sweepSpan_ = nullptr;
    Span* largeFree_ = nullptr;
    Span* classes_[kClasses] = {};
    Phase phase_ = Phase::Idle;
    uint8_t markColor_ = 0;
    // GC：垃圾回收，自动查找并释放不再使用的对象。
    // 堆目标的下限（对应 Go 的 4MB 最小堆）。过小会让每几十个请求就触发一轮完整 GC，固定开销占满。
    enum : size_t { kMinHeapTarget = 4u * 1024u * 1024u };
    size_t accounted_ = 0, liveBytes_ = 0, allocatedSince_ = 0, targetBytes_ = size_t(kMinHeapTarget);
    size_t liveCount_ = 0, markedCount_ = 0;
    // 标记阶段的存活字节数（与 markedCount_ 同步维护），决定下一轮目标。
    size_t markedBytes_ = 0, markedBytesAtEnter_ = 0;
    size_t scanned_ = 0, barrierWrites_ = 0, assistSteps_ = 0, sweepBacklog_ = 0;
    unsigned growth_ = 100;
    size_t budget_ = 0;
    bool overBudget_ = false;
    uint64_t epoch_ = 0;
    mutable Span* hotSpan_ = nullptr;
    // 堆空闲时 gate_ 为 0。修改者用一次 seq_cst 交换发布一个字节的标志，
    // 然后用普通的原子存储写入指针。
    // 回收会设置门闩，并等待所有标志清零后再扫描。
    std::atomic<int> gate_{0};
    std::atomic<bool> markingParallel_{false};
    std::atomic<bool> terminateWanted_{false};
    std::atomic<bool> terminating_{false};
    // 每个线程占一条缓存行，并以链表串联，使存储不会超出固定的表。
    struct MutatorChunk {
        static constexpr int N = 32;
        struct alignas(64) Slot { std::atomic<int> n{0}; };
        Slot slots[N];
        std::atomic<MutatorChunk*> next{nullptr};
    };
    std::atomic<MutatorChunk*> mutatorHead_{nullptr};
    std::mutex mutatorMu_;
    // 否则地址复用会让新堆拿到旧堆的标志。
    uint64_t mutatorIdentity_ = 0;
    static uint64_t nextMutatorIdentity() {
        static std::atomic<uint64_t> next{1};
        return next.fetch_add(1, std::memory_order_relaxed);
    }
    CM_OPAQUE_TLS MutatorChunk::Slot* currentMutatorFlag() {
        CM_TLS_FENCE();
        static std::atomic<unsigned> nextId{0};
        struct Cache { uint64_t identity; MutatorChunk::Slot* slot; int id; };
        static thread_local Cache cache{0, nullptr, -2};
        if (cache.id == -2) cache.id = static_cast<int>(nextId.fetch_add(1, std::memory_order_relaxed));
        if (cache.identity == mutatorIdentity_ && cache.slot) return cache.slot;
        int id = cache.id;
        MutatorChunk* chunk = mutatorHead_.load(std::memory_order_acquire);
        int index = id;
        while (chunk && index >= MutatorChunk::N) {
            index -= MutatorChunk::N;
            chunk = chunk->next.load(std::memory_order_acquire);
        }
        if (!chunk) {
            std::lock_guard<std::mutex> lock(mutatorMu_);
            if (!mutatorHead_.load(std::memory_order_relaxed)) {
                mutatorHead_.store(new MutatorChunk, std::memory_order_release);
            }
            chunk = mutatorHead_.load(std::memory_order_relaxed);
            index = id;
            while (index >= MutatorChunk::N) {
                index -= MutatorChunk::N;
                MutatorChunk* nxt = chunk->next.load(std::memory_order_relaxed);
                if (!nxt) {
                    nxt = new MutatorChunk;
                    chunk->next.store(nxt, std::memory_order_release);
                }
                chunk = nxt;
            }
        }
        cache.identity = mutatorIdentity_;
        cache.slot = &chunk->slots[index];
        return cache.slot;
    }
    int mutatorsActive() const {
        int sum = 0;
        for (MutatorChunk* chunk = mutatorHead_.load(std::memory_order_acquire); chunk;
             chunk = chunk->next.load(std::memory_order_acquire)) {
            for (auto& slot : chunk->slots) sum += slot.n.load(std::memory_order_acquire);
        }
        return sum;
    }

    static Hdr* slot(Span* span, size_t index) {
        return reinterpret_cast<Hdr*>(span->slotBase + index * span->stride);
    }
    Hdr* headerOf(void* p, Span** cache) const {
        if (!p) return nullptr;
        auto addr = reinterpret_cast<uintptr_t>(p);
        Span* span = cache ? *cache : hotSpan_;
        if (!span || addr < span->slotBase || addr >= span->limit) {
            span = pages_.find(addr >> 12);
            if (!span || addr < span->slotBase || addr >= span->limit) return nullptr;
            if (cache) *cache = span;
            else hotSpan_ = span;
        }
        size_t off = addr - span->slotBase;
        Hdr* h = reinterpret_cast<Hdr*>(span->slotBase + (off / span->stride) * span->stride);
        auto pay = reinterpret_cast<uintptr_t>(h->payload());
        if (!__atomic_load_n(&h->live, __ATOMIC_ACQUIRE) || addr < pay || addr >= pay + h->size) return nullptr;
        return h;
    }
    Hdr* headerOf(void* p) const { return headerOf(p, nullptr); }
    void mapPages(void* mem, size_t bytes, Span* span) {
        auto base = reinterpret_cast<uintptr_t>(mem);
        for (auto addr = base; addr < base + bytes; addr += kPage) pages_.insert(addr >> 12, span);
    }
    void unmapPages(void* mem, size_t bytes) {
        auto base = reinterpret_cast<uintptr_t>(mem);
        for (auto addr = base; addr < base + bytes; addr += kPage) pages_.erase(addr >> 12);
    }
    void pushClass(Span* span) {
        if (span->onList) return;
        span->onList = true;
        span->nextClass = classes_[span->cls];
        classes_[span->cls] = span;
    }
    void shade(void* p) {
        if (!p || phase_ != Phase::Mark) return;
        Hdr* h = headerOf(p);
        if (!h || h->color == markColor_) return;
        h->color = markColor_;
        ++markedCount_;
        markedBytes_ += h->size;
        work_.push_back(h);
    }
    void flushBufferLocked(std::vector<void*>& local) {
        if (phase_ == Phase::Mark) for (void* p : local) shade(p);
        barrierWrites_ += local.size();
        local.clear();
    }
    void flushLocked() {
        for (auto& barrier : barriers_) {
            std::lock_guard<std::mutex> guard(*barrier.lock);
            flushBufferLocked(*barrier.buffer);
        }
    }
    void whiten() {
        for (Span* span = all_; span; span = span->nextAll)
            for (size_t i = 0; i < span->capacity; ++i) {
                Hdr* h = slot(span, i);
                if (h->live) h->color = 0;
            }
    }
    void mergeCacheCountsLocked(AllocCache& c) {
        liveCount_ += c.liveAdded; c.liveAdded = 0;
        markedCount_ += c.markedAdded; c.markedAdded = 0;
        markedBytes_ += c.markedBytesAdded; c.markedBytesAdded = 0;
        accounted_ += c.accountedAdded; c.accountedAdded = 0;
        allocatedSince_ += c.allocatedAdded; c.allocatedAdded = 0;
    }
    void syncCachesLocked(bool updateColor) {
        uint8_t col = (phase_ != Phase::Idle) ? markColor_ : 0;
        for (AllocCache* c : caches_) {
            std::lock_guard<sync::SpinLock> guard(c->lock);
            mergeCacheCountsLocked(*c);
            if (updateColor) c->markColor = col;
        }
    }
    void drainCacheBinsLocked(AllocCache& c) {
        std::lock_guard<sync::SpinLock> guard(c.lock);
        mergeCacheCountsLocked(c);
        c.markColor = (phase_ != Phase::Idle) ? markColor_ : 0;
        for (int cls = 0; cls < kClasses; ++cls) {
            void* cur = c.bins[cls].head;
            c.bins[cls].head = nullptr;
            c.bins[cls].count = 0;
            while (cur) {
                Hdr* h = static_cast<Hdr*>(cur);
                cur = *reinterpret_cast<void**>(h->payload());
                Span* span = pages_.find(reinterpret_cast<uintptr_t>(h) >> 12);
                if (!span) continue;
                --span->lives;
                *reinterpret_cast<Hdr**>(h->payload()) = span->freelist;
                span->freelist = h;
                pushClass(span);
            }
        }
    }
    void drainAllCachesLocked() {
        for (AllocCache* c : caches_) drainCacheBinsLocked(*c);
    }
    void enterSweep() {
        // 所有存活对象都已被访问或出生即标记，没有可回收的内容。
        // 调用者独占持有执行门闩，因此标记停止时
        // 不会仍有存储写入 P 缓冲区。进入清扫后存活集合已固定，立即关闭门闩使读写回到快路径。
        markOn_.store(false, std::memory_order_seq_cst);
        gate_.store(0, std::memory_order_release);
        terminateWanted_.store(false, std::memory_order_relaxed);
        syncCachesLocked(false);
        // 目标值只依据标记阶段结束时的存活量（对应 Go 的 heapMarked）。
        // 清扫期间新分配的对象不计入，否则它们会放大下一轮的目标，形成正反馈。
        markedBytesAtEnter_ = markedBytes_;
        if (markedCount_ == liveCount_) { finishSweep(); return; }
        phase_ = Phase::Sweep;
        for (Span* span = all_; span; span = span->nextAll) span->sweepAt = 0;
        sweepSpan_ = all_;
        sweepBacklog_ = liveCount_ - markedCount_;
    }
    void unlinkClass(Span* span) {
        if (span->large || span->cls < 0 || !span->onList) return;
        Span** link = &classes_[span->cls];
        while (*link) {
            if (*link == span) { *link = span->nextClass; break; }
            link = &(*link)->nextClass;
        }
        span->onList = false;
        span->nextClass = nullptr;
    }
    void unlinkLarge(Span* span) {
        for (Span** link = &largeFree_; *link; link = &(*link)->nextClass) {
            if (*link == span) { *link = span->nextClass; break; }
        }
        span->nextClass = nullptr;
    }
    void destroySpan(Span* span) {
        if (hotSpan_ == span) hotSpan_ = nullptr;
        if (span->large) unlinkLarge(span);
        else unlinkClass(span);
        unmapPages(span->block, span->blockBytes);
        for (size_t i = 0; i < span->capacity; ++i) slot(span, i)->scan.~Scanner();
        runtime::platform::freeAligned(span->block);
        delete span;
    }
    // 完全空闲的 span 归还操作系统。仍有存活对象的 span 上的
    // 槽位通过空闲链表继续可复用。
    void releaseEmptySpans() {
        Span** link = &all_;
        while (*link) {
            Span* span = *link;
            if (span->lives != 0) { link = &span->nextAll; continue; }
            *link = span->nextAll;
            destroySpan(span);
        }
    }
    void finishSweep() {
        phase_ = Phase::Idle;
        syncCachesLocked(true);
        liveBytes_ = markedBytesAtEnter_;
        allocatedSince_ = 0;
        sweepBacklog_ = 0;
        sweepSpan_ = nullptr;
        size_t base = std::max(liveBytes_, size_t(kMinHeapTarget));
        targetBytes_ = base + base * growth_ / 100;
        releaseEmptySpans();
        terminateWanted_.store(false, std::memory_order_relaxed);
        gate_.store(0, std::memory_order_release);
    }
    void freeSlot(Hdr* h, Span* span) {
        accounted_ -= h->size;
        --liveCount_;
        --span->lives;
        h->scan = Scanner{};
        h->live = 0;
        h->color = 0;
        h->size = 0;
        if (span->large) {
            span->nextClass = largeFree_;
            largeFree_ = span;
            return;
        }
        *reinterpret_cast<Hdr**>(h->payload()) = span->freelist;
        span->freelist = h;
        pushClass(span);
    }
    void* finishAlloc(Hdr* h, Span* span, size_t size) {
        h->live = 1;
        h->size = static_cast<uint32_t>(size);
        h->color = phase_ != Phase::Idle ? markColor_ : 0;
        if (phase_ != Phase::Idle) { ++markedCount_; if (phase_ == Phase::Mark) markedBytes_ += size; }
        std::memset(h->payload(), 0, size);
        ++liveCount_;
        ++span->lives;
        accounted_ += size;
        allocatedSince_ += size;
        if (budget_ && accounted_ >= budget_) overBudget_ = true;
        return h->payload();
    }
    Span* makeSmall(int cls) {
        size_t payload = classBytes(cls);
        size_t stride = (sizeof(Hdr) + payload + 15) & ~size_t(15);
        void* mem = nullptr;
        if (posix_memalign(&mem, kPage, kSpanBytes) != 0) throw std::bad_alloc();
        std::memset(mem, 0, kSpanBytes);
        Span* span = new Span;
        span->block = mem;
        span->blockBytes = kSpanBytes;
        span->slotBase = reinterpret_cast<uintptr_t>(mem);
        span->stride = stride;
        span->capacity = kSpanBytes / stride;
        span->limit = span->slotBase + span->capacity * span->stride;
        span->elem = payload;
        span->cls = cls;
        Hdr* head = nullptr;
        for (size_t i = span->capacity; i-- > 0;) {
            Hdr* h = slot(span, i);
            construct(h);
            *reinterpret_cast<Hdr**>(h->payload()) = head;
            head = h;
        }
        span->freelist = head;
        mapPages(mem, kSpanBytes, span);
        span->nextAll = all_;
        all_ = span;
        pushClass(span);
        return span;
    }
    Hdr* takeSmall(int cls, Span*& span) {
        span = classes_[cls];
        if (!span) span = makeSmall(cls);
        Hdr* h = span->freelist;
        span->freelist = *reinterpret_cast<Hdr**>(h->payload());
        if (!span->freelist) {
            classes_[cls] = span->nextClass;
            span->nextClass = nullptr;
            span->onList = false;
        }
        return h;
    }
    Hdr* takeLarge(size_t size, Span*& span) {
        size_t bytes = (sizeof(Hdr) + size + kPage - 1) & ~(kPage - 1);
        for (Span** link = &largeFree_; *link; link = &(*link)->nextClass) {
            if ((*link)->blockBytes == bytes) {
                span = *link;
                *link = span->nextClass;
                span->nextClass = nullptr;
                return slot(span, 0);
            }
        }
        void* mem = nullptr;
        if (posix_memalign(&mem, kPage, bytes) != 0) throw std::bad_alloc();
        std::memset(mem, 0, bytes);
        span = new Span;
        span->block = mem;
        span->blockBytes = bytes;
        span->large = true;
        span->slotBase = reinterpret_cast<uintptr_t>(mem);
        span->stride = bytes;
        span->capacity = 1;
        span->limit = span->slotBase + bytes;
        span->elem = size;
        construct(slot(span, 0));
        mapPages(mem, bytes, span);
        span->nextAll = all_;
        all_ = span;
        return slot(span, 0);
    }
    bool tryAllocCached(AllocCache* c, int cls, size_t size, Scanner& scan, void*& out) {
        if (!c || budget_ != 0) return false;
        std::lock_guard<sync::SpinLock> guard(c->lock);
        if (c->owner != this || !c->bins[cls].head || c->allocatedAdded + size >= AllocCache::kFlushBytes)
            return false;
        Hdr* h = static_cast<Hdr*>(c->bins[cls].head);
        c->bins[cls].head = *reinterpret_cast<void**>(h->payload());
        --c->bins[cls].count;
        h->size = static_cast<uint32_t>(size);
        h->scan = std::move(scan);
        std::memset(h->payload(), 0, size);
        uint8_t col = c->markColor;
        __atomic_store_n(&h->color, col, __ATOMIC_RELAXED);
        __atomic_store_n(&h->live, uint8_t(1), __ATOMIC_RELEASE);
        ++c->liveAdded;
        if (col != 0) { ++c->markedAdded; c->markedBytesAdded += size; }
        c->accountedAdded += size;
        c->allocatedAdded += size;
        out = h->payload();
        return true;
    }
    void refillCacheBinLocked(AllocCache& c, int cls) {
        {
            std::lock_guard<sync::SpinLock> guard(c.lock);
            mergeCacheCountsLocked(c);
        }
        maybeStartLocked();
        if (phase_ == Phase::Mark) { markSomeLocked(64); ++assistSteps_; }
        if (phase_ == Phase::Sweep) sweepSomeLocked(64);
        std::lock_guard<sync::SpinLock> guard(c.lock);
        c.markColor = (phase_ != Phase::Idle) ? markColor_ : 0;
        while (c.bins[cls].count < AllocCache::kRefillBatch) {
            Span* span = nullptr;
            Hdr* h = takeSmall(cls, span);
            ++span->lives;
            *reinterpret_cast<void**>(h->payload()) = c.bins[cls].head;
            c.bins[cls].head = h;
            ++c.bins[cls].count;
        }
    }
    void* allocateUnlocked(size_t size, Scanner scan) {
        maybeStartLocked();
        if (phase_ == Phase::Mark) { markSomeLocked(32); ++assistSteps_; }
        if (phase_ == Phase::Sweep) sweepSomeLocked(32);
        size = std::max(size, size_t(1));
        if (size > static_cast<size_t>(UINT32_MAX)) throw std::bad_alloc();
        Span* span = nullptr;
        Hdr* h = nullptr;
        int cls = classOf(size);
        if (cls >= 0) h = takeSmall(cls, span);
        else h = takeLarge(size, span);
        h->scan = std::move(scan);
        return finishAlloc(h, span, size);
    }
    void writeUnlocked(std::vector<void*>* local, void*& slot, void* value) {
        void* old = __atomic_load_n(&slot, __ATOMIC_ACQUIRE);
        if (phase_ == Phase::Mark) {
            if (local) {
                local->push_back(old);
                local->push_back(value);
                if (local->size() >= 64) {
                    for (void* p : *local) shade(p);
                    barrierWrites_ += local->size();
                    local->clear();
                }
            } else {
                shade(old); shade(value); barrierWrites_ += 2;
            }
        }
        __atomic_store_n(&slot, value, __ATOMIC_RELEASE);
    }
    // 只有当本线程已持有执行门闩时，栈的状态才可信，
    // 因此已发布的帧是稳定的。分配在不做该扫描的情况下开始一轮回收，
    // 并在下一个安全点结束它。
    void whitenWithCachesLocked(size_t idx) {
        if (idx < caches_.size()) {
            std::lock_guard<sync::SpinLock> guard(caches_[idx]->lock);
            mergeCacheCountsLocked(*caches_[idx]);
            whitenWithCachesLocked(idx + 1);
            caches_[idx]->markColor = 1;
            return;
        }
        whiten();
        markColor_ = 1;
    }
    void beginLocked(bool stacks) {
        if (phase_ != Phase::Idle) return;
        flushLocked();
        ++epoch_;
        work_.clear();
        markedCount_ = 0;
        markedBytes_ = 0;
        phase_ = Phase::Mark;
        if (markColor_ == 255) {
            whitenWithCachesLocked(0);
            markedCount_ = 0;
            markedBytes_ = 0;
        } else {
            ++markColor_;
            syncCachesLocked(true);
            markedCount_ = 0;
            markedBytes_ = 0;
        }
        // markOn_ 先于门闩递增，因此任何看到门闩的存储
        // 也都能看到它应当记录到 P 缓冲区。
        markOn_.store(true, std::memory_order_seq_cst);
        // 在释放锁之前发布门闩，使已观察到空闲状态的存储
        // 要么完成，要么在扫描开始前完成着色。
        gate_.store(1, std::memory_order_seq_cst);
        mutex_.unlock();
        while (mutatorsActive() != 0) sync::relax();
        mutex_.lock();
        flushLocked();
        for (auto& root : roots_) shade(*root.first);
        for (auto& root : valueRoots_) shade(value::SlotAccess::load(root.first).reference());
        if (!stacks) return;
        scanStacksLocked();
        if (work_.empty()) enterSweep();
    }
    static void consumeStack(void* ctx, void* ptr) { static_cast<Heap*>(ctx)->shade(ptr); }
    void scanStacksLocked() {
        for (StackScanner* scanner = stackScanners_; scanner; scanner = scanner->next)
            if (scanner->fn) scanner->fn(scanner->ctx, &Heap::consumeStack, this);
    }
    void markSomeLocked(size_t budget) {
        if (phase_ != Phase::Mark) return;
        while (budget && !work_.empty()) {
            Hdr* h = work_.back(); work_.pop_back();
            scanned_ += h->size;
            if (h->scan) {
                void* payload = h->payload();
                sync::prefetch(payload);
                h->scan(payload, visitor_);
            }
            --budget;
        }
    }
    // 宽图会分散到各核心上并行处理；单条链仍留在同一个工作线程上。
    // 分配在堆锁之外等待，使读取页表的线程不会与写入者竞争。
    void parallelMark() {
        unsigned n = std::thread::hardware_concurrency();
        if (n < 2) n = 2;
        if (n > 8) n = 8;
        if (work_.size() < static_cast<size_t>(n) * 32) return;
        struct Env {
            Heap* heap;
            Span* cache;
            std::vector<Hdr*>* local;
            std::atomic<size_t>* extra;
            std::atomic<size_t>* extraBytes;
            uint8_t color;
            void claim(void* p) {
                if (!p) return;
                sync::prefetch(p);
                Hdr* h = heap->headerOf(p, &cache);
                if (!h) return;
                uint8_t cur = __atomic_load_n(&h->color, __ATOMIC_RELAXED);
                if (cur == color) return;
                if (!__atomic_compare_exchange_n(&h->color, &cur, color, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;
                local->push_back(h);
                extra->fetch_add(1, std::memory_order_relaxed);
                extraBytes->fetch_add(h->size, std::memory_order_relaxed);
            }
        };
        std::vector<std::vector<Hdr*>> bags(n);
        for (size_t i = 0; i < work_.size(); ++i) bags[i % n].push_back(work_[i]);
        work_.clear();
        std::atomic<size_t> extra{0}, extraBytes{0};
        markingParallel_.store(true, std::memory_order_release);
        mutex_.unlock();
        std::vector<std::thread> threads;
        for (unsigned t = 0; t < n; ++t) {
            threads.emplace_back([this, bag = std::move(bags[t]), &extra, &extraBytes]() mutable {
                Env env{this, nullptr, &bag, &extra, &extraBytes, markColor_};
                std::function<void(void*)> visit = [&env](void* p) { env.claim(p); };
                while (!bag.empty()) {
                    Hdr* h = bag.back(); bag.pop_back();
                    if (!h->scan) continue;
                    h->scan(h->payload(), visit);
                }
            });
        }
        for (auto& thread : threads) thread.join();
        mutex_.lock();
        markingParallel_.store(false, std::memory_order_release);
        markedCount_ += extra.load(std::memory_order_relaxed);
        markedBytes_ += extraBytes.load(std::memory_order_relaxed);
    }
    void sweepSomeLocked(size_t budget) {
        if (phase_ != Phase::Sweep) return;
        size_t seen = 0;
        while (sweepSpan_ && seen < budget) {
            Span* span = sweepSpan_;
            if (span->lives == 0) { sweepSpan_ = span->nextAll; continue; }
            while (seen < budget && span->sweepAt < span->capacity) {
                Hdr* h = slot(span, span->sweepAt++);
                ++seen;
                if (!__atomic_load_n(&h->live, __ATOMIC_ACQUIRE) ||
                    __atomic_load_n(&h->color, __ATOMIC_RELAXED) == markColor_) continue;
                freeSlot(h, span);
                if (sweepBacklog_) --sweepBacklog_;
            }
            if (span->sweepAt >= span->capacity) sweepSpan_ = span->nextAll;
        }
        if (!sweepSpan_) finishSweep();
    }
    void maybeStartLocked() {
        if (phase_ != Phase::Idle) return;
        if (budget_ && accounted_ >= budget_) overBudget_ = true;
        size_t trigger = std::max(size_t(kMinHeapTarget), targetBytes_ / 2);
        if (allocatedSince_ >= trigger) beginLocked(false);
    }
public:
    Heap() {
        mutatorIdentity_ = nextMutatorIdentity();
        if (const char* setting = std::getenv("CMINUS_GC_GROWTH")) {
            int value = std::atoi(setting);
            if (value >= 0 && value <= 100000) growth_ = static_cast<unsigned>(value);
        }
        if (const char* setting = std::getenv("CMINUS_GC_BUDGET")) {
            budget_ = static_cast<size_t>(std::strtoull(setting, nullptr, 10));
        }
        targetBytes_ = kMinHeapTarget + kMinHeapTarget * growth_ / 100;
        visitor_ = [this](void* p) { if (p) sync::prefetch(p); shade(p); };
    }
    ~Heap() {
        for (Span* span = all_; span; ) {
            Span* next = span->nextAll;
            for (size_t i = 0; i < span->capacity; ++i) slot(span, i)->scan.~Scanner();
            runtime::platform::freeAligned(span->block);
            delete span;
            span = next;
        }
        MutatorChunk* chunk = mutatorHead_.load(std::memory_order_relaxed);
        while (chunk) {
            MutatorChunk* next = chunk->next.load(std::memory_order_relaxed);
            delete chunk;
            chunk = next;
        }
    }
    Heap(const Heap&) = delete;
    Heap& operator=(const Heap&) = delete;
    class Root {
        Heap& heap_; void** slot_;
    public:
        Root(Heap& h, void*& slot) : heap_(h), slot_(&slot) {
            if (movableStackAddress(slot_) || movableStackAddress(this))
                throw std::logic_error("Heap::Root requires stable native storage; use StackMap on language stacks");
            Hold hold(h);
            ++h.roots_[slot_]; if (h.phase_ == Phase::Mark) h.shade(slot);
        }
        ~Root() {
            Hold hold(heap_);
            if (heap_.phase_ == Phase::Mark) heap_.shade(*slot_);
            if (--heap_.roots_.at(slot_) == 0) heap_.roots_.erase(slot_);
        }
        Root(const Root&) = delete;
        Root& operator=(const Root&) = delete;
    };
    // 调度器登记每个 P 缓冲区；回收在追踪前刷新它们。
    void addBarrierBuffer(std::vector<void*>* buffer, std::mutex* lock) {
        Hold hold(*this);
        if (!buffer || !lock) throw std::invalid_argument("null barrier buffer");
        auto same = [buffer](const BarrierBuffer& b) { return b.buffer == buffer; };
        if (std::find_if(barriers_.begin(), barriers_.end(), same) == barriers_.end())
            barriers_.push_back(BarrierBuffer{buffer, lock});
    }
    void removeBarrierBuffer(std::vector<void*>* buffer) {
        Hold hold(*this);
        auto found = std::find_if(barriers_.begin(), barriers_.end(),
                                  [buffer](const BarrierBuffer& b) { return b.buffer == buffer; });
        if (found == barriers_.end()) return;
        {
            std::lock_guard<std::mutex> guard(*found->lock);
            flushBufferLocked(*found->buffer);
        }
        barriers_.erase(found);
    }
    void addAllocCache(AllocCache* cache) {
        if (!cache) return;
        Hold hold(*this);
        if (std::find(caches_.begin(), caches_.end(), cache) == caches_.end()) {
            std::lock_guard<sync::SpinLock> guard(cache->lock);
            cache->owner = this;
            cache->markColor = (phase_ != Phase::Idle) ? markColor_ : 0;
            caches_.push_back(cache);
        }
    }
    void removeAllocCache(AllocCache* cache) {
        if (!cache) return;
        Hold hold(*this);
        auto found = std::find(caches_.begin(), caches_.end(), cache);
        if (found == caches_.end()) return;
        drainCacheBinsLocked(*cache);
        {
            std::lock_guard<sync::SpinLock> guard(cache->lock);
            cache->owner = nullptr;
            cache->markColor = 0;
        }
        caches_.erase(found);
    }
    // 调度器把调用线程绑定到它正在运行的 P 上。
    // 未绑定的线程，或绑定到其他堆的线程，走堆锁路径。
    void bindBarrier(std::vector<void*>* buffer, std::mutex* lock, AllocCache* cache = nullptr) {
        sink() = buffer && lock ? Sink{this, buffer, lock, cache} : Sink{nullptr, nullptr, nullptr, nullptr};
    }
    void unbindBarrier() { sink() = Sink{nullptr, nullptr, nullptr, nullptr}; }
    void* allocate(size_t size, Scanner scan = {}) {
        preemptPoint();
        size_t effSize = std::max(size, size_t(1));
        if (effSize > static_cast<size_t>(UINT32_MAX)) throw std::bad_alloc();
        int cls = classOf(effSize);
        if (cls >= 0 && budget_ == 0) {
            if (AllocCache* c = sink().cache) {
                void* fast = nullptr;
                if (tryAllocCached(c, cls, effSize, scan, fast)) return fast;
            }
        }
        void* result = nullptr;
        bool terminate = false;
        {
            Hold hold(*this);
            if (cls >= 0 && budget_ == 0) {
                if (AllocCache* c = sink().cache) {
                    if (c->owner == this) {
                        refillCacheBinLocked(*c, cls);
                        tryAllocCached(c, cls, effSize, scan, result);
                    }
                }
            }
            if (!result) result = allocateUnlocked(effSize, std::move(scan));
            terminate = phase_ == Phase::Mark && work_.empty();
            if (terminate) terminateWanted_.store(true, std::memory_order_release);
        }
        if (terminate) tryTerminate();
        return result;
    }
    void allocateInto(void*& slot, size_t size, Scanner scan = {}) {
        preemptPoint();
        bool terminate = false;
        {
            Hold hold(*this);
            writeUnlocked(nullptr, slot, allocateUnlocked(size, std::move(scan)));
            terminate = phase_ == Phase::Mark && work_.empty();
            if (terminate) terminateWanted_.store(true, std::memory_order_release);
        }
        if (terminate) tryTerminate();
    }
    // 空闲时的发布跳过堆锁。在该存储期间开始的回收，
    // 必须先给两个被引用对象着色，然后才允许扫描。
    // 标记期间，持有共享租约的存储会把被覆盖的
    // 以及新存入的被引用对象记录到调用者的 P 缓冲区中，不获取堆锁。该
    // 缓冲区由下一次刷新排空，刷新发生在标记结束之前。
    // 若没有绑定的 P 缓冲区，存储回退到堆锁。
    bool bufferedBarrierReady() const {
        const Sink& s = sink();
        return s.owner == this && s.buffer && markOn_.load(std::memory_order_seq_cst);
    }
    void recordBarrier(void* old, void* value) {
        Sink s = sink();
        bool full = false;
        {
            std::lock_guard<std::mutex> guard(*s.lock);
            s.buffer->push_back(old);
            s.buffer->push_back(value);
            bufferedBarriers_.fetch_add(2, std::memory_order_relaxed);
            full = s.buffer->size() >= 256;
        }
        if (!full) return;
        // 在 P 锁之外排空。租约持有者先锁门闩再锁堆，
        // 因此这里获取堆锁的顺序与回收一致。
        std::vector<void*> batch;
        {
            std::lock_guard<std::mutex> guard(*s.lock);
            batch.swap(*s.buffer);
        }
        Hold hold(*this);
        flushBufferLocked(batch);
    }
    // Tagged values share the pointer write barrier's mutator admission.
    // Pair locks are released before recording barriers or taking the heap lock.
    void registerValueRoot(value::Value* slot) {
        Hold hold(*this);
        ++valueRoots_[slot];
        shade(value::SlotAccess::load(slot).reference());
    }
    value::Value loadValue(const value::Value* slot) const {
        return value::SlotAccess::load(slot);
    }
    void storeValue(value::Value* slot, value::Value next) {
        auto& flag = currentMutatorFlag()->n;
        flag.exchange(1, std::memory_order_seq_cst);
        try {
            if (gate_.load(std::memory_order_seq_cst) != 0 && !bufferedBarrierReady()) {
                flag.store(0, std::memory_order_release);
                Hold hold(*this);
                auto previous = value::SlotAccess::exchange(slot,next);
                if (phase_ == Phase::Mark) {
                    shade(previous.reference()); shade(next.reference()); barrierWrites_ += 2;
                }
                return;
            }
            auto previous = value::SlotAccess::exchange(slot,next);
            if (gate_.load(std::memory_order_seq_cst) != 0) {
                if (bufferedBarrierReady()) recordBarrier(previous.reference(),next.reference());
                else {
                    Hold hold(*this);
                    if (phase_ == Phase::Mark) {
                        shade(previous.reference()); shade(next.reference()); barrierWrites_ += 2;
                    }
                }
            }
        } catch (...) {
            flag.store(0, std::memory_order_release);
            throw;
        }
        flag.store(0, std::memory_order_release);
    }
    void store(void*& slot, void* value) {
        auto& flag = currentMutatorFlag()->n;
        flag.exchange(1, std::memory_order_seq_cst);
        try {
            if (gate_.load(std::memory_order_seq_cst) != 0 && bufferedBarrierReady()) {
                void* old = __atomic_load_n(&slot, __ATOMIC_ACQUIRE);
                __atomic_store_n(&slot, value, __ATOMIC_RELEASE);
                recordBarrier(old, value);
                flag.store(0, std::memory_order_release);
                return;
            }
            if (gate_.load(std::memory_order_seq_cst) != 0) {
                flag.store(0, std::memory_order_release);
                Hold hold(*this);
                writeUnlocked(nullptr, slot, value);
                return;
            }
            void* old = __atomic_load_n(&slot, __ATOMIC_RELAXED);
            __atomic_store_n(&slot, value, __ATOMIC_RELEASE);
            if (gate_.load(std::memory_order_seq_cst) != 0) {
                if (bufferedBarrierReady()) {
                    recordBarrier(old, value);
                } else {
                    Hold hold(*this);
                    if (phase_ == Phase::Mark) {
                        shade(old); shade(value); barrierWrites_ += 2;
                    }
                }
            }
        } catch (...) {
            flag.store(0, std::memory_order_release);
            throw;
        }
        flag.store(0, std::memory_order_release);
    }
    void writeRef(std::vector<void*>* local, void*& slot, void* value) {
        Hold hold(*this);
        writeUnlocked(local, slot, value);
    }
    void flushBuffer(std::vector<void*>& local) {
        Hold hold(*this);
        flushBufferLocked(local);
    }
    // 本堆不移动对象且采用双色写屏障，读取引用无需获取堆锁。
    bool tryLoadUnlocked(void* const& slot, void*& out) const {
        out = __atomic_load_n(const_cast<void**>(&slot), __ATOMIC_ACQUIRE);
        return true;
    }
    void* load(void* const& slot) const {
        return __atomic_load_n(const_cast<void**>(&slot), __ATOMIC_ACQUIRE);
    }
    void begin() { Hold hold(*this); beginLocked(false); }
    // 发布栈时获取执行门闩，使扫描不会跟随
    // 正在重新链接的帧列表。复制期间门闩为独占。
    void enterStackOp() { executionGate_.lock(); }
    void leaveStackOp() { executionGate_.unlock(); }
    bool stackScanRequested() const { return markOn_.load(std::memory_order_acquire); }
    void shadeStack(void* p) { Hold hold(*this); shade(p); }
    void shadeStackBatch(void* const* ptrs, size_t count) {
        if (!count || !markOn_.load(std::memory_order_acquire)) return;
        if (bufferedBarrierReady()) {
            Sink s = sink();
            bool full = false;
            {
                std::lock_guard<std::mutex> guard(*s.lock);
                s.buffer->insert(s.buffer->end(), ptrs, ptrs + count);
                bufferedBarriers_.fetch_add(count, std::memory_order_relaxed);
                full = s.buffer->size() >= 256;
            }
            if (!full) return;
            std::vector<void*> batch;
            {
                std::lock_guard<std::mutex> guard(*s.lock);
                batch.swap(*s.buffer);
            }
            Hold hold(*this);
            flushBufferLocked(batch);
            return;
        }
        Hold hold(*this);
        if (phase_ == Phase::Mark) {
            for (size_t i = 0; i < count; ++i) shade(ptrs[i]);
        }
    }
    void addStackScanner(StackScanner* scanner) {
        Hold hold(*this);
        scanner->next = stackScanners_;
        stackScanners_ = scanner;
    }
    void removeStackScanner(StackScanner* scanner) {
        Hold hold(*this);
        StackScanner** link = &stackScanners_;
        while (*link && *link != scanner) link = &(*link)->next;
        if (*link) *link = scanner->next;
        scanner->next = nullptr;
    }
    bool step(size_t budget = 64) {
        {
            Hold hold(*this);
            if (phase_ == Phase::Idle) return true;
            if (phase_ == Phase::Mark) markSomeLocked(budget);
            if (phase_ == Phase::Sweep) sweepSomeLocked(budget);
        }
        tryTerminate();
        Hold hold(*this);
        return phase_ == Phase::Idle;
    }
    void lockHeap() const {
        for (;;) {
            mutex_.lock();
            if (!markingParallel_.load(std::memory_order_acquire)) return;
            mutex_.unlock();
            while (markingParallel_.load(std::memory_order_acquire)) sync::relax();
        }
    }
    ExecutionGate& executionGate() const { return executionGate_; }
    // 为栈扫描做一次短暂停顿，然后在修改者继续分配的同时进行标记与清扫。
    // 第二次停顿用于发布标记期间写入栈中的指针。
    void collect() {
        preemptPoint();
        {
            std::lock_guard<ExecutionGate> world(executionGate_);
            lockHeap();
            drainAllCachesLocked();
            if (phase_ == Phase::Idle) beginLocked(true);
            else if (phase_ == Phase::Mark) {
                flushLocked();
                scanStacksLocked();
                if (work_.empty()) enterSweep();
            }
            mutex_.unlock();
        }
        for (;;) {
            bool idle = false;
            bool pause = false;
            lockHeap();
            if (phase_ == Phase::Mark) {
                if (work_.size() >= 256) parallelMark();
                if (phase_ == Phase::Mark) markSomeLocked(4096);
            } else if (phase_ == Phase::Sweep) sweepSomeLocked(4096);
            idle = phase_ == Phase::Idle;
            pause = phase_ == Phase::Mark && work_.empty();
            mutex_.unlock();
            if (idle) return;
            if (!pause) continue;
            std::lock_guard<ExecutionGate> world(executionGate_);
            lockHeap();
            if (phase_ == Phase::Mark && work_.empty()) {
                flushLocked();
                scanStacksLocked();
                if (work_.empty()) enterSweep();
            }
            idle = phase_ == Phase::Idle;
            bool more = phase_ == Phase::Mark && !work_.empty();
            bool sweeping = phase_ == Phase::Sweep;
            mutex_.unlock();
            if (idle) return;
            if (!more && !sweeping) return;
        }
    }
    void tryTerminate() {
        if (!executionGate_.try_lock()) return;
        lockHeap();
        terminateWanted_.store(false, std::memory_order_relaxed);
        if (phase_ == Phase::Mark && work_.empty()) {
            flushLocked();
            scanStacksLocked();
            if (work_.empty()) enterSweep();
        }
        if (phase_ == Phase::Sweep) sweepSomeLocked(128);
        mutex_.unlock();
        executionGate_.unlock();
    }
    bool shouldFinishMark() const {
        return terminateWanted_.load(std::memory_order_acquire) &&
               !terminating_.load(std::memory_order_relaxed);
    }
    void finishMark() {
        bool expected = false;
        if (!terminating_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) return;
        struct FlagGuard {
            std::atomic<bool>& flag;
            ~FlagGuard() { flag.store(false, std::memory_order_release); }
        } guard{terminating_};
        if (!terminateWanted_.load(std::memory_order_acquire)) return;
        std::lock_guard<ExecutionGate> world(executionGate_);
        lockHeap();
        terminateWanted_.store(false, std::memory_order_relaxed);
        if (phase_ == Phase::Mark && work_.empty()) {
            flushLocked();
            scanStacksLocked();
            if (work_.empty()) enterSweep();
        }
        mutex_.unlock();
    }
    size_t objects() const {
        Hold hold(*this);
        const_cast<Heap*>(this)->syncCachesLocked(false);
        return liveCount_;
    }
    Stats stats() const {
        Hold hold(*this);
        const_cast<Heap*>(this)->syncCachesLocked(false);
        Stats s;
        s.liveBytes = phase_ == Phase::Idle ? accounted_ : liveBytes_;
        s.targetBytes = targetBytes_; s.allocatedBytes = allocatedSince_;
        s.scannedBytes = scanned_; s.barrierWrites = barrierWrites_; s.bufferedBarriers = bufferedBarriers_.load(std::memory_order_relaxed);
        s.assistSteps = assistSteps_; s.sweepBacklog = sweepBacklog_;
        s.growthPercent = growth_; s.overBudget = overBudget_; s.phase = phase_;
        return s;
    }
    uint64_t epoch() const { Hold hold(*this); return epoch_; }
};

// 任务控制块使用 slab 加按尺寸分桶的空闲链表。池的生命周期
// 长于调度器，以便调用者仍持有 Handle 时可用。
struct BlockPool {
    std::mutex mu;
    std::map<size_t, std::vector<void*>> bins;
    std::vector<void*> chunks;
    char* bump = nullptr;
    size_t left = 0;
    void* alloc(size_t bytes) {
        bytes = (bytes + 15) & ~size_t(15);
        std::lock_guard<std::mutex> lock(mu);
        auto& bin = bins[bytes];
        if (!bin.empty()) { void* p = bin.back(); bin.pop_back(); return p; }
        if (left < bytes) {
            size_t chunk = std::max(bytes, size_t(1 << 16));
            void* mem = nullptr;
            if (posix_memalign(&mem, 16, chunk) != 0) throw std::bad_alloc();
            chunks.push_back(mem);
            bump = static_cast<char*>(mem);
            left = chunk;
        }
        void* p = bump;
        bump += bytes;
        left -= bytes;
        return p;
    }
    void release(void* p, size_t bytes) {
        bytes = (bytes + 15) & ~size_t(15);
        std::lock_guard<std::mutex> lock(mu);
        bins[bytes].push_back(p);
    }
    ~BlockPool() { for (void* chunk : chunks) runtime::platform::freeAligned(chunk); }
};
template<class T>
struct PoolAlloc {
    using value_type = T;
    std::shared_ptr<BlockPool> pool;
    PoolAlloc() = default;
    explicit PoolAlloc(std::shared_ptr<BlockPool> p) : pool(std::move(p)) {}
    template<class U> PoolAlloc(const PoolAlloc<U>& other) : pool(other.pool) {}
    template<class U> struct rebind { using other = PoolAlloc<U>; };
    T* allocate(size_t n) { return static_cast<T*>(pool->alloc(sizeof(T) * n)); }
    void deallocate(T* p, size_t n) { pool->release(p, sizeof(T) * n); }
};
template<class T, class U>
bool operator==(const PoolAlloc<T>& a, const PoolAlloc<U>& b) { return a.pool == b.pool; }
template<class T, class U>
bool operator!=(const PoolAlloc<T>& a, const PoolAlloc<U>& b) { return !(a == b); }

// 连续的协程栈，遵循 Go 的 runtime/stack.go：
// 初始 2KB，低端 928 字节是软件保护区（序言检查之前的余量），
// 扩容时复制已用后缀并加倍，硬上限 2MiB。
// 栈从 span 里切出来，同一映射里放多块同尺寸的栈。
// 溢出靠序言里的比较，不给每块栈单独做 PROT_NONE 页。
// 系统调用和调度留在线程自己的栈（g0）上。挂起只保存语言栈指针。
constexpr size_t kStackMin = 2048;
constexpr size_t kStackGuard = 928;
constexpr size_t kStackMax = size_t(1) << 21;
constexpr int kStackOrders = 11;
// 每个尺寸的空闲栈合计超过这个字节数，就把已经全部空闲的 span 还给系统。
constexpr size_t kStackCacheBytes = 64 * 1024;

inline size_t stackPage() {
    static size_t page = 0;
    if (!page) {
        long value = sysconf(_SC_PAGESIZE);
        page = value > 0 ? static_cast<size_t>(value) : 4096;
    }
    return page;
}

// 创建栈失败是不可恢复的。这里给出明确的致命错误并以 70 退出，
// 与“stack overflow”等致命错误一致，而不是让 bad_alloc 在工作线程里变成 terminate/abort。
[[noreturn]] inline void failStackCreate(const char* what) {
    // 多个工作线程可能同时失败：只让第一个打印并退出，其余等待进程结束。
    static std::atomic<bool> failing{false};
    if (failing.exchange(true)) {
        for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    std::fflush(stdout);
    std::fprintf(stderr,
                 "fatal runtime error: cannot allocate a stack for %s (too many live tasks or "
                 "out of memory; on Linux raise vm.max_map_count)\n", what);
    std::fflush(stderr);
    std::_Exit(70);
}

struct StackSpan;

struct StackBlock {
    uintptr_t lo = 0, hi = 0, guard = 0, initial = 0, mem = 0;
    StackBlock* next = nullptr;
    StackSpan* span = nullptr;
    uint32_t order = 0;
};

// 一块映射，按固定尺寸切成若干语言栈。小栈多个共用一次 mmap；
// 大于等于 32KB 的栈单独一次 mmap，空出来就可以整块还给系统。
struct StackSpan {
    uintptr_t mem = 0;
    size_t bytes = 0;
    StackBlock* blocks = nullptr;
    StackSpan* next = nullptr;
    uint32_t order = 0;
    uint32_t capacity = 0;
    uint32_t live = 0;
};

struct StackPool {
    std::mutex mu;
    StackBlock* bins[kStackOrders] = {};
    StackSpan* spans[kStackOrders] = {};
    size_t freeBytes[kStackOrders] = {};
    size_t emptySpans[kStackOrders] = {};
    std::vector<StackSpan*> all;
    static int orderFor(size_t bytes) {
        size_t size = kStackMin;
        int order = 0;
        while (size < bytes) {
            if (order + 1 >= kStackOrders || size > kStackMax / 2) throw std::bad_alloc();
            size *= 2;
            ++order;
        }
        return order;
    }
    static size_t slotSize(int order) { return kStackMin << order; }
    static StackSpan* create(int order) {
        if (order < 0 || order >= kStackOrders) throw std::bad_alloc();
        size_t slot = slotSize(order);
        size_t bytes = 0;
        uint32_t capacity = 0;
        if (slot >= 32 * 1024) {
            size_t page = stackPage();
            bytes = (slot + page - 1) & ~(page - 1);
            capacity = 1;
        } else {
            bytes = 64 * 1024;
            capacity = static_cast<uint32_t>(bytes / slot);
        }
        void* mem = runtime::platform::mapAnonymous(bytes);
        if (!mem) failStackCreate("a language stack");
        StackSpan* span = nullptr;
        try {
            span = new StackSpan;
            span->blocks = new StackBlock[capacity];
        } catch (...) {
            runtime::platform::unmapAnonymous(mem, bytes);
            delete span;
            throw;
        }
        span->mem = reinterpret_cast<uintptr_t>(mem);
        span->bytes = bytes;
        span->order = static_cast<uint32_t>(order);
        span->capacity = capacity;
        auto base = reinterpret_cast<uintptr_t>(mem);
        for (uint32_t i = 0; i < capacity; ++i) {
            StackBlock& block = span->blocks[i];
            block.lo = base + static_cast<uintptr_t>(i) * slot;
            block.hi = block.lo + slot;
            block.guard = block.lo + kStackGuard;
            block.mem = block.lo;
            block.initial = slot;
            block.order = static_cast<uint32_t>(order);
            block.span = span;
            block.next = nullptr;
        }
        return span;
    }
    void destroySpanLocked(StackSpan* span) {
        int order = static_cast<int>(span->order);
        if (emptySpans[order]) --emptySpans[order];
        StackSpan** link = &spans[order];
        while (*link && *link != span) link = &(*link)->next;
        if (*link) *link = span->next;
        StackBlock** bin = &bins[order];
        while (*bin) {
            if ((*bin)->span == span) *bin = (*bin)->next;
            else bin = &(*bin)->next;
        }
        size_t slot = slotSize(order);
        if (freeBytes[order] >= static_cast<size_t>(span->capacity) * slot)
            freeBytes[order] -= static_cast<size_t>(span->capacity) * slot;
        else freeBytes[order] = 0;
        for (auto it = all.begin(); it != all.end(); ++it) {
            if (*it == span) { all.erase(it); break; }
        }
        runtime::platform::unmapAnonymous(reinterpret_cast<void*>(span->mem), span->bytes);
        delete[] span->blocks;
        delete span;
    }
    void reclaimLocked(int order) {
        // 多个线程并行补充空闲块时，可能只是零散地让出了一些空闲槽位，
        // 手里并没有一整块全空的 span。没有可回收对象时（emptySpans 为空）
        // 就别再挨个扫描所有存活 span，那只是白费力气。
        while (freeBytes[order] > kStackCacheBytes && emptySpans[order]) {
            StackSpan* victim = nullptr;
            for (StackSpan* span = spans[order]; span; span = span->next) {
                if (span->live == 0) { victim = span; break; }
            }
            if (!victim) break;
            destroySpanLocked(victim);
        }
    }
    StackBlock* alloc(size_t bytes) {
        int order = orderFor(bytes);
        {
            std::lock_guard<std::mutex> lock(mu);
            if (StackBlock* block = bins[order]) {
                bins[order] = block->next;
                block->next = nullptr;
                block->initial = block->hi - block->lo;
                if (block->span) {
                    if (block->span->live == 0 && emptySpans[order]) --emptySpans[order];
                    ++block->span->live;
                }
                size_t slot = slotSize(order);
                if (freeBytes[order] >= slot) freeBytes[order] -= slot;
                return block;
            }
        }
        StackSpan* span = create(order);
        std::lock_guard<std::mutex> lock(mu);
        try { all.push_back(span); }
        catch (...) {
            runtime::platform::unmapAnonymous(reinterpret_cast<void*>(span->mem), span->bytes);
            delete[] span->blocks;
            delete span;
            throw;
        }
        span->next = spans[order];
        spans[order] = span;
        StackBlock* taken = &span->blocks[0];
        taken->next = nullptr;
        taken->initial = taken->hi - taken->lo;
        span->live = 1;
        for (uint32_t i = span->capacity; i-- > 1;) {
            span->blocks[i].next = bins[order];
            bins[order] = &span->blocks[i];
            freeBytes[order] += slotSize(order);
        }
        reclaimLocked(order);
        return taken;
    }
    void release(StackBlock* block) {
        if (!block) return;
        std::lock_guard<std::mutex> lock(mu);
        int order = static_cast<int>(block->order);
        block->next = bins[order];
        bins[order] = block;
        if (block->span && block->span->live) {
            if (--block->span->live == 0) ++emptySpans[order];
        }
        freeBytes[order] += slotSize(order);
        reclaimLocked(order);
    }
    ~StackPool() {
        for (StackSpan* span : all) {
            runtime::platform::unmapAnonymous(reinterpret_cast<void*>(span->mem), span->bytes);
            delete[] span->blocks;
            delete span;
        }
    }
};

// 一个存活的语言帧。位图会被复制，以便在其所依托的栈迁移后仍然有效。
// 其中 base 是字地址；第 i 位标记的是
// 地址 base+i*sizeof(uintptr_t) 处的字。
// 内联帧可容纳的最大字数（位图 32 字节）。超过则退回 malloc + systemCall 慢路径。
constexpr uint32_t kInlineFrameBits = 256;
struct StackFrame {
    StackFrame* parent = nullptr;
    uintptr_t base = 0;
    uint32_t nbits = 0;
    uint32_t fromInline = 0;
    uint8_t* bits = nullptr;
    uint8_t inlineBits[32] = {};
    bool ptrbit(uint32_t i) const {
        return bits && i < nbits && ((bits[i / 8] >> (i % 8)) & 1);
    }
    uint8_t* valueBits() const { return (fromInline & 2) ? bits + (nbits+7)/8 : nullptr; }
    bool valuebit(uint32_t i) const {
        auto* values = valueBits();
        return values && i < nbits && ((values[i / 8] >> (i % 8)) & 1);
    }
    void* valueReference(uint32_t i) const {
        // Register slots descend in memory: payload precedes metadata.
        uintptr_t address = base + static_cast<uintptr_t>(i) * sizeof(uintptr_t);
        value::Value v;
        std::memcpy(&v.meta,reinterpret_cast<const void*>(address),8);
        std::memcpy(&v.payload,reinterpret_cast<const void*>(address-8),8);
        return v.reference();
    }
};

// Go 风格的栈映射：第 i 位置 1 表示 base+i*PtrSize 处的字保存指针。
// 每个字节内的位按小端顺序排列，与 runtime/stack.go 一致。
struct StackMap {
    uintptr_t base = 0;
    uint32_t nbits = 0;
    const uint8_t* bits = nullptr;
    const uint8_t* values = nullptr;
    bool ptrbit(uint32_t i) const {
        return bits && i < nbits && ((bits[i / 8] >> (i % 8)) & 1);
    }
};

// 栈切换按固定偏移读取的字段。sp/fp/newSp/delta/bounds/systemSp
// 放在最前面，使汇编不依赖该类型的其余部分。
struct StackThread {
    uintptr_t sp = 0, fp = 0, newSp = 0;
    std::intptr_t delta = 0;
    uintptr_t oldLo = 0, oldHi = 0;
    void* systemSp = nullptr;
    uintptr_t heldSp = 0;
    StackBlock* stack = nullptr;
    StackPool* pool = nullptr;
    void* scheduler = nullptr;
    void* machine = nullptr;
    void* task = nullptr;
    void (*grow)(StackThread*) = nullptr;
    StackFrame* frames = nullptr;
    size_t need = 0;
    size_t shrinkTo = 0;
    bool growFailed = false;
    StackMap map;
    std::exception_ptr failed;
    unsigned char onLanguage = 0;
    unsigned char hostActive = 0;
    unsigned char yieldKind = 0;
#if defined(_WIN32)
    CONTEXT growContext{};
    // g0/OS 线程栈边界（进入宿主栈之前保存）。
    void* osStackBase = nullptr;
    void* osStackLimit = nullptr;
    void* osStackDealloc = nullptr;
    // callOnStack 保存的“系统侧”栈（通常是宿主栈）边界，供 callOnSystem/grow 使用。
    void* systemStackBase = nullptr;
    void* systemStackLimit = nullptr;
    void* systemStackDealloc = nullptr;
#endif
};

struct HostBlock;
#if defined(_WIN32)
inline void rememberOsStackBounds(StackThread& thread) {
    if (!thread.osStackBase)
        runtime::platform::tibStackBounds(&thread.osStackBase, &thread.osStackLimit, &thread.osStackDealloc);
    // Windows 会随着保护页的位置移动，为 g0 系统栈提交更多内存。最初缓存的
    // StackLimit（栈边界）随后就会过时；恢复旧边界会让结构化异常处理机制 SEH 错误地拒绝有效栈帧。
    MEMORY_BASIC_INFORMATION region{};
    if (thread.osStackBase && VirtualQuery(static_cast<char*>(thread.osStackBase) - 1,
                                          &region, sizeof(region)) &&
        region.State == MEM_COMMIT && !(region.Protect & (PAGE_GUARD | PAGE_NOACCESS))) {
        if (reinterpret_cast<uintptr_t>(region.BaseAddress) < reinterpret_cast<uintptr_t>(thread.osStackLimit))
            thread.osStackLimit = region.BaseAddress;
        if (thread.systemStackBase == thread.osStackBase)
            thread.systemStackLimit = thread.osStackLimit;
    }
}
inline void useOsStackBounds(StackThread& thread) {
    rememberOsStackBounds(thread);
    runtime::platform::setTibStackBounds(thread.osStackBase, thread.osStackLimit, thread.osStackDealloc);
}
inline void useSystemStackBounds(StackThread& thread) {
    if (thread.systemStackBase)
        runtime::platform::setTibStackBounds(thread.systemStackBase, thread.systemStackLimit, thread.systemStackDealloc);
    else
        useOsStackBounds(thread);
}
// base=hi, limit=最低可写地址 lo，dealloc=保留区起点 mem（含 PROT_NONE 护页）。
inline void useStackBounds(uintptr_t hi, uintptr_t lo, uintptr_t mem) {
    runtime::platform::setTibStackBounds(reinterpret_cast<void*>(hi), reinterpret_cast<void*>(lo),
                                         reinterpret_cast<void*>(mem));
}
inline void useLanguageStackBounds(StackThread& thread) {
    if (thread.stack)
        useStackBounds(thread.stack->hi, thread.stack->lo, thread.stack->mem);
}
#else
inline void rememberOsStackBounds(StackThread&) {}
inline void useOsStackBounds(StackThread&) {}
inline void useSystemStackBounds(StackThread&) {}
inline void useLanguageStackBounds(StackThread&) {}
#endif
static_assert(offsetof(StackThread, sp) == 0, "stack switch sp");
static_assert(offsetof(StackThread, fp) == 8, "stack switch fp");
static_assert(offsetof(StackThread, newSp) == 16, "stack switch newSp");
static_assert(offsetof(StackThread, delta) == 24, "stack switch delta");
static_assert(offsetof(StackThread, oldLo) == 32, "stack switch oldLo");
static_assert(offsetof(StackThread, oldHi) == 40, "stack switch oldHi");
static_assert(offsetof(StackThread, systemSp) == 48, "stack switch systemSp");
static_assert(offsetof(StackThread, heldSp) == 56, "stack switch heldSp");

CM_OPAQUE_TLS inline StackThread& stackThread() {
    CM_TLS_FENCE();
    static thread_local StackThread tls;
    return tls;
}
inline bool movableStackAddress(const void* address) {
    auto* block = stackThread().stack;
    auto value = reinterpret_cast<uintptr_t>(address);
    return block && value >= block->lo && value < block->hi;
}
inline void captureSystemStackLimit(StackThread& thread) {
#if defined(_WIN32)
    void* base = nullptr;
    void* limit = nullptr;
    void* dealloc = nullptr;
    runtime::platform::tibStackBounds(&base, &limit, &dealloc);
    if (base == thread.systemStackBase) thread.systemStackLimit = limit;
    if (base == thread.osStackBase &&
        reinterpret_cast<uintptr_t>(limit) < reinterpret_cast<uintptr_t>(thread.osStackLimit))
        thread.osStackLimit = limit;
#else
    (void)thread;
#endif
}
extern "C" void runtime_stack_grow(StackThread* thread) {
    thread->grow(thread);
    if (thread->failed) {
        thread->growFailed = true;
        thread->failed = nullptr; // 在 g0 上清掉原生错误对象，只留“增长失败”这个标记。
    }
    captureSystemStackLimit(*thread);
}
// 由汇编在系统调用后调用；该系统调用可能已在另一个 OS 线程上恢复。
extern "C" StackThread* runtime_current_stack_thread() {
    auto& thread = stackThread();
    captureSystemStackLimit(thread);
    return &thread;
}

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
#elif defined(_WIN32) && defined(__aarch64__)
// Windows ARM64 的 TEB 基址固定在 x18（平台保留寄存器，只读使用）。
// StackBase/StackLimit 偏移与 Win64 一致；DeallocationStack 同为 0x1478，
// 与 platform::kTebDeallocationStack 保持同步。
#define CM_WIN_TEB_APPLY_SYS_ARM64(baseReg, limitReg, deallocReg) \
    "str " baseReg ", [x18, #0x8]\n" \
    "str " limitReg ", [x18, #0x10]\n" \
    "str " deallocReg ", [x18, #0x1478]\n"
#define CM_WIN_TEB_APPLY_LANG_FROM_STACK_ARM64(blockReg) \
    "ldr x3, [" blockReg ", #8]\n" \
    "ldr x4, [" blockReg "]\n" \
    "ldr x5, [" blockReg ", #32]\n" \
    "str x3, [x18, #0x8]\n" \
    "str x4, [x18, #0x10]\n" \
    "str x5, [x18, #0x1478]\n"
#endif

// POSIX 栈搬迁须向调用方暴露 clobber。Win64 的 RtlCaptureContext
// 具有 returns_twice 语义，GCC 禁止强制内联，保持原有调用方式。
#if defined(_WIN32)
inline bool stackSwitchGrow() {
#else
__attribute__((always_inline)) inline bool stackSwitchGrow() {
#endif
    StackThread* thread = &stackThread();
    void (*fn)(StackThread*) = runtime_stack_grow;
#if defined(__x86_64__) && defined(_WIN32)
    RtlCaptureContext(&thread->growContext);
    rememberOsStackBounds(*thread);
    void* sysBase = thread->systemStackBase;
    void* sysLimit = thread->systemStackLimit;
    void* sysDealloc = thread->systemStackDealloc;
    // Win64：首参 RCX；切到系统栈后写 TEB，再 grow；回到语言栈后写语言 TEB。
    asm volatile(
        "movq %[thread], %%rcx\n"
        "movq %[fn], %%r8\n"
        "movq %[sysBase], %%r9\n"
        "movq %[sysLimit], %%r10\n"
        "movq %[sysDealloc], %%r11\n"
        "movq %%rsp, (%%rcx)\n"
        "movq %%rbp, 8(%%rcx)\n"
        "movq 48(%%rcx), %%rsp\n"
        "andq $-16, %%rsp\n"
        "subq $48, %%rsp\n"
        "movq %%rcx, 32(%%rsp)\n"
        "movq %%r8, 40(%%rsp)\n"
        CM_WIN_TEB_APPLY_SYS("%%r9", "%%r10", "%%r11")
        "movq 32(%%rsp), %%rcx\n"
        "movq 40(%%rsp), %%rax\n"
        "callq *%%rax\n"
        "movq 32(%%rsp), %%rcx\n"
        "addq $48, %%rsp\n"
        "movq 16(%%rcx), %%rax\n"
        "movq %%rax, %%rsp\n"
        "movq 32(%%rcx), %%rdx\n"
        "cmpq %%rdx, %%rbp\n"
        "jb 1f\n"
        "movq 40(%%rcx), %%rdx\n"
        "cmpq %%rdx, %%rbp\n"
        "jae 1f\n"
        "addq 24(%%rcx), %%rbp\n"
        "1:\n"
        "movq %[stackOff], %%rax\n"
        "movq (%%rcx,%%rax), %%rdx\n"
        "testq %%rdx, %%rdx\n"
        "jz 2f\n"
        CM_WIN_TEB_APPLY_LANG_FROM_STACK("%%rdx")
        "2:\n"
        :
        : [thread] "m"(thread), [fn] "m"(fn), [sysBase] "m"(sysBase), [sysLimit] "m"(sysLimit),
          [sysDealloc] "m"(sysDealloc), [stackOff] "i"(offsetof(StackThread, stack))
        : "rax", "rcx", "rdx", "r8", "r9", "r10", "r11", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "memory", "cc");
#elif defined(__x86_64__)
    useSystemStackBounds(*thread);
    asm volatile(
        "movq %[thread], %%rdi\n"
        "movq %[fn], %%rax\n"
        "movq %%rsp, (%%rdi)\n"
        "movq %%rbp, 8(%%rdi)\n"
        "movq 48(%%rdi), %%rsp\n"
        "andq $-16, %%rsp\n"
        "pushq %%rdi\n"
        "pushq %%rdi\n"
        "callq *%%rax\n"
        "popq %%rdi\n"
        "popq %%rdi\n"
        "movq 16(%%rdi), %%rax\n"
        "movq %%rax, %%rsp\n"
        "movq 32(%%rdi), %%rcx\n"
        "cmpq %%rcx, %%rbp\n"
        "jb 1f\n"
        "movq 40(%%rdi), %%rcx\n"
        "cmpq %%rcx, %%rbp\n"
        "jae 1f\n"
        "addq 24(%%rdi), %%rbp\n"
        "1:\n"
        :
        : [thread] "m"(thread), [fn] "m"(fn)
        : "rax", "rcx", "rdx", "rsi", "rdi", "rbx", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15", "memory", "cc");
    useLanguageStackBounds(*thread);
#elif defined(__aarch64__)
#if defined(_WIN32)
    // TEB 边界在切到目标栈之后再写：提前写会让仍运行在语言栈上的代码
    // 看到系统边界，UCRT/_chkstk 会按错误边界探测。
    rememberOsStackBounds(*thread);
    void* sysBase = thread->systemStackBase;
    void* sysLimit = thread->systemStackLimit;
    void* sysDealloc = thread->systemStackDealloc;
#else
    useSystemStackBounds(*thread);
#endif
    asm volatile(
#if defined(_WIN32)
        "ldr x3, %[sysBase]\n"
        "ldr x4, %[sysLimit]\n"
        "ldr x5, %[sysDealloc]\n"
#endif
        "ldr x0, %[thread]\n"
        "ldr x1, %[fn]\n"
        "mov x2, sp\n"
        "str x2, [x0]\n"
        "str x29, [x0, #8]\n"
        "ldr x2, [x0, #48]\n"
        "bic x2, x2, #15\n"
        "mov sp, x2\n"
#if defined(_WIN32)
        CM_WIN_TEB_APPLY_SYS_ARM64("x3", "x4", "x5")
#endif
        "stp x0, x30, [sp, #-16]!\n"
        "blr x1\n"
        "ldp x0, x30, [sp], #16\n"
        "ldr x2, [x0, #16]\n"
        "mov sp, x2\n"
#if defined(_WIN32)
        "ldr x6, [x0, %[stackOff]]\n"
        "cbz x6, 9f\n"
        CM_WIN_TEB_APPLY_LANG_FROM_STACK_ARM64("x6")
        "9:\n"
#endif
        "ldr x2, [x0, #32]\n"
        "cmp x29, x2\n"
        "b.lo 1f\n"
        "ldr x2, [x0, #40]\n"
        "cmp x29, x2\n"
        "b.hs 1f\n"
        "ldr x2, [x0, #24]\n"
        "add x29, x29, x2\n"
        "1:\n"
        :
        : [thread] "m"(thread), [fn] "m"(fn), [stackOff] "i"(offsetof(StackThread, stack))
#if defined(_WIN32)
        , [sysBase] "m"(sysBase), [sysLimit] "m"(sysLimit), [sysDealloc] "m"(sysDealloc)
#endif
        : "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
          "x12", "x13", "x14", "x15", "x16", "x17", CM_ARM64_PLATFORM_CLOBBER "x30",
          "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7",
          "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23",
          "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31", "memory", "cc");
    useLanguageStackBounds(*thread);
#else
    std::fputs("fatal runtime error: unsupported stack architecture\n", stderr);
    std::abort();
#endif
    return !thread->growFailed;
}

inline void callOnStack(void* sp, void (*fn)(void*), void* arg) {
    StackThread* thread = &stackThread();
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
        "movq %%rbx, 48(%%rdi)\n"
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
        "movq %%rbx, 48(%%r8)\n"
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
#if defined(_WIN32)
    void* sysBase = thread->systemStackBase;
    void* sysLimit = thread->systemStackLimit;
    void* sysDealloc = thread->systemStackDealloc;
#endif
    asm volatile(
        "ldr x9, %[sp]\n"
        "ldr x10, %[fn]\n"
        "ldr x11, %[arg]\n"
        "ldr x12, %[thread]\n"
#if defined(_WIN32)
        "ldr x22, %[sysBase]\n"
        "ldr x23, %[sysLimit]\n"
        "ldr x24, %[sysDealloc]\n"
#endif
        "stp x29, x30, [sp, #-16]!\n"
        "stp x19, x20, [sp, #-16]!\n"
        "stp x21, x22, [sp, #-16]!\n"
        "stp x23, x24, [sp, #-16]!\n"
        "stp x25, x26, [sp, #-16]!\n"
        "stp x27, x28, [sp, #-16]!\n"
        "mov x19, sp\n"
        "str x19, [x12, #48]\n"
        "mov sp, x9\n"
#if defined(_WIN32)
        "bic sp, sp, #15\n"
        "ldr x6, [x12, %[stackOff]]\n"
        "cbz x6, 9f\n"
        CM_WIN_TEB_APPLY_LANG_FROM_STACK_ARM64("x6")
        "9:\n"
#endif
        "mov x0, x11\n"
        "blr x10\n"
        "mov sp, x19\n"
#if defined(_WIN32)
        CM_WIN_TEB_APPLY_SYS_ARM64("x22", "x23", "x24")
#endif
        "ldp x27, x28, [sp], #16\n"
        "ldp x25, x26, [sp], #16\n"
        "ldp x23, x24, [sp], #16\n"
        "ldp x21, x22, [sp], #16\n"
        "ldp x19, x20, [sp], #16\n"
        "ldp x29, x30, [sp], #16\n"
        :
        : [sp] "m"(sp), [fn] "m"(fn), [arg] "m"(arg), [thread] "m"(thread), [stackOff] "i"(offsetof(StackThread, stack))
#if defined(_WIN32)
        , [sysBase] "m"(sysBase), [sysLimit] "m"(sysLimit), [sysDealloc] "m"(sysDealloc)
#endif
        : "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
          "x12", "x13", "x14", "x15", "x16", "x17", CM_ARM64_PLATFORM_CLOBBER "x30",
          "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7",
          "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23",
          "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31", "memory", "cc");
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
inline void callOnSystem(void (*fn)(void*), void* arg) {
    StackThread* thread = &stackThread();
    StackThread* (*getter)() = &runtime_current_stack_thread;
    if (!thread->onLanguage) {
        fn(arg);
        return;
    }
    thread->onLanguage = 0;
    thread->oldLo = 0;
    thread->oldHi = 0;
    thread->delta = 0;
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
        "movq %%rsp, 56(%%rbx)\n"
        "movq %%rbp, 8(%%rbx)\n"
        "movq 48(%%rbx), %%rsp\n"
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
        "movq 56(%%rbx), %%rsp\n"
        "movq 32(%%rbx), %%rdx\n"
        "cmpq %%rdx, %%rbp\n"
        "jb 1f\n"
        "movq 40(%%rbx), %%rdx\n"
        "cmpq %%rdx, %%rbp\n"
        "jae 1f\n"
        "addq 24(%%rbx), %%rbp\n"
        "1:\n"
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
        "movq %%rsp, 56(%%rbx)\n"
        "movq %%rbp, 8(%%rbx)\n"
        "movq 48(%%rbx), %%rsp\n"
        "andq $-16, %%rsp\n"
        "pushq %%rbx\n"
        "pushq %%rbx\n"
        "callq *%%r10\n"
        "popq %%rbx\n"
        "popq %%rbx\n"
        "callq *%%r13\n"
        "movq %%rax, %%rbx\n"
        "movq 56(%%rbx), %%rsp\n"
        "movq 32(%%rbx), %%rcx\n"
        "cmpq %%rcx, %%rbp\n"
        "jb 1f\n"
        "movq 40(%%rbx), %%rcx\n"
        "cmpq %%rcx, %%rbp\n"
        "jae 1f\n"
        "addq 24(%%rbx), %%rbp\n"
        "1:\n"
        :
        : [thread] "m"(thread), [fn] "m"(fn), [arg] "m"(arg), [getter] "m"(getter)
        : "rax", "rcx", "rdx", "rsi", "rdi", "rbx", "r8", "r9", "r10", "r11",
          "r12", "r13", "r14", "r15", "memory", "cc");
#elif defined(__aarch64__)
#if defined(_WIN32)
    rememberOsStackBounds(*thread);
    void* sysBase = thread->systemStackBase;
    void* sysLimit = thread->systemStackLimit;
    void* sysDealloc = thread->systemStackDealloc;
#endif
    // Windows ARM64 与 Win64 同样在切换到位后写 TEB：先系统栈、回到语言栈后再写语言边界。
    asm volatile(
        "ldr x19, %[thread]\n"
        "ldr x20, %[fn]\n"
        "ldr x21, %[getter]\n"
        "ldr x0, %[arg]\n"
#if defined(_WIN32)
        "ldr x3, %[sysBase]\n"
        "ldr x4, %[sysLimit]\n"
        "ldr x5, %[sysDealloc]\n"
#endif
        "mov x2, sp\n"
        "str x2, [x19, #56]\n"
        "str x29, [x19, #8]\n"
        "ldr x2, [x19, #48]\n"
        "bic x2, x2, #15\n"
        "mov sp, x2\n"
#if defined(_WIN32)
        CM_WIN_TEB_APPLY_SYS_ARM64("x3", "x4", "x5")
#endif
        "blr x20\n"
        "blr x21\n"
        "mov x19, x0\n"
        "ldr x2, [x19, #56]\n"
        "mov sp, x2\n"
#if defined(_WIN32)
        "ldr x6, [x19, %[stackOff]]\n"
        "cbz x6, 9f\n"
        CM_WIN_TEB_APPLY_LANG_FROM_STACK_ARM64("x6")
        "9:\n"
#endif
        "ldr x2, [x19, #32]\n"
        "cmp x29, x2\n"
        "b.lo 1f\n"
        "ldr x2, [x19, #40]\n"
        "cmp x29, x2\n"
        "b.hs 1f\n"
        "ldr x2, [x19, #24]\n"
        "add x29, x29, x2\n"
        "1:\n"
        :
        : [thread] "m"(thread), [fn] "m"(fn), [arg] "m"(arg), [getter] "m"(getter), [stackOff] "i"(offsetof(StackThread, stack))
#if defined(_WIN32)
        , [sysBase] "m"(sysBase), [sysLimit] "m"(sysLimit), [sysDealloc] "m"(sysDealloc)
#endif
        : "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
          "x12", "x13", "x14", "x15", "x16", "x17", "x19", "x20", "x21", CM_ARM64_PLATFORM_CLOBBER "x30",
          "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7",
          "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23",
          "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31", "memory", "cc");
#else
    thread->onLanguage = 1;
    std::fputs("fatal runtime error: unsupported stack architecture\n", stderr);
    std::abort();
#endif
    StackThread* resumed = runtime_current_stack_thread();
    resumed->onLanguage = 1;
    useLanguageStackBounds(*resumed);
}

#if defined(_WIN32)
// Win64 UCRT（堆/stdio）在宿主栈上比 POSIX libc 更吃栈；128KiB 在多 M
// 并发 await/cancel 时会偶发顶穿到 lo（RtlAllocateHeap 里 push 踩 PROT_NONE）。
constexpr size_t kHostStack = 512 * 1024;
#else
constexpr size_t kHostStack = 128 * 1024;
#endif

struct HostBlock {
    uintptr_t mem = 0, lo = 0, hi = 0;
    HostBlock* next = nullptr;
};
#if defined(_WIN32)
inline void useHostStackBounds(HostBlock* host) {
    if (!host) return;
    useStackBounds(host->hi, host->lo, host->mem);
    // 同步 systemStack*：callOnSystem / grow 必须按 HostBlock 恢复 TEB，不能依赖
    // 可能已被语言栈污染的 TEB 快照。
    StackThread& t = stackThread();
    t.systemStackBase = reinterpret_cast<void*>(host->hi);
    t.systemStackLimit = reinterpret_cast<void*>(host->lo);
    t.systemStackDealloc = reinterpret_cast<void*>(host->mem);
}
#else
inline void useHostStackBounds(HostBlock*) {}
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
#elif defined(__aarch64__) && defined(__linux__)
// 使用文件级汇编，确保 GCC/Clang 都不会插入序言；弱符号允许多个翻译单元包含此头。
void stackSwap(uintptr_t* save, uintptr_t dest) __asm__("cm_stack_swap_arm64");
__asm__(".text\n"
        ".balign 16\n"
        ".weak cm_stack_swap_arm64\n"
        ".type cm_stack_swap_arm64, %function\n"
        "cm_stack_swap_arm64:\n"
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
        "mov x2, sp\n\t"
        "str x2, [x0]\n\t"
        "mov sp, x1\n\t"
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
        ".size cm_stack_swap_arm64, .-cm_stack_swap_arm64\n");
#elif defined(__aarch64__)
__attribute__((naked)) inline void stackSwap(uintptr_t* save, uintptr_t dest) {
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
        "mov x2, sp\n\t"
        "str x2, [x0]\n\t"
        "mov sp, x1\n\t"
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
        "ret\n\t");
}
#endif

// “确认信号”和“发起调度请求”是两件事。如果信号打断的 PC 不在安全点，
// 只能用先让它继续执行、稍后重试的办法处理；重试时绝不能把尚未完成的
// 调度请求给清掉。
CM_OPAQUE_TLS inline std::atomic<bool>*& preemptSignalPending() {
    CM_TLS_FENCE();
    static thread_local std::atomic<bool>* pending = nullptr;
    return pending;
}
using AsyncPreemptSite = CmAsyncPreemptSite;

// 异步抢占：信号送达后把认证区间内的 PC 改写到跳板。Unix 走信号，Windows 走 SuspendThread。
#if defined(__x86_64__) && (defined(__APPLE__) || defined(__linux__))
#define CM_ASYNC_PREEMPT 1
#else
#define CM_ASYNC_PREEMPT 0
#endif
#if defined(_WIN32) && defined(__x86_64__) && !defined(CM_WIN_NO_ASYNC_PREEMPT)
#define CM_ASYNC_PREEMPT_WIN 1
#else
#define CM_ASYNC_PREEMPT_WIN 0
#endif

// 认证区间表的有序二分：返回覆盖 pc 的表项，无覆盖返回 nullptr。
inline const AsyncPreemptSite* findAsyncPreemptSite(const AsyncPreemptSite* sites, size_t count,
                                                    uintptr_t pc) {
    size_t low = 0, high = count;
    while (low < high) {
        const size_t mid = low + (high - low) / 2;
        if (sites[mid].end <= pc) low = mid + 1;
        else high = mid;
    }
    if (low == count || pc < sites[low].begin) return nullptr;
    return &sites[low];
}

#if CM_ASYNC_PREEMPT_WIN
// 监视线程冻结目标后观察到的全部门控。纯函数，测试直接构造视图验证拒绝路径。
struct WinPreemptView {
    uint64_t sliceGeneration;
    uint64_t requestedGeneration;
    bool inLanguage;
    uintptr_t pc;
    uintptr_t sp;
    uintptr_t stackBase;   // 目标线程 TEB.StackBase（高地址）
    uintptr_t stackLimit;  // 目标线程 TEB.StackLimit（低地址，语言栈即块 lo）
};

// 通过返回落地地址；0 表示拒绝（保留请求，下个 tick 重试）。
// 栈余量语义与 Unix 处理器一致：sp >= lo + kStackGuard + 4KB 且 16 字节对齐。
inline uintptr_t classifyWindowsPreempt(const AsyncPreemptSite* sites, size_t count,
                                        const WinPreemptView& view) {
    if (!view.inLanguage) return 0;
    if (view.sliceGeneration == 0 || view.sliceGeneration != view.requestedGeneration) return 0;
    const AsyncPreemptSite* site = findAsyncPreemptSite(sites, count, view.pc);
    if (!site) return 0;
    if (!view.stackLimit || view.stackBase <= view.stackLimit) return 0;
    if (view.sp < view.stackLimit + kStackGuard + 4096) return 0;
    if (view.sp >= view.stackBase) return 0;
    if ((view.sp & 15) != 0) return 0;
    return site->landing;
}

// 目标已挂起：读其 TEB 的公开 NT_TIB 边界。StackBase/StackLimit 由每次切栈同步维护，
// 冻结窗口内稳定；无法查询（受保护进程等）时返回 false，本 tick 放弃。
inline bool winThreadStackBounds(HANDLE thread, uintptr_t* base, uintptr_t* limit) {
    struct WinThreadBasicInfo {
        LONG ExitStatus;
        void* TebBaseAddress;
        CLIENT_ID ClientId;
        ULONG_PTR AffinityMask;
        LONG Priority;
        LONG BasePriority;
    } info{};
    ULONG returned = 0;
    if (NtQueryInformationThread(thread, ThreadBasicInformation, &info, sizeof(info), &returned) < 0)
        return false;
    auto* teb = static_cast<unsigned char*>(info.TebBaseAddress);
    if (!teb) return false;
    *base = *reinterpret_cast<const uintptr_t*>(teb + 0x8);
    *limit = *reinterpret_cast<const uintptr_t*>(teb + 0x10);
    return true;
}
#endif

#if CM_ASYNC_PREEMPT
struct AsyncPreemptWorker {
    const AsyncPreemptSite* sites;
    size_t count;
    const std::atomic<uint64_t>* generation;
    const std::atomic<uint64_t>* request;
    const std::atomic<bool>* inLanguage;
};

CM_OPAQUE_TLS inline const AsyncPreemptWorker*& asyncPreemptWorker() {
    CM_TLS_FENCE();
    static thread_local const AsyncPreemptWorker* worker = nullptr;
    return worker;
}

// 从内核上下文读写被中断的 PC 与 SP。Darwin 的 mcontext 是一级指针，
// Linux(glibc/musl) 的 gregs 是内嵌数组。
inline uintptr_t asyncContextPc(void* context) {
    auto* uc = static_cast<ucontext_t*>(context);
#if defined(__APPLE__)
    return static_cast<uintptr_t>(uc->uc_mcontext->__ss.__rip);
#else
    return static_cast<uintptr_t>(uc->uc_mcontext.gregs[REG_RIP]);
#endif
}
inline uintptr_t asyncContextSp(void* context) {
    auto* uc = static_cast<ucontext_t*>(context);
#if defined(__APPLE__)
    return static_cast<uintptr_t>(uc->uc_mcontext->__ss.__rsp);
#else
    return static_cast<uintptr_t>(uc->uc_mcontext.gregs[REG_RSP]);
#endif
}
inline void setAsyncContextPc(void* context, uintptr_t pc) {
    auto* uc = static_cast<ucontext_t*>(context);
#if defined(__APPLE__)
    uc->uc_mcontext->__ss.__rip = pc;
#else
    uc->uc_mcontext.gregs[REG_RIP] = pc;
#endif
}

inline void redirectAsyncPreempt(void* context) {
    const auto* worker = asyncPreemptWorker();
    if (!context || !worker || !worker->inLanguage->load(std::memory_order_relaxed)) return;
    if (worker->generation->load(std::memory_order_relaxed) !=
        worker->request->load(std::memory_order_acquire)) return;

    const uintptr_t pc = asyncContextPc(context);
    const AsyncPreemptSite* site = findAsyncPreemptSite(worker->sites, worker->count, pc);
    if (!site) return;

    const uintptr_t sp = asyncContextSp(context);
    const auto& thread = stackThread();
    if (!thread.onLanguage || thread.hostActive || !thread.stack || !thread.systemSp ||
        sp > thread.stack->hi || sp < thread.stack->guard ||
        sp - thread.stack->guard < 4096 ||
        (sp & 15) != 0)
        return;
    setAsyncContextPc(context, site->landing);
}
#endif

#if CM_ASYNC_PREEMPT
// Darwin 的 TLS 要到第一次访问时才懒分配。SIGURG 发给整个进程时，
// 非工作线程的宿主线程也可能收到信号，所以信号处理器要先查登记表、
// 确认这是自己登记过的调度工作线程，之后才去读它的 TLS。
// 同样的登记表在 Linux 上也把未登记的宿主线程挡在信号处理器之外。
class PreemptSignalThreads {
    enum : size_t { capacity = 1024 };
    static std::atomic<uintptr_t>* table() {
        static std::atomic<uintptr_t> slots[capacity]{};
        return slots;
    }
    // pthread_t 在 Darwin/musl 是指针，在 glibc 是整数；统一按字宽保存。
    static uintptr_t idOf(pthread_t thread) {
        return reinterpret_cast<uintptr_t>(thread);
    }
    static size_t first(pthread_t thread) {
        const auto address = idOf(thread);
        return ((address >> 12) ^ (address >> 22)) % capacity;
    }
public:
    struct Registration {
        std::atomic<uintptr_t>* slot = nullptr;
        bool enable() {
            const auto thread = pthread_self();
            for (size_t i = 0; i < capacity; ++i) {
                auto& candidate = table()[(first(thread) + i) % capacity];
                uintptr_t empty = 0;
                if (candidate.compare_exchange_strong(empty, idOf(thread), std::memory_order_release)) {
                    slot = &candidate;
                    return true;
                }
            }
            return false;
        }
        ~Registration() {
            if (slot) slot->store(0, std::memory_order_release);
        }
        Registration() = default;
        Registration(const Registration&) = delete;
        Registration& operator=(const Registration&) = delete;
    };

    static bool containsCurrentThread() {
        static_assert(ATOMIC_POINTER_LOCK_FREE == 2, "signal dispatch requires lock-free pointers");
        const auto thread = pthread_self();
        for (size_t i = 0; i < capacity; ++i) {
            if (table()[(first(thread) + i) % capacity].load(std::memory_order_acquire) == idOf(thread))
                return true;
        }
        return false;
    }
};
#endif

#if !defined(_WIN32)
inline void preemptSignal(int, siginfo_t*, void* context) {
    static_assert(ATOMIC_BOOL_LOCK_FREE == 2, "signal acknowledgement must be lock-free");
#if CM_ASYNC_PREEMPT
    if (!PreemptSignalThreads::containsCurrentThread()) return;
#endif
    if (std::atomic<bool>* pending = preemptSignalPending()) {
#if CM_ASYNC_PREEMPT
        redirectAsyncPreempt(context);
#else
        (void)context;
#endif
        pending->store(false, std::memory_order_release);
    }
}
#endif

#if CM_ASYNC_PREEMPT
inline bool installPreemptSignal() {
    static const bool installed = [] {
        struct sigaction previous{};
        if (sigaction(SIGURG, nullptr, &previous) != 0 ||
            previous.sa_handler != SIG_DFL)
            return false;
        struct sigaction action{};
        action.sa_sigaction = preemptSignal;
        sigemptyset(&action.sa_mask);
        action.sa_flags = SA_RESTART | SA_ONSTACK | SA_SIGINFO;
        return sigaction(SIGURG, &action, nullptr) == 0;
    }();
    return installed;
}
#endif

// 临时诊断：CMINUS_NET_TRACE=1 时打印网络收割与挂起链路。
inline bool netTraceEnabled() {
    static const bool on = [] {
        const char* v = std::getenv("CMINUS_NET_TRACE");
        return v && v[0] && v[0] != '0';
    }();
    return on;
}

// 临时诊断：CMINUS_NET_MILE=1 时把链路里程碑写入命名共享内存（无 I/O，不改变时序）。
// 外部进程通过共享内存名 Local\cminus_net_mile 读取：前 64 字节 ushort 日志头
// （LONG 计数在偏移 0），其后的槽位为 {code, pad, a, b, c}。
struct NetMileEntry {
    unsigned code;
    unsigned pad;
    uintptr_t a;
    uintptr_t b;
    uintptr_t c;
};
inline void netMile(unsigned code, uintptr_t a = 0, uintptr_t b = 0, uintptr_t c = 0) {
#if defined(_WIN32)
    static volatile LONG* counter = nullptr;
    static NetMileEntry* entries = nullptr;
    static const unsigned kCap = 8192;
    struct Init {
        volatile LONG*& counter;
        NetMileEntry*& entries;
        unsigned cap;
        Init(volatile LONG*& c, NetMileEntry*& e, unsigned cap_) : counter(c), entries(e), cap(cap_) {
            const char* v = std::getenv("CMINUS_NET_MILE");
            if (!v || !v[0] || v[0] == '0') return;
            size_t bytes = 64 + static_cast<size_t>(cap) * sizeof(NetMileEntry);
            HANDLE h = ::CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                            static_cast<DWORD>(bytes), "Local\\cminus_net_mile");
            if (!h) return;
            void* view = ::MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, bytes);
            if (!view) return;
            counter = static_cast<volatile LONG*>(view);
            entries = reinterpret_cast<NetMileEntry*>(static_cast<char*>(view) + 64);
        }
    };
    static Init init(counter, entries, kCap);
    if (!counter) return;
    LONG idx = ::InterlockedIncrement(counter);
    if (idx >= 1 && static_cast<unsigned>(idx) <= kCap)
        entries[idx - 1] = NetMileEntry{code, 0, a, b, c};
#endif
}

// G/M/P 调度器。语言续体只在其 M 持有 P 时运行。
// 本地运行队列、全局队列与半队列窃取共同分担工作。
// 原生调用会释放 P，使其他 M 能继续运行；调用者
// 在续体返回调度循环之前重新获取一个 P。
class Scheduler {
public:
    struct Task;
    struct PollDesc;
    using Handle = std::shared_ptr<Task>;
    struct Action {
        enum Kind { Done, Ready, Sleep, Await, Poll, Park, EnterLanguage, Failed, Preempted } kind;
        std::chrono::milliseconds delay{0};
        Handle dependency;
        int fd = -1;
        short events = 0;
        PollDesc* pollDesc = nullptr;
        int64_t deadlineNs = 0;
        std::function<void(std::function<void()>)> registerWake;
        std::exception_ptr error;
    };
    enum class ResumeStatus { Completed, Cancelled, Stopped, WaitFailed, InvalidContext, Failed };
    struct Result {
        ResumeStatus status = ResumeStatus::Completed;
        std::exception_ptr error;
        explicit operator bool() const { return status == ResumeStatus::Completed; }
    };
    using Continuation = std::function<Action()>;
    // 原生栈回退方案。每个挂起的主体都保留其原始线程；
    // 不会有 C++ 栈帧或异常状态跨越线程边界。
    class StackfulBody {
        std::mutex mutex;
        std::condition_variable changed;
        std::thread thread;
        bool released = false, yielded = false, finished = false, cancelling = false;
        Action next{Action::Done};
        Task* ownerTask = nullptr;
        std::exception_ptr error;
        std::chrono::steady_clock::time_point deadline;
        static StackfulBody*& current() { static thread_local StackfulBody* p = nullptr; return p; }
    public:
        explicit StackfulBody(std::function<void()> body, Task* task = nullptr) : ownerTask(task) {
            thread = std::thread([this, body]() {
                current() = this;
                try {
                    { std::unique_lock<std::mutex> lock(mutex);
                      changed.wait(lock, [this] { return released || cancelling; });
                      if (cancelling) { finished = true; yielded = true; changed.notify_all(); current() = nullptr; return; } }
                    deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2);
                    body();
                } catch (...) { error = std::current_exception(); }
                { std::lock_guard<std::mutex> lock(mutex); finished = true; yielded = true; next = {Action::Done}; }
                changed.notify_all(); current() = nullptr;
            });
        }
        ~StackfulBody() { cancel(); }
        void cancel() {
            { std::lock_guard<std::mutex> lock(mutex); cancelling = true; }
            changed.notify_all();
            if (thread.joinable()) thread.join();
        }
        Action resume() {
            std::unique_lock<std::mutex> lock(mutex);
            if (!finished) {
                yielded = false; released = true; changed.notify_all();
                changed.wait(lock, [this] { return yielded; });
            }
            if (error) { Action failed{Action::Failed}; failed.error = error; return failed; }
            return next;
        }
        static bool active() { return current() != nullptr; }
        static ResumeStatus checkpoint() {
            auto* self = current();
            if (!self) return ResumeStatus::InvalidContext;
            { std::lock_guard<std::mutex> lock(self->mutex);
              if (self->cancelling) return ResumeStatus::Cancelled; }
            if (std::chrono::steady_clock::now() >= self->deadline)
                return suspend({Action::Ready});
            return ResumeStatus::Completed;
        }
        static ResumeStatus suspend(Action action) {
            auto* self = current();
            if (!self || !validSuspendAction(action, self->ownerTask)) return ResumeStatus::InvalidContext;
            std::unique_lock<std::mutex> lock(self->mutex);
            self->next = std::move(action); self->yielded = true; self->released = false;
            self->changed.notify_all();
            self->changed.wait(lock, [self] { return self->released || self->cancelling; });
            if (self->cancelling) return ResumeStatus::Cancelled;
            self->deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2);
            return ResumeStatus::Completed;
        }
    };
    Handle submitStackful(std::function<void()> body) {
        struct Request { std::function<void()> body; std::shared_ptr<StackfulBody> context; std::shared_ptr<int> ticket; };
        auto request = std::make_shared<Request>(); request->body = std::move(body);request->ticket=std::make_shared<int>(0);
        { std::lock_guard<std::mutex> lock(stackfulMutex_); stackfulQueue_.push_back(request->ticket); }
        return submit([this, request] {
            auto* task=static_cast<Task*>(stackThread().task);
            if (!request->context) {
                std::lock_guard<std::mutex> admission(stackfulMutex_);
                task->capacityPending.store(true);
                stackfulActive_.erase(std::remove_if(stackfulActive_.begin(),stackfulActive_.end(),
                    [](const std::weak_ptr<Task>& weak){auto task=weak.lock();return !task || task->done.load();}),stackfulActive_.end());
                while(!stackfulQueue_.empty() && stackfulQueue_.front().expired()) stackfulQueue_.pop_front();
                if (stackfulQueue_.front().lock()!=request->ticket || stackfulCount_->load()>=maxStackful_) {
                    for(auto& weak:stackfulActive_) if(auto active=weak.lock())
                        if(!active->done.load()) return Action{Action::Await,{},active};
                    return Action{Action::Ready};
                }
                stackfulQueue_.pop_front(); task->capacityPending.store(false);
                auto count=stackfulCount_;count->fetch_add(1);StackfulBody* raw=nullptr;
                try{raw=new StackfulBody(std::move(request->body), task);}catch(...){count->fetch_sub(1);throw;}
                request->context=std::shared_ptr<StackfulBody>(raw,[count](StackfulBody* p){delete p;count->fetch_sub(1);});
                stackfulActive_.push_back(task->shared_from_this());
            }
            Action result{Action::Done};
            auto nativeError = blockingCall([&]{result=request->context->resume();});
            if (nativeError) { result.kind = Action::Failed; result.error = nativeError; }
            if(result.kind==Action::Await && result.dependency && result.dependency->capacityPending.load() && stackfulCount_->load()>=maxStackful_)
                return Action{Action::Failed};
            return result;
        },[request]{if(request->context)request->context->cancel();request->context.reset();request->ticket.reset();}, {}, true);
    }
    static ResumeStatus suspend(Action action);
    static bool checkpoint() { return safepoint(); }
    static bool safepoint();
    // ABI：二进制调用约定，规定参数传递、返回值和寄存器使用方式。
    // 状态式挂起/安全点，供 C ABI 使用：取消和等待失败直接返回，
    // 以返回值报告，避免在只剩几百字节的语言栈上启动 C++ 异常。
    // 返回 true 表示正常恢复，false 表示任务已被取消(或等待本身失败)。
    static bool suspendQuiet(Action action);
    static void recordResumeStatus(ResumeStatus status) {
        if (auto* task = static_cast<Task*>(stackThread().task)) task->lastResume = status;
    }
    static ResumeStatus lastResumeStatus() {
        auto* task = static_cast<Task*>(stackThread().task);
        return task ? task->lastResume : ResumeStatus::InvalidContext;
    }
    static bool waitPollQuiet(PollDesc* pd, short events, int64_t deadlineNs);
    static bool waitPollQuietFallback(PollDesc* pd, short events, int64_t deadlineNs);
    static bool safepointQuiet();
    static void finishMarkOnSystem(Heap* heap);
    template <class RegisterFn>
    static bool parkQuiet(RegisterFn&& reg);
    static bool stackCheckLanguage(size_t frameBytes, StackMap map = {});
    static uint64_t currentTaskKey() {
        return reinterpret_cast<uint64_t>(stackThread().task);
    }
    static void setCurrentTaskContext(void* ctx) {
        if (auto* task = static_cast<Task*>(stackThread().task)) task->userContext = ctx;
    }
    static void* currentTaskContext() {
        auto* task = static_cast<Task*>(stackThread().task);
        return task ? task->userContext : nullptr;
    }
    static void pushCancelShield() {
        if (auto* task = static_cast<Task*>(stackThread().task))
            task->cancelShield.fetch_add(1, std::memory_order_acq_rel);
    }
    static void popCancelShield() {
        if (auto* task = static_cast<Task*>(stackThread().task))
            task->cancelShield.fetch_sub(1, std::memory_order_acq_rel);
    }
    static bool currentTaskCancelledNow() {
        auto* task = static_cast<Task*>(stackThread().task);
        return task && task->cancelledNow();
    }
    // 为编译后的语言代码发布帧：帧的指针字
    // 在 unpublishFrame 之前都是精确的 GC 根。映射为空或
    // 本线程未绑定调度器时返回 null。
    static StackFrame* publishFrame(StackMap map) {
        StackThread& thread = stackThread();
        if (!thread.scheduler) return nullptr;
        return static_cast<Scheduler*>(thread.scheduler)->pushFrame(map);
    }
    static void unpublishFrame(StackFrame* frame) {
        if (!frame) return;
        StackThread& thread = stackThread();
        if (!thread.scheduler) return;
        static_cast<Scheduler*>(thread.scheduler)->popFrame(frame);
    }
    static StackFrame* publishFrameFast(uintptr_t base, uint32_t nbits, const uint8_t* bits, const uint8_t* values = nullptr);
    static StackFrame* publishFrameSlow(Scheduler* scheduler, uintptr_t base, uint32_t nbits, const uint8_t* bits, const uint8_t* values = nullptr);
    static void unpublishFrameFast(StackFrame* frame);
    static void unpublishFrameSlow(Scheduler* scheduler, StackFrame* frame);
    static ResumeStatus sleep(std::chrono::milliseconds delay) {
        if (delay.count() < 0) return ResumeStatus::InvalidContext;
        if (delay.count() == 0) return safepoint() ? ResumeStatus::Completed : ResumeStatus::Cancelled;
        return suspend({Action::Sleep, delay});
    }
    // 挂起，直到 fd 就绪、超时或任务被取消。
    // 超时为负数时无期限等待。events 使用 poll() 的位。
    static ResumeStatus waitFd(int fd, short events, std::chrono::milliseconds timeout = std::chrono::milliseconds(-1)) {
        if (fd < 0) return ResumeStatus::InvalidContext;
        Action action;
        action.kind = Action::Poll;
        action.fd = fd;
        action.events = events ? events : static_cast<short>(POLLIN);
        action.delay = timeout;
        return suspend(action);
    }

    struct PollDesc {
        static constexpr uintptr_t kEmpty = 0;
        static constexpr uintptr_t kReady = 1;
        Scheduler* owner = nullptr;
        int fd = -1;
        short events = 0;
        bool oneshot = false;
        std::atomic<bool> closing{false};
        std::atomic<uintptr_t> rg{kEmpty};
        std::atomic<uintptr_t> wg{kEmpty};
        std::atomic<uint64_t> rGen{1};
        std::atomic<uint64_t> wGen{1};
        PollDesc* nextFree = nullptr;

        void reset(Scheduler* sched, int f, short ev, bool once) {
            owner = sched;
            fd = f;
            events = ev;
            oneshot = once;
            closing.store(false, std::memory_order_relaxed);
            rg.store(kEmpty, std::memory_order_relaxed);
            wg.store(kEmpty, std::memory_order_relaxed);
            rGen.fetch_add(1, std::memory_order_acq_rel);
            wGen.fetch_add(1, std::memory_order_acq_rel);
            nextFree = nullptr;
        }
        void clearReady(short ev) {
            if ((ev & POLLIN) && rg.load(std::memory_order_relaxed) == kReady) {
                uintptr_t r = kReady;
                rg.compare_exchange_strong(r, kEmpty, std::memory_order_acq_rel, std::memory_order_relaxed);
            }
            if ((ev & POLLOUT) && wg.load(std::memory_order_relaxed) == kReady) {
                uintptr_t w = kReady;
                wg.compare_exchange_strong(w, kEmpty, std::memory_order_acq_rel, std::memory_order_relaxed);
            }
        }
        bool consumeReady(short ev) {
            bool got = false;
            if (ev & POLLIN) {
                uintptr_t r = kReady;
                if (rg.compare_exchange_strong(r, kEmpty, std::memory_order_acq_rel, std::memory_order_relaxed))
                    got = true;
            }
            if (ev & POLLOUT) {
                uintptr_t w = kReady;
                if (wg.compare_exchange_strong(w, kEmpty, std::memory_order_acq_rel, std::memory_order_relaxed))
                    got = true;
            }
            return got;
        }
    };

    struct Task : std::enable_shared_from_this<Task> {
        enum State { Queued, Running, Waiting, Completed };
        std::atomic<bool> capacityPending{false};
        std::atomic<void*> boundMachine{nullptr};
        Task* inboxNext = nullptr;
        Scheduler* owner = nullptr;
        struct Waiter { std::weak_ptr<Task> task; uint64_t generation; };
        std::vector<Waiter> waiters;
        uint64_t waitGeneration = 0; // 由调度器的 mutex_ 保护
        std::function<void()> cleanup;
        std::function<void(std::exception_ptr, bool)> completed;
        Continuation resume;
        std::atomic<unsigned> state{Queued};
        std::atomic<bool> cancelled{false};
        std::atomic<unsigned> cancelShield{0};
        void* userContext = nullptr;
        bool cancelledNow() const {
            return cancelled.load(std::memory_order_acquire) &&
                   cancelShield.load(std::memory_order_acquire) == 0;
        }
        std::atomic<bool> hasWaiters{false};
        std::exception_ptr error;
        std::atomic<bool> done{false};
        size_t liveIndex = 0;
        Task* retiredNext = nullptr;
        StackBlock* stack = nullptr;
        std::atomic<StackFrame*> stackFrames{nullptr};
        HostBlock* host = nullptr;
        uintptr_t hostSp = 0;
        bool parked = false;
        bool searching = false;
        Action parkedAction{Action::Done};
        void* savedSystemSp = nullptr;
        uintptr_t savedHeldSp = 0;
        uintptr_t savedFp = 0;
        unsigned char savedHost = 0;
        unsigned char savedOnLanguage = 0;
        ExecutionGate* savedGate = nullptr;
        size_t savedGateReads = 0;
        std::atomic<PollDesc*> pollDesc{nullptr};
        PollDesc* oneshotPoll = nullptr;
        bool pollFailed = false;
        ResumeStatus lastResume = ResumeStatus::Completed;
        ResumeStatus completionStatus = ResumeStatus::Completed;
        // 语言栈上的生成代码。C++ 续体在 g0 上，不放进这条栈。
        void (*langFn)(void*) = nullptr;
        void* langArg = nullptr;
        void (*langCleanup)(void*) = nullptr;
        size_t langBytes = 0;
        bool langDone = false;
        static constexpr size_t kInlineFrameCap = 32;
        size_t inlineFrameTop = 0;
        StackFrame inlineFrames[kInlineFrameCap];
    };
    static bool validSuspendAction(const Action& action, const Task* task) {
        switch (action.kind) {
        case Action::Ready: case Action::Preempted: return true;
        case Action::Sleep: return action.delay.count() >= 0;
        case Action::Await:
            return task && action.dependency && action.dependency.get() != task &&
                   action.dependency->owner == task->owner;
        case Action::Poll: return action.pollDesc || action.fd >= 0;
        case Action::Park: return bool(action.registerWake);
        default: return false;
        }
    }
    // 对应 Go 的 _StackMin、stackGuard 与 2MiB 上限。initial 是该
    // 协程出生时的大小；bytes() 是扩容之后它所占的块。
    enum : size_t { stackMin = kStackMin, stackGuard = kStackGuard, stackMax = kStackMax };
    struct StackSpan {
        uintptr_t lo, hi, guard, initial;
        size_t bytes() const { return static_cast<size_t>(hi - lo); }
    };
    static StackSpan currentStack() {
        StackBlock* block = stackThread().stack;
        if (!block) return StackSpan{};
        return StackSpan{block->lo, block->hi, block->guard, block->initial};
    }
    // 当 frameBytes 会越过保护区时，复制到加倍的栈上。
    // 每个已发布的帧映射以及 map 本身都会被改写。只有被标记为指针、
    // 且其值位于旧栈范围内的字才会移动。
    // 保存的帧指针是已知的槽位。
    // AAPCS64 间接传递较大的 StackMap；普通调用可能缓存旧栈参数区地址。
    // 内联使搬迁桥接的 clobber 对调用方可见，避免复用旧参数区。
    __attribute__((always_inline)) static inline bool growStack(size_t frameBytes, StackMap map = {}) {
        StackThread& thread = stackThread();
        if (!thread.stack || !thread.systemSp || !thread.grow || !thread.onLanguage)
            return false;
        thread.need = frameBytes;
        thread.map = map;
        thread.failed = nullptr;
        bool grown = stackSwitchGrow();
        asm volatile("" ::: "memory");
        return grown;
    }
    static uintptr_t currentSp() {
        uintptr_t sp = 0;
#if defined(__x86_64__)
        asm volatile("movq %%rsp, %0" : "=r"(sp));
#elif defined(__aarch64__)
        asm volatile("mov %0, sp" : "=r"(sp));
#else
        std::fputs("fatal runtime error: unsupported stack architecture\n", stderr);
    std::abort();
#endif
        return sp;
    }
    static bool stackCheck(size_t frameBytes, StackMap map = {}) {
        safepoint();
        StackThread& thread = stackThread();
        if (!thread.stack || !thread.onLanguage)
            return false;
        // 只在需要时扩栈。不在这里缩栈：递归深度上下波动时，每次缩栈后又扩栈
        // 都要做一次全局停顿（ExecutionGate 独占），会严重拖慢多工作线程。
        // 缩栈只在任务结束时进行（shrinkIdle）。
        uintptr_t sp = currentSp();
        if (sp < thread.stack->guard || frameBytes > sp - thread.stack->guard)
            return growStack(frameBytes, map);
        return true;
    }
    // 在语言栈上给随后的调用留出 frameBytes。当前帧已经分配，这里只保证它下面还有空间。
    static bool ensureLanguage(size_t frameBytes) {
        StackThread& thread = stackThread();
        if (!thread.stack || !thread.onLanguage || !thread.systemSp || !thread.grow) return false;
        uintptr_t sp = currentSp();
        if (sp < thread.stack->guard || frameBytes > sp - thread.stack->guard)
            return growStack(frameBytes);
        return true;
    }
    // C++ 续体在 g0 上运行。frameBytes 与 map 不再把这段 C++ 放进语言栈。
    template<class F>
    static std::exception_ptr callOnLanguage(size_t, StackMap, F&& fn) {
        if (stackThread().onLanguage) return systemCall(std::forward<F>(fn));
        try { fn(); } catch (...) { return std::current_exception(); }
        return {};
    }
    // 进入生成代码。已在语言栈上则直接调用；否则记下入口，回到调度器再切栈。
    // 调度器在 g0 上，不能把这次调用的 C++ 帧冻在线程栈里。
    template<class F>
    static Action callGenerated(F&& fn, size_t frameBytes = 8 * 1024) {
        using Fn = typename std::decay<F>::type;
        StackThread& thread = stackThread();
        if (thread.onLanguage) {
            fn();
            return Action{Action::Done};
        }
        auto* task = static_cast<Task*>(thread.task);
        if (!task || !thread.scheduler) return Action{Action::Failed};
        Fn* box = new Fn(std::forward<F>(fn));
        if (task->langCleanup && task->langArg) task->langCleanup(task->langArg);
        task->langCleanup = [](void* p) { delete static_cast<Fn*>(p); };
        task->langArg = box;
        task->langFn = [](void* p) { (*static_cast<Fn*>(p))(); };
        task->langBytes = frameBytes;
        task->langDone = false;
        return Action{Action::EnterLanguage};
    }
    static Action callGenerated(void (*fn)(void*), void* arg) {
        if (!fn) return Action{Action::Failed};
        StackThread& thread = stackThread();
        if (thread.onLanguage) {
            if (fn) fn(arg);
            return Action{Action::Done};
        }
        auto* task = static_cast<Task*>(thread.task);
        if (!task || !thread.scheduler) return Action{Action::Failed};
        if (task->langCleanup && task->langArg) task->langCleanup(task->langArg);
        task->langCleanup = nullptr;
        task->langFn = fn;
        task->langArg = arg;
        task->langBytes = 0;
        task->langDone = false;
        return Action{Action::EnterLanguage};
    }
    static bool languageReturned() {
        auto* task = static_cast<Task*>(stackThread().task);
        return task && task->langDone;
    }
    static void markLanguageDone() {
        auto* task = static_cast<Task*>(stackThread().task);
        if (!task) return;
        task->langDone = true;
        task->langFn = nullptr;
    }
    // 每个任务只进入一次语言栈。生成代码返回后，续体在 g0 上接着跑。
    template<class F>
    static Action callGeneratedOnce(F&& fn, size_t frameBytes = 8 * 1024) {
        if (!languageReturned()) return callGenerated(std::forward<F>(fn), frameBytes);
        return Action{Action::Done};
    }
    // 在系统栈上运行 fn。语言指针映射保持已发布状态。
    template<class F>
#if defined(_WIN32)
    // Win64：禁止内联进 cm_await 等大函数。GCC 会把 Passed 打成语言栈上的 movaps 槽，
    // 多 M 下偶发读到 fn==nullptr（已用 gdb 确认）。独立帧 + 普通存储更稳。
    __attribute__((noinline))
#endif
    static std::exception_ptr systemCall(F&& fn) {
        using Fn = typename std::remove_reference<F>::type;
        struct Passed { Fn* fn; std::exception_ptr error; };
        Passed passed{&fn, nullptr};
        auto run = [](void* p) {
            Passed* box = static_cast<Passed*>(p);
            try { (*box->fn)(); }
            catch (...) { box->error = std::current_exception(); }
        };
#if defined(_WIN32)
        // 切到系统栈前：先按 HostBlock 刷新 systemStack*（防止被语言 TEB 快照污染），
        // 再把 TEB 对齐到当前语言栈，避免 UCRT 在错误 StackLimit 下探测。
        if (stackThread().onLanguage) {
            if (auto* task = static_cast<Task*>(stackThread().task)) {
                if (task->host) useHostStackBounds(task->host);
            }
            useLanguageStackBounds(stackThread());
        }
#endif
        callOnSystem(run, &passed);
        return passed.error;
    }
    struct Stats {
        size_t localSubmits = 0, globalSubmits = 0, steals = 0, globalPulls = 0;
        size_t nativeHandoffs = 0, yields = 0, machines = 0;
    };
private:
    static const size_t localCap = 256;
    struct PollTimer {
        int64_t deadlineNs;
        PollDesc* pd;
        uint64_t gen;
        short dir;
    };
    struct Processor {
        std::mutex mu;
        std::deque<Task*> runq;
        Task* runnext = nullptr;
        std::vector<void*> barrier;
        Heap::AllocCache allocCache;
        std::atomic<Task*> inbox{nullptr};
        size_t ticks = 0;
        std::atomic<bool> idle{false};
        std::vector<PollTimer> timers;
        size_t timerCompactCap = 512;
        std::atomic<int64_t> nextTimerNs{INT64_MAX};
    };
    struct Machine {
        G0Thread thread;
        Scheduler* owner = nullptr;
        Processor* p = nullptr;
        bool parked = false;
        bool notified = false;
        std::condition_variable note;
        bool searching = false;
        std::deque<Task*> pinned;
        std::atomic<size_t> pinnedCount{0};
        StackBlock* cached = nullptr;
        HostBlock* hostCache = nullptr;
        uintptr_t g0Sp = 0;
        std::atomic<uint64_t> sliceGeneration{0};
        std::atomic<uint64_t> requestedGeneration{0};

        bool preemptRequested() const {
            const auto generation = sliceGeneration.load(std::memory_order_relaxed);
            return generation != 0 &&
                   requestedGeneration.load(std::memory_order_acquire) == generation;
        }
        std::atomic<bool> signalPending{false};
        std::atomic<bool> signalReady{false};
        std::atomic<bool> inLanguage{false};
        std::atomic<int64_t> sliceDeadlineNs{0};
#if CM_ASYNC_PREEMPT_WIN
        // DuplicateHandle(GetCurrentThread()) 得到的真句柄；pthread_t 在 MinGW 下不可用于系统调用。
        std::atomic<void*> osThreadHandle{nullptr};
        std::atomic<uint32_t> osThreadId{0};
        std::atomic<bool> preemptInFlight{false}; // 防御性去重：monitor 单线程本不会重入
#endif
    };
    mutable std::mutex mutex_;
    std::mutex liveMutex_;
    std::condition_variable changed_;
    std::atomic<int> sleepers_{0};
    std::atomic<int> searchers_{0};
    std::deque<Task*> global_;
    std::atomic<size_t> globalSize_{0};
    std::deque<Processor> processors_;
    std::deque<Processor*> idlePs_;
    std::atomic<size_t> idlePCount_{0};
    std::deque<Machine> machines_;
    std::multimap<int64_t, Task*> timers_;
    mutable std::atomic<int64_t> approxNowNs_{fastSteadyNs()};
    std::vector<Handle> live_;
    std::shared_ptr<std::atomic<size_t>> stackfulCount_{std::make_shared<std::atomic<size_t>>(0)};
    size_t maxStackful_ = 64;
    std::mutex stackfulMutex_;
    std::deque<std::weak_ptr<Task>> stackfulActive_;
    std::deque<std::weak_ptr<int>> stackfulQueue_;
    std::shared_ptr<BlockPool> blocks_{std::make_shared<BlockPool>()};
    ExecutionGate unattachedGate_;
    ExecutionGate& executionGate() { return heap_ ? heap_->executionGate() : unattachedGate_; }
    StackPool stacks_;
    struct Poller {
        std::unique_ptr<EventPoller> events;
    } poller_;
    std::mutex pollAllocMu_;
    std::vector<PollDesc*> pollChunks_;
    PollDesc* pollFree_ = nullptr;
    PollDesc* pollQuarantine_ = nullptr;
    std::atomic<PollDesc*> pollRetire_{nullptr};
    std::mutex pollHarvestMu_;
    Machine* netpollWaiter_ = nullptr;         // 由 mutex_ 保护：当前唯一阻塞在内核轮询上的工作线程
    std::atomic<int64_t> netpollDeadlineNs_{0}; // 0 表示无阻塞等待者；INT64_MAX 表示无限等待
    std::thread monitor_;
    bool signalInstalled_ = false;
    const AsyncPreemptSite* asyncSites_ = nullptr;
    size_t asyncSiteCount_ = 0;
    const bool cooperativePreemption_;
    std::atomic<bool> monitorStop_{false};
    std::chrono::microseconds monitorInterval_{2000};
#if defined(_WIN32)
    std::atomic<bool> timerPeriodRaised_{false};
#endif
    std::mutex hostMu_;
    HostBlock* hostFree_ = nullptr;
    std::vector<HostBlock*> hostAll_;
    std::atomic<Task*> retired_{nullptr};
    Heap* heap_ = nullptr;
    StackScanner stackScanner_{};
    size_t maxM_ = 1;
    std::vector<Machine*> nativeWaiters_;
    std::atomic<bool> nativeReturnPending_{false};
    std::atomic<bool> stopping_{false};
    std::atomic<bool> sealed_{false};
    std::atomic<bool> release_{false};
    std::atomic<int> busy_{0};
    std::atomic<size_t> joiners_{0};
    std::mutex stopMutex_;
    std::atomic<size_t> submitCursor_{0};
    // 宿主提交的任务交给已在轮询的工作线程，使其他
    // 机器可以保持休眠，而不是为一个生产者全部唤醒。
    std::atomic<Processor*> awake_{nullptr};
    std::atomic<size_t> localSubmits_{0}, steals_{0}, globalPulls_{0};
    std::atomic<size_t> globalSubmits_{0};
    std::atomic<size_t> nativeHandoffs_{0}, yields_{0};
    CM_OPAQUE_TLS static Machine*& tls() { CM_TLS_FENCE(); static thread_local Machine* current = nullptr; return current; }
    // 另一个调度器的工作线程与本线程共享线程，但不共享此运行队列。
    Machine* here() const {
        Machine* machine = tls();
        return machine && machine->owner == this ? machine : nullptr;
    }

    bool validate(const Handle& task) const { return task && task->owner == this; }
    bool queuedNow() {
        if (!global_.empty()) return true;
        bool anyTimer = !timers_.empty();
        for (auto& p : processors_) {
            {
                std::lock_guard<std::mutex> lock(p.mu);
                if (p.runnext || !p.runq.empty()) return true;
            }
            if (p.nextTimerNs.load(std::memory_order_acquire) != INT64_MAX) anyTimer = true;
        }
        if (!anyTimer) return false;
        int64_t nowNs = nowSteadyNs();
        if (!timers_.empty() && timers_.begin()->first <= nowNs) return true;
        for (auto& p : processors_) {
            if (p.nextTimerNs.load(std::memory_order_acquire) <= nowNs) return true;
        }
        return false;
    }
    bool readyWorkLocked() {
        if (queuedNow()) return true;
        for (auto& p : processors_) if (p.inbox.load(std::memory_order_acquire)) return true;
        return false;
    }
    bool hasWork() {
        return readyWorkLocked() || !timers_.empty();
    }
    bool shouldExit() { return release_.load(std::memory_order_acquire) && !hasWork(); }
    int64_t earliestDeadlineLocked() const {
        int64_t earliest = INT64_MAX;
        if (!timers_.empty()) {
            int64_t ns = timers_.begin()->first;
            if (ns < earliest) earliest = ns;
        }
        for (const auto& p : processors_) {
            int64_t ns = p.nextTimerNs.load(std::memory_order_acquire);
            if (ns < earliest) earliest = ns;
        }
        return earliest;
    }
    void pumpTimers() {
        if (timers_.empty()) return;
        int64_t approx = approxNowNs_.load(std::memory_order_relaxed);
        if (timers_.begin()->first > approx + 4000000LL) return;
        int64_t now = nowSteadyNs();
        while (!timers_.empty() && timers_.begin()->first <= now) {
            Task* task = timers_.begin()->second;
            timers_.erase(timers_.begin());
            task->state.store(Task::Queued, std::memory_order_release);
            global_.push_back(task);
            globalSize_.fetch_add(1, std::memory_order_release);
        }
    }
    Processor* acquireP() {
        if (idlePs_.empty()) return nullptr;
        auto* p = idlePs_.back(); idlePs_.pop_back(); idlePCount_.fetch_sub(1,std::memory_order_release);
        p->idle = false; return p;
    }
    bool queuedWork() { return hasWork(); }
    void handoffNativeReturn(Machine* self) {
        if (!self->p || !nativeReturnPending_.load(std::memory_order_acquire)) return;
        std::lock_guard<std::mutex> lock(mutex_);
        if (!nativeWaiters_.empty()) releaseP(self);
    }
    void releaseP(Machine* self) {
        if (!self->p) return;
        Processor* released = self->p;
        Processor* published = released;
        awake_.compare_exchange_strong(published, nullptr, std::memory_order_release,
                                       std::memory_order_relaxed);
        if (heap_) heap_->unbindBarrier();
        self->p = nullptr;
        if (!nativeWaiters_.empty()) {
            // 接手的 M 正拿着 mutex_ 在 changed_ 上等着这个 P。
            // 这里故意不把 P 放进空闲列表，防止别的 M 在原生调用者
            // 恢复运行之前抢先把它拿走，导致交接落空。
            auto* recipient = nativeWaiters_.front();
            nativeWaiters_.erase(nativeWaiters_.begin());
            recipient->p = released;
            nativeReturnPending_.store(!nativeWaiters_.empty(), std::memory_order_release);
            changed_.notify_all();
            return;
        }
        released->idle = true;
        idlePs_.push_back(released);
        idlePCount_.fetch_add(1, std::memory_order_release);
    }
    void startMachine() {
        if (machines_.size() >= maxM_ || stopping_) return;
        machines_.emplace_back();
        auto& created = machines_.back();
        created.owner = this;
        try { created.thread.start([this, &created] { run(&created); }); }
        catch (...) { machines_.pop_back(); throw; }
    }
    bool notifyParked() {
        for (auto& machine : machines_) {
            if (!machine.parked || machine.notified) continue;
            machine.notified = true;
            machine.note.notify_one();
            return true;
        }
        return false;
    }
    // mutex_ 保护每个 M 的通知令牌，包括令牌的消费。
    void notifyWaiters() {
        changed_.notify_all(); // 宿主 join、原生 P 等待者与关闭协调者
        if (stopping_.load(std::memory_order_acquire)) {
            for (auto& machine : machines_) if (machine.parked) {
                machine.notified = true; machine.note.notify_one();
            }
            if (netpollWaiter_ && poller_.events) poller_.events->breakWait();
        } else {
            if (!notifyParked() && netpollWaiter_ && poller_.events) poller_.events->breakWait();
        }
    }
    void wakeSomeone() {
        for (auto& machine : machines_) if (machine.parked && machine.notified) return;
        if (notifyParked()) return;
        if (netpollWaiter_ && poller_.events) {
            poller_.events->breakWait();
            return;
        }
        startMachine();
    }
    // 必须存在一个备用 M，使原生调用期间提交的工作能够运行。
    // 队列为空时唤醒它，只会让 P 来回弹跳，没有实际收益。
    void ensureSpareExists() {
        Machine* self = here();
        for (auto& machine : machines_) {
            if (&machine == self) continue;
            if (machine.parked || machine.p) return;
        }
        startMachine();
    }
    void beginSearch(Machine* machine) {
        if (!machine->searching) {
            machine->searching=true;
            searchers_.fetch_add(1,std::memory_order_seq_cst);
        }
    }
    void endSearch(Machine* machine) {
        if (machine->searching) {
            machine->searching=false;
            searchers_.fetch_sub(1,std::memory_order_seq_cst);
            std::atomic_thread_fence(std::memory_order_seq_cst);
        }
    }
    // 工作发布先于搜索状态检查。最后一个搜索者
    // 在 park() 中于 mutex_ 下重新检查队列之前先移除自身的搜索状态。
    void publishWork() {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (!idlePCount_.load(std::memory_order_acquire)) return;
        if (searchers_.load(std::memory_order_seq_cst)) return;
        std::lock_guard<std::mutex> lock(mutex_);
        if (!idlePs_.empty() && !searchers_.load(std::memory_order_seq_cst)) {
            wakeSomeone();
        }
    }
    void pushInbox(Processor* p, Task* task) {
        Task* head = p->inbox.load(std::memory_order_relaxed);
        do task->inboxNext = head;
        while (!p->inbox.compare_exchange_weak(head, task, std::memory_order_release, std::memory_order_relaxed));
    }
    // 被唤醒后返回；若工作在休眠前已到达，则立即返回。
    // 当没有工作线程阻塞在内核轮询上时，首个进入空闲且已释放 P 的工作线程担任
    // 唯一的内核事件等待者，兼顾套接字事件与最早到期定时器，完全取代独立轮询线程。
    bool park(std::unique_lock<std::mutex>& lock, Machine* self) {
        endSearch(self);
        Processor* mine = self->p;
        if (mine) awake_.compare_exchange_strong(mine, nullptr, std::memory_order_release, std::memory_order_relaxed);
        pumpTimers();
        pumpAllPollTimersLocked();
        if (!self->p && poller_.events && !netpollWaiter_ && !stopping_.load(std::memory_order_acquire)) {
            poller_.events->clearWake();
            netpollDeadlineNs_.store(INT64_MAX, std::memory_order_seq_cst);
            pumpTimers();
            pumpAllPollTimersLocked();
            if (!self->pinned.empty() || readyWorkLocked() || shouldExit()) {
                netpollDeadlineNs_.store(0, std::memory_order_relaxed);
                return false;
            }
            int64_t earliestNs = earliestDeadlineLocked();
            int timeoutMs = -1;
            if (earliestNs != INT64_MAX) {
                int64_t nowNs = nowSteadyNs();
                if (earliestNs <= nowNs) {
                    timeoutMs = 0;
                } else {
                    int64_t ms = (earliestNs - nowNs + 999999) / 1000000;
                    timeoutMs = ms > 2147483647LL ? 2147483647 : static_cast<int>(ms);
                }
            }
            netpollWaiter_ = self;
            netpollDeadlineNs_.store(earliestNs, std::memory_order_seq_cst);
            sleepers_.fetch_add(1, std::memory_order_acq_rel);
            netMile(1, static_cast<uintptr_t>(timeoutMs));
            if (netTraceEnabled()) {
                std::fprintf(stderr, "[net] park->netpoll timeoutMs=%d\n", timeoutMs);
                std::fflush(stderr);
            }
            lock.unlock();
            Task* batch[256];
            size_t count = 0;
            try {
                count = harvestPollBatch(timeoutMs, batch, 256);
            } catch (...) {}
            lock.lock();
            sleepers_.fetch_sub(1, std::memory_order_acq_rel);
            netpollWaiter_ = nullptr;
            netpollDeadlineNs_.store(0, std::memory_order_relaxed);
            netMile(2, count);
            if (netTraceEnabled()) {
                std::fprintf(stderr, "[net] park<-netpoll woken=%zu\n", count);
                std::fflush(stderr);
            }
            pumpTimers();
            pumpAllPollTimersLocked();
            for (size_t i = 0; i < count; ++i) {
                global_.push_back(batch[i]);
                globalSize_.fetch_add(1, std::memory_order_release);
            }
            if (globalSize_.load(std::memory_order_relaxed) > 1) notifyParked();
            return true;
        }
        self->notified = false;
        self->parked = true;
        sleepers_.fetch_add(1, std::memory_order_acq_rel);
        netMile(10);
        // releaseP 可能已经把 self->p 置空。任何收件箱（包括该 P 的）
        // 仍须让该机器保持清醒。
        if (!self->pinned.empty() || readyWorkLocked() || shouldExit()) {
            if (self->p) awake_.store(self->p, std::memory_order_release);
            sleepers_.fetch_sub(1, std::memory_order_acq_rel);
            self->parked = false;
            return false;
        }
        if (netpollWaiter_ && poller_.events) {
            int64_t earliestNs = earliestDeadlineLocked();
            if (earliestNs < netpollDeadlineNs_.load(std::memory_order_acquire))
                poller_.events->breakWait();
        }
        if (!timers_.empty()) {
            int64_t waitNs = timers_.begin()->first - nowSteadyNs();
            if (waitNs <= 0) self->notified = true;
            else self->note.wait_for(lock, std::chrono::nanoseconds(waitNs), [&]{ return self->notified; });
        } else {
            self->note.wait(lock, [&]{ return self->notified; });
        }
        self->notified = false;
        sleepers_.fetch_sub(1, std::memory_order_acq_rel);
        self->parked = false;
        return true;
    }
    void unlinkLive(Task* task) {
        size_t index = task->liveIndex;
        size_t last = live_.size() - 1;
        if (index != last) {
            live_[last]->liveIndex = index;
            live_[index] = std::move(live_[last]);
        }
        live_.pop_back();
    }
    void drainRetired() {
        Task* head = retired_.exchange(nullptr, std::memory_order_acquire);
        while (head) {
            Task* next = head->retiredNext;
            unlinkLive(head);
            head = next;
        }
    }
    void enqueueGlobal(Task* task) {
        task->state.store(Task::Queued, std::memory_order_release);
        global_.push_back(task);
        globalSize_.fetch_add(1, std::memory_order_release);
        globalSubmits_.fetch_add(1, std::memory_order_relaxed);
        notifyWaiters();
    }
    void wakeLocal(Machine* self, Task* task) {
        task->state.store(Task::Queued, std::memory_order_release);
        if (self && self->p) {
            std::lock_guard<std::mutex> lock(self->p->mu);
            if (!self->p->runnext) self->p->runnext = task;
            else self->p->runq.push_back(task);
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        global_.push_back(task);
        globalSize_.fetch_add(1, std::memory_order_release);
        notifyWaiters();
    }
    Task* pullGlobal(Processor* p, size_t n) {
        if (global_.empty() || !p || n == 0) return nullptr;
        auto first = global_.front(); global_.pop_front();
        globalSize_.fetch_sub(1, std::memory_order_relaxed);
        globalPulls_.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard<std::mutex> local(p->mu);
        while (n-- > 1 && !global_.empty() && p->runq.size() < localCap) {
            p->runq.push_back(global_.front());
            global_.pop_front();
            globalSize_.fetch_sub(1, std::memory_order_relaxed);
        }
        return first;
    }
    // 必须持有 p->mu。宿主工作留在收件箱中，直到某个工作线程将其取走；
    // 空闲的 P 不会被其休眠中的所有者取走。
    void drainInbox(Processor* p) {
        Task* head = p->inbox.exchange(nullptr, std::memory_order_acquire);
        Task* reversed = nullptr;
        while (head) {
            Task* next = head->inboxNext;
            head->inboxNext = reversed;
            reversed = head;
            head = next;
        }
        size_t drained = 0;
        while (reversed) {
            Task* next = reversed->inboxNext;
            p->runq.push_back(reversed);
            reversed = next;
            ++drained;
        }
        if (drained) globalPulls_.fetch_add(1, std::memory_order_relaxed);
    }
    Task* pollLocal(Processor* p) {
        std::lock_guard<std::mutex> lock(p->mu);
        drainInbox(p);
        if (p->runnext) { Task* task = p->runnext; p->runnext = nullptr; return task; }
        if (!p->runq.empty()) { auto task = p->runq.front(); p->runq.pop_front(); return task; }
        return nullptr;
    }
    Task* steal(Processor* self) {
        for (auto& other : processors_) {
            if (&other == self) continue;
            std::unique_lock<std::mutex> mine(self->mu);
            std::unique_lock<std::mutex> theirs(other.mu, std::try_to_lock);
            if (!theirs) continue;
            bool ownerIdle = other.idle.load(std::memory_order_relaxed);
            drainInbox(&other);
            size_t n = other.runq.size() + (other.runnext ? 1 : 0);
            // 繁忙的所有者保留一个短队列。窃取它只会为单个生产者的零星任务
            // 唤醒另一台机器。
            if (!n) continue;
            size_t take = std::max(size_t(1), n / 2);
            Task* first = nullptr;
            if (other.runnext) { first = other.runnext; other.runnext = nullptr; --take; }
            while (take && !other.runq.empty()) {
                auto task = other.runq.back(); other.runq.pop_back();
                if (!first) first = task; else self->runq.push_back(task);
                --take;
            }
            if (first) { steals_.fetch_add(1, std::memory_order_relaxed); return first; }
        }
        return nullptr;
    }
    Task* spinLocal(Machine* self) {
        if (!self->p) return nullptr;
        // 短暂自旋等待宿主收件箱或刚抵达的网络就绪事件；不调用系统时钟。
        for (int spins = 0; spins < 48; ++spins) {
            if (self->p->inbox.load(std::memory_order_acquire)) return pollLocal(self->p);
            if (globalSize_.load(std::memory_order_acquire) > 0) return nullptr;
            if ((spins & 15) == 15) {
                if (Task* net = tryPollNetwork(self)) return net;
            }
            sync::relax();
        }
        return nullptr;
    }
    void finishTask(Machine* self, Task* task, std::exception_ptr error) {
        if (task->oneshotPoll) {
            PollDesc* pd = task->oneshotPoll;
            task->oneshotPoll = nullptr;
            closePoll(pd);
        }
        task->pollDesc.store(nullptr, std::memory_order_relaxed);
        releaseStack(self, task->stack);
        task->stack = nullptr;
        bool cancelled = task->cancelled.load(std::memory_order_acquire);
        try { if (task->cleanup) task->cleanup(); }
        catch (...) { if (!error) error = std::current_exception(); }
        try { if (task->completed) task->completed(error, cancelled); }
        catch (...) { if (!error) error = std::current_exception(); }
        task->resume = {}; task->cleanup = {}; task->completed = {};
        task->error = error;
        task->completionStatus = error ? ResumeStatus::Failed :
            (cancelled ? ResumeStatus::Cancelled : ResumeStatus::Completed);
        // 顺序一致性与等待者在重新读取状态前发布 hasWaiters 配对。
        task->state.store(Task::Completed, std::memory_order_seq_cst);
        task->done.store(true, std::memory_order_seq_cst);
        if (task->hasWaiters.load(std::memory_order_seq_cst)) {
            std::vector<Handle> ready;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                for (auto& registration : task->waiters) if (auto waiter = registration.task.lock()) {
                    if (waiter->waitGeneration != registration.generation) continue;
                    unsigned waiting = Task::Waiting;
                    if (waiter->state.compare_exchange_strong(waiting, Task::Queued, std::memory_order_acq_rel))
                        ready.push_back(waiter);
                }
                task->waiters.clear();
            }
            for (auto& waiter : ready) wakeLocal(self, waiter.get());
        }
        Task* published = task;
        published->retiredNext = retired_.load(std::memory_order_relaxed);
        while (!retired_.compare_exchange_weak(published->retiredNext, published,
                                                std::memory_order_release, std::memory_order_relaxed)) {}
        if (joiners_.load(std::memory_order_seq_cst) > 0) {
            std::lock_guard<std::mutex> lock(mutex_);
            notifyWaiters();
        }
    }
    void suspendAwait(Machine* self, Task* task, const Handle& dependency) {
        bool wakeNow = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            // cancel() 使用同一把互斥锁：要么它看到 Waiting 并
            // 唤醒我们，要么我们在发布 Waiting 之前就观察到取消。
            if (stopping_.load(std::memory_order_acquire) ||
                task->cancelledNow()) {
                task->cancelled.store(true, std::memory_order_release);
                enqueueGlobal(task);
                return;
            }
            // 在重新读取完成状态之前先发布等待者。否则
            // 依赖项可能在未看到等待者的情况下完成，而本任务
            // 可能读到完成前的状态并永远休眠。
            dependency->waiters.push_back({task->shared_from_this(), ++task->waitGeneration});
            dependency->hasWaiters.store(true, std::memory_order_seq_cst);
            if (dependency->state.load(std::memory_order_seq_cst) == Task::Completed ||
                dependency->done.load(std::memory_order_seq_cst)) wakeNow = true;
            else task->state.store(Task::Waiting, std::memory_order_seq_cst);
        }
        if (wakeNow) wakeLocal(self, task);
    }
    void suspendSleep(Task* task, std::chrono::milliseconds delay) {
        std::lock_guard<std::mutex> lock(mutex_);
        ++task->waitGeneration;
        if (stopping_.load(std::memory_order_acquire) || task->cancelledNow()) {
            task->cancelled.store(true, std::memory_order_release);
            enqueueGlobal(task);
            return;
        }
        int64_t wakeAt = nowSteadyNs() + delay.count() * 1000000LL;
        task->state.store(Task::Waiting, std::memory_order_release);
        timers_.emplace(wakeAt, task);
        if (netpollWaiter_ && poller_.events) {
            if (wakeAt < netpollDeadlineNs_.load(std::memory_order_acquire)) poller_.events->breakWait();
        }
    }
    void suspendPark(Task* task, std::function<void(std::function<void()>)> registerWake) {
        uint64_t gen = 0;
        Handle handle;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopping_.load(std::memory_order_acquire) || task->cancelledNow()) {
                task->cancelled.store(true, std::memory_order_release);
                enqueueGlobal(task);
                return;
            }
            gen = ++task->waitGeneration;
            task->state.store(Task::Waiting, std::memory_order_seq_cst);
            handle = task->shared_from_this();
        }
        auto wake = [this, handle, gen]() {
            std::lock_guard<std::mutex> lock(mutex_);
            if (handle->waitGeneration != gen) return;
            unsigned waiting = Task::Waiting;
            if (handle->state.compare_exchange_strong(waiting, Task::Queued, std::memory_order_acq_rel)) {
                if (auto* worker = here()) {
                    if (worker->p) {
                        // 资源刚被释放，尽快把它交给正在等待的任务：
                        // 当前线程有 P 就放进本地队列；
                        // 来自外部的通知则仍然走全局队列。
                        wakeLocal(worker, handle.get());
                        return;
                    }
                }
                enqueueGlobal(handle.get());
                if (!idlePs_.empty() && !searchers_.load(std::memory_order_seq_cst)) wakeSomeone();
            }
        };
        if (registerWake) registerWake(std::move(wake));
        else wake();
    }
    void requeueReady(Machine* self, Task* task) {
        task->state.store(Task::Queued, std::memory_order_release);
        if (self->p) {
            bool queued = false, kick = false;
            {
                std::lock_guard<std::mutex> lock(self->p->mu);
                if (!self->p->runq.empty()) yields_.fetch_add(1, std::memory_order_relaxed);
                if (self->p->runq.size() < localCap) {
                    self->p->runq.push_back(task);
                    queued = true;
                    kick = self->p->runq.size() >= 2;
                }
            }
            if (queued) {
                if (kick && sleepers_.load(std::memory_order_acquire) > 0) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    notifyWaiters();
                }
                return;
            }
        }
        std::lock_guard<std::mutex> lock(mutex_);
        global_.push_back(task);
        globalSize_.fetch_add(1, std::memory_order_release);
        notifyWaiters();
    }
    struct FrameGuard {
        Scheduler* scheduler;
        StackFrame* frame;
        FrameGuard(Scheduler* s, StackMap map) : scheduler(s), frame(nullptr) { frame = s->pushFrame(map); }
        ~FrameGuard() { if (frame) scheduler->popFrame(frame); }
    };
    StackBlock* takeStack(Machine* machine) {
        if (machine && machine->cached && machine->cached->hi - machine->cached->lo == kStackMin) {
            StackBlock* block = machine->cached;
            machine->cached = nullptr;
            block->initial = kStackMin;
            return block;
        }
        if (machine && machine->cached) {
            stacks_.release(machine->cached);
            machine->cached = nullptr;
        }
        StackBlock* block = stacks_.alloc(kStackMin);
        block->initial = kStackMin;
        return block;
    }
    void releaseStack(Machine* machine, StackBlock* block) {
        if (!block) return;
        if (machine && !machine->cached && block->hi - block->lo == kStackMin) {
            machine->cached = block;
            return;
        }
        stacks_.release(block);
    }
    void bindStack(Machine* machine, Task* task) {
        StackThread& thread = stackThread();
        thread.stack = task->stack;
        thread.pool = &stacks_;
        thread.scheduler = this;
        thread.machine = machine;
        thread.task = task;
        thread.frames = task->stackFrames.load(std::memory_order_acquire);
        thread.grow = &Scheduler::growCallback;
        thread.failed = nullptr;
        thread.onLanguage = 0;
        thread.systemSp = nullptr;
        thread.heldSp = 0;
        thread.shrinkTo = 0;
        thread.map = {};
        thread.need = 0;
    }
    void unbindStack() {
        StackThread& thread = stackThread();
        thread.stack = nullptr;
        thread.task = nullptr;
        thread.frames = nullptr;
        thread.systemSp = nullptr;
        thread.onLanguage = 0;
        thread.scheduler = nullptr;
        thread.grow = nullptr;
    }
    // 只有位于复制后缀 [sp, hi) 中的槽及其所持有的指针值才会被调整。
    // 低于 sp 的字没有被复制。
    static void relocateWords(StackMap map, uintptr_t sp, uintptr_t oldHi, std::intptr_t delta) {
        auto live = [&](uintptr_t addr) { return addr >= sp && addr < oldHi; };
        for (uint32_t i = 0; i < map.nbits; ++i) {
            if (!map.ptrbit(i)) continue;
            uintptr_t addr = map.base + static_cast<uintptr_t>(i) * sizeof(uintptr_t);
            if (!live(addr) || addr + sizeof(uintptr_t) > oldHi) continue;
            uintptr_t value = 0;
            std::memcpy(&value, reinterpret_cast<void*>(addr), sizeof(value));
            if (!live(value)) continue;
            uintptr_t moved = static_cast<uintptr_t>(static_cast<std::intptr_t>(value) + delta);
            std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(static_cast<std::intptr_t>(addr) + delta)),
                        &moved, sizeof(moved));
        }
    }
    void performGrow(StackThread* thread) {
        struct Flag {
            Heap* heap;
            explicit Flag(Heap* h) : heap(h) { if (heap) heap->enterStackOp(); }
            ~Flag() { if (heap) heap->leaveStackOp(); }
        } flag(thread->frames ? heap_ : nullptr);
        thread->failed = nullptr;
        thread->growFailed = false;
        thread->delta = 0;
        thread->oldLo = 0;
        thread->oldHi = 0;
        thread->newSp = thread->sp;
        size_t shrinkTo = thread->shrinkTo;
        thread->shrinkTo = 0;
        try {
            StackBlock* old = thread->stack;
            uintptr_t sp = thread->sp;
            if (!old || sp < old->lo || sp > old->hi) {
                thread->growFailed = true;
                return;
            }
            size_t used = static_cast<size_t>(old->hi - sp);
            size_t oldSize = static_cast<size_t>(old->hi - old->lo);
            size_t newSize = oldSize;
            if (shrinkTo) {
                newSize = shrinkTo;
                if (newSize >= oldSize || newSize <= used + kStackGuard || newSize - used - kStackGuard < thread->need)
                    return;
            } else {
                while (newSize <= used + kStackGuard || newSize - used - kStackGuard < thread->need) {
                    if (newSize > kStackMax / 2) {
                        thread->growFailed = true;
                        return;
                    }
                    newSize *= 2;
                }
                if (newSize == oldSize) return;
            }
            StackBlock* grown = thread->pool->alloc(newSize);
            grown->initial = old->initial;
            std::intptr_t delta = static_cast<std::intptr_t>(grown->hi) - static_cast<std::intptr_t>(old->hi);
            if (used) std::memcpy(reinterpret_cast<void*>(grown->hi - used), reinterpret_cast<void*>(sp), used);
            auto inOld = [&](uintptr_t addr) { return addr >= old->lo && addr < old->hi; };
            auto moved = [&](uintptr_t addr) {
                return static_cast<uintptr_t>(static_cast<std::intptr_t>(addr) + delta);
            };
#if defined(_WIN32) && defined(__x86_64__)
            // Win64 的帧寄存器可能指向栈帧内部，不能直接把它当作栈帧起点。需要读取异常展开元数据，
            // 才能找到真正保存旧 RBP 的槽位；仅访问 RBP 指向的内存无法可靠定位。
            CONTEXT context = thread->growContext;
            while (context.Rsp >= sp && context.Rsp < old->hi) {
                DWORD64 imageBase = 0;
                auto* entry = RtlLookupFunctionEntry(context.Rip, &imageBase, nullptr);
                DWORD64 previousSp = context.Rsp;
                if (entry) {
                    void* handlerData = nullptr;
                    DWORD64 establisher = 0;
                    KNONVOLATILE_CONTEXT_POINTERS pointers{};
                    RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, context.Rip,
                                     entry, &context, &handlerData, &establisher, &pointers);
                    auto* saved = pointers.IntegerContext[5];
                    if (saved && reinterpret_cast<uintptr_t>(saved) >= sp &&
                        reinterpret_cast<uintptr_t>(saved) + sizeof(uintptr_t) <= old->hi &&
                        inOld(*saved)) {
                        uintptr_t adjusted = moved(*saved);
                        std::memcpy(reinterpret_cast<void*>(moved(reinterpret_cast<uintptr_t>(saved))),
                                    &adjusted, sizeof(adjusted));
                    }
                } else {
                    // 编译器生成的语言栈帧使用明确的 RBP 链：每个栈帧记录上一层栈帧的位置，便于沿调用链查找。
                    // 这些栈帧目前没有向 Windows 登记异常展开元数据，因此需要按语言自身的栈帧约定处理。
                    uintptr_t fp = context.Rbp;
                    if (fp >= context.Rsp && fp + 2 * sizeof(uintptr_t) <= old->hi &&
                        fp >= sp && inOld(*reinterpret_cast<uintptr_t*>(fp)) &&
                        *reinterpret_cast<uintptr_t*>(fp) > fp) {
                        uintptr_t next = *reinterpret_cast<uintptr_t*>(fp);
                        uintptr_t adjusted = moved(next);
                        std::memcpy(reinterpret_cast<void*>(moved(fp)), &adjusted, sizeof(adjusted));
                        context.Rip = *reinterpret_cast<uintptr_t*>(fp + sizeof(uintptr_t));
                        context.Rsp = fp + 2 * sizeof(uintptr_t);
                        context.Rbp = next;
                    } else {
                        if (context.Rsp + sizeof(uintptr_t) > old->hi) break;
                        context.Rip = *reinterpret_cast<uintptr_t*>(context.Rsp);
                        context.Rsp += sizeof(uintptr_t);
                    }
                }
                if (context.Rsp <= previousSp) break;
            }
#else
            for (uintptr_t fp = thread->fp; inOld(fp); ) {
                uintptr_t next = 0;
                std::memcpy(&next, reinterpret_cast<void*>(fp), sizeof(next));
                if (!inOld(next)) break;
                uintptr_t adjusted = moved(next);
                std::memcpy(reinterpret_cast<void*>(moved(fp)), &adjusted, sizeof(adjusted));
                fp = next;
            }
#endif
            relocateWords(thread->map, sp, old->hi, delta);
            for (StackFrame* frame = thread->frames; frame; frame = frame->parent) {
                StackMap map{frame->base, frame->nbits, frame->bits};
                relocateWords(map, sp, old->hi, delta);
                if (frame->base >= sp && frame->base < old->hi) frame->base = moved(frame->base);
            }
            if (thread->heldSp >= old->lo && thread->heldSp <= old->hi) thread->heldSp = moved(thread->heldSp);
            thread->oldLo = old->lo;
            thread->oldHi = old->hi;
            thread->delta = delta;
            thread->newSp = moved(sp);
            thread->sp = thread->newSp;
            thread->stack = grown;
            if (auto* task = static_cast<Task*>(thread->task)) task->stack = grown;
            thread->pool->release(old);
        } catch (...) {
            thread->failed = std::current_exception();
            thread->newSp = thread->sp;
            thread->delta = 0;
            thread->oldLo = 0;
            thread->oldHi = 0;
        }
    }
    static uintptr_t resumeLanguageSp(StackThread& thread) {
        auto inside = [&](uintptr_t sp) {
            return thread.stack && sp >= thread.stack->lo && sp <= thread.stack->hi;
        };
        if (inside(thread.heldSp)) return thread.heldSp;
        if (inside(thread.sp)) return thread.sp;
        return thread.stack->hi;
    }
    // 把当前语言栈缩到 bytes（至少 kStackMin）。已用后缀放不下就保持原样。
    // 在 g0 上复制，然后切回新的栈指针。调用方帧必须已经能放进目标大小。
    void shrinkLanguageTo(size_t bytes, StackMap map = {}) {
        StackThread& thread = stackThread();
        if (!thread.onLanguage || thread.hostActive || !thread.stack || !thread.systemSp || !thread.grow || !thread.pool) return;
        if (bytes < kStackMin) bytes = kStackMin;
        size_t size = static_cast<size_t>(thread.stack->hi - thread.stack->lo);
        if (size <= bytes) return;
        uintptr_t sp = currentSp();
        if (sp < thread.stack->lo || sp > thread.stack->hi) return;
        size_t used = static_cast<size_t>(thread.stack->hi - sp);
        if (bytes <= used + kStackGuard) return;
        thread.shrinkTo = bytes;
        thread.need = 0;
        // 这次调用发布过的映射已经弹出，但调用方槽位还在栈上，缩栈时仍要改写。
        thread.map = map;
        thread.failed = nullptr;
        stackSwitchGrow();
        if (thread.failed) {
            return;
        }
    }
    void shrinkIdle() {
        StackThread& thread = stackThread();
        // 没有已发布的帧指向这个私有的非活动块。扫描器
        // 枚举的是帧而不是 Task::stack，因此无关的读者无法阻止其被回收，
        // 也不得让超大的栈被无限期保留。
        if (thread.onLanguage || thread.frames || !thread.stack || !thread.pool) return;
        size_t size = static_cast<size_t>(thread.stack->hi - thread.stack->lo);
        if (size <= kStackMin) return;
        uintptr_t birth = thread.stack->initial;
        StackBlock* small = thread.pool->alloc(kStackMin);
        small->initial = birth;
        thread.pool->release(thread.stack);
        thread.stack = small;
        if (auto* task = static_cast<Task*>(thread.task)) task->stack = small;
    }
    void shadeFrame(StackFrame* frame) {
        if (!heap_ || !frame) return;
        void* batch[32];
        size_t count = 0;
        for (uint32_t i = 0; i < frame->nbits; ++i) {
            if (frame->valuebit(i)) {
                if (void* ref = frame->valueReference(i)) {
                    batch[count++] = ref;
                    if (count == 32) { heap_->shadeStackBatch(batch,count); count = 0; }
                }
                continue;
            }
            if (!frame->ptrbit(i)) continue;
            uintptr_t addr = frame->base + static_cast<uintptr_t>(i) * sizeof(uintptr_t);
            if (addr % sizeof(uintptr_t)) continue;
            uintptr_t value = 0;
            std::memcpy(&value, reinterpret_cast<void*>(addr), sizeof(value));
            if (!value) continue;
            batch[count++] = reinterpret_cast<void*>(value);
            if (count == 32) {
                heap_->shadeStackBatch(batch, count);
                count = 0;
            }
        }
        if (count) heap_->shadeStackBatch(batch, count);
    }
    StackFrame* pushFrame(StackMap map) {
        ExecutionGate::Read world(executionGate());
        if (!map.nbits || !map.bits) return nullptr;
        if (map.nbits > (1u << 20)) throw std::bad_alloc();
        size_t nbytes = (static_cast<size_t>(map.nbits) + 7) / 8;
        StackThread& thread = stackThread();
        auto* task = static_cast<Task*>(thread.task);
        StackFrame* frame = nullptr;
        if (task && map.nbits <= (map.values ? kInlineFrameBits / 2 : kInlineFrameBits) && task->inlineFrameTop < Task::kInlineFrameCap) {
            frame = &task->inlineFrames[task->inlineFrameTop++];
            frame->fromInline = 1;
            frame->bits = frame->inlineBits;
        } else {
            void* mem = std::malloc(sizeof(StackFrame) + nbytes * (map.values ? 2 : 1));
            if (!mem) throw std::bad_alloc();
            frame = static_cast<StackFrame*>(mem);
            frame->fromInline = 0;
            frame->bits = reinterpret_cast<uint8_t*>(frame + 1);
        }
        frame->base = map.base;
        frame->nbits = map.nbits;
        frame->parent = nullptr;
        std::memcpy(frame->bits, map.bits, nbytes);
        frame->fromInline = (frame->fromInline & 1) | (map.values ? 2 : 0);
        if (map.values) std::memcpy(frame->valueBits(),map.values,nbytes);
        frame->parent = thread.frames;
        thread.frames = frame;
        if (task) task->stackFrames.store(frame, std::memory_order_release);
        if (heap_ && heap_->stackScanRequested()) shadeFrame(frame);
        return frame;
    }
    void popFrame(StackFrame* frame) {
        ExecutionGate::Read world(executionGate());
        if (!frame) return;
        StackThread& thread = stackThread();
        StackFrame** link = &thread.frames;
        while (*link && *link != frame) link = &(*link)->parent;
        if (*link) *link = frame->parent;
        auto* task = static_cast<Task*>(thread.task);
        if (task) task->stackFrames.store(thread.frames, std::memory_order_release);
        if (heap_ && heap_->stackScanRequested()) shadeFrame(frame);
        if (frame->fromInline & 1) {
            if (task) {
                if (!thread.frames) task->inlineFrameTop = 0;
                else if (task->inlineFrameTop > 0 && frame == &task->inlineFrames[task->inlineFrameTop - 1])
                    --task->inlineFrameTop;
            }
        } else {
            std::free(frame);
        }
    }
    void clearFrames() {
        StackThread& thread = stackThread();
        while (thread.frames) popFrame(thread.frames);
    }
    static void scanStackFrames(void* ctx, void (*visit)(void*, void*), void* visitCtx) {
        Scheduler* self = static_cast<Scheduler*>(ctx);
        std::lock_guard<std::mutex> live(self->liveMutex_);
        for (auto& task : self->live_) {
            if (!task) continue;
            for (StackFrame* frame = task->stackFrames.load(std::memory_order_acquire); frame; frame = frame->parent) {
                for (uint32_t i = 0; i < frame->nbits; ++i) {
                    if (frame->valuebit(i)) {
                        if (void* ref = frame->valueReference(i)) visit(visitCtx,ref);
                        continue;
                    }
                    if (!frame->ptrbit(i)) continue;
                    uintptr_t addr = frame->base + static_cast<uintptr_t>(i) * sizeof(uintptr_t);
                    if (addr % sizeof(uintptr_t)) continue;
                    uintptr_t value = 0;
                    std::memcpy(&value, reinterpret_cast<void*>(addr), sizeof(value));
                    if (value) visit(visitCtx, reinterpret_cast<void*>(value));
                }
            }
        }
    }
    static void growCallback(StackThread* thread) {
        static_cast<Scheduler*>(thread->scheduler)->performGrow(thread);
    }
    static int64_t steadyNs() {
        return fastSteadyNs();
    }
    int64_t nowSteadyNs() const {
        int64_t ns = fastSteadyNs();
        approxNowNs_.store(ns, std::memory_order_relaxed);
        return ns;
    }
    static void armSlice(Machine* machine) {
        if (!machine || !machine->owner) return;
        // 时间片按“实际流逝的时间”来算，而不是数监控线程醒了几次：
        // 即使监控线程自己被延迟，计算密集的任务也不该因此多蹭到几个完整时间片。
        machine->sliceDeadlineNs.store(steadyNs() + 10000000LL, std::memory_order_release);
        machine->sliceGeneration.fetch_add(1, std::memory_order_release);
    }
    HostBlock* createHost() {
        size_t page = stackPage();
        size_t bytes = page + kHostStack;
        bytes = (bytes + page - 1) & ~(page - 1);
        void* mem = nullptr;
        if (posix_memalign(&mem, page, bytes) != 0) failStackCreate("a native host stack");
        if (mprotect(mem, page, PROT_NONE) != 0) { runtime::platform::freeAligned(mem); failStackCreate("a native host stack"); }
        HostBlock* block = new HostBlock;
        block->mem = reinterpret_cast<uintptr_t>(mem);
        block->lo = block->mem + page;
        block->hi = block->lo + kHostStack;
        return block;
    }
    static void destroyHost(HostBlock* block) {
        if (!block) return;
        size_t page = stackPage();
        mprotect(reinterpret_cast<void*>(block->mem), page, PROT_READ | PROT_WRITE);
        runtime::platform::freeAligned(reinterpret_cast<void*>(block->mem));
        delete block;
    }
    HostBlock* takeHost() {
        std::lock_guard<std::mutex> lock(hostMu_);
        if (HostBlock* block = hostFree_) { hostFree_ = block->next; block->next = nullptr; return block; }
        HostBlock* block = createHost();
        hostAll_.push_back(block);
        return block;
    }
    void releaseHost(HostBlock* block) {
        if (!block) return;
        std::lock_guard<std::mutex> lock(hostMu_);
        block->next = hostFree_;
        hostFree_ = block;
    }
    static uintptr_t fabricateEntry(uintptr_t hi, void (*entry)()) {
        hi &= ~uintptr_t(15);
#if defined(__x86_64__) && defined(_WIN32)
        hi -= 272; // 空间按字节计算：XMM 向量寄存器占 160，通用寄存器占 64，返回地址占 8，调用预留区占 32，对齐填充占 8。
        // 入口栈指针 RSP 放在原始栈顶 hi 下方 40 字节处，为返回地址和 32 字节调用预留区留出位置。
        auto* slot = reinterpret_cast<uintptr_t*>(hi);
        for (int i = 0; i < 28; ++i) slot[i] = 0;
        slot[28] = reinterpret_cast<uintptr_t>(entry);
        return hi;
#elif defined(__x86_64__)
        hi -= 72;
        auto* slot = reinterpret_cast<uintptr_t*>(hi);
        std::memset(slot, 0, 64);
        asm volatile("stmxcsr %0" : "=m"(*reinterpret_cast<uint32_t*>(hi)));
        asm volatile("fnstcw %0" : "=m"(*reinterpret_cast<uint16_t*>(hi + 4)));
        slot[7] = reinterpret_cast<uintptr_t>(entry);
        return hi;
#elif defined(__aarch64__)
        hi -= 160;
        std::memset(reinterpret_cast<void*>(hi), 0, 160);
        reinterpret_cast<uintptr_t*>(hi)[19] = reinterpret_cast<uintptr_t>(entry);
        return hi;
#else
        (void)entry;
        return hi;
#endif
    }
    static uintptr_t fabricateHost(HostBlock* host) {
        return fabricateEntry(host->hi, &Scheduler::hostTrampoline);
    }
    // 在语言栈上跑生成代码。g0 只留调度循环；挂起时从这条栈直接切回 g0。
    static void languageTrampoline() noexcept {
        StackThread& entered = stackThread();
        auto* task = static_cast<Task*>(entered.task);
        auto* machine = static_cast<Machine*>(entered.machine);
        auto* scheduler = static_cast<Scheduler*>(entered.scheduler);
        ExecutionGate* leaseGate = scheduler ? &scheduler->executionGate() : nullptr;
        if (leaseGate) leaseGate->lock_shared();
        entered.onLanguage = 1;
        entered.hostActive = 0;
        if (machine) {
            entered.systemSp = reinterpret_cast<void*>(machine->g0Sp);
            machine->inLanguage.store(true, std::memory_order_release);
        }
        useLanguageStackBounds(entered);
        bool entryFailed = false;
        if (task) {
            // 生成代码会在每个栈帧进入时自行检查空间是否够用；
            // 原生调用者则通过 langBytes 明确报出自己需要的帧空间。
            // 两条路径都不会额外预留栈展开（unwind）用的空间。
            size_t reserve = task->langBytes;
            if (!reserve || ensureLanguage(reserve)) {
                if (task->langFn) task->langFn(task->langArg);
            } else entryFailed = true;
        }
        // resume 可能已在另一个 OS 线程上挂起并再次进入。切回 g0 前重新读取。
        StackThread& thread = stackThread();
        task = static_cast<Task*>(thread.task);
        machine = static_cast<Machine*>(thread.machine);
        // 栈增长后，语言栈上不能再留下任何还被引用的局部 Action，
        // 因为栈可能被整体搬走。收尾统一通过堆上稳定的 task 对象完成，
        // g0 会从它身上读结果。
        if (task) task->parkedAction.kind = entryFailed ? Action::Failed : Action::Done;
        thread.yieldKind = 2;
        thread.onLanguage = 0;
        if (machine) machine->inLanguage.store(false, std::memory_order_release);
        if (leaseGate) leaseGate->unlock_shared();
#if defined(__x86_64__) || defined(__aarch64__)
        useOsStackBounds(thread);
        if (machine) stackSwap(&task->hostSp, machine->g0Sp);
#else
        (void)machine;
#endif
    }
    static void hostTrampoline() {
        stackThread().hostActive = 1;
        auto* task = static_cast<Task*>(stackThread().task);
        Action action{Action::Done};
        action = task->resume();
        // resume() 可能已在另一个 OS 线程上挂起并结束。该线程
        // 及其机器必须重新读取；g0 上下文属于那台机器。
        StackThread& thread = stackThread();
        thread.hostActive = 0;
        task->parkedAction = action;
        thread.yieldKind = 2;
        auto* machine = static_cast<Machine*>(thread.machine);
#if defined(__x86_64__) || defined(__aarch64__)
        useOsStackBounds(thread);
        stackSwap(&task->hostSp, machine->g0Sp);
#else
        (void)machine;
#endif
    }
    static ResumeStatus parkHere(Action action) {
        StackThread& thread = stackThread();
        auto* task = static_cast<Task*>(thread.task);
        auto* machine = static_cast<Machine*>(thread.machine);
        auto* scheduler = static_cast<Scheduler*>(thread.scheduler);
        if (!task || !machine || !scheduler || !validSuspendAction(action, task))
            return ResumeStatus::InvalidContext;
        task->savedSystemSp = thread.systemSp;
        task->savedHeldSp = thread.heldSp;
        task->savedFp = thread.fp;
        task->savedHost = thread.hostActive;
        task->savedOnLanguage = thread.onLanguage;
        task->parkedAction = std::move(action);
        thread.yieldKind = 1;
        thread.failed = nullptr;
        task->savedGate = &scheduler->executionGate();
        task->savedGateReads = task->savedGate->dropShared();
        if (machine) machine->inLanguage.store(false, std::memory_order_release);
#if defined(__x86_64__) || defined(__aarch64__)
        useOsStackBounds(thread);
        stackSwap(&task->hostSp, machine->g0Sp);
#else
        std::fputs("fatal runtime error: unsupported stack architecture\n", stderr);
    std::abort();
#endif
        // 任务可能已在另一个 OS 线程上恢复。须重新读取线程与
        // 机器：上面的引用属于挂起时所在的那个线程。
        StackThread& resumed = stackThread();
        auto* resumedMachine = static_cast<Machine*>(resumed.machine);
        // 系统栈是当前线程的 g0，不跟着任务走。恢复到另一台 M 时必须改指向那台机器。
        resumed.systemSp = resumedMachine ? reinterpret_cast<void*>(resumedMachine->g0Sp) : nullptr;
        resumed.heldSp = task->savedHeldSp;
        resumed.fp = task->savedFp;
        resumed.hostActive = task->savedHost;
        resumed.onLanguage = task->savedOnLanguage;
#if defined(_WIN32)
        rememberOsStackBounds(resumed);
        resumed.systemStackBase = resumed.osStackBase;
        resumed.systemStackLimit = resumed.osStackLimit;
        resumed.systemStackDealloc = resumed.osStackDealloc;
#endif
        if (resumed.onLanguage) useLanguageStackBounds(resumed);
        else if (task->host) useHostStackBounds(task->host);
        if (task->savedGate) {
            task->savedGate->restoreShared(task->savedGateReads);
            task->savedGate = nullptr;
            task->savedGateReads = 0;
        }
        if ((resumed.onLanguage || resumed.systemSp != nullptr) && resumedMachine)
            resumedMachine->inLanguage.store(true, std::memory_order_release);
        if (resumedMachine) armSlice(resumedMachine);
        if (scheduler->stopping_.load(std::memory_order_acquire)) return ResumeStatus::Stopped;
        if (task->cancelledNow()) return ResumeStatus::Cancelled;
        if (task->pollFailed) {
            task->pollFailed = false;
            return ResumeStatus::WaitFailed;
        }
        return ResumeStatus::Completed;
    }
public:
    // 从分块对象池分配 PollDesc，并在内核中一次性登记边沿触发事件。
    PollDesc* openPoll(int fd, short events, bool oneshot = false, int* errOut = nullptr) {
        if (errOut) *errOut = 0;
        if (fd < 0) {
            if (errOut) *errOut = EBADF;
            return nullptr;
        }
        short ev = events ? events : static_cast<short>(POLLIN);
        PollDesc* pd = nullptr;
        {
            std::lock_guard<std::mutex> lock(pollAllocMu_);
            if (!pollFree_) {
                constexpr size_t kChunk = 256;
                PollDesc* chunk = new PollDesc[kChunk];
                pollChunks_.push_back(chunk);
                for (size_t i = 0; i < kChunk; ++i) {
                    chunk[i].nextFree = pollFree_;
                    pollFree_ = &chunk[i];
                }
            }
            pd = pollFree_;
            pollFree_ = pd->nextFree;
        }
        pd->reset(this, fd, ev, oneshot);
        if (poller_.events) {
            int err = poller_.events->add(fd, ev, pd);
            netMile(7, static_cast<uintptr_t>(fd), static_cast<uintptr_t>(ev), static_cast<uintptr_t>(err));
            if (netTraceEnabled()) {
                std::fprintf(stderr, "[net] openPoll fd=%d ev=%04x oneshot=%d err=%d pd=%p\n",
                             fd, static_cast<unsigned>(ev), oneshot ? 1 : 0, err,
                             static_cast<void*>(pd));
                std::fflush(stderr);
            }
            if (err != 0) {
                if (errOut) *errOut = err;
                pd->closing.store(true, std::memory_order_release);
                pd->fd = -1;
                std::lock_guard<std::mutex> lock(pollAllocMu_);
                pd->nextFree = pollFree_;
                pollFree_ = pd;
                return nullptr;
            }
        }
        return pd;
    }

    // 从各 P 的期限堆中摘掉指向 pd 的条目，避免关闭后仍按原 deadline 占着堆与引用。
    void purgePollTimers(PollDesc* pd) {
        if (!pd) return;
        for (auto& p : processors_) {
            std::lock_guard<std::mutex> local(p.mu);
            if (p.timers.empty()) continue;
            size_t dst = 0;
            for (size_t i = 0; i < p.timers.size(); ++i) {
                if (p.timers[i].pd == pd) continue;
                if (dst != i) p.timers[dst] = p.timers[i];
                ++dst;
            }
            if (dst == p.timers.size()) continue;
            p.timers.resize(dst);
            if (p.timers.empty()) {
                p.nextTimerNs.store(INT64_MAX, std::memory_order_release);
            } else {
                std::make_heap(p.timers.begin(), p.timers.end(), pollTimerGreater);
                p.nextTimerNs.store(p.timers.front().deadlineNs, std::memory_order_release);
            }
            p.timerCompactCap = std::max<size_t>(512, p.timers.size() * 2);
        }
    }

    // 注销内核登记、唤醒该 PollDesc 上挂起的读写协程，摘掉期限条目，并将 PollDesc 送入双代隔离链等待回收。
    void closePoll(PollDesc* pd) {
        if (!pd) return;
        if (pd->closing.exchange(true, std::memory_order_seq_cst)) return;
        int fd = pd->fd;
        short ev = pd->events;
        pd->fd = -1;
        if (poller_.events && fd >= 0) poller_.events->remove(fd, ev);
        Task* rTask = netpollUnblock(pd, pd->rg, pd->rGen, false, true, false);
        Task* wTask = netpollUnblock(pd, pd->wg, pd->wGen, false, true, false);
        Machine* self = here();
        if (rTask) dispatchReadyTask(self, rTask);
        if (wTask && wTask != rTask) dispatchReadyTask(self, wTask);
        purgePollTimers(pd);
        PollDesc* head = pollRetire_.load(std::memory_order_relaxed);
        do {
            pd->nextFree = head;
        } while (!pollRetire_.compare_exchange_weak(head, pd,
                                                    std::memory_order_release, std::memory_order_relaxed));
    }

private:
    static bool pollTimerGreater(const PollTimer& a, const PollTimer& b) {
        return a.deadlineNs > b.deadlineNs;
    }

    // 将已处于 Task::Queued 状态的任务投入当前 P（或全局队列），并按需唤醒空闲工作线程。
    void dispatchReadyTask(Machine* self, Task* task) {
        if (!task) return;
        if (self && self->p) {
            bool queued = false;
            {
                std::lock_guard<std::mutex> local(self->p->mu);
                if (!self->p->runnext) {
                    self->p->runnext = task;
                    queued = true;
                } else if (self->p->runq.size() < localCap) {
                    self->p->runq.push_back(task);
                    queued = true;
                }
            }
            if (queued) {
                publishWork();
                return;
            }
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            global_.push_back(task);
            globalSize_.fetch_add(1, std::memory_order_release);
            notifyWaiters();
        }
    }

    void dispatchReadyBatch(Machine* self, Task** batch, size_t count) {
        if (count == 0) return;
        size_t pushedLocal = 0;
        if (self && self->p) {
            std::lock_guard<std::mutex> local(self->p->mu);
            while (pushedLocal < count) {
                if (!self->p->runnext) {
                    self->p->runnext = batch[pushedLocal++];
                } else if (self->p->runq.size() < localCap) {
                    self->p->runq.push_back(batch[pushedLocal++]);
                } else {
                    break;
                }
            }
        }
        if (pushedLocal < count) {
            std::lock_guard<std::mutex> lock(mutex_);
            for (size_t i = pushedLocal; i < count; ++i) {
                global_.push_back(batch[i]);
                globalSize_.fetch_add(1, std::memory_order_release);
            }
            notifyWaiters();
        } else {
            publishWork();
        }
    }

    Task* netpollUnblock(PollDesc* pd, std::atomic<uintptr_t>& slot,
                         std::atomic<uint64_t>& gen, bool markFailed,
                         bool markReady, bool fromKernel) {
        (void)pd;
        uintptr_t cur = slot.load(std::memory_order_acquire);
        if (markReady && cur == PollDesc::kReady && !markFailed) return nullptr;
        if (!markReady && cur <= PollDesc::kReady) return nullptr;
        for (;;) {
            if (cur == PollDesc::kReady) {
                if (markReady) return nullptr;
                return nullptr;
            }
            if (cur == PollDesc::kEmpty) {
                if (!markReady) return nullptr;
                if (slot.compare_exchange_weak(cur, PollDesc::kReady,
                                               std::memory_order_acq_rel, std::memory_order_acquire))
                    return nullptr;
                continue;
            }
            uintptr_t next = (markReady && !fromKernel) ? PollDesc::kReady : PollDesc::kEmpty;
            if (slot.compare_exchange_weak(cur, next,
                                           std::memory_order_seq_cst, std::memory_order_acquire)) {
                gen.fetch_add(1, std::memory_order_acq_rel);
                Task* task = reinterpret_cast<Task*>(cur);
                if (markFailed) task->pollFailed = true;
                unsigned waiting = Task::Waiting;
                if (task->state.compare_exchange_strong(waiting, Task::Queued, std::memory_order_acq_rel)) {
                    task->pollDesc.store(nullptr, std::memory_order_release);
                    return task;
                }
                if (fromKernel && next == PollDesc::kEmpty) {
                    uintptr_t empty = PollDesc::kEmpty;
                    slot.compare_exchange_strong(empty, PollDesc::kReady,
                                                 std::memory_order_acq_rel, std::memory_order_relaxed);
                }
                return nullptr;
            }
        }
    }

    void detachTaskPoll(Task* task) {
        PollDesc* pd = task->pollDesc.exchange(nullptr, std::memory_order_acq_rel);
        if (!pd) return;
        uintptr_t rExpected = reinterpret_cast<uintptr_t>(task);
        if (pd->rg.compare_exchange_strong(rExpected, PollDesc::kEmpty,
                                           std::memory_order_seq_cst, std::memory_order_relaxed))
            pd->rGen.fetch_add(1, std::memory_order_acq_rel);
        uintptr_t wExpected = reinterpret_cast<uintptr_t>(task);
        if (pd->wg.compare_exchange_strong(wExpected, PollDesc::kEmpty,
                                           std::memory_order_seq_cst, std::memory_order_relaxed))
            pd->wGen.fetch_add(1, std::memory_order_acq_rel);
    }

    void pushPollTimer(Processor* p, const PollTimer& timer) {
        std::lock_guard<std::mutex> local(p->mu);
        while (!p->timers.empty()) {
            const PollTimer& top = p->timers.front();
            if (top.pd && !top.pd->closing.load(std::memory_order_relaxed)) {
                uint64_t liveGen = (top.dir == POLLIN)
                    ? top.pd->rGen.load(std::memory_order_relaxed)
                    : top.pd->wGen.load(std::memory_order_relaxed);
                if (liveGen == top.gen) break;
            }
            std::pop_heap(p->timers.begin(), p->timers.end(), pollTimerGreater);
            p->timers.pop_back();
        }
        if (p->timers.size() >= p->timerCompactCap) {
            size_t dst = 0;
            for (size_t i = 0; i < p->timers.size(); ++i) {
                const PollTimer& cur = p->timers[i];
                if (!cur.pd || cur.pd->closing.load(std::memory_order_acquire)) continue;
                uint64_t liveGen = (cur.dir == POLLIN)
                    ? cur.pd->rGen.load(std::memory_order_acquire)
                    : cur.pd->wGen.load(std::memory_order_acquire);
                if (liveGen != cur.gen) continue;
                if (dst != i) p->timers[dst] = cur;
                ++dst;
            }
            p->timers.resize(dst);
            std::make_heap(p->timers.begin(), p->timers.end(), pollTimerGreater);
            p->timerCompactCap = std::max<size_t>(512, dst * 2);
        }
        p->timers.push_back(timer);
        std::push_heap(p->timers.begin(), p->timers.end(), pollTimerGreater);
        p->nextTimerNs.store(p->timers.front().deadlineNs, std::memory_order_release);
    }

    size_t pumpProcessorTimers(Processor* p, int64_t nowNs, Task** out, size_t cap) {
        if (p->nextTimerNs.load(std::memory_order_acquire) > nowNs) return 0;
        size_t count = 0;
        std::lock_guard<std::mutex> local(p->mu);
        while (!p->timers.empty() && p->timers.front().deadlineNs <= nowNs && count < cap) {
            PollTimer top = p->timers.front();
            std::pop_heap(p->timers.begin(), p->timers.end(), pollTimerGreater);
            p->timers.pop_back();
            if (!top.pd || top.pd->closing.load(std::memory_order_acquire)) continue;
            auto& slot = (top.dir == POLLIN) ? top.pd->rg : top.pd->wg;
            auto& gen = (top.dir == POLLIN) ? top.pd->rGen : top.pd->wGen;
            if (gen.load(std::memory_order_acquire) != top.gen) continue;
            if (Task* task = netpollUnblock(top.pd, slot, gen, false, false, false))
                out[count++] = task;
        }
        p->nextTimerNs.store(p->timers.empty() ? INT64_MAX : p->timers.front().deadlineNs,
                             std::memory_order_release);
        return count;
    }

    void pumpAllPollTimersLocked() {
        int64_t approx = approxNowNs_.load(std::memory_order_relaxed);
        int64_t nowNs = 0;
        for (auto& p : processors_) {
            int64_t nextNs = p.nextTimerNs.load(std::memory_order_acquire);
            if (nextNs == INT64_MAX || nextNs > approx + 4000000LL) continue;
            if (nowNs == 0) nowNs = nowSteadyNs();
            if (nextNs > nowNs) continue;
            Task* batch[64];
            for (;;) {
                size_t n = pumpProcessorTimers(&p, nowNs, batch, 64);
                for (size_t i = 0; i < n; ++i) {
                    global_.push_back(batch[i]);
                    globalSize_.fetch_add(1, std::memory_order_release);
                }
                if (n < 64) break;
            }
        }
    }

    size_t harvestPollBatch(int timeoutMs, Task** out, size_t outCap) {
        if (!poller_.events || outCap == 0) return 0;
        std::unique_lock<std::mutex> harvestLock(pollHarvestMu_, std::defer_lock);
        if (timeoutMs == 0) {
            if (!harvestLock.try_lock()) return 0;
        } else {
            harvestLock.lock();
        }
        PollEvent events[128];
        size_t evCap = std::min<size_t>(128, outCap / 2 > 0 ? outCap / 2 : 1);
        int n = poller_.events->poll(timeoutMs, events, evCap);
        netMile(9, static_cast<uintptr_t>(n), static_cast<uintptr_t>(timeoutMs),
                n > 0 ? ((static_cast<uintptr_t>(static_cast<unsigned>(events[0].revents)) << 16) |
                         (reinterpret_cast<uintptr_t>(events[0].token) & 0xffff))
                      : 0);
        if (netTraceEnabled()) {
            std::fprintf(stderr, "[net] harvest timeout=%d n=%d\n", timeoutMs, n);
            for (int i = 0; i < n; ++i)
                std::fprintf(stderr, "[net]   ev pd=%p rev=%04x events=%04x rg=%zx wg=%zx\n",
                             events[i].token, static_cast<unsigned>(events[i].revents),
                             static_cast<unsigned>(static_cast<PollDesc*>(events[i].token)->events),
                             static_cast<size_t>(static_cast<PollDesc*>(events[i].token)->rg.load()),
                             static_cast<size_t>(static_cast<PollDesc*>(events[i].token)->wg.load()));
            std::fflush(stderr);
        }
        size_t woken = 0;
        for (int i = 0; i < n; ++i) {
            auto* pd = static_cast<PollDesc*>(events[i].token);
            if (!pd || pd->closing.load(std::memory_order_acquire)) continue;
            short rev = events[i].revents;
            bool failed = (rev & POLLNVAL) != 0;
            bool rReady = (rev & (POLLIN | POLLERR | POLLHUP | POLLNVAL)) != 0 && (pd->events & POLLIN);
            bool wReady = (rev & (POLLOUT | POLLERR | POLLHUP | POLLNVAL)) != 0 && (pd->events & POLLOUT);
            Task* rTask = nullptr;
            Task* wTask = nullptr;
            if (rReady) rTask = netpollUnblock(pd, pd->rg, pd->rGen, failed, true, true);
            if (wReady) wTask = netpollUnblock(pd, pd->wg, pd->wGen, failed, true, true);
            if (rTask && woken < outCap) { netMile(8, 1, reinterpret_cast<uintptr_t>(pd) & 0xfffff); out[woken++] = rTask; }
            if (wTask && wTask != rTask && woken < outCap) { netMile(8, 2, reinterpret_cast<uintptr_t>(pd) & 0xfffff); out[woken++] = wTask; }
        }
        // 双代隔离回收：上一轮隔离的 PollDesc 已确认不再出现在任何进行中的内核收割批次中，归还空闲池。
        PollDesc* freshRetired = pollRetire_.exchange(nullptr, std::memory_order_acq_rel);
        if (pollQuarantine_ || freshRetired) {
            if (pollQuarantine_) {
                std::lock_guard<std::mutex> allocLock(pollAllocMu_);
                PollDesc* cur = pollQuarantine_;
                while (cur) {
                    PollDesc* next = cur->nextFree;
                    cur->nextFree = pollFree_;
                    pollFree_ = cur;
                    cur = next;
                }
            }
            pollQuarantine_ = freshRetired;
        }
        return woken;
    }

    Task* tryPollNetwork(Machine* self) {
        Task* batch[256];
        size_t count = 0;
        if (self && self->p) {
            int64_t nextNs = self->p->nextTimerNs.load(std::memory_order_relaxed);
            if (nextNs != INT64_MAX && nextNs <= approxNowNs_.load(std::memory_order_relaxed) + 4000000LL) {
                int64_t nowNs = nowSteadyNs();
                count += pumpProcessorTimers(self->p, nowNs, batch, 64);
            }
        }
        count += harvestPollBatch(0, batch + count, 256 - count);
        if (count == 0) return nullptr;
        Task* first = batch[0];
        if (count > 1) dispatchReadyBatch(self, batch + 1, count - 1);
        return first;
    }

#if CM_ASYNC_PREEMPT_WIN
    // SuspendThread 传输：挂起目标 M，确认它停在可安全重定向的位置后把 Rip 改写到认证区段的落地垫。
    // 目标随后经落地垫进入 suspendQuiet(Preempted) 重新入队，寄存器与 SP 均不变。
    // 校验全部基于挂起后的真实上下文（TEB 栈界 + 公开 NT_TIB 偏移），
    // 语言栈与系统栈区域不相交，错挂了的陈旧视图最多导致误拒，不会误改。
    void winPreemptMachine(Machine& machine) {
        HANDLE handle = static_cast<HANDLE>(machine.osThreadHandle.load(std::memory_order_acquire));
        if (!handle || !asyncSiteCount_) return;
        if (machine.preemptInFlight.exchange(true, std::memory_order_acq_rel)) return;
        struct ReleaseFlag {
            std::atomic<bool>& flag;
            ~ReleaseFlag() { flag.store(false, std::memory_order_release); }
        } releaseFlag{machine.preemptInFlight};

        // 若其他挂起者（如调试器）持有线程，previous 会非零；GetThreadContext 仍返回挂起态上下文，
        // 本轮重定向会推迟到对方恢复后由落地垫处理，与本协议一致。
        if (::SuspendThread(handle) == static_cast<DWORD>(-1)) return;
        struct ResumeOnce {
            HANDLE handle;
            ~ResumeOnce() { ::ResumeThread(handle); }
        } resumeOnce{handle};

        CONTEXT context{};
        context.ContextFlags = CONTEXT_CONTROL | CONTEXT_EXCEPTION_REQUEST;
        if (!::GetThreadContext(handle, &context)) return;
        // 内核异常分发进行中的上下文不可改写：异常状态必须可见且没有活动的异常或服务调用。
        if (!(context.ContextFlags & CONTEXT_EXCEPTION_REPORTING)) return;
        if (context.ContextFlags & (CONTEXT_EXCEPTION_ACTIVE | CONTEXT_SERVICE_ACTIVE)) return;

        uintptr_t stackBase = 0, stackLimit = 0;
        if (!winThreadStackBounds(handle, &stackBase, &stackLimit)) return;

        const WinPreemptView view{
            machine.sliceGeneration.load(std::memory_order_acquire),
            machine.requestedGeneration.load(std::memory_order_acquire),
            machine.inLanguage.load(std::memory_order_acquire),
            static_cast<uintptr_t>(context.Rip),
            static_cast<uintptr_t>(context.Rsp),
            stackBase,
            stackLimit};
        const uintptr_t landing = classifyWindowsPreempt(asyncSites_, asyncSiteCount_, view);
        if (!landing) return;
        context.Rip = static_cast<DWORD64>(landing);
        context.ContextFlags = CONTEXT_CONTROL;
        ::SetThreadContext(handle, &context);
    }
#endif

    void monitorLoop() {
        while (!monitorStop_.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(monitorInterval_);
            if (monitorStop_.load(std::memory_order_acquire)) break;
            const int64_t now = nowSteadyNs();
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto& machine : machines_) {
                if (!machine.inLanguage.load(std::memory_order_acquire)) continue;
                const auto generation = machine.sliceGeneration.load(std::memory_order_acquire);
                const int64_t deadline = machine.sliceDeadlineNs.load(std::memory_order_acquire);
                if (!deadline || now < deadline) continue;
                // 监控线程采样时，工作线程可能已经开始了新的时间片。
                // 把采样到的代号（generation）一起发布出去：工作线程发现
                // 请求的代号和自己当前的对不上，就知道这是过期请求，不会因此让出时间片。
                machine.requestedGeneration.store(generation, std::memory_order_release);
#if CM_ASYNC_PREEMPT_WIN
                winPreemptMachine(machine);
#elif !defined(_WIN32)
                if (machine.signalReady.load(std::memory_order_acquire) && machine.thread.joinable() &&
                    !machine.signalPending.exchange(true, std::memory_order_acq_rel)) {
                    int error = pthread_kill(static_cast<pthread_t>(machine.thread.native_handle()), SIGURG);
                    if (error) machine.signalPending.store(false, std::memory_order_release);
                }
#endif
            }
        }
    }

    void suspendNetPoll(Machine* self, Task* task, PollDesc* pd, short events, int64_t deadlineNs) {
        if (!pd || pd->closing.load(std::memory_order_acquire) ||
            stopping_.load(std::memory_order_acquire) || task->cancelledNow()) {
            if (stopping_.load(std::memory_order_acquire) || task->cancelledNow())
                task->cancelled.store(true, std::memory_order_release);
            wakeLocal(self, task);
            return;
        }
        if (deadlineNs > 0 && nowSteadyNs() >= deadlineNs) {
            wakeLocal(self, task);
            return;
        }
        Handle keepAlive = task->shared_from_this();
        short ev = events ? events : static_cast<short>(POLLIN);
        task->pollFailed = false;
        task->pollDesc.store(pd, std::memory_order_relaxed);
        task->state.store(Task::Waiting, std::memory_order_seq_cst);

        auto armSlot = [&](std::atomic<uintptr_t>& slot, std::atomic<uint64_t>& gen, uint64_t& armedGen) -> bool {
            armedGen = gen.fetch_add(1, std::memory_order_acq_rel) + 1;
            uintptr_t cur = slot.load(std::memory_order_acquire);
            for (;;) {
                if (cur == PollDesc::kReady) {
                    if (slot.compare_exchange_weak(cur, PollDesc::kEmpty,
                                                   std::memory_order_acq_rel, std::memory_order_acquire))
                        return false;
                    continue;
                }
                if (cur != PollDesc::kEmpty) return false;
                if (slot.compare_exchange_weak(cur, reinterpret_cast<uintptr_t>(task),
                                               std::memory_order_seq_cst, std::memory_order_acquire))
                    return true;
            }
        };

        uint64_t rArmedGen = 0, wArmedGen = 0;
        bool rArmed = false, wArmed = false;
        bool immediate = false;
        if (ev & POLLIN) {
            if (armSlot(pd->rg, pd->rGen, rArmedGen)) rArmed = true;
            else immediate = true;
        }
        if (!immediate && (ev & POLLOUT)) {
            if (armSlot(pd->wg, pd->wGen, wArmedGen)) wArmed = true;
            else immediate = true;
        }

        if (immediate || pd->closing.load(std::memory_order_seq_cst) ||
            stopping_.load(std::memory_order_seq_cst) || keepAlive->cancelledNow()) {
            if (rArmed) {
                uintptr_t expected = reinterpret_cast<uintptr_t>(task);
                if (pd->rg.compare_exchange_strong(expected, PollDesc::kEmpty,
                                                   std::memory_order_seq_cst, std::memory_order_relaxed))
                    pd->rGen.fetch_add(1, std::memory_order_acq_rel);
            }
            if (wArmed) {
                uintptr_t expected = reinterpret_cast<uintptr_t>(task);
                if (pd->wg.compare_exchange_strong(expected, PollDesc::kEmpty,
                                                   std::memory_order_seq_cst, std::memory_order_relaxed))
                    pd->wGen.fetch_add(1, std::memory_order_acq_rel);
            }
            unsigned waiting = Task::Waiting;
            if (keepAlive->state.compare_exchange_strong(waiting, Task::Queued, std::memory_order_acq_rel)) {
                keepAlive->pollDesc.store(nullptr, std::memory_order_release);
                if (stopping_.load(std::memory_order_acquire) || keepAlive->cancelledNow())
                    keepAlive->cancelled.store(true, std::memory_order_release);
                dispatchReadyTask(self, task);
            }
            return;
        }

        if (deadlineNs > 0) {
            Processor* timerP = (self && self->p) ? self->p : &processors_[0];
            if (rArmed) pushPollTimer(timerP, PollTimer{deadlineNs, pd, rArmedGen, POLLIN});
            if (wArmed) pushPollTimer(timerP, PollTimer{deadlineNs, pd, wArmedGen, POLLOUT});
            if (deadlineNs < netpollDeadlineNs_.load(std::memory_order_acquire) && poller_.events)
                poller_.events->breakWait();
        }
        netMile(3, reinterpret_cast<uintptr_t>(task) & 0xfffff, reinterpret_cast<uintptr_t>(pd) & 0xfffff,
                (static_cast<uintptr_t>(rArmed ? 1 : 0) << 8) | (static_cast<uintptr_t>(wArmed ? 1 : 0) << 16) |
                    static_cast<uintptr_t>(ev));
        if (netTraceEnabled()) {
            std::fprintf(stderr, "[net] arm task=%p pd=%p ev=%04x rArmed=%d wArmed=%d deadlineNs=%lld\n",
                         static_cast<void*>(task), static_cast<void*>(pd),
                         static_cast<unsigned>(ev), rArmed ? 1 : 0, wArmed ? 1 : 0,
                         static_cast<long long>(deadlineNs));
            std::fflush(stderr);
        }
    }

    void suspendPoll(Machine* self, Task* task, const Action& action) {
        short ev = action.events ? action.events : static_cast<short>(POLLIN);
        if (action.pollDesc) {
            suspendNetPoll(self, task, action.pollDesc, ev, action.deadlineNs);
            return;
        }
        if (stopping_.load(std::memory_order_acquire) || task->cancelledNow()) {
            task->cancelled.store(true, std::memory_order_release);
            wakeLocal(self, task);
            return;
        }
        int err = 0;
        PollDesc* pd = openPoll(action.fd, ev, true, &err);
        if (!pd || err != 0) {
            if (pd) closePoll(pd);
            task->pollFailed = true;
            wakeLocal(self, task);
            return;
        }
        if (action.delay.count() == 0) {
            closePoll(pd);
            wakeLocal(self, task);
            return;
        }
        task->oneshotPoll = pd;
        int64_t deadlineNs = action.delay.count() < 0
            ? 0
            : nowSteadyNs() + action.delay.count() * 1000000LL;
        suspendNetPoll(self, task, pd, ev, deadlineNs);
    }

    void retireLanguage(Machine* self, Task* task) {
        if (task->langCleanup && task->langArg) task->langCleanup(task->langArg);
        task->langCleanup = nullptr;
        task->langFn = nullptr;
        task->langArg = nullptr;
        task->langDone = true;
        task->parked = false;
        clearFrames();
        StackBlock* block = stackThread().stack ? stackThread().stack : task->stack;
        task->stack = nullptr;
        task->hostSp = 0;
        stackThread().stack = nullptr;
        stackThread().onLanguage = 0;
        stackThread().frames = nullptr;
        stackThread().systemSp = nullptr;
        releaseStack(self, block);
    }
    // 从 g0 切到语言栈。resume 为真时回到挂起的语言帧，否则从栈顶进入生成代码。
    void driveLanguage(Machine* self, Task* task, bool resume, Action& action, std::exception_ptr& error, bool& yielded) {
#if defined(_WIN32)
        // A suspended language stack retains the Windows host/TEB context.
        // Bind only when entering that stack. Pinning plain continuations (in
        // particular FIFO stackful admission requests) can strand the head on
        // a machine without a P while other machines keep retrying its tail.
        task->boundMachine.store(self, std::memory_order_release);
#endif
        if (!task->stack) task->stack = takeStack(self);
        bindStack(self, task);
        armSlice(self);
#if defined(__x86_64__) || defined(__aarch64__)
        if (resume) {
            stackThread().heldSp = task->savedHeldSp;
            stackThread().fp = task->savedFp;
            stackThread().hostActive = task->savedHost;
            stackThread().onLanguage = task->savedOnLanguage;
        } else {
            task->hostSp = fabricateEntry(task->stack->hi, &Scheduler::languageTrampoline);
        }
        stackThread().yieldKind = 0;
        stackThread().failed = nullptr;
        rememberOsStackBounds(stackThread());
#if defined(_WIN32)
        stackThread().systemStackBase = stackThread().osStackBase;
        stackThread().systemStackLimit = stackThread().osStackLimit;
        stackThread().systemStackDealloc = stackThread().osStackDealloc;
#endif
        useLanguageStackBounds(stackThread());
        stackSwap(&self->g0Sp, task->hostSp);
        useOsStackBounds(stackThread());
        {
            Action& parked = task->parkedAction;
            action.kind = parked.kind;
            action.delay = parked.delay;
            action.dependency = std::move(parked.dependency);
            action.error = std::move(parked.error);
            action.fd = parked.fd;
            action.events = parked.events;
            action.pollDesc = parked.pollDesc;
            action.deadlineNs = parked.deadlineNs;
            if (parked.kind == Action::Park)
                action.registerWake = std::move(parked.registerWake);
            else
                action.registerWake = nullptr;
            parked.kind = Action::Done;
        }
        error = stackThread().failed;
        stackThread().failed = nullptr;
        yielded = stackThread().yieldKind == 1;
        stackThread().hostActive = 0;
#else
        (void)self; (void)resume;
        action = task->resume();
        error = nullptr;
        yielded = false;
#endif
    }
    void execute(Machine* self, Task* task) {
        auto* owner=static_cast<Machine*>(task->boundMachine.load(std::memory_order_acquire));
        if (owner && owner != self) {
            std::lock_guard<std::mutex> lock(mutex_);
            owner->pinned.push_back(task);owner->pinnedCount.fetch_add(1,std::memory_order_release);
            owner->notified=true;owner->note.notify_one();
            // 若 owner 正阻塞在内核 netpoll（不在 note 上等待），必须打断，否则钉住的任务会饿死。
            if (netpollWaiter_ == owner && poller_.events) poller_.events->breakWait();
            return;
        }
        unsigned queued = Task::Queued;
        if (!task->state.compare_exchange_strong(queued, Task::Running, std::memory_order_acq_rel)) return;
        struct Running {
            Scheduler* scheduler;
            explicit Running(Scheduler* s) : scheduler(s) { scheduler->busy_.fetch_add(1, std::memory_order_acq_rel); }
            ~Running() {
                if (scheduler->busy_.fetch_sub(1, std::memory_order_acq_rel) == 1 &&
                    scheduler->stopping_.load(std::memory_order_acquire)) {
                    std::lock_guard<std::mutex> lock(scheduler->mutex_);
                    scheduler->notifyWaiters();
                }
            }
        } running(this);
        if (task->oneshotPoll) {
            PollDesc* pd = task->oneshotPoll;
            task->oneshotPoll = nullptr;
            closePoll(pd);
        }
        bool resumeParked = task->parked;
        // 语言代码已经返回后，g0 上的收尾（等待子任务）仍要跑完，取消不能把它跳过。
        bool skip = task->cancelled.load(std::memory_order_acquire) && !resumeParked && !task->langDone;
        Action action{Action::Done};
        std::exception_ptr error;
        bool yielded = false;
        try {
            if (!skip) {
                bindStack(self, task);
                armSlice(self);
                self->inLanguage.store(false, std::memory_order_release);
                for (;;) {
                    bool resumeLang = resumeParked && task->savedOnLanguage && task->stack;
                    bool freshLang = task->langFn && !task->langDone;
                    if (resumeLang || freshLang) {
                        driveLanguage(self, task, resumeLang, action, error, yielded);
                        if (yielded) break;
                        if (!error) task->boundMachine = nullptr;
                        retireLanguage(self, task);
                        resumeParked = false;
                        if (error || action.kind == Action::Failed) {
                            if (!error) error = std::make_exception_ptr(std::runtime_error("language stack entry failed"));
                            break;
                        }
                        continue;
                    }
                    action = task->resume();
                    if (action.kind == Action::EnterLanguage) continue;
                    if (action.kind == Action::Failed)
                        error = action.error ? action.error : std::make_exception_ptr(std::runtime_error("task operation failed"));
                    break;
                }
            }
        } catch (...) { error = std::current_exception(); }
        if (yielded) {
            task->parked = true;
            if (stackThread().stack) task->stack = stackThread().stack;
            unbindStack();
        } else if (!skip) {
            task->parked = false;
            clearFrames();
            StackBlock* block = stackThread().stack ? stackThread().stack : task->stack;
            unbindStack();
            releaseStack(self, block);
            task->stack = nullptr;
            task->hostSp = 0;
        }
        if (!self->p) {
            std::unique_lock<std::mutex> lock(mutex_);
            while (!self->p) {
                if (auto* p = acquireP()) { self->p = p; break; }
                if (stopping_.load(std::memory_order_acquire)) break;
                changed_.wait(lock);
            }
        }
        // 任务边界：原生调用返回时直接移交当前 P，后续就绪任务不能继续
        // 占用它并让等待 leaveNative 的 M 一直拿不到执行资格。
        handoffNativeReturn(self);
        if (!error && !task->cancelledNow() && action.kind == Action::Await &&
            (!action.dependency || action.dependency->owner != this || action.dependency.get() == task))
            error = std::make_exception_ptr(std::invalid_argument("invalid await dependency"));
        if (!yielded && (error || task->cancelled.load(std::memory_order_acquire) || action.kind == Action::Done))
            finishTask(self, task, error);
        else if (action.kind == Action::Await) suspendAwait(self, task, action.dependency);
        else if (action.kind == Action::Sleep) suspendSleep(task, action.delay);
        else if (action.kind == Action::Poll) suspendPoll(self, task, action);
        else if (action.kind == Action::Park) suspendPark(task, std::move(action.registerWake));
        else if (action.kind == Action::Preempted) {
            // 被抢占的任务直接排到全局队列末尾。这样工作线程在再次取到它之前，
            // 会先看看定时器等其它任务来源，不会马上又跑回同一个任务。
            std::lock_guard<std::mutex> lock(mutex_);
            enqueueGlobal(task);
        } else requeueReady(self, task);
    }
    // 每个 M 线程的备用信号栈。抢占信号(SIGURG)可能在语言栈快用完时到达；
    // 内核若把信号帧压在语言栈上，会写入保护页而导致进程被杀（SIGILL）。
    struct AltSignalStack {
#if defined(_WIN32)
        explicit AltSignalStack(bool) {}
#else
        static constexpr size_t kSize = 64 * 1024;
        void* mem = nullptr;
        explicit AltSignalStack(bool enabled) {
            if (!enabled) return;
            mem = std::malloc(kSize);
            if (!mem) return;
            stack_t ss{};
            ss.ss_sp = mem;
            ss.ss_size = kSize;
            ss.ss_flags = 0;
            if (sigaltstack(&ss, nullptr) != 0) {
                std::free(mem);
                mem = nullptr;
            }
        }
        ~AltSignalStack() {
            if (!mem) return;
            stack_t ss{};
            ss.ss_flags = SS_DISABLE;
            sigaltstack(&ss, nullptr);
            std::free(mem);
        }
#endif
        AltSignalStack(const AltSignalStack&) = delete;
        AltSignalStack& operator=(const AltSignalStack&) = delete;
    };
#if defined(_WIN32)
    __attribute__((noinline)) static void prepareSystemStack() {
        // 先为异常分发过程提交足够的备用栈内存，再公布 g0 系统栈的边界，确保异常处理时也有可用空间。
        volatile unsigned char headroom[64 * 1024];
        for (size_t i = 0; i < sizeof(headroom); i += 4096) headroom[i] = 0;
        asm volatile("" :: "m"(headroom) : "memory");
    }
#endif
    void run(Machine* self) {
#if defined(_WIN32)
        // DeallocationStack 是 TEB 的未文档化偏移（0x1478），切栈与 chkstk 依赖它。
        // 若系统改变了布局，继续运行会写坏 TEB 并让异常分发崩溃在更远处；
        // 启动时用公开 API 交叉验证，不符立即终止并给出明确原因。
        {
            void* base = nullptr;
            void* limit = nullptr;
            void* dealloc = nullptr;
            platform::tibStackBounds(&base, &limit, &dealloc);
            MEMORY_BASIC_INFORMATION info{};
            if (!dealloc || !limit || ::VirtualQuery(limit, &info, sizeof(info)) == 0 ||
                info.AllocationBase != dealloc) {
                std::fprintf(stderr,
                             "运行时启动失败: TEB 布局校验未通过（DeallocationStack@0x%lx 与栈分配基址不一致）。\n"
                             "  原因: 当前系统/模拟层与已知的 Win10/11 x64 TEB 布局不符，切换语言栈会破坏异常分发。\n"
                             "  处理: 在受支持的 Windows 10/11 x64 上运行。\n",
                             static_cast<unsigned long>(platform::kTebDeallocationStack));
                std::abort();
            }
        }
        prepareSystemStack();
#endif
        tls() = self;
#if CM_ASYNC_PREEMPT_WIN
        // MinGW 的 pthread_t 不是 HANDLE：用 DuplicateHandle 拿到可供 SuspendThread 使用的真句柄。
        {
            HANDLE process = ::GetCurrentProcess();
            HANDLE dup = nullptr;
            if (::DuplicateHandle(process, ::GetCurrentThread(), process, &dup,
                                  THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT |
                                      THREAD_QUERY_INFORMATION,
                                  FALSE, 0))
                self->osThreadHandle.store(dup, std::memory_order_release);
            self->osThreadId.store(::GetCurrentThreadId(), std::memory_order_release);
        }
#endif
#if !defined(_WIN32)
        AltSignalStack altSignalStack(signalInstalled_);
#if CM_ASYNC_PREEMPT
        PreemptSignalThreads::Registration signalRegistration;
        const AsyncPreemptWorker asyncWorker{
            asyncSites_, asyncSiteCount_, &self->sliceGeneration, &self->requestedGeneration,
            &self->inLanguage};
        if (asyncSiteCount_) asyncPreemptWorker() = &asyncWorker;
#endif
        sigset_t inheritedMask;
        if (signalInstalled_ && altSignalStack.mem &&
            pthread_sigmask(SIG_SETMASK, nullptr, &inheritedMask) == 0 &&
            sigismember(&inheritedMask, SIGURG) == 0) {
            preemptSignalPending() = &self->signalPending;
#if CM_ASYNC_PREEMPT
            if (signalRegistration.enable())
                self->signalReady.store(true, std::memory_order_release);
#endif
        }
#endif
        // 离开循环时解除本线程的 P 绑定，使之后的存储无法记录到 P 缓冲区。
        struct Unbind { Scheduler* owner; ~Unbind() { if (owner->heap_) owner->heap_->unbindBarrier(); } } unbind{this};
        for (;;) {
            handoffNativeReturn(self);
            if (!self->p) {
                std::unique_lock<std::mutex> lock(mutex_);
                self->p = acquireP();
                if (!self->p) {
                    if (shouldExit()) break;
                    park(lock, self);
                    if (shouldExit()) break;
                    continue;
                }
            }
            beginSearch(self);
            if (self->p) awake_.store(self->p, std::memory_order_release);
            if (heap_ && self->p && !self->p->barrier.empty()) {
                std::vector<void*> buffered;
                {
                    std::lock_guard<std::mutex> local(self->p->mu);
                    buffered.swap(self->p->barrier);
                }
                if (!buffered.empty()) heap_->flushBuffer(buffered);
            }
            Task* task = nullptr;
            if(self->pinnedCount.load(std::memory_order_acquire)) {
                std::lock_guard<std::mutex> lock(mutex_);
                task=self->pinned.front();self->pinned.pop_front();self->pinnedCount.fetch_sub(1,std::memory_order_release);
            }
            if (!task && self->p) {
                size_t tick = ++self->p->ticks;
                if (tick % 61 == 0) {
                    std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
                    if (lock) {
                        pumpTimers();
                        task = pullGlobal(self->p, 1);
                    }
                }
                if (!task && (tick & 31) == 0) task = tryPollNetwork(self);
            }
            if (!task && self->p) task = pollLocal(self->p);
            if (!task && self->p) task = tryPollNetwork(self);
            if (!task && self->p) task = steal(self->p);
            if (!task && self->p) task = spinLocal(self);
            if (!task) {
                std::unique_lock<std::mutex> lock(mutex_);
                bool drained = false;
                for (auto& processor : processors_) {
                    if (!processor.inbox.load(std::memory_order_acquire)) continue;
                    std::lock_guard<std::mutex> local(processor.mu);
                    drainInbox(&processor);
                    drained = true;
                }
                if (drained) notifyWaiters();
                if (self->p) {
                    pumpTimers();
                    pumpAllPollTimersLocked();
                    size_t batch = std::max(size_t(1), global_.size() / std::max(processors_.size(), size_t(1)));
                    task = pullGlobal(self->p, batch);
                    if (!task) task = steal(self->p);
                }
                if (!task) {
                    if (shouldExit()) break;
                    releaseP(self);
                    park(lock, self);
                    continue;
                }
            }
            endSearch(self);
            // 本 M 即将运行用户代码，不再搜索队列。
            // 进入该代码之前，先移交发现工作的职责。
            publishWork();
            // 搜索之后再绑定：本轮搜索期间可能已发生 attach。
            if (heap_) {
                if (self->p) heap_->bindBarrier(&self->p->barrier, &self->p->mu, &self->p->allocCache);
                else heap_->unbindBarrier();
            }
            execute(self, task);
            if (heap_ && heap_->shouldFinishMark()) heap_->finishMark();
        }
        std::lock_guard<std::mutex> lock(mutex_);
        endSearch(self);
        releaseP(self);
        tls() = nullptr;
        self->signalReady.store(false, std::memory_order_release);
        preemptSignalPending() = nullptr;
#if CM_ASYNC_PREEMPT
        asyncPreemptWorker() = nullptr;
#endif
    }
public:
    explicit Scheduler(size_t parallelism = std::thread::hardware_concurrency(),
                       const AsyncPreemptSite* asyncSites = nullptr,
                       bool cooperativePreemption = true)
        : asyncSites_(asyncSites), cooperativePreemption_(cooperativePreemption) {
        if (asyncSites_) {
            while (asyncSites_[asyncSiteCount_].begin) ++asyncSiteCount_;
        }
        size_t n = std::max(size_t(1), parallelism);
        processors_.resize(n);
        maxM_ = std::max(n * 2, n + 4);
        nativeWaiters_.reserve(maxM_);
        if (const char* intervalUs = std::getenv("CM_PREEMPT_INTERVAL_US")) {
            long long us = std::strtoll(intervalUs, nullptr, 10);
            if (us < 200) us = 200;
            if (us > 100000) us = 100000;
            monitorInterval_ = std::chrono::microseconds(us);
        }
        try {
#if defined(_WIN32)
            // 默认计时器精度是 15.6ms，Sleep/poll 的亚毫秒等待和 slice 判定都会被拖慢。
            if (::timeBeginPeriod(1) == TIMERR_NOERROR)
                timerPeriodRaised_.store(true, std::memory_order_release);
#endif
            poller_.events.reset(new EventPoller());
#if CM_ASYNC_PREEMPT
            if (asyncSiteCount_) signalInstalled_ = installPreemptSignal();
#endif
            for (size_t i = 0; i < n; ++i) {
                machines_.emplace_back();
                auto& m = machines_.back();
                m.owner = this;
                m.p = &processors_[i];
                m.thread.start([this, &m] { run(&m); });
            }
            monitor_ = std::thread([this] { monitorLoop(); });
        } catch (...) { stop(); throw; }
    }
    ~Scheduler() {
        stop();
        if (heap_) {
            for (auto& p : processors_) {
                heap_->removeAllocCache(&p.allocCache);
                heap_->removeBarrierBuffer(&p.barrier);
            }
            heap_->removeStackScanner(&stackScanner_);
        }
        for (auto& machine : machines_) {
            if (machine.cached) stacks_.release(machine.cached);
            machine.cached = nullptr;
        }
        for (auto& machine : machines_) machine.hostCache = nullptr;
        for (HostBlock* block : hostAll_) destroyHost(block);
        hostAll_.clear();
        hostFree_ = nullptr;
        for (PollDesc* chunk : pollChunks_) delete[] chunk;
        pollChunks_.clear();
        pollFree_ = nullptr;
        pollQuarantine_ = nullptr;
        pollRetire_.store(nullptr, std::memory_order_relaxed);
    }
    void attach(Heap& heap) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (heap_ != &heap) {
            if (heap_) {
                for (auto& p : processors_) {
                    heap_->removeAllocCache(&p.allocCache);
                    heap_->removeBarrierBuffer(&p.barrier);
                }
                heap_->removeStackScanner(&stackScanner_);
            }
            heap_ = &heap;
            stackScanner_.fn = &Scheduler::scanStackFrames;
            stackScanner_.ctx = this;
            stackScanner_.next = nullptr;
            heap.addStackScanner(&stackScanner_);
        }
        for (auto& p : processors_) {
            heap.addBarrierBuffer(&p.barrier, &p.mu);
            heap.addAllocCache(&p.allocCache);
        }
    }
    // 在阻塞的原生调用周围释放 P；其他 M 可以一直运行到 leaveNative。
    void enterNative() {
        Machine* self = here();
        if (!self || !self->p) return;
        std::lock_guard<std::mutex> lock(mutex_);
        if (!self->p) return;
        nativeHandoffs_.fetch_add(1, std::memory_order_relaxed);
        bool work = queuedWork();
        releaseP(self);
        if (work) wakeSomeone();
        else ensureSpareExists();
    }
    ResumeStatus leaveNative() {
        Machine* self = here();
        if (!self) return ResumeStatus::InvalidContext;
        std::unique_lock<std::mutex> lock(mutex_);
        if (!self->p) self->p = acquireP();
        if (!self->p && !stopping_.load(std::memory_order_acquire)) {
            nativeWaiters_.push_back(self);
            nativeReturnPending_.store(true, std::memory_order_release);
            changed_.wait(lock, [&] {
                return self->p || stopping_.load(std::memory_order_acquire);
            });
            if (!self->p) {
                auto waiter = std::find(nativeWaiters_.begin(), nativeWaiters_.end(), self);
                if (waiter != nativeWaiters_.end()) nativeWaiters_.erase(waiter);
                nativeReturnPending_.store(!nativeWaiters_.empty(), std::memory_order_release);
            }
        }
        if (!self->p) return ResumeStatus::Stopped;
        lock.unlock();
        if (heap_) heap_->bindBarrier(&self->p->barrier, &self->p->mu, &self->p->allocCache);
        return ResumeStatus::Completed;
    }
    // 宿主续体的受控阻塞入口。语言代码必须
    // 先跨越其系统栈边界；任意原生调用都是不透明的。
    template<class F>
    std::exception_ptr blockingCall(F&& fn) {
        std::exception_ptr error;
        bool operationFailed = false;
        recordResumeStatus(ResumeStatus::Completed);
        auto invoke = [&] {
            auto* worker = here();
            if (!worker || !worker->p) {
                try { fn(); } catch (...) { error = std::current_exception(); operationFailed = true; }
                return;
            }
#if defined(_WIN32)
            Task* boundTask = static_cast<Task*>(stackThread().task);
            void* savedBound = boundTask ? boundTask->boundMachine.exchange(nullptr, std::memory_order_acq_rel) : nullptr;
#endif
            enterNative();
            try { fn(); } catch (...) { error = std::current_exception(); operationFailed = true; }
            auto nativeStatus = leaveNative();
            if (nativeStatus != ResumeStatus::Completed) {
                recordResumeStatus(nativeStatus);
                if (!error) error = std::make_exception_ptr(std::runtime_error("scheduler stopped"));
            }
#if defined(_WIN32)
            if (boundTask && savedBound) boundTask->boundMachine.store(savedBound, std::memory_order_release);
#endif
        };
        StackThread& thread = stackThread();
        if (thread.onLanguage || thread.frames) {
            auto* scheduler = static_cast<Scheduler*>(thread.scheduler);
            auto run = [&] {
                ExecutionGate* gate = scheduler ? &scheduler->executionGate() : nullptr;
                size_t dropped = gate ? gate->dropShared() : 0;
                invoke();
                if (gate) gate->restoreShared(dropped);
            };
            if (thread.onLanguage) {
                auto bridgeError = systemCall(run);
                if (bridgeError) { error = bridgeError; operationFailed = true; }
            } else run();
            safepoint();
        } else invoke();
        if (operationFailed) recordResumeStatus(ResumeStatus::Failed);
        return error;
    }
    Handle submit(Continuation resume, std::function<void()> cleanup = {},
                  std::function<void(std::exception_ptr, bool)> completed = {}, bool capacityPending = false) {
        auto task = std::allocate_shared<Task>(PoolAlloc<Task>(blocks_));
        task->capacityPending.store(capacityPending);
        task->resume = std::move(resume);
        task->cleanup = std::move(cleanup); task->completed = std::move(completed);
        task->owner = this;
        task->state.store(Task::Queued, std::memory_order_relaxed);
        Machine* worker = here();
        {
            std::lock_guard<std::mutex> live(liveMutex_);
            if (stopping_.load(std::memory_order_acquire)) return {};
            drainRetired();
            task->liveIndex = live_.size();
            live_.push_back(task);
        }
        if (worker && worker->p) {
            bool queued = false, kick = false;
            {
                std::lock_guard<std::mutex> local(worker->p->mu);
                if (worker->p->runq.size() < localCap) {
                    worker->p->runq.push_back(task.get());
                    localSubmits_.fetch_add(1, std::memory_order_relaxed);
                    queued = true;
                    kick = worker->p->runq.size() >= 2;
                }
            }
            if (queued) {
                publishWork();
                return task;
            }
        }
        Processor* home = awake_.load(std::memory_order_acquire);
        if (!home) home = &processors_[submitCursor_.fetch_add(1, std::memory_order_relaxed) % processors_.size()];
        pushInbox(home, task.get());
        globalSubmits_.fetch_add(1, std::memory_order_relaxed);
        publishWork();
        return task;
    }
    bool taskCancelled(const Handle& task) {
        if (!validate(task)) return false;
        return task->cancelled.load(std::memory_order_acquire);
    }
    bool done(const Handle& task) {
        if (!validate(task)) return false;
        return task->state.load(std::memory_order_acquire) == Task::Completed;
    }
    ResumeStatus cancel(const Handle& task) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!validate(task)) return ResumeStatus::InvalidContext;
        if (task->done.load(std::memory_order_acquire)) return ResumeStatus::Completed;
        task->cancelled.store(true, std::memory_order_seq_cst);
        if (task->cancelShield.load(std::memory_order_seq_cst) == 0 &&
            task->state.load(std::memory_order_seq_cst) == Task::Waiting) {
            for (auto it = timers_.begin(); it != timers_.end(); ++it) if (it->second == task.get()) {
                timers_.erase(it); break;
            }
            detachTaskPoll(task.get());
            unsigned waiting = Task::Waiting;
            if (task->state.compare_exchange_strong(waiting, Task::Queued, std::memory_order_acq_rel)) {
                global_.push_back(task.get());
                globalSize_.fetch_add(1, std::memory_order_release);
                globalSubmits_.fetch_add(1, std::memory_order_relaxed);
            }
        }
        notifyWaiters();
        return ResumeStatus::Completed;
    }
    Result join(const Handle& task) {
        if (stackThread().onLanguage || !validate(task)) return {ResumeStatus::InvalidContext, {}};
        auto result = [&]() -> Result { return {task->completionStatus, task->error}; };
        for (int i = 0; i < 4000; ++i) {
            if (task->done.load(std::memory_order_acquire)) return result();
            if (i > 64) sync::relax();
        }
        std::unique_lock<std::mutex> lock(mutex_);
        joiners_.fetch_add(1, std::memory_order_seq_cst);
        try {
            while (!task->done.load(std::memory_order_seq_cst)) changed_.wait(lock);
        } catch (...) {
            joiners_.fetch_sub(1, std::memory_order_seq_cst);
            return {ResumeStatus::Failed, std::current_exception()};
        }
        joiners_.fetch_sub(1, std::memory_order_seq_cst);
        return result();
    }
    Stats stats() const {
        std::lock_guard<std::mutex> lock(mutex_);
        Stats s;
        s.localSubmits = localSubmits_.load(std::memory_order_relaxed);
        s.globalSubmits = globalSubmits_.load(std::memory_order_relaxed);
        s.steals = steals_.load(std::memory_order_relaxed);
        s.globalPulls = globalPulls_.load(std::memory_order_relaxed);
        s.nativeHandoffs = nativeHandoffs_.load(std::memory_order_relaxed);
        s.yields = yields_.load(std::memory_order_relaxed);
        s.machines = machines_.size();
        return s;
    }
    void stop() {
        std::lock_guard<std::mutex> stopLock(stopMutex_);
        std::vector<Handle> alive;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_.store(true, std::memory_order_seq_cst);
            while (!timers_.empty()) {
                Task* task = timers_.begin()->second;
                timers_.erase(timers_.begin());
                task->cancelled.store(true, std::memory_order_release);
                unsigned waiting = Task::Waiting;
                if (task->state.compare_exchange_strong(waiting, Task::Queued, std::memory_order_acq_rel)) {
                    global_.push_back(task);
                    globalSize_.fetch_add(1, std::memory_order_release);
                }
            }
            notifyWaiters();
        }
        { std::lock_guard<std::mutex> live(liveMutex_); alive = live_; }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto& task : alive) {
                task->cancelled.store(true, std::memory_order_seq_cst);
                if (task->state.load(std::memory_order_seq_cst) != Task::Waiting) continue;
                for (auto it = timers_.begin(); it != timers_.end(); ++it) if (it->second == task.get()) {
                    timers_.erase(it); break;
                }
                detachTaskPoll(task.get());
                unsigned waiting = Task::Waiting;
                if (task->state.compare_exchange_strong(waiting, Task::Queued, std::memory_order_acq_rel)) {
                    global_.push_back(task.get());
                    globalSize_.fetch_add(1, std::memory_order_release);
                }
            }
            sealed_.store(true, std::memory_order_release);
            notifyWaiters();
        }
        // Queued 任务已经由队列或正在取任务的工作线程持有，不能再次入队。
        // 保留快照的强引用直到所有执行者离开 execute，避免队列中的裸指针提前失效。
        // Running 的析构在 busy_ 归零时持有 mutex_ 通知，因此谓词检查与等待
        // 不会丢失最后一次完成通知，也不会靠忙循环争抢工作线程需要的锁。
        {
            std::unique_lock<std::mutex> lock(mutex_);
            changed_.wait(lock, [&] {
                if (busy_.load(std::memory_order_acquire) != 0) return false;
                for (const auto& task : alive) {
                    if (task->state.load(std::memory_order_acquire) != Task::Completed) return false;
                }
                return true;
            });
            release_.store(true, std::memory_order_release);
            notifyWaiters();
        }
        monitorStop_.store(true, std::memory_order_release);
        if (monitor_.joinable()) monitor_.join();
        for (auto& worker : machines_) if (worker.thread.joinable()) worker.thread.join();
#if CM_ASYNC_PREEMPT_WIN
        // 监视线程已停止且工作线程已回收，此后不会再有 SuspendThread 使用这些句柄。
        for (auto& worker : machines_) {
            HANDLE handle = static_cast<HANDLE>(worker.osThreadHandle.exchange(nullptr, std::memory_order_acq_rel));
            if (handle) ::CloseHandle(handle);
        }
#endif
#if defined(_WIN32)
        if (timerPeriodRaised_.exchange(false, std::memory_order_acq_rel)) ::timeEndPeriod(1);
#endif
    }
};

inline bool Scheduler::safepoint() { return safepointQuiet(); }
inline Scheduler::ResumeStatus Scheduler::suspend(Action action) {
    StackThread& thread = stackThread();
    ResumeStatus status;
    if ((thread.onLanguage || thread.hostActive) && thread.scheduler) {
        status = parkHere(std::move(action));
        if (auto* task = static_cast<Task*>(stackThread().task)) task->lastResume = status;
    } else status = StackfulBody::suspend(std::move(action));
    return status;
}
inline bool Scheduler::suspendQuiet(Action action) {
    return suspend(std::move(action)) == ResumeStatus::Completed;
}
__attribute__((noinline)) inline bool Scheduler::waitPollQuietFallback(PollDesc* pd, short events, int64_t deadlineNs) {
    Action action{Action::Poll};
    action.pollDesc = pd; action.events = events; action.deadlineNs = deadlineNs;
    return suspendQuiet(std::move(action));
}
inline bool Scheduler::waitPollQuiet(PollDesc* pd, short events, int64_t deadlineNs) {
    if (currentTaskCancelledNow()) { recordResumeStatus(ResumeStatus::Cancelled); return false; }
    if (!pd || pd->closing.load(std::memory_order_acquire) || pd->consumeReady(events)) return true;
    return waitPollQuietFallback(pd, events, deadlineNs);
}
template <class RegisterFn>
inline bool Scheduler::parkQuiet(RegisterFn&& reg) {
    Action action{Action::Park}; action.registerWake = std::forward<RegisterFn>(reg);
    return suspendQuiet(std::move(action));
}
__attribute__((noinline)) inline StackFrame* Scheduler::publishFrameSlow(Scheduler* scheduler, uintptr_t base, uint32_t nbits, const uint8_t* bits, const uint8_t* values) {
    StackFrame* frame = nullptr;
    systemCall([&] { frame = scheduler->pushFrame(StackMap{base, nbits, bits, values}); });
    return frame;
}
inline StackFrame* Scheduler::publishFrameFast(uintptr_t base, uint32_t nbits, const uint8_t* bits, const uint8_t* values) {
    if (!nbits || !bits) return nullptr;
    StackThread& thread = stackThread();
    auto* scheduler = static_cast<Scheduler*>(thread.scheduler);
    if (!scheduler) return nullptr;
    auto* task = static_cast<Task*>(thread.task);
    if (thread.onLanguage && task && nbits <= (values ? kInlineFrameBits / 2 : kInlineFrameBits) &&
        task->inlineFrameTop < Task::kInlineFrameCap &&
        (!scheduler->heap_ || !scheduler->heap_->stackScanRequested())) {
        StackFrame* frame = &task->inlineFrames[task->inlineFrameTop++];
        frame->base = base;
        frame->nbits = nbits;
        frame->fromInline = 1;
        frame->bits = frame->inlineBits;
        size_t nbytes = (static_cast<size_t>(nbits) + 7) / 8;
        std::memcpy(frame->inlineBits, bits, nbytes);
        frame->fromInline |= values ? 2 : 0;
        if (values) std::memcpy(frame->valueBits(),values,nbytes);
        frame->parent = thread.frames;
        thread.frames = frame;
        task->stackFrames.store(frame, std::memory_order_release);
        return frame;
    }
    return publishFrameSlow(scheduler, base, nbits, bits, values);
}
__attribute__((noinline)) inline void Scheduler::unpublishFrameSlow(Scheduler* scheduler, StackFrame* frame) {
    systemCall([&] { scheduler->popFrame(frame); });
}
inline void Scheduler::unpublishFrameFast(StackFrame* frame) {
    if (!frame) return;
    StackThread& thread = stackThread();
    auto* scheduler = static_cast<Scheduler*>(thread.scheduler);
    if (!scheduler) return;
    auto* task = static_cast<Task*>(thread.task);
    if (thread.onLanguage && task && (frame->fromInline & 1) &&
        thread.frames == frame &&
        (!scheduler->heap_ || !scheduler->heap_->stackScanRequested())) {
        thread.frames = frame->parent;
        task->stackFrames.store(thread.frames, std::memory_order_release);
        if (!thread.frames) task->inlineFrameTop = 0;
        else if (task->inlineFrameTop > 0 && frame == &task->inlineFrames[task->inlineFrameTop - 1])
            --task->inlineFrameTop;
        return;
    }
    unpublishFrameSlow(scheduler, frame);
}
__attribute__((noinline)) inline void Scheduler::finishMarkOnSystem(Heap* heap) {
    systemCall([heap] { heap->finishMark(); });
}
inline bool Scheduler::safepointQuiet() {
    StackThread& thread = stackThread();
    if (thread.onLanguage && thread.scheduler) {
        auto* task = static_cast<Task*>(thread.task);
        if (task && task->cancelledNow()) { recordResumeStatus(ResumeStatus::Cancelled); return false; }
        auto* scheduler = static_cast<Scheduler*>(thread.scheduler);
        if (scheduler->executionGate().exclusivePending())
            scheduler->executionGate().checkpoint();
        else if (scheduler->heap_ && scheduler->heap_->shouldFinishMark())
            finishMarkOnSystem(scheduler->heap_);
        if (task && task->cancelledNow()) { recordResumeStatus(ResumeStatus::Cancelled); return false; }
        auto* machine = static_cast<Machine*>(thread.machine);
        if (!machine) return true;
        // monitorLoop 发布到期时间片的代号，安全点无需读取时钟。
        if (!scheduler->cooperativePreemption_ || !machine->preemptRequested()) return true;
        return suspendQuiet(Action{Action::Preempted});
    }
    return !StackfulBody::active() || StackfulBody::checkpoint() == ResumeStatus::Completed;
}
inline bool Scheduler::stackCheckLanguage(size_t frameBytes, StackMap map) {
    StackThread& thread = stackThread();
    if (!thread.stack || !thread.onLanguage)
        return false;
    if (thread.scheduler) {
        auto* scheduler = static_cast<Scheduler*>(thread.scheduler);
        if (scheduler->executionGate().exclusivePending())
            scheduler->executionGate().checkpoint();
        auto* task = static_cast<Task*>(thread.task);
        auto* machine = static_cast<Machine*>(thread.machine);
        if (machine && (!task || !task->cancelledNow())) {
            if (scheduler->cooperativePreemption_ && machine->preemptRequested())
                suspendQuiet(Action{Action::Preempted});
        }
    }
    // 上面的挂起可能已在另一个 OS 线程上恢复。只按需扩栈，不在运行中缩栈（见 stackCheck）。
    StackThread& now = stackThread();
    uintptr_t sp = currentSp();
    if (sp < now.stack->guard || frameBytes > sp - now.stack->guard)
        return growStack(frameBytes, map);
    return true;
}
inline void preemptPoint() { Scheduler::safepoint(); }
}

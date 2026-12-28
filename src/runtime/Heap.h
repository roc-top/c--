#pragma once
// 不移动的精确堆：分尺寸 span、页表、写屏障、标记着色与增量清扫。
#include "Stack.h"
#include "WorkerPool.h"
#include <atomic>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <string>
#include <vector>

namespace runtime {
// 线程局部 GC CPU 归属深度：最外层 GcCpuScope 记录本线程的 GC CPU，
// 内层嵌套作用域不重复计数。
inline bool& gcCpuActiveTls() {
    thread_local bool active = false;
    return active;
}
// 不移动的精确堆。标记与清扫分阶段推进；标记期间出生的新对象
// 视为存活。混合写屏障同时对被覆盖的旧槽和新存入的值进行着色。
// 内部指针会保留其所在的整个块。
// P 本地屏障缓冲区在回收结束前的安全点刷新。
// 小对象从按尺寸分类的 span 中回收；页表用于找到
// 包含内部指针的块。
#include <chrono>
#include <memory>
class Heap {
public:
    class Root;
    using Visitor = std::function<void(void*)>;
    using Scanner = std::function<void(void*, const Visitor&)>;
    // 终结器回调在目标不可达、即将清扫时排队；目标会额外存活一轮，直到回调
    // 执行完毕。回调在堆锁外执行，只应做轻量收尾；语言级包装负责调度任务。
    using FinalizerFn = void (*)(void* target, void* ctx);
    using RawVisitor = void (*)(void* ctx, void* ptr);
    // 生成代码与运行时自带对象使用的扫描器。上下文、数组元素数和元素大小
    // 都由对象头保存，不再为每个对象构造一个 std::function；遍历回调也使用
    // RawVisitor 加上下文指针，避免每个引用再走一层 std::function。
    using ScanFn = void (*)(void*, void*, uint32_t, uint32_t, uint32_t, void*, RawVisitor);
    enum class Phase { Idle, Mark, Sweep };
    enum class GcCpuRole { Worker, Assist, Parallel, Monitor, Other };
    // 只统计 GC 相关线程的实际 CPU 时间（CLOCK_THREAD_CPUTIME_ID / GetThreadTimes）。
    // 并发标记 WorkerPool 线程各自创建 Parallel 作用域；GC worker/assist/monitor
    // 只在自己的外层作用域计数，内层嵌套作用域自动忽略。
    class GcCpuScope {
        Heap* heap_;
        GcCpuRole role_;
        int64_t start_ = 0;
        bool active_ = false;
    public:
        GcCpuScope(Heap& heap, GcCpuRole role) : heap_(&heap), role_(role) {
            if (!gcCpuActiveTls()) {
                gcCpuActiveTls() = true;
                active_ = true;
                start_ = threadCpuNs();
            }
        }
        GcCpuScope(const GcCpuScope&) = delete;
        GcCpuScope& operator=(const GcCpuScope&) = delete;
        ~GcCpuScope() {
            if (!active_) return;
            gcCpuActiveTls() = false;
            int64_t elapsed = threadCpuNs() - start_;
            if (elapsed > 0) heap_->noteGcCpu(role_, static_cast<uint64_t>(elapsed));
        }
    };
    struct Stats {
        size_t liveBytes = 0, targetBytes = 0, allocatedBytes = 0, scannedBytes = 0;
        size_t barrierWrites = 0, bufferedBarriers = 0, assistSteps = 0, sweepBacklog = 0;
        unsigned growthPercent = 100;
        bool overBudget = false;
        Phase phase = Phase::Idle;
    };
    // 诊断快照：把 GC 活对象与堆/分配缓存保留的容量分开报告。
    struct MemStats {
        size_t liveObjects = 0, liveBytes = 0;
        size_t targetBytes = 0, allocatedBytes = 0;
        size_t markedObjects = 0, markedBytes = 0, sweepBacklog = 0;
        size_t spanCount = 0, spanBytes = 0, slotBytes = 0, freeSlotBytes = 0;
        size_t emptySpanBytes = 0;
        size_t cacheFreeSlots = 0, cacheFreeBytes = 0;
        size_t pageMapBytes = 0, roots = 0;
        size_t barrierWrites = 0, assistSteps = 0;
        unsigned growthPercent = 100;
        uint64_t epoch = 0;
        Phase phase = Phase::Idle;
        uint64_t gcCycles = 0;
        uint64_t markStartStws = 0;
        uint64_t markStartStwFallbacks = 0;
        uint64_t markFinishStws = 0;
        uint64_t markFinishStwFallbacks = 0;
        uint64_t markNanos = 0;
        uint64_t sweepNanos = 0;
        uint64_t minorCycles = 0;
        uint64_t majorCycles = 0;
        // remembered set / 分代 / 暂停 / CPU 观测字段。
        uint64_t rememberedRecorded = 0;
        uint64_t rememberedDrained = 0;
        uint64_t rememberedOverflowEvents = 0;
        uint64_t rememberedForcedMajors = 0;
        size_t rememberedCurrent = 0;
        uint64_t majorFirstCycles = 0;
        uint64_t majorExplicitCycles = 0;
        uint64_t majorMinorLimitCycles = 0;
        uint64_t majorMemoryLimitCycles = 0;
        uint64_t majorRememberedOverflowCycles = 0;
        uint64_t lastMinorPromotedObjects = 0;
        uint64_t lastMinorCollectedObjects = 0;
        uint64_t youngPromotedTotal = 0;
        uint64_t youngCollectedTotal = 0;
        uint64_t gcCpuNanos = 0;
        uint64_t gcWorkerCpuNanos = 0;
        uint64_t gcAssistCpuNanos = 0;
        uint64_t gcParallelCpuNanos = 0;
        uint64_t gcMonitorCpuNanos = 0;
        uint64_t gcOtherCpuNanos = 0;
        uint64_t processCpuNanos = 0;
        uint64_t markStartStwWaitNanos = 0;
        uint64_t markStartStwPauseNanos = 0;
        uint64_t markStartStwMaxPauseNanos = 0;
        uint64_t markFinishStwWaitNanos = 0;
        uint64_t markFinishStwPauseNanos = 0;
        uint64_t markFinishStwMaxPauseNanos = 0;
    };
    // 诊断用：把会阻塞根扫描/收尾的门闩单独暴露出来。
    struct GcDiag {
        bool lockAcquired = false;
        Phase phase = Phase::Idle;
        bool markOn = false;
        bool markStartCheckpoint = false;
        bool markStartStwEnabled = false;
        bool markBeginComplete = false;
        bool manualMarkHold = false;
        bool terminateWanted = false;
        bool shouldFinishMark = false;
        bool terminating = false;
        bool markingParallel = false;
        bool sweeping = false;
        bool stackScanIncomplete = false;
        int mutatorsActive = 0;
        size_t liveObjects = 0;
        size_t markedObjects = 0;
        size_t markWork = 0;
        size_t sweepBacklog = 0;
        size_t pendingFinalizers = 0;
        uint64_t epoch = 0;
        uint64_t publishedEpoch = 0;
        uint64_t gcCycles = 0;
    };
    static constexpr int kSmallClasses = 10;
    struct alignas(64) AllocCache {
        static constexpr size_t kRefillBatch = 64;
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
    // 对象头不持有 std::function：常见对象直接存扫描函数指针，通用
    // std::function 扫描器则把函数对象放在堆外由这里释放。
    struct alignas(16) Hdr {
        uint8_t color;
        uint8_t live;
        // 0 = young（上一轮之后出生），1 = old（至少存活过一轮）。
        uint16_t age;
        uint32_t size;
        uint32_t used; // 字符串缓冲已发布长度；数组扫描时是元素数
        uint32_t elemSize;
        ScanFn scanFn;
        void* scanCtx;
        unsigned char* payload() { return reinterpret_cast<unsigned char*>(this + 1); }
    };
    static_assert(sizeof(Hdr) == 32, "Heap header should stay compact");
    // 槽位头必须从零开始；未分配的载荷不依赖整块清零，对象分配时按 size
    // 清零。这样新 span 不再做一次 64 KiB 的 bzero。
    static void construct(Hdr* h) { new (h) Hdr{}; }
    static void genericScanAdapter(void* payload, void* ctx, uint32_t, uint32_t, uint32_t,
                                   void* visitCtx, RawVisitor visit) {
        Visitor wrapper = [visit, visitCtx](void* p) { visit(visitCtx, p); };
        (*static_cast<Scanner*>(ctx))(payload, wrapper);
    }
    static void releaseScan(Hdr* h) {
        if (h->scanFn == &genericScanAdapter && h->scanCtx)
            delete static_cast<Scanner*>(h->scanCtx);
        h->scanFn = nullptr;
        h->scanCtx = nullptr;
        h->used = 0;
        h->elemSize = 0;
    }
    struct ScanSpec {
        ScanFn fn;
        void* ctx;
        uint32_t count;
        uint32_t elemSize;
        ScanSpec() : fn(nullptr), ctx(nullptr), count(0), elemSize(0) {}
        ScanSpec(ScanFn f, void* c, uint32_t n = 0, uint32_t e = 0)
            : fn(f), ctx(c), count(n), elemSize(e) {}
    };
    struct Span {
        void* block = nullptr;
        Span* nextAll = nullptr;
        Span* nextClass = nullptr;
        Hdr* freelist = nullptr;
        uintptr_t slotBase = 0, limit = 0;
        size_t stride = 0, capacity = 0, blockBytes = 0, elem = 0;
        size_t lives = 0, sweepAt = 0;
        // 新 span 不预建空闲链：先从零内存按 bump 分配，回收槽才进 freelist。
        size_t bump = 0;
        int cls = -1;
        bool large = false, onList = false;
    };
    struct PageMap {
        struct Ent {
            std::atomic<uintptr_t> page{0};
            std::atomic<Span*> span{nullptr};
            std::atomic<uint8_t> tomb{0};
        };
        struct Table {
            size_t mask = 0;
            size_t count = 0;
            std::unique_ptr<Ent[]> slots;
        };
        std::atomic<Table*> live{nullptr};
        std::vector<std::unique_ptr<Table>> owned;
        size_t used = 0;
        static size_t hash(uintptr_t page) {
            page ^= page >> 33;
            page *= static_cast<uintptr_t>(0xff51afd7ed558ccdULL);
            page ^= page >> 33;
            return static_cast<size_t>(page);
        }
        Table* current() const { return live.load(std::memory_order_acquire); }
        void place(Table* table, uintptr_t page, Span* span) {
            size_t i = hash(page) & table->mask;
            for (;;) {
                Span* cur = table->slots[i].span.load(std::memory_order_relaxed);
                const uint8_t tomb = table->slots[i].tomb.load(std::memory_order_relaxed);
                const uintptr_t found = table->slots[i].page.load(std::memory_order_relaxed);
                if ((!cur && !tomb) || (cur && found == page)) {
                    if (!cur && !tomb) ++used;
                    table->slots[i].page.store(page, std::memory_order_relaxed);
                    table->slots[i].tomb.store(0, std::memory_order_relaxed);
                    table->slots[i].span.store(span, std::memory_order_release);
                    return;
                }
                i = (i + 1) & table->mask;
            }
        }
        void rehash() {
            Table* old = current();
            const size_t n = !old || old->count == 0 ? 1024 : old->count * 2;
            auto next = std::make_unique<Table>();
            next->count = n;
            next->mask = n - 1;
            next->slots.reset(new Ent[n]);
            used = 0;
            if (old) {
                for (size_t i = 0; i < old->count; ++i) {
                    Span* span = old->slots[i].span.load(std::memory_order_relaxed);
                    if (!span) continue;
                    place(next.get(), old->slots[i].page.load(std::memory_order_relaxed), span);
                }
            }
            live.store(next.get(), std::memory_order_release);
            owned.push_back(std::move(next));
        }
        void insert(uintptr_t page, Span* span) {
            Table* table = current();
            if (!table || (used + 1) * 2 > table->count) {
                rehash();
                table = current();
            }
            place(table, page, span);
        }
        Span* find(uintptr_t page) const {
            for (;;) {
                Table* table = current();
                if (!table) return nullptr;
                size_t i = hash(page) & table->mask;
                Span* result = nullptr;
                for (;;) {
                    Span* span = table->slots[i].span.load(std::memory_order_acquire);
                    const uint8_t tomb = table->slots[i].tomb.load(std::memory_order_relaxed);
                    if (!span && !tomb) break;
                    if (span && table->slots[i].page.load(std::memory_order_relaxed) == page) {
                        result = span;
                        break;
                    }
                    i = (i + 1) & table->mask;
                }
                if (current() == table) return result;
            }
        }
        void erase(uintptr_t page) {
            Table* table = current();
            if (!table) return;
            size_t i = hash(page) & table->mask;
            for (;;) {
                Span* span = table->slots[i].span.load(std::memory_order_relaxed);
                const uint8_t tomb = table->slots[i].tomb.load(std::memory_order_relaxed);
                if (!span && !tomb) return;
                if (span && table->slots[i].page.load(std::memory_order_relaxed) == page) {
                    table->slots[i].span.store(nullptr, std::memory_order_release);
                    table->slots[i].tomb.store(1, std::memory_order_relaxed);
                    return;
                }
                i = (i + 1) & table->mask;
            }
        }
        size_t bytes() const {
            size_t total = 0;
            for (const auto& table : owned) total += table->count * sizeof(Ent);
            return total;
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
        // 大小类按 8, 16, 32, ... 4096 递增；用最高位直接定位，避免每次
        // 分配线性试 10 个门限。调用方已经保证 size >= 1。
        if (size <= 8) return 0;
        if (size > 4096) return -1;
#if defined(__GNUC__) || defined(__clang__)
        unsigned bits = 64u - static_cast<unsigned>(
            __builtin_clzll(static_cast<unsigned long long>(size - 1)));
#else
        unsigned bits = 0;
        for (size_t x = size - 1; x; x >>= 1) ++bits;
#endif
        return static_cast<int>(bits) - 3;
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
    std::vector<Root*> roots_;
    std::map<value::Value*, bool> valueRoots_;
    StackScanner* stackScanners_ = nullptr;
    std::vector<Hdr*> work_;
    // 每个 P 一个屏障缓冲：本 P 的工人是唯一写者。热路径先写入线程暂存，
    // 满了或收尾时再一次拿 P.mu 合并；堆锁只在倒进标记队列时拿。
    struct BarrierBuffer { std::vector<void*>* buffer; std::mutex* lock; };
    struct RememberedBuffer { std::vector<void*>* buffer; std::mutex* lock; };
    std::vector<BarrierBuffer> barriers_;
    std::vector<RememberedBuffer> rememberedBuffers_;
    mutable std::vector<AllocCache*> caches_;
    // 仅在 beginLocked 与 enterSweep 之间为真。此时存储会记录到
    // 调用者的 P 缓冲区中（仅当该标志为真时）。
    std::atomic<bool> markOn_{false};
    // 异步目标上的自动标记开始边界：GC worker 在停住任务前暂停标记工作，
    // 等它扫描完所有任务的根后再放行。显式回收不启用这个门闩。
    std::atomic<bool> markStartStwEnabled_{false};
    std::atomic<bool> markStartCheckpoint_{false};
    std::atomic<bool> markBeginComplete_{false};
    // A manual driver (or a barrier test) may need to keep the current mark
    // cycle open after publishing roots and before collecting it.
    std::atomic<bool> manualMarkHold_{false};
    // 可观测计数：完成的完整回收轮次和标记开始/终结 STW 的成功/回退次数。
    std::atomic<uint64_t> gcCycles_{0};
    std::atomic<uint64_t> markStartStws_{0};
    std::atomic<uint64_t> markStartStwFallbacks_{0};
    std::atomic<uint64_t> markFinishStws_{0};
    std::atomic<uint64_t> markFinishStwFallbacks_{0};
    std::atomic<uint64_t> markNanos_{0};
    std::atomic<uint64_t> sweepNanos_{0};
    std::atomic<uint64_t> minorCycles_{0};
    std::atomic<uint64_t> majorCycles_{0};
    std::atomic<uint64_t> rememberedRecorded_{0};
    std::atomic<uint64_t> rememberedDrained_{0};
    std::atomic<uint64_t> rememberedOverflowEvents_{0};
    std::atomic<uint64_t> rememberedForcedMajors_{0};
    std::atomic<uint64_t> gcCpuNanos_{0};
    std::atomic<uint64_t> gcWorkerCpuNanos_{0};
    std::atomic<uint64_t> gcAssistCpuNanos_{0};
    std::atomic<uint64_t> gcParallelCpuNanos_{0};
    std::atomic<uint64_t> gcMonitorCpuNanos_{0};
    std::atomic<uint64_t> gcOtherCpuNanos_{0};
    std::atomic<uint64_t> markStartStwWaitNanos_{0};
    std::atomic<uint64_t> markStartStwPauseNanos_{0};
    std::atomic<uint64_t> markStartStwMaxPauseNanos_{0};
    std::atomic<uint64_t> markFinishStwWaitNanos_{0};
    std::atomic<uint64_t> markFinishStwPauseNanos_{0};
    std::atomic<uint64_t> markFinishStwMaxPauseNanos_{0};
    // 以下计数只在堆锁下更新/读取。
    uint64_t majorFirstCycles_ = 0;
    uint64_t majorExplicitCycles_ = 0;
    uint64_t majorMinorLimitCycles_ = 0;
    uint64_t majorMemoryLimitCycles_ = 0;
    uint64_t majorRememberedOverflowCycles_ = 0;
    uint64_t minorPromotedThis_ = 0;
    uint64_t minorCollectedThis_ = 0;
    uint64_t lastMinorPromoted_ = 0;
    uint64_t lastMinorCollected_ = 0;
    uint64_t youngPromotedTotal_ = 0;
    uint64_t youngCollectedTotal_ = 0;
    enum class MajorReason { None, First, Explicit, MinorLimit, MemoryLimit, RememberedOverflow, Other };
    MajorReason majorReason_ = MajorReason::None;
    // 弱引用表只存裸目标地址和语言值标签，不作为 GC 根；标记结束后
    // 由 GC 清理死目标。pinnedRoots_ 只用于把弱引用取得的强引用安全地
    // 桥接到语言根槽，条目生命周期很短，但仍必须参与扫描。
    struct WeakEntry {
        void* target;
        uint64_t tag;
    };
    std::unordered_map<uint64_t, WeakEntry> weakRefs_;
    std::unordered_map<void*, size_t> pinnedRoots_;
    uint64_t nextWeakHandle_ = 1;
    struct FinalizerEntry {
        FinalizerFn fn;
        void* ctx;
    };
    struct FinalizerJob {
        void* target;
        FinalizerFn fn;
        void* ctx;
    };
    std::unordered_map<void*, FinalizerEntry> finalizers_;
    // 语言终结器用 holder 作为任务参数（holder 的第 0 个字指向目标对象）。
    // holder 本身注册终结器；只有目标被标记时 holder 才应保持可达。
    std::unordered_map<void*, void*> finalizerHolders_; // holder -> target
    std::vector<FinalizerJob> finalizerJobs_;
    std::atomic<bool> finalizerDrain_{false};
    std::atomic<bool> finalizerPending_{false};
    size_t finalizerRunCount_ = 0;
    uint64_t markStartNs_ = 0;
    uint64_t sweepStartNs_ = 0;
    std::atomic<size_t> bufferedBarriers_{0};
    enum : size_t { kBarrierScratch = 512, kBarrierFlush = 256 };
    // 值级 remembered set：跨年轻/年老边界写入的候选目标。真正判断
    // 目标是否为 young 在下一轮 minor 开始时做；这里只做线程安全的收集。
    enum : size_t { kRememberedCap = 1u << 18 };
    std::atomic<bool> rememberEnabled_{false};
    std::atomic<bool> rememberOverflow_{false};
    // 调试配置：CMINUS_GC_VERIFY=1 时在标记完成、进入清扫前做一次独立
    // 可达性遍历，断言所有应着色的可达对象都已着色，用来抓写屏障/remembered
    // 记录或根扫描的遗漏。默认关闭，代价是一次完整追踪。
    bool verifyEnabled_ = false;
    std::unordered_set<Hdr*> verifySeen_;
    std::vector<Hdr*> verifyWork_;
    std::mutex rememberedFallbackMutex_;
    std::vector<void*> rememberedFallback_;
    // 调用线程与其 P 缓冲区的绑定。所有者检查确保
    // 为一个堆建立的绑定不会记录到另一个堆中。
    struct Sink {
        const Heap* owner;
        std::vector<void*>* buffer;
        std::mutex* lock;
        AllocCache* cache;
        std::vector<void*>* remembered;
    };
    // sink/scratch 定义在 HeapTls.cpp，避免头文件 inline 造成多份 TLS。
    static Sink& sink();
    struct Scratch {
        const Heap* owner = nullptr;
        void* ptrs[kBarrierScratch];
        size_t n = 0;
    };
    static Scratch& scratch();
    Span* all_ = nullptr;
    Span* sweepSpan_ = nullptr;
    Span* largeFree_ = nullptr;
    Span* classes_[kClasses] = {};
    Phase phase_ = Phase::Idle;
    uint8_t markColor_ = 0;
    // 当前轮是否为 minor（只回收 young，old 垃圾留到 major）。minor
    // 跳过 old 追踪；old→young 边由值级 remembered set 在轮首补色。
    bool minor_ = false;
    unsigned minorCount_ = 0;
    static constexpr unsigned kMaxMinorCycles = 8;
    // GC：垃圾回收，自动查找并释放不再使用的对象。
    // 堆目标的下限（对应 Go 的 4MB 最小堆）。过小会让每几十个请求就触发一轮完整 GC，固定开销占满。
    enum : size_t { kMinHeapTarget = 4u * 1024u * 1024u };
    size_t accounted_ = 0, liveBytes_ = 0, allocatedSince_ = 0, targetBytes_ = size_t(kMinHeapTarget);
    size_t liveCount_ = 0, markedCount_ = 0;
    // 标记阶段的存活字节数（与 markedCount_ 同步维护），决定下一轮目标。
    size_t markedBytes_ = 0, markedBytesAtEnter_ = 0;
    size_t scanned_ = 0, barrierWrites_ = 0, assistSteps_ = 0, sweepBacklog_ = 0;
    unsigned growth_ = 100;
    // 后台 GC 线程的 CPU 占空比上限（1..100，100 为不限速）；0 表示关闭限速。
    unsigned gcCpuPercent_ = 100;
    size_t budget_ = 0;
    // 可选的软内存上限（CMINUS_GC_MEMLIMIT）；只影响何时提前开标，不是硬上限。
    size_t memoryLimit_ = 0;
    bool overBudget_ = false;
    uint64_t epoch_ = 0;
    std::atomic<uint64_t> publishedEpoch_{0};
    mutable Span* hotSpan_ = nullptr;
    // 堆空闲时 gate_ 为 0。修改者用一次 seq_cst 交换发布一个字节的标志，
    // 然后用普通的原子存储写入指针。
    // 回收会设置门闩，并等待所有标志清零后再扫描。
    std::atomic<int> gate_{0};
    std::atomic<bool> markingParallel_{false};
    std::atomic<bool> terminateWanted_{false};
    std::atomic<bool> terminating_{false};
    std::atomic<bool> sweeping_{false};
    // 每个线程占一条缓存行，并以链表串联，使存储不会超出固定的表。
    struct MutatorChunk {
        static constexpr int N = 32;
        struct alignas(64) Slot { std::atomic<int> n{0}; };
        Slot slots[N];
        std::atomic<MutatorChunk*> next{nullptr};
    };
    std::atomic<MutatorChunk*> mutatorHead_{nullptr};
    std::mutex mutatorMu_;
    std::unique_ptr<WorkerPool> markPool_;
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
#if defined(__GNUC__) || defined(__clang__)
        static thread_local Cache cache __attribute__((tls_model("initial-exec"))) =
            {0, nullptr, -2};
#else
        static thread_local Cache cache{0, nullptr, -2};
#endif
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
        Span* span = cache ? *cache : nullptr;
        if (!span || addr < span->slotBase || addr >= span->limit) {
            span = pages_.find(addr >> 12);
            if (!span || addr < span->slotBase || addr >= span->limit) return nullptr;
            if (cache) *cache = span;
        }
        size_t off = addr - span->slotBase;
        Hdr* h = reinterpret_cast<Hdr*>(span->slotBase + (off / span->stride) * span->stride);
        auto pay = reinterpret_cast<uintptr_t>(h->payload());
        if (!__atomic_load_n(&h->live, __ATOMIC_ACQUIRE)) return nullptr;
        const uint32_t size = h->size;
        if (addr < pay || addr >= pay + size) return nullptr;
        return h;
    }
    Hdr* headerOf(void* p) const { return headerOf(p, nullptr); }
    // p 正好是某次分配的 payload 起点时，返回该次请求的字节数；内部指针、外部指针和空指针返回 0。
    size_t payloadBytesUnlocked(void* p) const {
        Hdr* h = headerOf(p);
        if (!h || h->payload() != p) return 0;
        return h->size;
    }
    uint32_t stringUsedUnlocked(void* p) const {
        Hdr* h = headerOf(p);
        if (!h || h->payload() != p) return 0;
        return __atomic_load_n(&h->used, __ATOMIC_ACQUIRE);
    }
    bool claimStringUsedUnlocked(void* p, uint32_t expect, uint32_t next) {
        Hdr* h = headerOf(p);
        if (!h || h->payload() != p) return false;
        return __atomic_compare_exchange_n(&h->used, &expect, next, false,
                                           __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }
    // 一次定位堆头：payload 起点、容量足够、已发布长度等于前缀时，占用到 next。
    bool claimStringAppendUnlocked(void* p, uint32_t expect, uint32_t next) {
        Hdr* h = headerOf(p);
        if (!h || h->payload() != p) return false;
        if (next < expect || next > h->size) return false;
        return __atomic_compare_exchange_n(&h->used, &expect, next, false,
                                           __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }
    void setStringUsedUnlocked(void* p, uint32_t used) {
        Hdr* h = headerOf(p);
        if (!h || h->payload() != p) return;
        __atomic_store_n(&h->used, used, __ATOMIC_RELEASE);
    }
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
    // 调用方已确认 phase_ == Mark：标记工作栈的 visitor 不再重复做阶段判断。
    void shadeMarked(void* p) {
        Hdr* h = headerOf(p);
        if (!h || h->color == markColor_) return;
        // minor 不追踪 old：old 对象本轮保留，其指向 young 的边由写入时
        // 记录的 remembered 候选目标在轮首补色。
        if (minor_ && h->age != 0) return;
        h->color = markColor_;
        ++markedCount_;
        markedBytes_ += h->size;
        // 没有引用的叶子对象标记后不需要再进扫描栈。
        if (h->scanFn) work_.push_back(h);
    }
    // 校验模式是线程局部的：只有执行校验的 GC 线程上的 shade 会被重定向，
    // 其他 mutator 线程仍必须正常着色，不能因为调试模式而改变标记语义。
    static bool& verifyTls() {
        thread_local bool active = false;
        return active;
    }
    void verifyMarked(void* p) {
        if (!p) return;
        Hdr* h = headerOf(p);
        if (!h || !__atomic_load_n(&h->live, __ATOMIC_ACQUIRE)) return;
        if (!verifySeen_.insert(h).second) return;
        const uint8_t color = __atomic_load_n(&h->color, __ATOMIC_RELAXED);
        const bool mustBeMarked = !minor_ || h->age == 0;
        if (mustBeMarked && color != markColor_) {
            std::fprintf(stderr,
                         "CMINUS_GC_VERIFY: reachable object %p unmarked "
                         "(minor=%d age=%u color=%u mark=%u size=%u)\n",
                         p, minor_ ? 1 : 0, static_cast<unsigned>(h->age),
                         static_cast<unsigned>(color), static_cast<unsigned>(markColor_),
                         static_cast<unsigned>(h->size));
            std::abort();
        }
        if (h->scanFn) verifyWork_.push_back(h);
    }
    static void verifyVisitor(void* ctx, void* p) {
        if (!p) return;
        sync::prefetch(p);
        static_cast<Heap*>(ctx)->verifyMarked(p);
    }
    // 在正常标记完成、终结器复活之后调用。重新从全部根（含任务栈）追踪，
    // 但只写 verifySeen_/verifyWork_，不改变对象的标记色。minor 时 old
    // 可达对象允许未标记（old-skip），但要继续穿过它们检查 young 子对象。
    void verifyMarkLocked() {
        if (!verifyEnabled_ || verifyTls()) return;
        verifyTls() = true;
        struct Reset {
            ~Reset() { verifyTls() = false; }
        } reset;
        verifySeen_.clear();
        verifyWork_.clear();
        for (Root* root : roots_) shade(*root->slot_);
        for (auto& root : valueRoots_) shade(value::SlotAccess::load(root.first).reference());
        for (auto& pinned : pinnedRoots_) shade(pinned.first);
        for (auto& job : finalizerJobs_) shade(job.target);
        scanStacksLocked();
        while (!verifyWork_.empty()) {
            Hdr* h = verifyWork_.back();
            verifyWork_.pop_back();
            if (!h->scanFn) continue;
            h->scanFn(h->payload(), h->scanCtx, h->size, h->used, h->elemSize,
                      this, &Heap::verifyVisitor);
        }
    }
    void shade(void* p) {
        if (!p || phase_ != Phase::Mark) return;
        if (verifyTls()) {
            verifyMarked(p);
            return;
        }
        shadeMarked(p);
    }
    static void markVisitor(void* ctx, void* p) {
        if (!p) return;
        sync::prefetch(p);
        static_cast<Heap*>(ctx)->shadeMarked(p);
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
    // 标记已完成但仍有带终结器的未着色目标：把这些目标及它们的可达图重新
    // 着色，保证本轮清扫不会释放它们；随后由终结器队列在锁外执行回调。
    void resurrectFinalizersLocked() {
        // 目标可达时，对应的 holder 也必须可达；目标死亡后 holder 才能进入
        // 终结器队列。终结器救援可能又标记新的目标，因此反复迭代到不动点。
        for (;;) {
            bool changed = false;
            for (auto it = finalizerHolders_.begin(); it != finalizerHolders_.end();) {
                void* holder = it->first;
                void* target = it->second;
                Hdr* targetHeader = headerOf(target);
                Hdr* holderHeader = headerOf(holder);
                if (!targetHeader || !targetHeader->live ||
                    !holderHeader || !holderHeader->live) {
                    it = finalizerHolders_.erase(it);
                    continue;
                }
                if (__atomic_load_n(&targetHeader->color, __ATOMIC_RELAXED) == markColor_ &&
                    __atomic_load_n(&holderHeader->color, __ATOMIC_RELAXED) != markColor_) {
                    shade(holder);
                    changed = true;
                }
                ++it;
            }
            if (changed) {
                while (!work_.empty()) markSomeLocked(4096);
            }
            for (auto it = finalizers_.begin(); it != finalizers_.end();) {
                void* target = it->first;
                Hdr* h = headerOf(target);
                if (!h || !h->live) {
                    it = finalizers_.erase(it);
                    continue;
                }
                if (__atomic_load_n(&h->color, __ATOMIC_RELAXED) == markColor_) {
                    ++it;
                    continue;
                }
                // minor 不追踪 old：旧目标的终结器延迟到 major，避免把
                // 仍可能被 old 根保留的对象误判为死亡。
                if (minor_ && h->age != 0) {
                    ++it;
                    continue;
                }
                FinalizerEntry entry = it->second;
                it = finalizers_.erase(it);
                finalizerHolders_.erase(target);
                finalizerJobs_.push_back(FinalizerJob{target, entry.fn, entry.ctx});
                finalizerPending_.store(true, std::memory_order_release);
                shade(target);
                changed = true;
                while (!work_.empty()) markSomeLocked(4096);
            }
            if (!changed) break;
        }
    }
    // 在堆锁下排空 remembered 缓冲区。minor 开始时把记录到的候选目标补色
    //（shadeMarked 会过滤掉 old）；major 或标记结束时不使用候选值。
    void drainRememberedLocked(bool useValues) {
        if (useValues) {
            for (auto& rb : rememberedBuffers_) {
                std::lock_guard<std::mutex> guard(*rb.lock);
                rememberedDrained_.fetch_add(rb.buffer->size(), std::memory_order_relaxed);
                for (void* p : *rb.buffer) shade(p);
                rb.buffer->clear();
            }
            std::lock_guard<std::mutex> guard(rememberedFallbackMutex_);
            rememberedDrained_.fetch_add(rememberedFallback_.size(), std::memory_order_relaxed);
            for (void* p : rememberedFallback_) shade(p);
            rememberedFallback_.clear();
        } else {
            for (auto& rb : rememberedBuffers_) {
                std::lock_guard<std::mutex> guard(*rb.lock);
                rb.buffer->clear();
            }
            std::lock_guard<std::mutex> guard(rememberedFallbackMutex_);
            rememberedFallback_.clear();
        }
        rememberOverflow_.store(false, std::memory_order_release);
    }
    void enterSweep() {
        if (phase_ == Phase::Mark) resurrectFinalizersLocked();
        if (phase_ == Phase::Mark) verifyMarkLocked();
        // 标记期间写入的目标已由写屏障着色，并且 young 目标会在本轮清扫
        // 被提升；它们不需要成为下一轮 remembered set 的输入。
        drainRememberedLocked(false);
        markNanos_.fetch_add(gcClockNs() - markStartNs_, std::memory_order_relaxed);
        sweepStartNs_ = gcClockNs();
        // 所有存活对象都已被访问或出生即标记，没有可回收的内容。
        // 调用者独占持有执行门闩，因此标记停止时
        // 不会仍有存储写入 P 缓冲区。进入清扫后存活集合已固定，立即关闭门闩使读写回到快路径。
        clearDeadWeakRefsLocked();
        markOn_.store(false, std::memory_order_seq_cst);
        gate_.store(0, std::memory_order_release);
        terminateWanted_.store(false, std::memory_order_relaxed);
        syncCachesLocked(false);
        // 目标值只依据标记阶段结束时的存活量（对应 Go 的 heapMarked）。
        // 清扫期间新分配的对象不计入，否则它们会放大下一轮的目标，形成正反馈。
        markedBytesAtEnter_ = markedBytes_;
        // 不再用 markedCount_ == liveCount_ 跳过清扫：每轮都需要遍历存活对象，
        // 把 young 提升为 old，并让 minor 跳过 unmarked 的 old。
        if (liveCount_ == 0) { finishSweep(); return; }
        phase_ = Phase::Sweep;
        sweeping_.store(true, std::memory_order_release);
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
        for (size_t i = 0; i < span->capacity; ++i) releaseScan(slot(span, i));
        runtime::platform::unmapAnonymous(span->block, span->blockBytes);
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
        sweepNanos_.fetch_add(gcClockNs() - sweepStartNs_, std::memory_order_relaxed);
        phase_ = Phase::Idle;
        sweeping_.store(false, std::memory_order_release);
        syncCachesLocked(true);
        if (minor_) {
            // old 垃圾在 minor 中保留；accounted_ 才是清扫后的总存活字节。
            liveBytes_ = accounted_;
            ++minorCount_;
            minorCycles_.fetch_add(1, std::memory_order_relaxed);
            lastMinorPromoted_ = minorPromotedThis_;
            lastMinorCollected_ = minorCollectedThis_;
        } else {
            liveBytes_ = markedBytesAtEnter_;
            minorCount_ = 0;
            majorCycles_.fetch_add(1, std::memory_order_relaxed);
            switch (majorReason_) {
                case MajorReason::First: ++majorFirstCycles_; break;
                case MajorReason::Explicit: ++majorExplicitCycles_; break;
                case MajorReason::MinorLimit: ++majorMinorLimitCycles_; break;
                case MajorReason::MemoryLimit: ++majorMemoryLimitCycles_; break;
                case MajorReason::RememberedOverflow: ++majorRememberedOverflowCycles_; break;
                default: break;
            }
        }
        allocatedSince_ = 0;
        sweepBacklog_ = 0;
        sweepSpan_ = nullptr;
        size_t base = std::max(liveBytes_, size_t(kMinHeapTarget));
        targetBytes_ = base + base * growth_ / 100;
        // 软内存上限同时作为下一轮堆目标上限；只有上一轮存活量低于
        // 上限时才收紧目标，避免存活量已超限时把目标压到存活量以下。
        if (memoryLimit_ && liveBytes_ < memoryLimit_ && targetBytes_ > memoryLimit_)
            targetBytes_ = memoryLimit_;
        gcCycles_.fetch_add(1, std::memory_order_relaxed);
        releaseEmptySpans();
        terminateWanted_.store(false, std::memory_order_relaxed);
        gate_.store(0, std::memory_order_release);
    }
    void freeSlot(Hdr* h, Span* span) {
        accounted_ -= h->size;
        --liveCount_;
        --span->lives;
        releaseScan(h);
        // 先发布 live=0，再清 size：并发 headerOf 在 acquire 看到未存活后不再读容量。
        __atomic_store_n(&h->live, uint8_t(0), __ATOMIC_RELEASE);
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
    void* finishAlloc(Hdr* h, Span* span, size_t size, const ScanSpec& spec) {
        h->age = 0;
        h->size = static_cast<uint32_t>(size);
        h->scanFn = spec.fn;
        h->scanCtx = spec.ctx;
        h->used = spec.count;
        h->elemSize = spec.elemSize;
        h->color = phase_ != Phase::Idle ? markColor_ : 0;
        if (phase_ != Phase::Idle) { ++markedCount_; if (phase_ == Phase::Mark) markedBytes_ += size; }
        std::memset(h->payload(), 0, size);
        // 容量与扫描字段写完后再发布 live，与缓存分配路径一致。
        __atomic_store_n(&h->live, uint8_t(1), __ATOMIC_RELEASE);
        // 标记期出生即当前色（本轮存活）。字段初始为零；之后的引用写入走写屏障
        // 着色。不要把新生儿推进 work_——高压分配下会让标记永远排空不完。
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
        // 匿名映射按页清零；不再为新 span 逐个写 32 字节头/空闲链。
        // takeSmall 先消费回收槽（freelist），否则从 bump 指向的未用槽分配。
        void* mem = runtime::platform::mapAnonymous(kSpanBytes);
        if (!mem) throw std::bad_alloc();
        Span* span = new Span;
        span->block = mem;
        span->blockBytes = kSpanBytes;
        span->slotBase = reinterpret_cast<uintptr_t>(mem);
        span->stride = stride;
        span->capacity = kSpanBytes / stride;
        span->limit = span->slotBase + span->capacity * span->stride;
        span->elem = payload;
        span->cls = cls;
        span->freelist = nullptr;
        span->bump = 0;
        mapPages(mem, kSpanBytes, span);
        span->nextAll = all_;
        all_ = span;
        pushClass(span);
        return span;
    }
    Hdr* takeSmall(int cls, Span*& span) {
        span = classes_[cls];
        if (!span) span = makeSmall(cls);
        Hdr* h = nullptr;
        if (span->freelist) {
            h = span->freelist;
            span->freelist = *reinterpret_cast<Hdr**>(h->payload());
        } else {
            h = slot(span, span->bump++);
        }
        if (!span->freelist && span->bump >= span->capacity) {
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
        void* mem = runtime::platform::mapAnonymous(bytes);
        if (!mem) throw std::bad_alloc();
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
    bool tryAllocCached(AllocCache* c, int cls, size_t size, const ScanSpec& spec, void*& out) {
        if (!c || budget_ != 0) return false;
        std::lock_guard<sync::SpinLock> guard(c->lock);
        if (c->owner != this || !c->bins[cls].head || c->allocatedAdded + size >= AllocCache::kFlushBytes)
            return false;
        Hdr* h = static_cast<Hdr*>(c->bins[cls].head);
        c->bins[cls].head = *reinterpret_cast<void**>(h->payload());
        --c->bins[cls].count;
        h->size = static_cast<uint32_t>(size);
        h->scanFn = spec.fn;
        h->scanCtx = spec.ctx;
        h->used = spec.count;
        h->elemSize = spec.elemSize;
        std::memset(h->payload(), 0, size);
        h->age = 0;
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
    // 把「可能开标 + 标记/清扫辅助」从缓存补充和直接分配里拆出来，便于统一预算。
    void assistLocked(size_t budget) {
        GcCpuScope gcCpu(*this, GcCpuRole::Assist);
        maybeStartLocked();
        if (phase_ == Phase::Mark &&
            !markStartCheckpoint_.load(std::memory_order_acquire)) {
            // 软上限压力下加快并行/辅助标记的债务偿还，减少 mutator 在
            // 上限附近继续推高堆的时间；没有上限时保持原来的固定预算。
            const size_t paced = (memoryLimit_ && accounted_ >= memoryLimit_)
                ? budget * 2 : budget;
            markSomeLocked(paced);
            ++assistSteps_;
        }
        if (phase_ == Phase::Sweep) sweepSomeLocked(budget);
    }
    void refillCacheBinLocked(AllocCache& c, int cls) {
        {
            std::lock_guard<sync::SpinLock> guard(c.lock);
            mergeCacheCountsLocked(c);
        }
        assistLocked(64);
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
    void* allocateUnlocked(size_t size, const ScanSpec& spec) {
        assistLocked(32);
        size = std::max(size, size_t(1));
        if (size > static_cast<size_t>(UINT32_MAX)) throw std::bad_alloc();
        Span* span = nullptr;
        Hdr* h = nullptr;
        int cls = classOf(size);
        if (cls >= 0) h = takeSmall(cls, span);
        else h = takeLarge(size, span);
        return finishAlloc(h, span, size, spec);
    }
    void writeUnlocked(std::vector<void*>* local, void*& slot, void* value) {
        rememberValue(value);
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
    void beginLocked(bool stacks, bool minor = false,
                     MajorReason reason = MajorReason::None) {
        if (phase_ != Phase::Idle) return;
        GcCpuScope gcCpu(*this, GcCpuRole::Other);
        minor_ = minor;
        majorReason_ = minor ? MajorReason::None : reason;
        minorPromotedThis_ = 0;
        minorCollectedThis_ = 0;
        rememberEnabled_.store(true, std::memory_order_release);
        markBeginComplete_.store(false, std::memory_order_release);
        terminateWanted_.store(false, std::memory_order_release);
        markStartNs_ = gcClockNs();
        flushLocked();
        ++epoch_;
        publishedEpoch_.store(epoch_, std::memory_order_release);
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
        // 协作路径靠 markOn_/call 交帧；GC 收尾不申请全局停顿。
        // 抬 pollEpoch，让改过根槽的循环在下一次 poll 进入慢路径并交帧。
        gate_.store(1, std::memory_order_seq_cst);
        publishPollRequest(this);
        // 发起 GC 的线程可能刚完成 burst 引用写，并从分配慢路径进入。
        // 它的写已结束，必须先放下自己的旗帜，不能等待自己退出。
        disarmMutator();
        mutex_.unlock();
        while (mutatorsActive() != 0) sync::relax();
        mutex_.lock();
        // remembered 溢出时升级为 major；溢出只会在下一轮开始时被观察到，
        // 当前轮若已进入标记则 gate 已关闭候选写入的屏障缺口，后续由写屏障
        // 保证安全。这里先决定 minor/major，再补色，避免 old-skip 误用。
        if (minor_ && rememberOverflow_.exchange(false, std::memory_order_acq_rel)) {
            minor_ = false;
            majorReason_ = MajorReason::RememberedOverflow;
            rememberedForcedMajors_.fetch_add(1, std::memory_order_relaxed);
        }
        drainRememberedLocked(minor_);
        flushLocked();
        for (Root* root : roots_) shade(*root->slot_);
        for (auto& root : valueRoots_) shade(value::SlotAccess::load(root.first).reference());
        for (auto& pinned : pinnedRoots_) shade(pinned.first);
        for (auto& job : finalizerJobs_) shade(job.target);
        if (!stacks) {
            markBeginComplete_.store(true, std::memory_order_release);
            return;
        }
        scanStacksLocked();
        // 正在跑的任务这次没扫到。工作栈空只说明登记根上没有指针，栈上的对象还没交。
        if (work_.empty() && !stackScanIncomplete()) enterSweep();
        markBeginComplete_.store(true, std::memory_order_release);
    }
    static void consumeStack(void* ctx, void* ptr) { static_cast<Heap*>(ctx)->shade(ptr); }
    void scanStacksLocked() {
        for (StackScanner* scanner = stackScanners_; scanner; scanner = scanner->next)
            if (scanner->fn) scanner->fn(scanner->ctx, &Heap::consumeStack, this);
    }
    bool stackScanIncomplete() const {
        for (StackScanner* scanner = stackScanners_; scanner; scanner = scanner->next)
            if (scanner->incomplete && scanner->incomplete(scanner->ctx)) return true;
        return false;
    }
    void markSomeLocked(size_t budget) {
        if (phase_ != Phase::Mark) return;
        while (budget && !work_.empty()) {
            Hdr* h = work_.back(); work_.pop_back();
            scanned_ += h->size;
            if (h->scanFn) {
                void* payload = h->payload();
                sync::prefetch(payload);
                h->scanFn(payload, h->scanCtx, h->size, h->used, h->elemSize,
                          this, &Heap::markVisitor);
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
        if (!markPool_) markPool_ = std::make_unique<WorkerPool>(n);
        n = markPool_->size();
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
                if (heap->minor_ && h->age != 0) return;
                uint8_t cur = __atomic_load_n(&h->color, __ATOMIC_RELAXED);
                if (cur == color) return;
                if (!__atomic_compare_exchange_n(&h->color, &cur, color, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;
                if (h->scanFn) local->push_back(h);
                extra->fetch_add(1, std::memory_order_relaxed);
                extraBytes->fetch_add(h->size, std::memory_order_relaxed);
            }
            static void visit(void* ctx, void* p) { static_cast<Env*>(ctx)->claim(p); }
        };
        // 每个 worker 的当前工作向量独占缓存行，避免多线程 push_back 时伪共享。
        struct alignas(64) MarkBag { std::vector<Hdr*> items; };
        std::vector<MarkBag> bags(n);
        for (size_t i = 0; i < work_.size(); ++i) bags[i % n].items.push_back(work_[i]);
        work_.clear();
        std::atomic<size_t> extra{0}, extraBytes{0};
        const uint8_t color = markColor_;
        std::function<void(unsigned)> job = [this, &bags, &extra, &extraBytes, color](unsigned t) {
            GcCpuScope gcCpu(*this, GcCpuRole::Parallel);
            std::vector<Hdr*>& bag = bags[t].items;
            Env env{this, nullptr, &bag, &extra, &extraBytes, color};
            while (!bag.empty()) {
                Hdr* h = bag.back();
                bag.pop_back();
                if (!h->scanFn) continue;
                h->scanFn(h->payload(), h->scanCtx, h->size, h->used, h->elemSize,
                          &env, &Env::visit);
            }
        };
        markingParallel_.store(true, std::memory_order_release);
        mutex_.unlock();
        try {
            markPool_->run(job);
        } catch (...) {
            mutex_.lock();
            markingParallel_.store(false, std::memory_order_release);
            throw;
        }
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
                if (!__atomic_load_n(&h->live, __ATOMIC_ACQUIRE)) continue;
                if (__atomic_load_n(&h->color, __ATOMIC_RELAXED) == markColor_) {
                    // 本轮可达对象至少存活一轮，提升为 old。
                    if (h->age == 0) {
                        ++minorPromotedThis_;
                        ++youngPromotedTotal_;
                    }
                    h->age = 1;
                    continue;
                }
                // minor 只回收 young；unmarked old 留到下一轮 major。
                if (minor_ && h->age != 0) continue;
                if (h->age == 0) {
                    ++minorCollectedThis_;
                    ++youngCollectedTotal_;
                }
                freeSlot(h, span);
                if (sweepBacklog_) --sweepBacklog_;
            }
            if (span->sweepAt >= span->capacity) sweepSpan_ = span->nextAll;
        }
        if (!sweepSpan_) finishSweep();
    }
    void clearDeadWeakRefsLocked() {
        for (auto it = weakRefs_.begin(); it != weakRefs_.end();) {
            Hdr* h = headerOf(it->second.target);
            if (!h || !h->live) {
                it = weakRefs_.erase(it);
                continue;
            }
            // minor 不追踪 old：旧目标的弱引用留到 major 再判断真死。
            if (minor_ && h->age != 0) {
                ++it;
                continue;
            }
            if (__atomic_load_n(&h->color, __ATOMIC_RELAXED) != markColor_)
                it = weakRefs_.erase(it);
            else
                ++it;
        }
    }
    void maybeStartLocked() {
        if (phase_ != Phase::Idle) return;
        if (budget_ && accounted_ >= budget_) overBudget_ = true;
        bool start = false;
        if (memoryLimit_ && liveBytes_ < memoryLimit_ && accounted_ >= memoryLimit_) {
            start = true;
        } else {
            // 目标值的一半保留并发标记的提前量；低增长时按 target-live
            // 把开标点钳到堆目标本身，避免增长 0~99% 时空等到超过目标。
            const size_t growthBudget =
                targetBytes_ > liveBytes_ ? targetBytes_ - liveBytes_ : 0;
            const size_t trigger = std::max(
                size_t(kMinHeapTarget),
                std::min(targetBytes_ / 2, growthBudget));
            start = allocatedSince_ >= trigger;
        }
        if (!start) return;
        // 首次回收、显式回收后或达到 minor 上限时做 major；其余自动回收
        // 只回收 young。minor 跳过 old 追踪，依靠 remembered 候选目标补色。
        bool minor = gcCycles_.load(std::memory_order_acquire) > 0 &&
                     minorCount_ < kMaxMinorCycles;
        MajorReason reason = minor ? MajorReason::None : MajorReason::Other;
        if (gcCycles_.load(std::memory_order_acquire) == 0) {
            minor = false;
            reason = MajorReason::First;
        } else if (memoryLimit_ && accounted_ >= memoryLimit_) {
            minor = false;
            reason = MajorReason::MemoryLimit;
        } else if (minorCount_ >= kMaxMinorCycles) {
            minor = false;
            reason = MajorReason::MinorLimit;
        }
        if (markStartStwEnabled_.load(std::memory_order_acquire)) {
            markBeginComplete_.store(false, std::memory_order_release);
            markStartCheckpoint_.store(true, std::memory_order_release);
        }
        beginLocked(false, minor, reason);
    }
public:
    Heap() {
        mutatorIdentity_ = nextMutatorIdentity();
        // 环境变量只在启动时读一次；写错的配置必须报出来，否则用户会以为参数生效了。
        if (const char* setting = std::getenv("CMINUS_GC_GROWTH")) {
            if (*setting) {
                char* end = nullptr;
                const long value = std::strtol(setting, &end, 10);
                if (end && *end == '\0' && value >= 0 && value <= 100000) {
                    growth_ = static_cast<unsigned>(value);
                } else {
                    std::fprintf(stderr,
                                 "warning: CMINUS_GC_GROWTH=%s 无效（要求 0..100000 的整数），使用默认 100\n",
                                 setting);
                }
            }
        }
        if (const char* setting = std::getenv("CMINUS_GC_BUDGET")) {
            if (*setting) {
                char* end = nullptr;
                const unsigned long long value =
                    *setting == '-' ? 0 : std::strtoull(setting, &end, 10);
                if (end && *end == '\0' && *setting != '-') {
                    budget_ = static_cast<size_t>(value);
                } else {
                    std::fprintf(stderr,
                                 "warning: CMINUS_GC_BUDGET=%s 无效（要求非负整数），不使用预算\n",
                                 setting);
                    budget_ = 0;
                }
            }
        }
        if (const char* setting = std::getenv("CMINUS_GC_MEMLIMIT")) {
            if (*setting) {
                char* end = nullptr;
                const unsigned long long value =
                    *setting == '-' ? 0 : std::strtoull(setting, &end, 10);
                if (end && *end == '\0' && *setting != '-') {
                    memoryLimit_ = static_cast<size_t>(value);
                } else {
                    std::fprintf(stderr,
                                 "warning: CMINUS_GC_MEMLIMIT=%s 无效（要求非负整数，单位字节），"
                                 "不设置软上限\n",
                                 setting);
                    memoryLimit_ = 0;
                }
            }
        }
        if (const char* setting = std::getenv("CMINUS_GC_CPU_PERCENT")) {
            if (*setting) {
                char* end = nullptr;
                const long value = std::strtol(setting, &end, 10);
                if (end && *end == '\0' && value >= 0 && value <= 100) {
                    gcCpuPercent_ = static_cast<unsigned>(value);
                } else {
                    std::fprintf(stderr,
                                 "warning: CMINUS_GC_CPU_PERCENT=%s 无效（要求 0..100 的整数），使用 100\n",
                                 setting);
                }
            }
        }
        if (const char* setting = std::getenv("CMINUS_GC_VERIFY")) {
            verifyEnabled_ = setting && *setting && std::strcmp(setting, "0") != 0;
        }
        targetBytes_ = kMinHeapTarget + kMinHeapTarget * growth_ / 100;
        if (memoryLimit_ && targetBytes_ > memoryLimit_)
            targetBytes_ = memoryLimit_;
    }
    ~Heap() {
        markPool_.reset();
        for (Span* span = all_; span; ) {
            Span* next = span->nextAll;
            for (size_t i = 0; i < span->capacity; ++i) releaseScan(slot(span, i));
            runtime::platform::unmapAnonymous(span->block, span->blockBytes);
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
        Heap* heap_ = nullptr;
        void** slot_ = nullptr;
        size_t index_ = 0;
        friend class Heap;
    public:
        Root() = default;
        Root(Heap& h, void*& slot) { attach(h, slot); }
        ~Root() { detach(); }
        void attach(Heap& h, void*& slot) {
            detach();
            if (languageStackAddress(&slot) || languageStackAddress(this))
                throw std::logic_error("Heap::Root requires stable native storage; use StackMap on language stacks");
            slot_ = &slot;
            Hold hold(h);
            index_ = h.roots_.size();
            h.roots_.push_back(this);
            heap_ = &h;
            if (h.phase_ == Phase::Mark) h.shade(slot_);
        }
        void detach() {
            if (!heap_) return;
            Heap& h = *heap_;
            Hold hold(h);
            if (h.phase_ == Phase::Mark) h.shade(*slot_);
            size_t last = h.roots_.size() - 1;
            if (index_ != last) {
                h.roots_[index_] = h.roots_[last];
                h.roots_[index_]->index_ = index_;
            }
            h.roots_.pop_back();
            heap_ = nullptr;
            slot_ = nullptr;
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
    void bindBarrier(std::vector<void*>* buffer, std::mutex* lock,
                     AllocCache* cache = nullptr,
                     std::vector<void*>* remembered = nullptr) {
        Sink& cur = sink();
        if (cur.owner == this && cur.buffer == buffer && cur.lock == lock &&
            cur.cache == cache && cur.remembered == remembered) return;
        flushThreadBarriers();
        cur = buffer && lock ? Sink{this, buffer, lock, cache, remembered}
                             : Sink{nullptr, nullptr, nullptr, nullptr, nullptr};
        Scratch& sc = scratch();
        sc.owner = buffer && lock ? this : nullptr;
        sc.n = 0;
    }
    void unbindBarrier() {
        flushThreadBarriers();
        sink() = Sink{nullptr, nullptr, nullptr, nullptr, nullptr};
        Scratch& sc = scratch();
        sc.owner = nullptr;
        sc.n = 0;
    }
    // 登记一个 P 的 remembered 目标缓冲区；GC 开始时在堆锁下排空。
    void addRememberedBuffer(std::vector<void*>* buffer, std::mutex* lock) {
        Hold hold(*this);
        if (!buffer || !lock) throw std::invalid_argument("null remembered buffer");
        auto same = [buffer](const RememberedBuffer& b) { return b.buffer == buffer; };
        if (std::find_if(rememberedBuffers_.begin(), rememberedBuffers_.end(), same) ==
            rememberedBuffers_.end())
            rememberedBuffers_.push_back(RememberedBuffer{buffer, lock});
    }
    void markRememberedOverflow() {
        if (!rememberOverflow_.exchange(true, std::memory_order_acq_rel))
            rememberedOverflowEvents_.fetch_add(1, std::memory_order_relaxed);
    }
    void clampRememberedLocked(std::vector<void*>& pending) {
        if (pending.empty()) return;
        std::lock_guard<std::mutex> guard(rememberedFallbackMutex_);
        if (rememberOverflow_.load(std::memory_order_relaxed)) {
            pending.clear();
            return;
        }
        if (rememberedFallback_.size() + pending.size() > kRememberedCap) {
            rememberedFallback_.clear();
            markRememberedOverflow();
            pending.clear();
            return;
        }
        try {
            rememberedFallback_.insert(rememberedFallback_.end(), pending.begin(), pending.end());
        } catch (...) {
            rememberedFallback_.clear();
            markRememberedOverflow();
        }
        pending.clear();
    }
    void removeRememberedBuffer(std::vector<void*>* buffer, std::mutex* lock) {
        Hold hold(*this);
        auto found = std::find_if(rememberedBuffers_.begin(), rememberedBuffers_.end(),
                                  [buffer](const RememberedBuffer& b) {
                                      return b.buffer == buffer;
                                  });
        if (found == rememberedBuffers_.end()) return;
        std::vector<void*> pending;
        {
            std::lock_guard<std::mutex> guard(*found->lock);
            pending.swap(*found->buffer);
        }
        clampRememberedLocked(pending);
        rememberedBuffers_.erase(found);
    }
    // 记下一个新写入的引用目标。目标可能是 old/非堆指针；真正过滤在 GC 时做。
    void rememberValue(void* value) {
        if (!value || !rememberEnabled_.load(std::memory_order_acquire)) return;
        if (rememberOverflow_.load(std::memory_order_acquire)) return;
        Sink s = sink();
        if (s.owner == this && s.remembered && s.lock) {
            std::lock_guard<std::mutex> guard(*s.lock);
            if (rememberOverflow_.load(std::memory_order_relaxed)) return;
            if (s.remembered->size() >= kRememberedCap) {
                markRememberedOverflow();
                return;
            }
            try {
                s.remembered->push_back(value);
                rememberedRecorded_.fetch_add(1, std::memory_order_relaxed);
            } catch (...) {
                markRememberedOverflow();
            }
            return;
        }
        std::lock_guard<std::mutex> guard(rememberedFallbackMutex_);
        if (rememberOverflow_.load(std::memory_order_relaxed)) return;
        if (rememberedFallback_.size() >= kRememberedCap) {
            markRememberedOverflow();
            return;
        }
        try {
            rememberedFallback_.push_back(value);
            rememberedRecorded_.fetch_add(1, std::memory_order_relaxed);
        } catch (...) {
            markRememberedOverflow();
        }
    }
    // 把本线程暂存合并进 P 缓冲（或直接进堆）。测试与收尾前可显式调用。
    void flushThreadBarriers() {
        flushScratch(true);
        disarmMutator();
    }
    // 调用入口/返回的快速判据：本线程暂存已空。
    static bool threadScratchEmpty() { return scratch().n == 0; }
    void disarmMutator() {
        currentMutatorFlag()->n.store(0, std::memory_order_release);
    }
private:
    void* allocateWithSpec(size_t size, const ScanSpec& spec) {
        preemptPoint();
        size_t effSize = std::max(size, size_t(1));
        if (effSize > static_cast<size_t>(UINT32_MAX)) throw std::bad_alloc();
        int cls = classOf(effSize);
        if (cls >= 0 && budget_ == 0) {
            if (AllocCache* c = sink().cache) {
                void* fast = nullptr;
                if (tryAllocCached(c, cls, effSize, spec, fast)) return fast;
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
                        tryAllocCached(c, cls, effSize, spec, result);
                    }
                }
            }
            if (!result) result = allocateUnlocked(effSize, spec);
            terminate = phase_ == Phase::Mark && work_.empty() &&
                        markBeginComplete_.load(std::memory_order_acquire);
            if (terminate) terminateWanted_.store(true, std::memory_order_release);
        }
        if (terminate) tryTerminate();
        return result;
    }

public:
    void* allocate(size_t size) {
        return allocateWithSpec(size, ScanSpec{});
    }
    void* allocate(size_t size, Scanner scan) {
        if (!scan) return allocateWithSpec(size, ScanSpec{});
        auto holder = std::unique_ptr<Scanner>(new Scanner(std::move(scan)));
        ScanSpec spec(&genericScanAdapter, holder.get());
        void* result = allocateWithSpec(size, spec);
        // allocateWithSpec 返回时对象头已经接管 holder。
        holder.release();
        return result;
    }
    // 运行时/生成代码的无分配扫描路径；传 fn=nullptr 表示对象没有引用字段。
    void* allocateLean(size_t size, ScanFn fn, void* ctx = nullptr,
                       uint32_t count = 0, uint32_t elemSize = 0) {
        return allocateWithSpec(size, ScanSpec(fn, ctx, count, elemSize));
    }
    // 异步目标的分配快路径：只尝试当前 P 的分配缓存。命中时不切 g0，
    // 未命中返回 nullptr，由调用方走完整分配慢路径。标记色/计数由缓存锁保护。
    void* tryAllocateCachedFast(size_t size, ScanFn fn, void* ctx = nullptr,
                                uint32_t count = 0, uint32_t elemSize = 0) {
        if (budget_ != 0) return nullptr;
        const size_t effSize = std::max(size, size_t(1));
        const int cls = classOf(effSize);
        if (cls < 0) return nullptr;
        AllocCache* c = sink().cache;
        if (!c) return nullptr;
        ScanSpec spec(fn, ctx, count, elemSize);
        void* out = nullptr;
        if (!tryAllocCached(c, cls, effSize, spec, out)) return nullptr;
        return out;
    }
    void allocateInto(void*& slot, size_t size, Scanner scan = {}) {
        ScanSpec spec;
        std::unique_ptr<Scanner> holder;
        if (scan) {
            holder.reset(new Scanner(std::move(scan)));
            spec = ScanSpec(&genericScanAdapter, holder.get());
        }
        preemptPoint();
        bool terminate = false;
        {
            Hold hold(*this);
            void* object = allocateUnlocked(size, spec);
            // 对象头已接管通用扫描器；即使后面的发布失败，也由堆在回收时释放。
            holder.release();
            writeUnlocked(nullptr, slot, object);
            terminate = phase_ == Phase::Mark && work_.empty() &&
                        markBeginComplete_.load(std::memory_order_acquire);
            if (terminate) terminateWanted_.store(true, std::memory_order_release);
        }
        if (terminate) tryTerminate();
    }
    // 与 allocateInto 相同，但直接发布到调用者提供的根槽并支持对象头
    // ScanFn/数组描述，避免“先返回裸指针、再登记根”之间的并发 GC 窗口。
    void allocateIntoSpec(void*& slot, size_t size, ScanFn fn, void* ctx = nullptr,
                          uint32_t count = 0, uint32_t elemSize = 0) {
        ScanSpec spec(fn, ctx, count, elemSize);
        preemptPoint();
        bool terminate = false;
        {
            Hold hold(*this);
            void* object = allocateUnlocked(size, spec);
            writeUnlocked(nullptr, slot, object);
            terminate = phase_ == Phase::Mark && work_.empty() &&
                        markBeginComplete_.load(std::memory_order_acquire);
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
    // 暂存满或收尾时：一次 P.mu 合并；P 缓冲满再一次堆锁倒空。
    void flushScratch(bool force) {
        Scratch& sc = scratch();
        if (!sc.n) return;
        if (!force && sc.n < kBarrierScratch) return;
        // owner 对不上或未绑 P 时仍必须涂色，不能丢条目。
        if (sc.owner != this) {
            Hold hold(*this);
            if (phase_ == Phase::Mark) {
                for (size_t i = 0; i < sc.n; ++i) shade(sc.ptrs[i]);
                barrierWrites_ += sc.n;
            }
            sc.n = 0;
            return;
        }
        Sink s = sink();
        if (s.owner != this || !s.buffer || !s.lock) {
            Hold hold(*this);
            if (phase_ == Phase::Mark) {
                for (size_t i = 0; i < sc.n; ++i) shade(sc.ptrs[i]);
                barrierWrites_ += sc.n;
            }
            sc.n = 0;
            return;
        }
        std::vector<void*> batch;
        bool drain = false;
        {
            std::lock_guard<std::mutex> guard(*s.lock);
            s.buffer->insert(s.buffer->end(), sc.ptrs, sc.ptrs + sc.n);
            bufferedBarriers_.fetch_add(sc.n, std::memory_order_relaxed);
            sc.n = 0;
            if (s.buffer->size() >= kBarrierFlush) {
                batch.swap(*s.buffer);
                drain = true;
            }
        }
        if (!drain) return;
        Hold hold(*this);
        flushBufferLocked(batch);
    }
    void stageBarrierPtr(void* p) {
        Scratch& sc = scratch();
        if (sc.owner != this) {
            sc.owner = this;
            sc.n = 0;
        }
        if (sc.n >= kBarrierScratch) flushScratch(true);
        sc.ptrs[sc.n++] = p;
    }
    void recordBarrier(void* old, void* value) {
        // 热路径无锁：先入线程暂存，满了才拿 P.mu。
        stageBarrierPtr(old);
        stageBarrierPtr(value);
        flushScratch(false);
    }
    // 堆门关闭（非标记协调）时写屏障未武装；cm_store_ref 可在语言栈走 store。
    bool writeBarrierArmed() const {
        return gate_.load(std::memory_order_acquire) != 0;
    }
    // 空闲期 burst：握手武装一次，连着写多笔；call / flush 再放下旗帜。
    void storeBurst(void*& slot, void* value) {
        auto& flag = currentMutatorFlag()->n;
        if (flag.load(std::memory_order_relaxed) == 0)
            flag.exchange(1, std::memory_order_seq_cst);
        rememberValue(value);
        // 不需要写前门闩检查：始终先取旧值再写，写后若门闩已开就记录屏障。
        // 这样空闲期少一次 seq_cst 装载；门闩竞争时仍由写后检查兜底。
        void* old = __atomic_load_n(&slot, __ATOMIC_ACQUIRE);
        __atomic_store_n(&slot, value, __ATOMIC_RELEASE);
        if (gate_.load(std::memory_order_seq_cst) == 0) return;
        if (bufferedBarrierReady()) recordBarrier(old, value);
        else {
            Hold hold(*this);
            if (phase_ == Phase::Mark) {
                shade(old); shade(value); barrierWrites_ += 2;
            }
        }
        flag.store(0, std::memory_order_release);
    }
    void store(void*& slot, void* value) {
        auto& flag = currentMutatorFlag()->n;
        flag.exchange(1, std::memory_order_seq_cst);
        try {
            if (gate_.load(std::memory_order_seq_cst) != 0 && bufferedBarrierReady()) {
                rememberValue(value);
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
            rememberValue(value);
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
    // 供 C ABI 的带 const 限定字段（如 CmStr::data）使用；语义与 store 相同，
    // 调用方负责确认 slotAddr 指向真正的堆/全局引用槽。
    void storeRaw(void* slotAddr, void* value) {
        store(*static_cast<void**>(slotAddr), value);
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
    value::Value loadValue(const value::Value* slot) const {
        return value::SlotAccess::load(slot);
    }
    void storeValue(value::Value* slot, value::Value next) {
        Hold hold(*this);
        if (next.hasReference()) rememberValue(next.reference());
        value::Value old = value::SlotAccess::exchange(slot, next);
        if (phase_ == Phase::Mark) {
            shade(old.reference());
            shade(next.reference());
            barrierWrites_ += 2;
        }
    }
    // Globals live for the heap lifetime; moving language-stack slots use frame maps.
    void registerValueRoot(value::Value* slot) {
        if (!slot || languageStackAddress(slot))
            throw std::logic_error("value roots require stable native storage");
        Hold hold(*this);
        valueRoots_[slot] = true;
        if (phase_ == Phase::Mark) shade(value::SlotAccess::load(slot).reference());
    }
    void begin() { Hold hold(*this); beginLocked(false, false, MajorReason::Explicit); }
    // Manual GC drivers can prevent automatic mark finalization while they
    // publish additional roots/barriers. Clear this before collect().
    void setManualMarkHold(bool hold) {
        manualMarkHold_.store(hold, std::memory_order_release);
    }
    unsigned gcCpuPercent() const { return gcCpuPercent_; }
    // 弱引用：handle 不是 GC 根；目标未存活时 getWeak 返回 nullptr。
    // getWeak 在标记期间会顺带把目标着色，使返回给调用方的强引用当前轮安全。
    uint64_t addWeak(void* target) { return addWeakValue(target, 0); }
    uint64_t addWeakValue(void* target, uint64_t tag) {
        Hold hold(*this);
        Hdr* h = headerOf(target);
        if (!h || !h->live || h->payload() != target) return 0;
        uint64_t handle = nextWeakHandle_++;
        if (handle == 0) handle = nextWeakHandle_++;
        weakRefs_.emplace(handle, WeakEntry{target, tag});
        return handle;
    }
    void* getWeak(uint64_t handle) {
        if (!handle) return nullptr;
        Hold hold(*this);
        auto found = weakRefs_.find(handle);
        if (found == weakRefs_.end()) return nullptr;
        Hdr* h = headerOf(found->second.target);
        if (!h || !h->live) {
            weakRefs_.erase(found);
            return nullptr;
        }
        if (phase_ == Phase::Mark) shadeMarked(found->second.target);
        return found->second.target;
    }
    // C ABI 语言封装用：取得目标并把它临时钉成强根，返回给语言根槽写入期间
    // 即使并发开始标记也不会被回收。
    void* acquireWeak(uint64_t handle, uint64_t& tag) {
        if (!handle) return nullptr;
        Hold hold(*this);
        auto found = weakRefs_.find(handle);
        if (found == weakRefs_.end()) return nullptr;
        Hdr* h = headerOf(found->second.target);
        if (!h || !h->live) {
            weakRefs_.erase(found);
            return nullptr;
        }
        if (phase_ == Phase::Mark) shadeMarked(found->second.target);
        tag = found->second.tag;
        ++pinnedRoots_[found->second.target];
        return found->second.target;
    }
    void releaseWeakPin(void* target) {
        if (!target) return;
        Hold hold(*this);
        auto found = pinnedRoots_.find(target);
        if (found == pinnedRoots_.end()) return;
        if (--found->second == 0) pinnedRoots_.erase(found);
    }
    void removeWeak(uint64_t handle) {
        Hold hold(*this);
        weakRefs_.erase(handle);
    }

    // 注册一次性的终结器。目标不可达时在标记结束阶段被保留并排队；回调
    // 执行前目标仍可作为强根存活。目标必须已注册为堆对象起始地址。
    bool addFinalizer(void* target, FinalizerFn fn, void* ctx = nullptr) {
        if (!fn) return false;
        Hold hold(*this);
        Hdr* h = headerOf(target);
        if (!h || !h->live || h->payload() != target) return false;
        finalizers_[target] = FinalizerEntry{fn, ctx};
        return true;
    }
    void removeFinalizer(void* target) {
        Hold hold(*this);
        finalizers_.erase(target);
    }
    // holder 的第 0 个载荷字保存 target。目标可达时 holder 被一起标记；
    // holder 自身的终结器负责把 target 交给语言 finalize 任务。
    bool bindFinalizerHolder(void* holder, void* target) {
        Hold hold(*this);
        Hdr* hh = headerOf(holder);
        Hdr* th = headerOf(target);
        if (!hh || !hh->live || hh->payload() != holder ||
            !th || !th->live || th->payload() != target)
            return false;
        finalizerHolders_[holder] = target;
        return true;
    }
    size_t pendingFinalizers() const {
        Hold hold(*this);
        return finalizerJobs_.size();
    }
    size_t finalizersRun() const {
        Hold hold(*this);
        return finalizerRunCount_;
    }
    // 在堆锁外执行已排队的终结器；返回本次执行数量。可重入调用被忽略。
    size_t runFinalizers(size_t budget = static_cast<size_t>(-1)) {
        if (!finalizerPending_.load(std::memory_order_acquire)) return 0;
        bool expected = false;
        if (!finalizerDrain_.compare_exchange_strong(expected, true,
                                                     std::memory_order_acq_rel))
            return 0;
        struct DrainGuard {
            std::atomic<bool>& flag;
            ~DrainGuard() { flag.store(false, std::memory_order_release); }
        } guard{finalizerDrain_};
        size_t ran = 0;
        while (ran < budget) {
            FinalizerJob job{nullptr, nullptr, nullptr};
            {
                Hold hold(*this);
                if (finalizerJobs_.empty()) {
                    finalizerPending_.store(false, std::memory_order_release);
                    break;
                }
                job = finalizerJobs_.front();
                finalizerJobs_.erase(finalizerJobs_.begin());
                ++pinnedRoots_[job.target];
            }
            try {
                if (job.fn) job.fn(job.target, job.ctx);
            } catch (...) {
                // 原生终结器失败不能杀死 GC 线程；语言级终结器会走任务错误路径。
            }
            {
                Hold hold(*this);
                auto found = pinnedRoots_.find(job.target);
                if (found != pinnedRoots_.end()) {
                    if (--found->second == 0) pinnedRoots_.erase(found);
                }
                ++finalizerRunCount_;
                if (finalizerJobs_.empty())
                    finalizerPending_.store(false, std::memory_order_release);
            }
            ++ran;
        }
        return ran;
    }
    // 仅异步目标在 Scheduler 附着时打开；显式 begin/collect 不会设置开始检查点。
    void enableMarkStartStw() {
        markStartStwEnabled_.store(true, std::memory_order_release);
    }
    void disableMarkStartStw() {
        markStartStwEnabled_.store(false, std::memory_order_release);
        markStartCheckpoint_.store(false, std::memory_order_release);
    }
    bool markStartCheckpointPending() const {
        return markStartCheckpoint_.load(std::memory_order_acquire);
    }
    bool markBeginComplete() const {
        return markBeginComplete_.load(std::memory_order_acquire);
    }
    void finishMarkStartCheckpoint() {
        markStartCheckpoint_.store(false, std::memory_order_release);
    }
    void noteGcCpu(GcCpuRole role, uint64_t ns) {
        gcCpuNanos_.fetch_add(ns, std::memory_order_relaxed);
        switch (role) {
            case GcCpuRole::Worker:
                gcWorkerCpuNanos_.fetch_add(ns, std::memory_order_relaxed); break;
            case GcCpuRole::Assist:
                gcAssistCpuNanos_.fetch_add(ns, std::memory_order_relaxed); break;
            case GcCpuRole::Parallel:
                gcParallelCpuNanos_.fetch_add(ns, std::memory_order_relaxed); break;
            case GcCpuRole::Monitor:
                gcMonitorCpuNanos_.fetch_add(ns, std::memory_order_relaxed); break;
            case GcCpuRole::Other:
                gcOtherCpuNanos_.fetch_add(ns, std::memory_order_relaxed); break;
        }
    }
    static uint64_t gcClockNs() {
        return static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
    }
    static void updateMax(std::atomic<uint64_t>& target, uint64_t value) {
        uint64_t old = target.load(std::memory_order_relaxed);
        while (value > old &&
               !target.compare_exchange_weak(old, value, std::memory_order_relaxed))
            ;
    }
    void noteMarkStartStw(bool stopped, uint64_t waitNs = 0, uint64_t pauseNs = 0) {
        (stopped ? markStartStws_ : markStartStwFallbacks_)
            .fetch_add(1, std::memory_order_relaxed);
        markStartStwWaitNanos_.fetch_add(waitNs, std::memory_order_relaxed);
        if (stopped) {
            markStartStwPauseNanos_.fetch_add(pauseNs, std::memory_order_relaxed);
            updateMax(markStartStwMaxPauseNanos_, pauseNs);
        }
    }
    void noteMarkFinishStw(bool stopped, uint64_t waitNs = 0, uint64_t pauseNs = 0) {
        (stopped ? markFinishStws_ : markFinishStwFallbacks_)
            .fetch_add(1, std::memory_order_relaxed);
        noteMarkFinishStwLatencyOnly(waitNs, pauseNs);
    }
    // 停世界成功但本轮仍未满足 finish 条件时不改成功/回退计数，只记录延迟。
    void noteMarkFinishStwLatencyOnly(uint64_t waitNs, uint64_t pauseNs) {
        markFinishStwWaitNanos_.fetch_add(waitNs, std::memory_order_relaxed);
        markFinishStwPauseNanos_.fetch_add(pauseNs, std::memory_order_relaxed);
        updateMax(markFinishStwMaxPauseNanos_, pauseNs);
    }
    // 发布栈时获取执行门闩，使扫描不会跟随
    // 正在重新链接的帧列表。复制期间门闩为独占。
    void enterStackOp() { executionGate_.lock(); }
    void leaveStackOp() { executionGate_.unlock(); }
    bool stackScanRequested() const { return markOn_.load(std::memory_order_acquire); }
    bool sweeping() const { return sweeping_.load(std::memory_order_acquire); }
    void shadeStack(void* p) { Hold hold(*this); shade(p); }
    void shadeStackBatch(void* const* ptrs, size_t count) {
        if (!count || !markOn_.load(std::memory_order_acquire)) return;
        if (bufferedBarrierReady()) {
            for (size_t i = 0; i < count; ++i) stageBarrierPtr(ptrs[i]);
            flushScratch(false);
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
    // finishGate=false 时由调用方先确认所有任务帧都已交齐（rootsReadyForSweep）再收尾，
    // 避免标记工作队列刚空就进入清扫、把只活在栈上的对象当垃圾。
    bool step(size_t budget = 64, bool finishGate = true) {
        GcCpuScope gcCpu(*this, GcCpuRole::Other);
        {
            Hold hold(*this);
            if (phase_ == Phase::Idle) return true;
            if (phase_ == Phase::Mark) {
                if (!markStartCheckpoint_.load(std::memory_order_acquire)) {
                    if (work_.size() >= 512 && std::thread::hardware_concurrency() > 1)
                        parallelMark();
                    markSomeLocked(budget);
                    // 无调度器时（单测 step 循环）也要能收尾；有调度器时由 call 上 finishMark 走同一条路。
                    if (work_.empty() && markBeginComplete_.load(std::memory_order_acquire))
                        terminateWanted_.store(true, std::memory_order_release);
                }
            }
            if (phase_ == Phase::Sweep) sweepSomeLocked(budget);
        }
        if (shouldFinishMark() && finishGate) finishMark();
        else tryTerminate();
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
    // 仅用于运行时测试：直接驱动一轮 young 回收。有调度器时不会扫描
    // 任务栈，调用方必须保证没有活跃语言帧。
    void collectMinor() {
        flushThreadBarriers();
        {
            Hold hold(*this);
            beginLocked(false, true);
        }
        for (int spins = 0; spins < 100000; ++spins) {
            if (step(4096, false)) return;
            if (shouldFinishMark() && (spins & 15) == 0) finishMark();
            if ((spins & 63) == 63) std::this_thread::yield();
        }
    }
    // 协作推进显式回收；无调度器的测试/宿主路径也不申请执行门闩独占租约或停顿任务。
    void collect() {
        GcCpuScope gcCpu(*this, GcCpuRole::Other);
        void (*cooperative)(void*) = nullptr;
        void* cooperativeCtx = nullptr;
        {
            Hold hold(*this);
            for (StackScanner* scanner = stackScanners_; scanner; scanner = scanner->next) {
                if (scanner->collect) {
                    cooperative = scanner->collect;
                    cooperativeCtx = scanner->ctx;
                    break;
                }
            }
        }
        if (cooperative) {
            cooperative(cooperativeCtx);
            return;
        }
        flushThreadBarriers();
        begin();
        for (int spins = 0; spins < 100000; ++spins) {
            if (step(4096, false)) return;
            if (shouldFinishMark() && (spins & 15) == 0) finishMark();
            if ((spins & 63) == 63) std::this_thread::yield();
        }
        // 协作预算耗尽后保留当前轮，由下一次分配或显式请求继续推进。
    }
    // 自动回收不在这里停世界。标记是否收尾由调度器在帧都读过之后进入 finishMark。
    void tryTerminate() {
        lockHeap();
        if (phase_ == Phase::Sweep) sweepSomeLocked(128);
        mutex_.unlock();
    }
    bool shouldFinishMark() const {
        return terminateWanted_.load(std::memory_order_acquire) &&
               !terminating_.load(std::memory_order_relaxed);
    }
    void finishMark() {
        // beginLocked publishes Phase::Mark before importing roots and then
        // temporarily drops the heap lock to close the mutator gate. A GC
        // worker must not sweep a cycle whose root scan has not finished.
        if (!markBeginComplete_.load(std::memory_order_acquire)) return;
        if (manualMarkHold_.load(std::memory_order_acquire)) return;
        bool expected = false;
        if (!terminating_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) return;
        struct FlagGuard {
            std::atomic<bool>& flag;
            ~FlagGuard() { flag.store(false, std::memory_order_release); }
        } guard{terminating_};
        if (!terminateWanted_.load(std::memory_order_acquire)) return;
        GcCpuScope gcCpu(*this, GcCpuRole::Other);
        // 先倒本线程暂存，再在堆锁下收各 P 缓冲。
        flushThreadBarriers();
        lockHeap();
        terminateWanted_.store(false, std::memory_order_relaxed);
        if (phase_ == Phase::Mark && work_.empty()) {
            flushLocked();
            if (work_.empty()) enterSweep();
        }
        mutex_.unlock();
    }
    size_t objects() const {
        Hold hold(*this);
        const_cast<Heap*>(this)->syncCachesLocked(false);
        return liveCount_;
    }
    // 页表查找走已发布的只读表，字符串热路径不再拿堆锁。
    // 插入、rehash 和销毁仍在堆锁下进行，并保留旧表直到堆对象析构。
    size_t payloadBytes(void* p) const {
        return payloadBytesUnlocked(p);
    }
    uint32_t stringUsed(void* p) const {
        return stringUsedUnlocked(p);
    }
    bool claimStringUsed(void* p, uint32_t expect, uint32_t next) {
        return claimStringUsedUnlocked(p, expect, next);
    }
    bool claimStringAppend(void* p, uint32_t expect, uint32_t next) {
        return claimStringAppendUnlocked(p, expect, next);
    }
    void setStringUsed(void* p, uint32_t used) {
        setStringUsedUnlocked(p, used);
    }
    // 调试断言用：只能在 CMINUS_GC_VERIFY 开启时做，避免生产热路径的堆锁/页表查询。
    bool verifyRequested() const { return verifyEnabled_; }
    bool isHeapAddress(void* p) const {
        if (!verifyEnabled_ || !p) return false;
        Hold hold(*this);
        return headerOf(p) != nullptr;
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
    // 活对象字节数始终取实时记账量(accounted_)，标记期间也包含尚未清扫的垃圾；
    // span/slot/cache 统计的是进程已保留、可复用但不必都装着活对象的容量。
    MemStats memStats() const {
        Hold hold(*this);
        const_cast<Heap*>(this)->syncCachesLocked(false);
        MemStats s;
        s.liveObjects = liveCount_;
        s.liveBytes = accounted_;
        s.targetBytes = targetBytes_;
        s.allocatedBytes = allocatedSince_;
        s.markedObjects = markedCount_;
        s.markedBytes = markedBytes_;
        s.sweepBacklog = sweepBacklog_;
        s.barrierWrites = barrierWrites_;
        s.assistSteps = assistSteps_;
        s.growthPercent = growth_;
        s.epoch = epoch_;
        s.phase = phase_;
        s.gcCycles = gcCycles_.load(std::memory_order_relaxed);
        s.markStartStws = markStartStws_.load(std::memory_order_relaxed);
        s.markStartStwFallbacks = markStartStwFallbacks_.load(std::memory_order_relaxed);
        s.markFinishStws = markFinishStws_.load(std::memory_order_relaxed);
        s.markFinishStwFallbacks = markFinishStwFallbacks_.load(std::memory_order_relaxed);
        s.markNanos = markNanos_.load(std::memory_order_relaxed);
        s.sweepNanos = sweepNanos_.load(std::memory_order_relaxed);
        s.minorCycles = minorCycles_.load(std::memory_order_relaxed);
        s.majorCycles = majorCycles_.load(std::memory_order_relaxed);
        s.rememberedRecorded = rememberedRecorded_.load(std::memory_order_relaxed);
        s.rememberedDrained = rememberedDrained_.load(std::memory_order_relaxed);
        s.rememberedOverflowEvents = rememberedOverflowEvents_.load(std::memory_order_relaxed);
        s.rememberedForcedMajors = rememberedForcedMajors_.load(std::memory_order_relaxed);
        s.majorFirstCycles = majorFirstCycles_;
        s.majorExplicitCycles = majorExplicitCycles_;
        s.majorMinorLimitCycles = majorMinorLimitCycles_;
        s.majorMemoryLimitCycles = majorMemoryLimitCycles_;
        s.majorRememberedOverflowCycles = majorRememberedOverflowCycles_;
        s.lastMinorPromotedObjects = lastMinorPromoted_;
        s.lastMinorCollectedObjects = lastMinorCollected_;
        s.youngPromotedTotal = youngPromotedTotal_;
        s.youngCollectedTotal = youngCollectedTotal_;
        s.gcCpuNanos = gcCpuNanos_.load(std::memory_order_relaxed);
        s.gcWorkerCpuNanos = gcWorkerCpuNanos_.load(std::memory_order_relaxed);
        s.gcAssistCpuNanos = gcAssistCpuNanos_.load(std::memory_order_relaxed);
        s.gcParallelCpuNanos = gcParallelCpuNanos_.load(std::memory_order_relaxed);
        s.gcMonitorCpuNanos = gcMonitorCpuNanos_.load(std::memory_order_relaxed);
        s.gcOtherCpuNanos = gcOtherCpuNanos_.load(std::memory_order_relaxed);
        s.processCpuNanos = static_cast<uint64_t>(processCpuNs());
        s.markStartStwWaitNanos = markStartStwWaitNanos_.load(std::memory_order_relaxed);
        s.markStartStwPauseNanos = markStartStwPauseNanos_.load(std::memory_order_relaxed);
        s.markStartStwMaxPauseNanos = markStartStwMaxPauseNanos_.load(std::memory_order_relaxed);
        s.markFinishStwWaitNanos = markFinishStwWaitNanos_.load(std::memory_order_relaxed);
        s.markFinishStwPauseNanos = markFinishStwPauseNanos_.load(std::memory_order_relaxed);
        s.markFinishStwMaxPauseNanos = markFinishStwMaxPauseNanos_.load(std::memory_order_relaxed);
        {
            size_t current = 0;
            for (const auto& rb : rememberedBuffers_) {
                std::lock_guard<std::mutex> guard(*rb.lock);
                current += rb.buffer->size();
            }
            auto* self = const_cast<Heap*>(this);
            std::lock_guard<std::mutex> guard(self->rememberedFallbackMutex_);
            current += self->rememberedFallback_.size();
            s.rememberedCurrent = current;
        }
        s.pageMapBytes = pages_.bytes();
        s.roots = roots_.size();
        for (AllocCache* c : caches_) {
            std::lock_guard<sync::SpinLock> guard(c->lock);
            for (int cls = 0; cls < kClasses; ++cls) {
                s.cacheFreeSlots += c->bins[cls].count;
                s.cacheFreeBytes += c->bins[cls].count * classBytes(cls);
            }
        }
        for (Span* span = all_; span; span = span->nextAll) {
            ++s.spanCount;
            s.spanBytes += span->blockBytes;
            if (span->lives == 0) s.emptySpanBytes += span->blockBytes;
            size_t capacityBytes = span->large ? span->blockBytes - sizeof(Hdr)
                                               : span->capacity * span->elem;
            size_t usedBytes = span->lives * span->elem;
            s.slotBytes += capacityBytes;
            if (capacityBytes > usedBytes) s.freeSlotBytes += capacityBytes - usedBytes;
        }
        return s;
    }
    GcDiag diagnosticState() const {
        GcDiag d;
        d.markOn = markOn_.load(std::memory_order_acquire);
        d.markStartCheckpoint = markStartCheckpoint_.load(std::memory_order_acquire);
        d.markStartStwEnabled = markStartStwEnabled_.load(std::memory_order_acquire);
        d.markBeginComplete = markBeginComplete_.load(std::memory_order_acquire);
        d.manualMarkHold = manualMarkHold_.load(std::memory_order_acquire);
        d.terminateWanted = terminateWanted_.load(std::memory_order_acquire);
        d.shouldFinishMark = shouldFinishMark();
        d.terminating = terminating_.load(std::memory_order_acquire);
        d.markingParallel = markingParallel_.load(std::memory_order_acquire);
        d.sweeping = sweeping_.load(std::memory_order_acquire);
        d.mutatorsActive = mutatorsActive();
        d.publishedEpoch = publishedEpoch_.load(std::memory_order_acquire);
        d.gcCycles = gcCycles_.load(std::memory_order_relaxed);
        std::unique_lock<sync::SpinLock> lock(mutex_, std::try_to_lock);
        d.lockAcquired = lock.owns_lock();
        if (d.lockAcquired) {
            d.phase = phase_;
            d.liveObjects = liveCount_;
            d.markedObjects = markedCount_;
            d.markWork = work_.size();
            d.sweepBacklog = sweepBacklog_;
            d.pendingFinalizers = finalizerJobs_.size();
            d.epoch = epoch_;
            d.stackScanIncomplete = stackScanIncomplete();
        }
        return d;
    }
    std::string diagnosticLine() const {
        GcDiag d = diagnosticState();
        std::string out = "gc{lock=";
        out += d.lockAcquired ? '1' : '0';
        out += " phase=";
        out += std::to_string(static_cast<int>(d.phase));
        out += " live=";
        out += std::to_string(d.liveObjects);
        out += " marked=";
        out += std::to_string(d.markedObjects);
        out += " work=";
        out += std::to_string(d.markWork);
        out += " mark_on=";
        out += d.markOn ? '1' : '0';
        out += " mark_begin=";
        out += d.markBeginComplete ? '1' : '0';
        out += " checkpoint=";
        out += d.markStartCheckpoint ? '1' : '0';
        out += " stw_start_enabled=";
        out += d.markStartStwEnabled ? '1' : '0';
        out += " terminate=";
        out += d.terminateWanted ? '1' : '0';
        out += " should_finish=";
        out += d.shouldFinishMark ? '1' : '0';
        out += " mutators=";
        out += std::to_string(d.mutatorsActive);
        out += " terminating=";
        out += d.terminating ? '1' : '0';
        out += " sweep=";
        out += d.sweeping ? '1' : '0';
        out += " stack_holes=";
        out += d.stackScanIncomplete ? '1' : '0';
        out += " epoch=";
        out += std::to_string(d.epoch);
        out += " cycles=";
        out += std::to_string(d.gcCycles);
        out += '}';
        return out;
    }
    std::string diagnosticSnapshot() const {
        GcDiag d = diagnosticState();
        std::string out;
        out.reserve(512);
        auto add = [&](const char* key, long long value) {
            out += key;
            out += '=';
            out += std::to_string(value);
            out += '\n';
        };
        add("heap_lock", d.lockAcquired ? 1 : 0);
        add("phase", static_cast<int>(d.phase));
        add("live_objects", static_cast<long long>(d.liveObjects));
        add("marked_objects", static_cast<long long>(d.markedObjects));
        add("mark_work", static_cast<long long>(d.markWork));
        add("sweep_backlog", static_cast<long long>(d.sweepBacklog));
        add("pending_finalizers", static_cast<long long>(d.pendingFinalizers));
        add("epoch", static_cast<long long>(d.epoch));
        add("published_epoch", static_cast<long long>(d.publishedEpoch));
        add("gc_cycles", static_cast<long long>(d.gcCycles));
        add("mark_on", d.markOn ? 1 : 0);
        add("mark_begin_complete", d.markBeginComplete ? 1 : 0);
        add("mark_start_checkpoint", d.markStartCheckpoint ? 1 : 0);
        add("mark_start_stw_enabled", d.markStartStwEnabled ? 1 : 0);
        add("manual_mark_hold", d.manualMarkHold ? 1 : 0);
        add("terminate_wanted", d.terminateWanted ? 1 : 0);
        add("should_finish_mark", d.shouldFinishMark ? 1 : 0);
        add("terminating", d.terminating ? 1 : 0);
        add("marking_parallel", d.markingParallel ? 1 : 0);
        add("sweeping", d.sweeping ? 1 : 0);
        add("stack_scan_incomplete", d.stackScanIncomplete ? 1 : 0);
        add("mutators_active", d.mutatorsActive);
        return out;
    }
    uint64_t epoch() const { Hold hold(*this); return epoch_; }
    uint64_t publishedEpoch() const { return publishedEpoch_.load(std::memory_order_acquire); }
};
}  // namespace runtime

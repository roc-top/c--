#pragma once
// 不移动的精确堆：分尺寸 span、页表、写屏障、标记着色与增量清扫。
#include "Stack.h"

namespace runtime {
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
    std::map<value::Value*, bool> valueRoots_;
    StackScanner* stackScanners_ = nullptr;
    std::vector<Hdr*> work_;
    // 每个 P 一个屏障缓冲：本 P 的工人是唯一写者。热路径先写入线程暂存，
    // 满了或收尾时再一次拿 P.mu 合并；堆锁只在倒进标记队列时拿。
    struct BarrierBuffer { std::vector<void*>* buffer; std::mutex* lock; };
    std::vector<BarrierBuffer> barriers_;
    mutable std::vector<AllocCache*> caches_;
    // 仅在 beginLocked 与 enterSweep 之间为真。此时存储会记录到
    // 调用者的 P 缓冲区中（仅当该标志为真时）。
    std::atomic<bool> markOn_{false};
    std::atomic<size_t> bufferedBarriers_{0};
    enum : size_t { kBarrierScratch = 512, kBarrierFlush = 256 };
    // 调用线程与其 P 缓冲区的绑定。所有者检查确保
    // 为一个堆建立的绑定不会记录到另一个堆中。
    struct Sink { const Heap* owner; std::vector<void*>* buffer; std::mutex* lock; AllocCache* cache; };
    // sink/scratch 定义在 HeapTls.cpp，避免头文件 inline 造成多份 TLS。
    static Sink& sink();
    struct Scratch {
        const Heap* owner = nullptr;
        void* ptrs[kBarrierScratch];
        size_t n = 0;
    };
    static Scratch& scratch();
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
    std::atomic<uint64_t> publishedEpoch_{0};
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
        gate_.store(1, std::memory_order_seq_cst);
        // 发起 GC 的线程可能刚完成 burst 引用写，并从分配慢路径进入。
        // 它的写已结束，必须先放下自己的旗帜，不能等待自己退出。
        disarmMutator();
        mutex_.unlock();
        while (mutatorsActive() != 0) sync::relax();
        mutex_.lock();
        flushLocked();
        for (auto& root : roots_) shade(*root.first);
        for (auto& root : valueRoots_) shade(value::SlotAccess::load(root.first).reference());
        if (!stacks) return;
        scanStacksLocked();
        // 正在跑的任务这次没扫到。工作栈空只说明登记根上没有指针，栈上的对象还没交。
        if (work_.empty() && !stackScanIncomplete()) enterSweep();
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
            if (languageStackAddress(slot_) || languageStackAddress(this))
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
        Sink& cur = sink();
        if (cur.owner == this && cur.buffer == buffer && cur.lock == lock && cur.cache == cache) return;
        flushThreadBarriers();
        cur = buffer && lock ? Sink{this, buffer, lock, cache} : Sink{nullptr, nullptr, nullptr, nullptr};
        Scratch& sc = scratch();
        sc.owner = buffer && lock ? this : nullptr;
        sc.n = 0;
    }
    void unbindBarrier() {
        flushThreadBarriers();
        sink() = Sink{nullptr, nullptr, nullptr, nullptr};
        Scratch& sc = scratch();
        sc.owner = nullptr;
        sc.n = 0;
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
        if (gate_.load(std::memory_order_seq_cst) != 0) {
            store(slot, value);
            return;
        }
        void* old = __atomic_load_n(&slot, __ATOMIC_RELAXED);
        __atomic_store_n(&slot, value, __ATOMIC_RELEASE);
        if (gate_.load(std::memory_order_seq_cst) == 0) return;
        if (bufferedBarrierReady()) recordBarrier(old, value);
        else {
            Hold hold(*this);
            if (phase_ == Phase::Mark) {
                shade(old); shade(value); barrierWrites_ += 2;
            }
        }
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
    value::Value loadValue(const value::Value* slot) const {
        return value::SlotAccess::load(slot);
    }
    void storeValue(value::Value* slot, value::Value next) {
        Hold hold(*this);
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
        {
            Hold hold(*this);
            if (phase_ == Phase::Idle) return true;
            if (phase_ == Phase::Mark) {
                markSomeLocked(budget);
                // 无调度器时（单测 step 循环）也要能收尾；有调度器时由 call 上 finishMark 走同一条路。
                if (work_.empty()) terminateWanted_.store(true, std::memory_order_release);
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
    // 协作推进显式回收；无调度器的测试/宿主路径也不申请执行门闩独占租约或停顿任务。
    void collect() {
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
        bool expected = false;
        if (!terminating_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) return;
        struct FlagGuard {
            std::atomic<bool>& flag;
            ~FlagGuard() { flag.store(false, std::memory_order_release); }
        } guard{terminating_};
        if (!terminateWanted_.load(std::memory_order_acquire)) return;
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
        s.pageMapBytes = pages_.tab.size() * sizeof(PageMap::Ent);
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
    uint64_t epoch() const { Hold hold(*this); return epoch_; }
    uint64_t publishedEpoch() const { return publishedEpoch_.load(std::memory_order_acquire); }
};
}  // namespace runtime

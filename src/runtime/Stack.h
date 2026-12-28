#pragma once
// 可搬迁的语言栈：地址空间预留、窗口提交/撤销提交、栈块复用、搬迁、
// 栈帧与栈映射、线程本地栈上下文，以及语言栈/系统栈边界查询。
#include "BlockPool.h"
#include "AsyncPreempt.h"
#include "Tsan.h"
#include <atomic>

namespace runtime {
// 连续的协程栈。
//
// 每块栈预留一段地址空间（reserved），只提交自栈顶起当前需要的一段窗口。
// 需要更多空间时先尽量**原地**把窗口往下扩（不复制、地址不变）；扩到预留上限
// 之后才**搬迁**：申请一块更大的栈、把用到的部分复制到新块顶部、沿 RBP 链修正
// 帧指针，然后在新栈上继续执行（见 Scheduler::relocateStack）。
//
// 搬迁之所以可行，是因为生成代码保证「栈地址只活一条指令」：
//   1. 局部变量的地址（alloca 的结果）在寄存器分配之前就被就地消解成
//      [rbp+off] 或紧邻的 lea（见 AllocaAddressFold），不会跨调用存活；
//   2. 局部变量的类型里没有指针，栈槽不可能存住另一个栈地址；
//   3. 唯一会把栈地址交给别人的地方，是「把栈上缓冲传给运行时」的少数几处，
//      它们只在调用期间有效，而搬迁只发生在生成代码的函数入口。
// 因此搬迁只需要修正帧指针链，不需要帧位图。
//
// 低端 928 字节是软件保护区（序言检查之前的余量）。
// 溢出靠序言里的比较，不给每块栈单独做 PROT_NONE 页。
// 系统调用和调度留在线程自己的栈（g0）上。挂起只保存语言栈指针。
// 语言栈要容纳大帧（如 sha256 压缩）+ stack_check/suspend 的 C++ 帧。
// 过小会在 cm_stack_check→suspendQuiet 路径上 SIGBUS（写到护页/TEXT），
// 因此起始值仍高于 suspend 路径的实测需求（约 1~2 KB）一个数量级。
constexpr size_t kStackMin = size_t(1) << 14;  // 16 KiB
constexpr size_t kStackGuard = 928;
// 单块栈的**预留**上限，也是原地扩窗的上限。超过它就要搬迁。
// 这个值同时决定了「运行时回调里（不能搬迁时）最多还能用多少栈」。
constexpr size_t kStackWindow = size_t(1) << 18;
// 增长路径自己（cm_function_enter → performGrow → 提交/复制）还要用的栈余量：
// 检查必须保证它和即将进入的帧都放得下，否则 Windows 上会在提交过程中踩到
// 尚未提交的页面。其他平台整段窗口都可写，多留一点没有代价。
// 入口检查留下的备用栈余量。异步信号落地区需要在当前 sp 以下放
// 512 字节的恢复块和调度桥帧，因此比旧协作路径的 2 KiB 更大；
// 不支持异步的回落平台仍用原来的 2 KiB，不增加它们的栈占用。
constexpr size_t kGrowReserve = CM_ASYNC_PREEMPT ? 8192 : 2048;
// 一次新语言入口至少要能装下 kStackMin 可用窗口、保护区和增长储备。
// 归还到机器缓存或栈池时不能缩到比它更小，否则下一次入口会立刻再次扩窗，
// 在支持撤销提交的平台上每个任务都要多一次 madvise/VirtualFree。
constexpr size_t kStackMinWindow = kStackMin + kStackGuard + kGrowReserve;
// 单栈硬上限：只用来在耗尽内存之前给出干净的致命错误。
constexpr size_t kStackMax = size_t(1) << 22;  // 4 MiB
// 空闲栈块的缓存数量。池与机器缓存都保留 kStackMinWindow，避免任务结束时
// 缩掉保护区和增长储备、下一个任务又立刻扩窗；超过缓存数量的块会被销毁并解除映射。
constexpr size_t kStackCacheBlocks = 8;
// 每台 M 自己保留少量已释放的栈。任务在 await 后恢复时会带着原有栈返回，
// 若机器只有一个槽位，这条恢复路径完成时会把栈反复交给全局栈池；多留几个
// 槽位可减少共享池锁竞争和映射抖动，尤其适合大量短生命周期任务。
constexpr size_t kMachineStackCache = 4;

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

struct StackBlock {
    uintptr_t lo = 0, hi = 0, guard = 0, initial = 0, mem = 0;
    // 预留的地址空间字节数。窗口永远不超过它；超过就要搬迁。
    size_t reserved = 0;
    bool fromArena = false;
    // next 只串空闲块。所有权链和退休链分开，避免和空闲链互相覆盖。
    StackBlock* next = nullptr;
    StackBlock* allNext = nullptr;
    StackBlock* retiredNext = nullptr;
};

// 语言栈池。每块栈预留 mem..hi 的地址空间，可写窗口是栈顶的 bytes 字节
// （lo..hi）；扩窗/收缩只移动 lo 与保护区，不复制内容；超过预留上限时
// 搬迁到新块（由 Scheduler::relocateStack 完成，旧块经 retire 延迟归还）。
struct StackPool {
    runtime::sync::SpinLock mu;
    StackBlock* free_ = nullptr;
    size_t freeBlocks_ = 0;
#if defined(__linux__)
    // Linux 的 vm.max_map_count 按 VMA 计数；每块语言栈单独 mmap 时，
    // 百万挂起任务会需要百万个映射。把 256 KiB 的初始栈从大块 arena
    // 切出来，可把映射数降到千级。释放时只 madvise 丢弃页面，arena
    // 本身复用到进程结束。
    struct Arena {
        uintptr_t base = 0;
        size_t bytes = 0;
        size_t used = 0;
        Arena* next = nullptr;
    };
    static constexpr size_t kArenaBytes = size_t(64) << 20;
    Arena* arenas_ = nullptr;
#endif
    // 全部还没销毁的块。增长路径（relocateStack → alloc/retire）跑在语言栈上，
    // 只留了 kGrowReserve。这里不能用会扩容的 vector：第一次扩容会进分配器和
    // 动态链接器，2048 字节放不下那一帧（linux-x64 的 gc_stack 单工人会 SIGSEGV）。
    StackBlock* all_ = nullptr;
    size_t allCount_ = 0;
    // 已经被搬迁掉的旧块。搬迁那一刻还在这块栈上执行，所以不能当场释放；
    // 由 drainRetired()（任务结束、或下一次搬迁）真正归还。
    StackBlock* retired_ = nullptr;
    // 绝大多数任务结束路径没有搬迁旧块；用一个原子提示避免每次 releaseStack
    // 都去抢池锁。真正的链表操作仍在 mu 下完成。
    std::atomic<bool> retiredPending_{false};

    static size_t roundReserved(size_t bytes) {
        size_t size = kStackWindow;
        while (size < bytes) size *= 2;
        return size;
    }
    // 把可写窗口设为栈顶的 bytes 字节。窗口锚在 hi 上：收缩时保留的是最靠上、
    // 也就是仍然活着的那部分栈。
    static void resizeWindow(StackBlock* block, size_t bytes) {
        if (bytes > block->reserved) bytes = block->reserved;
        if (bytes < kStackGuard) bytes = kStackGuard;
        size_t oldBytes = static_cast<size_t>(block->hi - block->lo);
        if (bytes > oldBytes &&
            !runtime::platform::commitStackMemory(
                reinterpret_cast<void*>(block->hi - bytes), bytes - oldBytes))
            throw std::bad_alloc();
        block->lo = block->hi - bytes;
        block->guard = block->lo + kStackGuard;
        if (bytes < oldBytes)
            runtime::platform::decommitStackMemory(
                reinterpret_cast<void*>(block->hi - oldBytes), oldBytes - bytes);
    }
    // 归还给池之前把窗口收回初始大小（任务结束、或者块要跨任务复用）。
    // keep 是保留窗口下限；机器缓存传 kStackMinWindow，池中空闲块用 kStackMin。
    static void normalize(StackBlock* block, size_t keep = kStackMin) {
        if (!block) return;
        if (keep < kStackMin) keep = kStackMin;
        size_t bytes = keep < block->reserved ? keep : block->reserved;
        resizeWindow(block, bytes);
        block->initial = bytes;
    }
    static StackBlock* create(size_t reserved) {
        void* mem = runtime::platform::reserveStackMemory(reserved);
        if (!mem) failStackCreate("a language stack");
        StackBlock* block = nullptr;
        try {
            block = new StackBlock;
        } catch (...) {
            runtime::platform::releaseStackMemory(mem, reserved);
            throw;
        }
        block->mem = reinterpret_cast<uintptr_t>(mem);
        block->hi = block->mem + reserved;
        block->lo = block->hi;  // 还没有提交任何窗口
        block->guard = block->lo;
        block->initial = 0;
        block->reserved = reserved;
        return block;
    }
    static std::mutex& arenaMutex() {
        static std::mutex mutex;
        return mutex;
    }
    StackBlock* createFromArena(size_t reserved) {
#if defined(__linux__)
        if (reserved != kStackWindow) return nullptr;
        void* mem = nullptr;
        {
            std::lock_guard<std::mutex> lock(arenaMutex());
            Arena* arena = arenas_;
            if (!arena || arena->used + reserved > arena->bytes) {
                void* base = runtime::platform::reserveStackMemory(kArenaBytes);
                if (!base) failStackCreate("a language stack");
                Arena* fresh = nullptr;
                try {
                    fresh = new Arena;
                } catch (...) {
                    runtime::platform::releaseStackMemory(base, kArenaBytes);
                    throw;
                }
                fresh->base = reinterpret_cast<uintptr_t>(base);
                fresh->bytes = kArenaBytes;
                fresh->next = arenas_;
                arenas_ = fresh;
                arena = fresh;
                runtime::platform::disableHugePagesForStackArena(base, kArenaBytes);
            }
            mem = reinterpret_cast<void*>(arena->base + arena->used);
            arena->used += reserved;
        }
        StackBlock* block = nullptr;
        try {
            block = new StackBlock;
        } catch (...) {
            return nullptr;
        }
        block->mem = reinterpret_cast<uintptr_t>(mem);
        block->hi = block->mem + reserved;
        block->lo = block->hi;
        block->guard = block->lo;
        block->initial = 0;
        block->reserved = reserved;
        block->fromArena = true;
        return block;
#else
        (void)reserved;
        return nullptr;
#endif
    }
    static void destroy(StackBlock* block) {
        if (!block) return;
        if (!block->fromArena)
            runtime::platform::releaseStackMemory(reinterpret_cast<void*>(block->mem), block->reserved);
        delete block;
    }
    // 借出一块至少有 bytes 字节可写窗口的栈。预留按 2 的幂对齐，便于复用。
    StackBlock* alloc(size_t bytes) {
        if (bytes < kStackGuard * 2) bytes = kStackGuard * 2;
        if (bytes > kStackMax) throw std::bad_alloc();
        const size_t reserved = roundReserved(bytes);
        StackBlock* block = nullptr;
        {
            std::lock_guard<runtime::sync::SpinLock> lock(mu);
            StackBlock* previous = nullptr;
            for (StackBlock* candidate = free_; candidate; candidate = candidate->next) {
                if (candidate->reserved < reserved) { previous = candidate; continue; }
                if (previous) previous->next = candidate->next;
                else free_ = candidate->next;
                candidate->next = nullptr;
                --freeBlocks_;
                block = candidate;
                break;
            }
        }
        const bool reused = block != nullptr;
        if (!block) {
#if defined(__linux__)
            if (reserved == kStackWindow) block = createFromArena(reserved);
#endif
            if (!block) block = create(reserved);
            try {
                std::lock_guard<runtime::sync::SpinLock> lock(mu);
                block->allNext = all_;
                all_ = block;
                ++allCount_;
            } catch (...) {
                destroy(block);
                throw;
            }
        }
        try {
            resizeWindow(block, bytes);
        } catch (...) {
            if (reused) {
                std::lock_guard<runtime::sync::SpinLock> lock(mu);
                block->next = free_;
                free_ = block;
                ++freeBlocks_;
            } else {
                {
                    std::lock_guard<runtime::sync::SpinLock> lock(mu);
                    for (StackBlock** link = &all_; *link; link = &(*link)->allNext) {
                        if (*link != block) continue;
                        *link = block->allNext;
                        block->allNext = nullptr;
                        --allCount_;
                        break;
                    }
                }
                destroy(block);
            }
            throw;
        }
        block->initial = bytes;
        return block;
    }
    // 旧块退休：现在还在它上面执行，等下一次 drainRetired() 再归还。
    void retire(StackBlock* block) {
        if (!block) return;
        std::lock_guard<runtime::sync::SpinLock> lock(mu);
        block->retiredNext = retired_;
        retired_ = block;
        retiredPending_.store(true, std::memory_order_release);
    }
    void drainRetired() {
        if (!retiredPending_.load(std::memory_order_acquire)) return;
        StackBlock* pending = nullptr;
        {
            std::lock_guard<runtime::sync::SpinLock> lock(mu);
            pending = retired_;
            retired_ = nullptr;
            retiredPending_.store(false, std::memory_order_release);
        }
        while (pending) {
            StackBlock* block = pending;
            pending = block->retiredNext;
            block->retiredNext = nullptr;
            release(block);
        }
    }
    void release(StackBlock* block) {
        if (!block) return;
        // 保留最小入口窗口，避免紧接着的任务再次扩窗；运行期超过该窗口的页
        // 仍会在这里收回。注意：arena 块不对整个 256 KiB slot 做 madvise。
        normalize(block, kStackMinWindow);
        std::lock_guard<runtime::sync::SpinLock> lock(mu);
        block->next = free_;
        free_ = block;
        if (++freeBlocks_ <= kStackCacheBlocks) return;
#if defined(__linux__)
        // arena 中的块必须留在 free_ 里复用；若在这里释放它，slot 会丢失，
        // 而且无法通过 munmap 单独归还。
        if (block->fromArena) return;
#endif
        // 缓存已满：把刚还回来的这块真正还给系统（它是最不常被复用的那块）。
        free_ = block->next;
        --freeBlocks_;
        block->next = nullptr;
        for (StackBlock** link = &all_; *link; link = &(*link)->allNext) {
            if (*link != block) continue;
            *link = block->allNext;
            block->allNext = nullptr;
            --allCount_;
            break;
        }
        destroy(block);
    }
    // 保留量按预留的地址空间计；live 是已借出的栈，free 是缓存着的空栈。
    struct Stats {
        size_t spans = 0, reservedBytes = 0, liveBytes = 0, freeBytes = 0;
    };
    Stats stats() {
        std::lock_guard<runtime::sync::SpinLock> lock(mu);
        Stats s;
        s.spans = allCount_;
        for (StackBlock* block = all_; block; block = block->allNext)
            s.reservedBytes += block->reserved;
        for (StackBlock* block = free_; block; block = block->next) s.freeBytes += block->reserved;
        s.liveBytes = s.reservedBytes > s.freeBytes ? s.reservedBytes - s.freeBytes : 0;
        return s;
    }
    ~StackPool() {
        while (all_) {
            StackBlock* block = all_;
            all_ = block->allNext;
            destroy(block);
        }
#if defined(__linux__)
        while (arenas_) {
            Arena* arena = arenas_;
            arenas_ = arena->next;
            runtime::platform::releaseStackMemory(reinterpret_cast<void*>(arena->base), arena->bytes);
            delete arena;
        }
#endif
    }
};

// 一个存活的语言帧。位图会被复制，这样帧所依托的栈块失效后仍然有效。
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
    uint8_t* values = nullptr;
    uint8_t inlineValues[32] = {};
    // 本轮标记读过这一帧则为 publishedEpoch，否则不能开始清扫。
    // 普通整数：慢路径用 malloc 得到帧，不跑构造函数。
    uint64_t markEpoch = 0;
    // values 位标在 meta 字：布局与堆上 CmVar / visitWords 一致为 {meta, payload}。
    value::Value taggedValue(uint32_t i) const {
        value::Value result;
        if (i + 1 >= nbits) return result;
        uintptr_t address = base + static_cast<uintptr_t>(i) * sizeof(uintptr_t);
        std::memcpy(&result.meta, reinterpret_cast<const void*>(address), 8);
        std::memcpy(&result.payload, reinterpret_cast<const void*>(address + 8), 8);
        return result;
    }
    bool valuebit(uint32_t i) const {
        return values && i < nbits && ((values[i / 8] >> (i % 8)) & 1);
    }
    bool ptrbit(uint32_t i) const {
        return bits && i < nbits && ((bits[i / 8] >> (i % 8)) & 1);
    }
};

// 栈映射：第 i 位置 1 表示 base+i*PtrSize 处的字保存指针。
// 位在字节内按小端排列；values 位表示该字起是 {meta,payload} 的 var。
struct StackMap {
    uintptr_t base = 0;
    uint32_t nbits = 0;
    const uint8_t* bits = nullptr;
    const uint8_t* values = nullptr;
    value::Value taggedValue(uint32_t i) const {
        value::Value result;
        if (i + 1 >= nbits) return result;
        uintptr_t address = base + static_cast<uintptr_t>(i) * sizeof(uintptr_t);
        std::memcpy(&result.meta, reinterpret_cast<const void*>(address), 8);
        std::memcpy(&result.payload, reinterpret_cast<const void*>(address + 8), 8);
        return result;
    }
    bool valuebit(uint32_t i) const {
        return values && i < nbits && ((values[i / 8] >> (i % 8)) & 1);
    }
    bool ptrbit(uint32_t i) const {
        return bits && i < nbits && ((bits[i / 8] >> (i % 8)) & 1);
    }
};

// 生成代码常驻的快速上下文（x86-64 上放在 R15）。
// 调用点异常检查只需要第一个字段，且裸汇编按偏移 0 读取，不能重排。
// 后面几项让 x86-64 函数入口跳板直接完成栈余量、pollEpoch 与预算检查：
// stackSlot 指向 Task::stack（栈块更换不需要改这里），pollEpochSlot 指向
// 原子 epoch 的存储，seenPollEpochSlot/enterBudgetSlot 指向任务自己的字段。
// 这样慢路径仍留在 C++ 实现里，快路径不再调用 cm_enter_probe。
struct LanguageFastContext {
    void** pendingSlot = nullptr;
    void* task = nullptr;
    void* stackSlot = nullptr;
    uint64_t* pollEpochSlot = nullptr;
    uint64_t* seenPollEpochSlot = nullptr;
    uint32_t* enterBudgetSlot = nullptr;
    // 入口栈检查的当前下限（已包含 kStackGuard + kGrowReserve）。
    // 取消请求会把它写成 UINTPTR_MAX，让原本只检查栈余量的快路径进入慢路径。
    // 直接存值而不是指针：x86-64 入口快路径少一次间接装载。
    uintptr_t entryLimit = ~uintptr_t(0);
    // 当前执行该任务的 StackThread。信号处理器不读 TLS，用它验证任务与栈。
    void* stackThread = nullptr;
};
static_assert(offsetof(LanguageFastContext, pendingSlot) == 0,
              "language context pending slot must be first");
static_assert(offsetof(LanguageFastContext, task) == 8,
              "language context task pointer offset changed");
static_assert(offsetof(LanguageFastContext, stackSlot) == 16,
              "language context stack slot offset changed");
static_assert(offsetof(LanguageFastContext, pollEpochSlot) == 24,
              "language context poll epoch offset changed");
static_assert(offsetof(LanguageFastContext, seenPollEpochSlot) == 32,
              "language context seen epoch offset changed");
static_assert(offsetof(LanguageFastContext, enterBudgetSlot) == 40,
              "language context enter budget offset changed");
static_assert(offsetof(LanguageFastContext, entryLimit) == 48,
              "language context entry limit offset changed");
static_assert(offsetof(LanguageFastContext, stackThread) == 56,
              "language context stack thread offset changed");

static_assert(offsetof(StackBlock, lo) == 0,
              "stack block lo must be first");

// 栈切换按固定偏移读取的字段。sp/fp/systemSp/heldSp 放在最前面，
// 使汇编不依赖该类型的其余部分。
struct StackThread {
    uintptr_t sp = 0, fp = 0;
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
    bool growFailed = false;
    std::exception_ptr failed;
    unsigned char onLanguage = 0;
    unsigned char hostActive = 0;
    unsigned char yieldKind = 0;
    // ---- 栈搬迁（扩容复制）----
    // 触发扩容的那次 cm_function_enter 的语言栈 sp（返回地址就在此处）
    // 与生成代码的帧指针。由入口跳板写入，performGrow 读取。
    uintptr_t growSp = 0;
    uintptr_t growFp = 0;
    uintptr_t growEntry = 0;
    // 本任务最外层生成帧的「调用者帧指针」，RBP 链遍历走到它就停。
    uintptr_t rootFp = 0;
    // >0：语言栈上压着不可搬迁的 C++ 帧（运行时回调进了生成代码）。
    unsigned pinned = 0;
    // 切到系统栈之前记下的语言帧指针。显式回收在系统栈上开始标记，
    // 不能用当时的帧指针去扫语言栈。
    uintptr_t gcWalkFp = 0;
    // 热路径缓存。任务可能换线程恢复，bindStack 必须重新装填。
    uintptr_t stackLimit = 0;
    void** pendingSlot = nullptr;
    std::atomic<uint8_t>* rootsDirty = nullptr;
    // 根扫描去重表。只在一个线程的一次根扫描内有效，代际号避免每次清零。
    // 同一个指针在一次扫描里重复出现时只交给 GC 着色一次；哈希冲突只会
    // 降低去重率，不会漏掉指针。
    static constexpr size_t kRootScanCache = 256;
    uintptr_t rootScanKeys[kRootScanCache] = {};
    uint32_t rootScanGens[kRootScanCache] = {};
    uint32_t rootScanGen = 0;
#if defined(_WIN32)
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
static_assert(offsetof(StackThread, systemSp) == 16, "stack switch systemSp");
static_assert(offsetof(StackThread, heldSp) == 24, "stack switch heldSp");

// 定义在 HeapTls.cpp，保证整进程一份。热路径读指针缓存，避开 StackThread 的 TLS 初始化守卫。
// 声明与定义使用相同的 initial-exec 模型；在支持它的 ELF 平台上，引用可直接
// 使用静态 TLS 偏移，避免每个 TU 按 general-dynamic 生成 TLS wrapper 调用。
// Darwin 不接受该模型，仍走 TLV wrapper；x86-64 生成代码的热路径已改用 R15 上下文，
// 这里的缓存只服务运行时内部、慢路径和尚未接入上下文寄存器的目标。
#if defined(__GNUC__) || defined(__clang__)
extern thread_local StackThread* stackThreadCache __attribute__((tls_model("initial-exec")));
#else
extern thread_local StackThread* stackThreadCache;
#endif
StackThread& stackThreadSlow();
// 任务可能在挂起点之后于另一个 OS 线程恢复。可能位于挂起/栈切换之后的
// 代码不能复用切换前算出的 TLS 地址，否则会读写到旧线程的 StackThread
// （Clang 会把 initial-exec TLS 地址提到切换前）。单独编译并禁止内联，
// 强制重读当前线程。
__attribute__((noinline)) StackThread& stackThreadAfterSwitch();
inline StackThread& stackThread() {
    StackThread* cached = stackThreadCache;
    if (cached) return *cached;
    return stackThreadSlow();
}
inline void refreshStackLimit(StackThread& thread) {
    thread.stackLimit = thread.stack ? thread.stack->lo + kStackGuard : 0;
}
inline bool languageStackAddress(const void* address) {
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
extern "C" {
void runtime_stack_grow(StackThread* thread);
StackThread* runtime_current_stack_thread();
// 搬迁之后回到生成代码：设置语言栈 sp/fp（arm64 另外用链接寄存器里的返回地址），
// 然后 ret/br。调用它的 C++ 帧都在旧栈上，随旧栈一起作废。
[[noreturn]] void cm_stack_relocated_return(void* sp, void* fp, void* entry);
#if !defined(RUNTIME_SKIP_STACK_HELPERS)
inline void runtime_stack_grow(StackThread* thread) {
    thread->grow(thread);
    if (thread->failed) {
        thread->growFailed = true;
        thread->failed = nullptr; // Release native error storage on g0.
    }
    captureSystemStackLimit(*thread);
}
// 由汇编在系统调用后调用；该系统调用可能已在另一个 OS 线程上恢复。
inline StackThread* runtime_current_stack_thread() {
    auto& thread = stackThread();
    captureSystemStackLimit(thread);
    return &thread;
}
#endif
}
}  // namespace runtime

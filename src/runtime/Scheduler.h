#pragma once
// G/M/P 调度器：任务控制块、本地运行队列、工作窃取、定时器、
// 事件轮询接入、阻塞网关、任务组与取消。
// PoolAlloc 先于调度器声明，其成员函数定义在本文件末尾。
//
// 文件内顺序：
//   控制动作与恢复状态（Action / ResumeStatus / Result）
//   原生栈回退（StackfulBody / submitStackful）
//   挂起、等待与安全点（suspend / waitPollQuiet / parkQuiet）
//   语言栈与帧发布（stackCheck / publishFrame / callGenerated / systemCall）
//   任务与调度资源（Task / RunQueue / Processor / Machine / PollShard）
//   调度循环、定时器与工作发布
//   提交入口、阻塞网关与宿主栈
//   关闭、统计与任务组
#include "Heap.h"
#include "HostStack.h"
#include "StackSwitch.h"
#include "Tsan.h"
#include <array>
#include <string>
#include <type_traits>

namespace runtime {
#if CM_ASYNC_PREEMPT
#if !defined(_WIN32)
template <class T>
inline uintptr_t threadHandleToUint(T value, std::true_type) {
    return static_cast<uintptr_t>(value);
}
template <class T>
inline uintptr_t threadHandleToUint(T value, std::false_type) {
    return reinterpret_cast<uintptr_t>(value);
}
template <class T>
inline T threadHandleFromUint(uintptr_t value, std::true_type) {
    return static_cast<T>(value);
}
template <class T>
inline T threadHandleFromUint(uintptr_t value, std::false_type) {
    return reinterpret_cast<T>(value);
}
#endif
inline uintptr_t asyncThreadHandle() {
#if defined(_WIN32)
    return static_cast<uintptr_t>(GetCurrentThreadId());
#else
    return threadHandleToUint(pthread_self(), std::is_integral<pthread_t>{});
#endif
}
#if !defined(_WIN32)
inline pthread_t asyncThreadHandleFromUint(uintptr_t value) {
    return threadHandleFromUint<pthread_t>(value, std::is_integral<pthread_t>{});
}
#endif
#endif
class Scheduler;
template<class T>
struct PoolAlloc {
    using value_type = T;
    std::shared_ptr<BlockPool> pool;
    Scheduler* scheduler = nullptr;
    PoolAlloc() = default;
    explicit PoolAlloc(std::shared_ptr<BlockPool> p, Scheduler* s = nullptr) : pool(std::move(p)), scheduler(s) {}
    template<class U> PoolAlloc(const PoolAlloc<U>& other) : pool(other.pool), scheduler(other.scheduler) {}
    template<class U> struct rebind { using other = PoolAlloc<U>; };
    T* allocate(size_t n);
    void deallocate(T* p, size_t n);
};
template<class T, class U>
bool operator==(const PoolAlloc<T>& a, const PoolAlloc<U>& b) { return a.pool == b.pool; }
template<class T, class U>
bool operator!=(const PoolAlloc<T>& a, const PoolAlloc<U>& b) { return !(a == b); }

// 编译器为每个含根的函数记一条。返回地址落在 [start, end) 里时，
// 帧底 = 帧指针 − frameSize，位图第 i 位对应帧底 + 8*i。
#if defined(__APPLE__)
#define CM_GC_FRAMES_ASM "_cm$gc$frames"
#define CM_GC_FRAME_COUNT_ASM "_cm$gc$frame_count"
#define CM_ASYNC_RANGES_ASM "_cm$async$funcs"
#define CM_ASYNC_RANGE_COUNT_ASM "_cm$async$func_count"
#define CM_GC_ROOTFUNCS_ASM "_cm$gc$rootfuncs"
#define CM_GC_ROOTFUNC_COUNT_ASM "_cm$gc$rootfunc_count"
#define CM_GC_STACKROOTS_ASM "_cm$gc$stackroots"
#define CM_GC_STACKROOT_COUNT_ASM "_cm$gc$stackroot_count"
#define CM_GC_PRECISE_FRAMES_ASM "_cm$gc$preciseframes"
#define CM_GC_PRECISE_FRAME_COUNT_ASM "_cm$gc$preciseframe_count"
#else
#define CM_GC_FRAMES_ASM "cm$gc$frames"
#define CM_GC_FRAME_COUNT_ASM "cm$gc$frame_count"
#define CM_ASYNC_RANGES_ASM "cm$async$funcs"
#define CM_ASYNC_RANGE_COUNT_ASM "cm$async$func_count"
#define CM_GC_ROOTFUNCS_ASM "cm$gc$rootfuncs"
#define CM_GC_ROOTFUNC_COUNT_ASM "cm$gc$rootfunc_count"
#define CM_GC_STACKROOTS_ASM "cm$gc$stackroots"
#define CM_GC_STACKROOT_COUNT_ASM "cm$gc$stackroot_count"
#define CM_GC_PRECISE_FRAMES_ASM "cm$gc$preciseframes"
#define CM_GC_PRECISE_FRAME_COUNT_ASM "cm$gc$preciseframe_count"
#endif
struct CmGcFrameInfo {
    uintptr_t start;
    uintptr_t end;
    uint32_t frameSize;
    uint32_t nbits;
    const uint8_t* bits;
    const uint8_t* values;
};
extern "C" {
extern const CmGcFrameInfo cm_gc_frames[] __asm__(CM_GC_FRAMES_ASM);
extern const uint32_t cm_gc_frame_count __asm__(CM_GC_FRAME_COUNT_ASM);
extern const CmAsyncRange cm_async_funcs[] __asm__(CM_ASYNC_RANGES_ASM);
extern const uint32_t cm_async_func_count __asm__(CM_ASYNC_RANGE_COUNT_ASM);
extern const CmGcRootFunc cm_gc_rootfuncs[] __asm__(CM_GC_ROOTFUNCS_ASM);
extern const uint32_t cm_gc_rootfunc_count __asm__(CM_GC_ROOTFUNC_COUNT_ASM);
extern const CmGcStackRootFunc cm_gc_stackroots[] __asm__(CM_GC_STACKROOTS_ASM);
extern const uint32_t cm_gc_stackroot_count __asm__(CM_GC_STACKROOT_COUNT_ASM);
extern const CmGcFrameInfo cm_gc_precise_frames[] __asm__(CM_GC_PRECISE_FRAMES_ASM);
extern const uint32_t cm_gc_precise_frame_count __asm__(CM_GC_PRECISE_FRAME_COUNT_ASM);
}

// 当前 PC 是否落在编译器生成的 C-- 函数体内。异步信号只在这些区间内落地；
// 运行时的 C++ 帧（可能持有堆/调度器锁）和宿主原生调用都不能打断。
inline const CmGcRootFunc* findGcRootFunc(uintptr_t pc);
inline bool gcRootRegisterMask(uintptr_t pc, uint32_t& mask);
inline bool isAsyncSafePc(uintptr_t pc) {
    const uint32_t n = cm_async_func_count;
    if (!n || !pc) return false;
    uint32_t lo = 0, hi = n;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        if (cm_async_funcs[mid].end <= pc) lo = mid + 1;
        else hi = mid;
    }
    if (lo == n || pc < cm_async_funcs[lo].start) return false;
    if (pc >= cm_async_funcs[lo].end) return false;
    // 有逐 PC 根表的函数只接受根点所在的 PC（原始 MIR 指令展开的第一条
    // MC 指令）。序言、尾声、溢出访存和展开中间地址不再作为异步停点；
    // 旧目标文件没有根表时保留纯区间兼容行为。
    if (findGcRootFunc(pc)) {
        uint32_t mask = 0;
        if (!gcRootRegisterMask(pc, mask)) return false;
    }
    return true;
}

inline const CmGcRootFunc* findGcRootFunc(uintptr_t pc) {
    const uint32_t n = cm_gc_rootfunc_count;
    if (!n || !pc) return nullptr;
    uint32_t lo = 0;
    uint32_t hi = n;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        if (cm_gc_rootfuncs[mid].start <= pc) lo = mid + 1;
        else hi = mid;
    }
    if (!lo) return nullptr;
    const CmGcRootFunc* func = &cm_gc_rootfuncs[lo - 1];
    if (pc < func->start || pc >= func->end) return nullptr;
    return func;
}

// 查当前 PC 的精确寄存器根掩码。查不到时返回 false，调用方继续走旧的
// 全寄存器保守扫描；这样 prologue/epilogue、展开中间地址和旧目标文件都安全。
inline bool gcRootRegisterMask(uintptr_t pc, uint32_t& mask) {
    const CmGcRootFunc* func = findGcRootFunc(pc);
    if (!func || !func->points || func->count == 0) return false;
    const uint64_t offset = static_cast<uint64_t>(pc - func->start);
    uint64_t lo = 0;
    uint64_t hi = func->count;
    while (lo < hi) {
        const uint64_t mid = lo + (hi - lo) / 2;
        if (func->points[mid * 2] < offset) lo = mid + 1;
        else hi = mid;
    }
    if (lo == func->count || func->points[lo * 2] != offset) return false;
    mask = func->points[lo * 2 + 1];
    return true;
}

inline const CmGcStackRootFunc* findGcStackRootTable(const CmGcRootFunc* func) {
    if (!func || !cm_gc_stackroot_count) return nullptr;
    uint32_t lo = 0;
    uint32_t hi = cm_gc_stackroot_count;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        if (cm_gc_stackroots[mid].start < func->start) lo = mid + 1;
        else hi = mid;
    }
    if (lo == cm_gc_stackroot_count ||
        cm_gc_stackroots[lo].start != func->start)
        return nullptr;
    return &cm_gc_stackroots[lo];
}

// 指针型函数的 RA 溢出槽不再静态标进 cm$gc$preciseframes；这里按当前帧的
// 精确根点、或调用者帧的调用根点，只扫描逐 PC 仍存活的 AS1 指针溢出槽。
// 调用者的 return PC 可能恰好等于下一条指令起点，所以必须用严格小于
// return PC 的最后一个根点，不能用下一个根点（值可能在调用后立刻重载进
// 寄存器）。找不到这样的根点或偏移越界时返回 false，回退整栈保守扫描。
template <class Visit>
inline bool visitPreciseSpillRoots(uintptr_t pc, bool current, uintptr_t fp,
                                   uintptr_t lo, uintptr_t hi, Visit&& visit) {
    const CmGcRootFunc* func = findGcRootFunc(pc);
    if (!func) return true;
    if (!func->points || func->count == 0) return false;
    const uint64_t offset = static_cast<uint64_t>(pc - func->start);
    uint64_t low = 0;
    uint64_t high = func->count;
    while (low < high) {
        const uint64_t mid = low + (high - low) / 2;
        const uint64_t point = func->points[mid * 2];
        if (point < offset || (current && point == offset)) low = mid + 1;
        else high = mid;
    }
    if (low == 0) return false;
    const uint64_t pointOffset = func->points[(low - 1) * 2];
    if (current && pointOffset != offset) return false;

    const CmGcStackRootFunc* table = findGcStackRootTable(func);
    if (!table) return true;
    if (!table->points || table->count == 0) return true;
    uint64_t pointLow = 0;
    uint64_t pointHigh = table->count;
    while (pointLow < pointHigh) {
        const uint64_t mid = pointLow + (pointHigh - pointLow) / 2;
        const uint32_t* point = table->points + mid * 3;
        if (point[0] < pointOffset) pointLow = mid + 1;
        else pointHigh = mid;
    }
    if (pointLow == table->count) return true;
    const uint32_t* point = table->points + pointLow * 3;
    if (point[0] != pointOffset) return true;
    if (!table->offsets) return false;
    const uint32_t index = point[1];
    const uint32_t count = point[2];
    for (uint32_t i = 0; i < count; ++i) {
        const int32_t rel = table->offsets[index + i];
        const uintptr_t addr = fp + static_cast<intptr_t>(rel);
        if (addr < lo || addr > hi || hi - addr < sizeof(uintptr_t))
            return false;
        uintptr_t value = 0;
        std::memcpy(&value, reinterpret_cast<const void*>(addr), sizeof(value));
        if (value) visit(value);
    }
    return true;
}

#if CM_ASYNC_PREEMPT
// 实现在 runtime_async_entry.cpp。独立运行时的测试目标也编译该文件。
bool installAsyncPreemptSignal();
void* asyncPreemptThreadPrepare(bool& ready);
void asyncPreemptThreadCleanup(void* handle);
#endif

inline const CmGcFrameInfo* findGcFrame(uintptr_t pc) {
    const uint32_t n = cm_gc_frame_count;
    if (!n || !pc) return nullptr;
    uint32_t lo = 0;
    uint32_t hi = n;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        if (cm_gc_frames[mid].start <= pc) lo = mid + 1;
        else hi = mid;
    }
    if (!lo) return nullptr;
    const CmGcFrameInfo* info = &cm_gc_frames[lo - 1];
    if (pc < info->start || pc >= info->end) return nullptr;
    return info;
}

inline const CmGcFrameInfo* findPreciseFrame(uintptr_t pc) {
    const uint32_t n = cm_gc_precise_frame_count;
    if (!n || !pc) return nullptr;
    uint32_t lo = 0;
    uint32_t hi = n;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        if (cm_gc_precise_frames[mid].start <= pc) lo = mid + 1;
        else hi = mid;
    }
    if (!lo) return nullptr;
    const CmGcFrameInfo* info = &cm_gc_precise_frames[lo - 1];
    if (pc < info->start || pc >= info->end) return nullptr;
    return info;
}

// 从 fp 顺着保存的帧指针往上走。
// 某一帧的返回地址写在它的子帧里：子帧的 [fp+8] 落在这一帧的函数范围内。
// 起点是运行时自己的帧，所以第一帧不查表。不认识的地址（C++ 帧）跳过。
// 只读 [lo, hi) 里的字。调用方必须保证这条栈此刻没有人在跑。
template <class Visit>
CM_NO_RAW_STACK_ASAN inline void visitLanguageStack(uintptr_t fp, uintptr_t lo, uintptr_t hi, Visit&& visit) {
#if defined(_WIN32) && !defined(__aarch64__)
    // Windows x64 上 Clang/GCC 的 C++ 帧在保存被调用者寄存器时，RBP 并不在
    // 「[rbp] 是保存的调用者 RBP、[rbp+8] 是返回地址」的位置；从运行时
    // C++ 帧沿 RBP 链走不到生成代码帧。生成代码帧的根都在当前帧指针
    // 之上，因此在 Windows x64 上保守扫描 [fp, hi) 作为根发现手段。这里只
    // 面向当前语言栈，不包含系统栈；代价是可能多保留已脱离的旧值。
    // Windows ARM64 使用 AAPCS64 的 x29 帧链，可以走精确帧图，不能走这里
    // 的保守扫描，否则已脱离的栈槽会延长对象寿命（弱引用终结器回归）。
    if (fp < lo || fp + 16 > hi) return;
    uintptr_t p = fp & ~uintptr_t(sizeof(uintptr_t) - 1);
    for (; p + sizeof(uintptr_t) <= hi; p += sizeof(uintptr_t)) {
        uintptr_t value = 0;
        std::memcpy(&value, reinterpret_cast<const void*>(p), sizeof(value));
        if (value) visit(value);
    }
    return;
#endif
    uintptr_t pc = 0;
    int guard = 0;
    while (fp >= lo && fp + 16 <= hi && (fp % sizeof(uintptr_t)) == 0 && guard++ < 100000) {
        if (pc) {
            if (const CmGcFrameInfo* info = findGcFrame(pc)) {
                if (info->nbits && info->frameSize >= 8 &&
                    (info->frameSize % sizeof(uintptr_t)) == 0 &&
                    info->frameSize <= fp - lo) {
                    StackMap map;
                    map.base = fp - info->frameSize;
                    map.nbits = info->nbits;
                    map.bits = info->bits;
                    map.values = info->values;
                    for (uint32_t i = 0; i < map.nbits; ++i) {
                        if (!map.ptrbit(i) && !map.valuebit(i)) continue;
                        const uintptr_t addr = map.base + static_cast<uintptr_t>(i) * sizeof(uintptr_t);
                        if (addr < lo || addr + sizeof(uintptr_t) > hi) continue;
                        uintptr_t value = 0;
                        if (map.valuebit(i))
                            value = reinterpret_cast<uintptr_t>(map.taggedValue(i).reference());
                        else
                            std::memcpy(&value, reinterpret_cast<const void*>(addr), sizeof(value));
                        if (value) visit(value);
                    }
                }
            }
        }
        uintptr_t next = 0;
        uintptr_t ret = 0;
        std::memcpy(&next, reinterpret_cast<const void*>(fp), sizeof(next));
        std::memcpy(&ret, reinterpret_cast<const void*>(fp + 8), sizeof(ret));
        if (next <= fp) break;
        fp = next;
        pc = ret;
    }
}

template <class Visit>
inline bool visitPreciseFrame(uintptr_t fp, const CmGcFrameInfo* info,
                              uintptr_t lo, uintptr_t hi, Visit&& visit) {
    if (!info || info->nbits == 0) return true;
    if (!info->bits || info->frameSize < 8 ||
        (info->frameSize % sizeof(uintptr_t)) != 0 ||
        info->nbits > info->frameSize / sizeof(uintptr_t))
        return false;
    if (info->frameSize > fp - lo) return false;
    const uintptr_t base = fp - info->frameSize;
    if (base < lo ||
        base + static_cast<uintptr_t>(info->nbits) * sizeof(uintptr_t) > hi)
        return false;
    StackMap map;
    map.base = base;
    map.nbits = info->nbits;
    map.bits = info->bits;
    map.values = info->values;
    for (uint32_t i = 0; i < map.nbits; ++i) {
        if (!map.ptrbit(i) && !map.valuebit(i)) continue;
        const uintptr_t addr =
            map.base + static_cast<uintptr_t>(i) * sizeof(uintptr_t);
        uintptr_t value = 0;
        if (map.valuebit(i))
            value = reinterpret_cast<uintptr_t>(map.taggedValue(i).reference());
        else
            std::memcpy(&value, reinterpret_cast<const void*>(addr), sizeof(value));
        if (value) visit(value);
    }
    return true;
}

inline uint32_t beginRootScan(StackThread& thread) {
    uint32_t gen = ++thread.rootScanGen;
    if (!gen) {
        std::memset(thread.rootScanGens, 0, sizeof(thread.rootScanGens));
        gen = thread.rootScanGen = 1;
    }
    return gen;
}

// 同一个根指针可能同时出现在分配临时根、局部变量和链表头里；一次根扫描
// 只需要把它交给 GC 一次。表按指针直接映射，命中要求键和代际都相等。
inline bool rootScanSeen(StackThread& thread, uint32_t gen, uintptr_t value) {
    const uint64_t hash = static_cast<uint64_t>(value) * 0x9e3779b97f4a7c15ULL;
    const size_t idx = static_cast<size_t>(hash >> 56) & (StackThread::kRootScanCache - 1);
    if (thread.rootScanGens[idx] == gen && thread.rootScanKeys[idx] == value) return true;
    thread.rootScanKeys[idx] = value;
    thread.rootScanGens[idx] = gen;
    return false;
}

inline void shadeLanguageStack(Heap* heap, uintptr_t fp, uintptr_t lo, uintptr_t hi) {
    if (!heap) return;
    StackThread& thread = stackThread();
    const uint32_t gen = beginRootScan(thread);
    void* batch[64];
    size_t count = 0;
    auto flush = [&] {
        if (!count) return;
        heap->shadeStackBatch(batch, count);
        count = 0;
    };
    visitLanguageStack(fp, lo, hi, [&](uintptr_t value) {
        if (rootScanSeen(thread, gen, value)) return;
        batch[count++] = reinterpret_cast<void*>(value);
        if (count == 64) flush();
    });
    flush();
}

// G/M/P 调度器。语言续体只在其 M 持有 P 时运行。
// 本地运行队列、全局队列与半队列窃取共同分担工作。
// 原生调用会释放 P，使其他 M 能继续运行；调用者
// 在续体返回调度循环之前重新获取一个 P。
// CMINUS_MAIN_EXCLUSIVE=1 时，调用 runExclusive 的线程只执行 main。
class Scheduler {
public:
    struct Task;
    struct PollDesc;
    using Handle = std::shared_ptr<Task>;
    struct Action {
        enum Kind { Done, Ready, Sleep, Await, AwaitRaw, Poll, Park, EnterLanguage, Failed, Preempted } kind;
        // Sleep 用 delay，AwaitRaw 复用同一 8 字节放裸 Task*；不增加 Action 大小。
        union DelayOrRaw {
            std::chrono::milliseconds delay;
            Task* raw;
            DelayOrRaw() : delay(0) {}
            DelayOrRaw(Task* task) : raw(task) {}
            template<class Rep, class Period>
            DelayOrRaw(std::chrono::duration<Rep, Period> value)
                : delay(std::chrono::duration_cast<std::chrono::milliseconds>(value)) {}
        };
        DelayOrRaw delayOrRaw;
        Handle dependency;
        int fd = -1;
        short events = 0;
        PollDesc* pollDesc = nullptr;
        int64_t deadlineNs = 0;
        std::unique_ptr<std::function<void(std::function<void()>)>> registerWake;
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
            return std::move(next);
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
                ensureSelfWeak(task);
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
                stackfulActive_.push_back(task->selfWeak);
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
        if (auto* task = static_cast<Task*>(stackThreadAfterSwitch().task)) task->lastResume = status;
    }
    static ResumeStatus lastResumeStatus() {
        auto* task = static_cast<Task*>(stackThreadAfterSwitch().task);
        return task ? task->lastResume : ResumeStatus::InvalidContext;
    }
    static bool waitPollQuiet(PollDesc* pd, short events, int64_t deadlineNs);
    static bool waitPollQuietFallback(PollDesc* pd, short events, int64_t deadlineNs);
    static bool safepointQuiet(bool asynchronous = false, bool deliverCancellation = true);
    // 标记期间把当前协程已发布的帧画进根。没有标记时直接返回。
    static void noteCurrentFrames();
    // safepoint.md I7：栈上根可见写之后置脏；下一次发布（cm_gc_point / 协作扫帧）清脏。
    static void markStackRootsDirty();
    // 安全点发布：重扫当前任务帧链并清脏（阶段 1：整帧位图等价于 CmStatepointDesc）。
    static void publishCurrentStatepoint();
    // 函数入口的 GC 协作：读帧；若标记已可收尾则尝试 finishMark。
    // 栈操作由 checkpointGate 另行处理；GC 收尾不依赖全局停顿或循环里的 Poll。
    static void cooperateGcAtCall();
    // 无 stack_check 的入口（如 cancel_enter）用来放下共享租约。
    static void checkpointGateIfNeeded();
    // 函数入口：时间片用完则让出。纯计算且不再进入函数的代码不会走到这里。
    static void yieldIfSliceExpired();
    // 正在跑的协程必须自己读过本轮的帧；已经停住的帧在这里补读。
    bool rootsReadyForSweep();
    // 按帧协作的整堆回收：不开 STW 扫栈；跑着的 G 在 call 上交帧，停住的帧此处代读。
    void collect();
    // 若标记已可收尾且帧已齐，推进 finishMark（调度循环与 call 共用）。
    void tryFinishMark();
    template <class RegisterFn>
    static bool parkQuiet(RegisterFn&& reg);
    static bool stackCheckLanguage(size_t frameBytes, StackMap map = {});
    static uint64_t currentTaskKey() {
        return reinterpret_cast<uint64_t>(stackThreadAfterSwitch().task);
    }
    static void setCurrentTaskContext(void* ctx) {
        if (auto* task = static_cast<Task*>(stackThreadAfterSwitch().task)) task->userContext = ctx;
    }
    static void setCurrentPendingSlot(void** slot) {
        StackThread& thread = stackThreadAfterSwitch();
        thread.pendingSlot = slot;
        if (auto* task = static_cast<Task*>(thread.task)) {
            task->pendingSlot = slot;
            task->fastContext.pendingSlot = slot;
        }
    }
    static void* currentTaskContext() {
        auto* task = static_cast<Task*>(stackThreadAfterSwitch().task);
        return task ? task->userContext : nullptr;
    }
    static void pushCancelShield() {
        if (auto* task = static_cast<Task*>(stackThreadAfterSwitch().task))
            task->cancelShield.fetch_add(1, std::memory_order_acq_rel);
    }
    static void popCancelShield() {
        if (auto* task = static_cast<Task*>(stackThreadAfterSwitch().task)) {
            task->cancelShield.fetch_sub(1, std::memory_order_acq_rel);
            if (task->cancelledNow()) task->owner->notifyTask(task);
        }
    }
    static bool currentTaskCancelledNow() {
        auto* task = static_cast<Task*>(stackThreadAfterSwitch().task);
        return task && task->cancelledNow();
    }
    // 为编译后的语言代码发布帧：帧的指针字
    // 在 unpublishFrame 之前都是精确的 GC 根。映射为空或
    // 本线程未绑定调度器时返回 null。
    static StackFrame* publishFrame(StackMap map) {
        StackThread& thread = stackThreadAfterSwitch();
        if (!thread.scheduler) return nullptr;
        return static_cast<Scheduler*>(thread.scheduler)->pushFrame(map);
    }
    static void unpublishFrame(StackFrame* frame) {
        if (!frame) return;
        StackThread& thread = stackThreadAfterSwitch();
        if (!thread.scheduler) return;
        static_cast<Scheduler*>(thread.scheduler)->popFrame(frame);
    }
    static StackFrame* publishFrameFast(uintptr_t base, uint32_t nbits, const uint8_t* bits, const uint8_t* values = nullptr);
    static StackFrame* publishFrameSlow(Scheduler* scheduler, uintptr_t base, uint32_t nbits, const uint8_t* bits, const uint8_t* values = nullptr);
    static void refillFramePool(Task* task);
    static StackFrame* takeFrameSlot(Task* task);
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
        action.delayOrRaw.delay = timeout;
        return suspend(std::move(action));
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
        uint16_t shard = 0; // 登记在哪一条内核队列上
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
            shard = 0;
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

    // fast C ABI 任务按提交 worker 分片登记；通用/宿主任务落在独立分片。
    static constexpr size_t kLiveWorkerShards = 16;
    static constexpr size_t kLiveGlobalShard = kLiveWorkerShards;
    static constexpr size_t kLiveShardCount = kLiveWorkerShards + 1;
    struct Task {
        enum State { Queued, Running, Waiting, Completed };
        enum AsyncRequest : uint32_t { AsyncGcPublish = 1, AsyncYield = 2 };
        static_assert(sizeof(std::atomic<uint64_t>) == sizeof(uint64_t),
                      "entry shim reads pollEpoch as a 64-bit word");
        Task() {
            fastContext.task = this;
            // 入口跳板直接读这些指针。Task 不会被移动，成员地址稳定；栈块
            // 本身可以更换，所以保存的是 Task::stack 的地址而不是栈块地址。
            // x86-64 上普通 64 位装载 pollEpoch 即满足 acquire。
            fastContext.stackSlot = &stack;
            fastContext.pollEpochSlot = reinterpret_cast<uint64_t*>(&pollEpoch);
            fastContext.seenPollEpochSlot = &seenPollEpoch;
            fastContext.enterBudgetSlot = &enterBudget;
        }
        std::atomic<bool> capacityPending{false};
        std::atomic<void*> boundMachine{nullptr};
        // TSan 把每条语言栈当成独立 fiber。任务结束或析构时释放。
        void* tsanFiber = nullptr;
        // 为真时只在 boundMachine 上恢复。别的 M 拿到它时交回那台机器的 pinned 队列。
        bool exclusive = false;
        std::atomic<uint64_t> pollEpoch{1};
        // 入口快路径：上次处理过的 pollEpoch，以及还能跳过多少次交帧/让出。
        // 只由正在跑这个任务的工人写。取消和独占门闩会抬 pollEpoch，下一次入口走慢路径。
        uint64_t seenPollEpoch = 0;
        uint32_t enterBudget = 0;
        // 异步占用的信息。请求位由监控线程写，落地区清掉；
        // asyncStopped 只在任务已停住、GC 可整栈扫描时置位。
        std::atomic<uint32_t> asyncRequests{0};
        std::atomic<bool> asyncStopped{false};
        // Async register snapshot is only needed while the task is running or
        // parked at an async safepoint. Keeping it in a per-machine recycled
        // context removes 416 bytes from every live Task control block.
        CmAsyncContext* asyncContext = nullptr;
        void refreshEntryLimit() {
            if (cancelled.load(std::memory_order_acquire) || !stack) {
                __atomic_store_n(&fastContext.entryLimit, ~uintptr_t(0),
                                 __ATOMIC_RELEASE);
                return;
            }
            const uintptr_t normal =
                stack->lo + static_cast<uintptr_t>(kStackGuard + kGrowReserve);
            __atomic_store_n(&fastContext.entryLimit, normal, __ATOMIC_RELEASE);
            // refresh 可能和 requestCancel 并发：最后再读一次取消状态，
            // 保证取消标记不会被这里刚写的正常值覆盖。
            if (cancelled.load(std::memory_order_acquire))
                __atomic_store_n(&fastContext.entryLimit, ~uintptr_t(0),
                                 __ATOMIC_RELEASE);
        }
        // 指向当前 TaskCtx 的 pending 异常指针。由 C ABI 在绑定任务上下文时写入。
        void** pendingSlot = nullptr;
        // 生成代码的常驻上下文（x86-64 放在 R15）。入口探针和调用点检查
        // 直接读它，省掉每次进入函数都查 TLS。
        LanguageFastContext fastContext;
        Task* inboxNext = nullptr;
        Scheduler* owner = nullptr;
        // 标量 fast path 会把 TaskCtx 和 Task 放进同一个分配块，不能只靠
        // enable_shared_from_this 初始化自句柄，因此显式保存弱自引用。
        std::weak_ptr<Task> selfWeak;
        Handle selfHandle() const { return selfWeak.lock(); }
        // 标量 fast path 直接使用裸函数指针，避开 std::function 的构造与
        // 间接调用；resume/completion 共用任务上下文。
        Action (*fastResume)(void*) = nullptr;
        void (*fastCompleted)(void*, std::exception_ptr, bool) = nullptr;
        void* fastCtx = nullptr;
        // 通用任务才需要的 std::function 存储；fast 任务不构造也不析构它。
        struct Callbacks {
            Continuation resume;
            std::unique_ptr<std::function<void()>> cleanup;
            std::function<void(std::exception_ptr, bool)> completed;
        };
        std::unique_ptr<Callbacks> callbacks;
        Action invokeResume() {
            if (fastResume) return fastResume(fastCtx);
            if (!callbacks) throw std::bad_function_call();
            return callbacks->resume();
        }
        void invokeCompleted(std::exception_ptr error, bool cancelled) {
            if (fastCompleted) fastCompleted(fastCtx, error, cancelled);
            else if (callbacks && callbacks->completed) callbacks->completed(error, cancelled);
        }
        struct Waiter { std::weak_ptr<Task> task; uint64_t generation; };
        // 绝大多数任务只有一个等待者；首个等待者内联，只有并发多等待者才
        // 分配溢出向量。隐式 group 等待不经过这里。
        Waiter inlineWaiter;
        bool inlineWaiterLive = false;
        std::unique_ptr<std::vector<Waiter>> waiterOverflow;
        // waitLock 保护 inlineWaiter/waiterOverflow、waitGeneration 以及
        // Waiting 状态的发布。
        // waiter 列表按依赖项分锁；扫描 waiter 时只短暂嵌套等待者的锁。
        sync::SpinLock waitLock;
        uint64_t waitGeneration = 0;
        std::atomic<unsigned> state{Queued};
        std::atomic<bool> cancelled{false};
        std::atomic<unsigned> cancelShield{0};
        void* userContext = nullptr;
        void requestCancel(std::memory_order order = std::memory_order_release) {
            cancelled.store(true, order);
            __atomic_store_n(&fastContext.entryLimit, ~uintptr_t(0),
                             __ATOMIC_RELEASE);
            if (owner) owner->notifyTask(this);
            else pollEpoch.fetch_add(1, std::memory_order_release);
        }
        bool cancelledNow() const {
            return cancelled.load(std::memory_order_acquire) &&
                   cancelShield.load(std::memory_order_acquire) == 0;
        }
        // 宿主 join() 只等待自己指定的任务；与 await 的 waiters 分开统计，
        // 任务完成时不必为无关的 join 广播调度器条件变量。
        std::atomic<size_t> joinWaiters{0};
        std::exception_ptr error;
        std::atomic<bool> done{false};
        uint8_t liveShard = static_cast<uint8_t>(kLiveGlobalShard);
        size_t liveIndex = 0;
        Task* retiredNext = nullptr;
        StackBlock* stack = nullptr;
        std::atomic<StackFrame*> stackFrames{nullptr};
        // execute 与外部停栈扫描的互斥状态。编码在一格 int 里：
        //   > 0  执行深度（execute 可重入：续体里可能再次进入调度）
        //   == 0 无人持有
        //   < 0  扫描者独占（恒为 -1）
        // 用无锁状态机代替 recursive_mutex：后者要维护 owner 与递归深度，
        // 每次调度多付 25~45 ns。
        std::atomic<int> frameScanState{0};
        std::atomic<uint64_t> frameScanEpoch{0};
        // safepoint.md I7：发布后若又改动了根可见栈槽，本代发布失效，必须重发布。
        std::atomic<uint8_t> rootsDirty{0};
        HostBlock* host = nullptr;
        uintptr_t hostSp = 0;
        bool parked = false;
        bool searching = false;
        Action parkedAction{Action::Done};
        void* savedSystemSp = nullptr;
        uintptr_t savedHeldSp = 0;
        uintptr_t savedFp = 0;
        // 挂起时的帧指针。别的线程只在任务停住时从这里往上扫。
        uintptr_t scanFp = 0;
        unsigned char savedHost = 0;
        unsigned char savedOnLanguage = 0;
        ExecutionGate* savedGate = nullptr;
        size_t savedGateReads = 0;
        std::atomic<PollDesc*> pollDesc{nullptr};
        // 在 timers_ 里的位置。multimap 是节点式的，迭代器只在被 erase 时失效，
        // 所以取消一个 sleep 是 O(log n) 而不是线性扫描（10 万挂起任务时差 5 个数量级）。
        std::multimap<int64_t, Task*>::iterator timerIt{};
        bool timerArmed = false;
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
        // 生成代码不再在函数入口发布 GC 帧（位图随返回地址查表）。仍显式
        // 调用 cm_frame_push 的外部调用者使用 frameFree 池，首次使用时批量
        // 分配；因此任务控制块不再内嵌一块 StackFrame。
        StackFrame* frameFree = nullptr;
        ~Task() {
            tsanDestroyFiber(tsanFiber);
            freeFramePool();
            delete asyncContext;
        }
        void freeFramePool() {
            StackFrame* pooled = frameFree;
            frameFree = nullptr;
            while (pooled) {
                StackFrame* next = pooled->parent;
                if (pooled->fromInline == 2) std::free(pooled);
                pooled = next;
            }
            for (StackFrame* live = stackFrames.exchange(nullptr, std::memory_order_acq_rel); live;) {
                StackFrame* next = live->parent;
                if (live->fromInline == 2) std::free(live);
                live = next;
            }
        }
    };
    struct LiveShard {
        alignas(64) sync::SpinLock lock;
        std::vector<Handle> tasks;
        std::atomic<Task*> retired{nullptr};
    };
    // 异步信号落地区（runtime_async_entry.cpp）调用：把任务从信号上下文
    // 安全地送入调度器；x86-64 恢复前把寄存器快照写入栈上的恢复块。
    static void asyncPreemptHook();
#if defined(__x86_64__)
    static void prepareAsyncRestore();
#endif
    // 信号处理器只读验证：当前执行线程确实属于这个任务（不取锁）。
    static bool asyncSignalContextMatches(const Task* task, const StackThread* thread);
    // 运行时回调期间禁止搬栈：语言栈上还有 C++ 帧，它们里面的局部指针
    // 无法在复制之后修正。
    struct PinnedFrames {
        explicit PinnedFrames(StackThread& t) : thread(t) { ++thread.pinned; }
        ~PinnedFrames() { --thread.pinned; }
        PinnedFrames(const PinnedFrames&) = delete;
        PinnedFrames& operator=(const PinnedFrames&) = delete;
        StackThread& thread;
    };
    static bool validSuspendAction(const Action& action, const Task* task) {
        switch (action.kind) {
        case Action::Ready: case Action::Preempted: return true;
        case Action::Sleep: return action.delayOrRaw.delay.count() >= 0;
        case Action::Await:
            return task && action.dependency && action.dependency.get() != task &&
                   action.dependency->owner == task->owner;
        case Action::AwaitRaw: {
            Task* dependency = action.delayOrRaw.raw;
            return task && dependency && dependency != task &&
                   dependency->owner == task->owner;
        }
        case Action::Poll: return action.pollDesc || action.fd >= 0;
        case Action::Park: return action.registerWake != nullptr;
        default: return false;
        }
    }
    // 对应 Stack.h 的 kStackMin / kStackGuard / kStackMax。initial 是该
    // 协程出生时的大小；bytes() 是扩容之后它所占的块。
    enum : size_t { stackMin = kStackMin, stackGuard = kStackGuard, stackMax = kStackMax };
    struct StackSpan {
        uintptr_t lo, hi, guard, initial;
        size_t bytes() const { return static_cast<size_t>(hi - lo); }
    };
    static StackSpan currentStack() {
        StackBlock* block = stackThreadAfterSwitch().stack;
        if (!block) return StackSpan{};
        return StackSpan{block->lo, block->hi, block->guard, block->initial};
    }
    // 当 frameBytes 会越过保护区时，把可写窗口向下扩大。
    // 窗口锚在同一个 hi 上，地址不变，所以 sp、已发布帧的 base、任务保存的
    // sp/fp 全部继续有效 —— 不需要重定位，也不需要全局停顿。
    // map 参数保留给调用方（旧实现用来描述要搬迁的字），现在不再需要。
    static bool growStack(size_t frameBytes, StackMap map = {}) {
        (void)map;
        StackThread& thread = stackThread();
        if (!thread.stack || !thread.grow || !thread.onLanguage)
            return false;
        // 没有搬迁锚点（不是从生成代码入口进来的）：只允许原地扩窗。
        thread.need = frameBytes;
        thread.growSp = 0;
        thread.growFp = 0;
        thread.growEntry = 0;
        thread.failed = nullptr;
        thread.grow(&thread);
        if (thread.failed) {
            thread.growFailed = true;
            thread.failed = nullptr;
        }
        captureSystemStackLimit(thread);
        return !thread.growFailed;
    }
    // 生成代码函数入口的扩栈入口。sp 是调用处的语言栈指针（返回地址就在那里），
    // fp 是生成帧的帧指针，entry 是回到生成代码的返回地址。这三个量只在这里
    // 才拿得到，搬迁依赖它们。
    static bool growAtEntry(size_t frameBytes, uintptr_t sp, uintptr_t fp, uintptr_t entry) {
        StackThread& thread = stackThread();
        if (!thread.stack || !thread.grow || !thread.onLanguage) return false;
        thread.need = frameBytes;
        thread.growSp = sp;
        thread.growFp = fp;
        thread.growEntry = entry;
        thread.failed = nullptr;
        thread.grow(&thread);
        if (thread.failed) {
            thread.growFailed = true;
            thread.failed = nullptr;
        }
        captureSystemStackLimit(thread);
        return !thread.growFailed;
    }
    static uintptr_t currentFp() {
        uintptr_t fp = 0;
#if defined(__x86_64__)
        asm volatile("movq %%rbp, %0" : "=r"(fp));
#elif defined(__aarch64__)
        asm volatile("mov %0, x29" : "=r"(fp));
#endif
        return fp;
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
        StackThread& thread = stackThreadAfterSwitch();
        if (!thread.stack || !thread.onLanguage)
            return false;
        // 只在需要时扩栈。运行中不缩栈：递归深度上下波动时反复收缩/扩大会让
        // 已触达的页面反复丢弃又重填。缩栈只在任务结束时一次性进行（StackPool::release）。
        uintptr_t sp = currentSp();
        if (sp < thread.stack->guard || frameBytes + kGrowReserve > sp - thread.stack->guard)
            return growStack(frameBytes, map);
        return true;
    }
    // 在语言栈上给随后的调用留出 frameBytes。当前帧已经分配，这里只保证它下面还有空间。
    static bool ensureLanguage(size_t frameBytes) {
        StackThread& thread = stackThreadAfterSwitch();
        if (!thread.stack || !thread.onLanguage || !thread.systemSp || !thread.grow) return false;
        uintptr_t sp = currentSp();
        if (sp < thread.stack->guard || frameBytes + kGrowReserve > sp - thread.stack->guard)
            return growStack(frameBytes);
        return true;
    }
    // C++ 续体在 g0 上运行。frameBytes 与 map 不再把这段 C++ 放进语言栈。
    template<class F>
    static std::exception_ptr callOnLanguage(size_t, StackMap, F&& fn) {
        if (stackThreadAfterSwitch().onLanguage) return systemCall(std::forward<F>(fn));
        std::exception_ptr error;
        try { fn(); } catch (...) { error = std::current_exception(); }
        // g0 上跑的「语言」辅助仍可能写了屏障暂存；回到调度前倒空。
        if (auto* sched = static_cast<Scheduler*>(stackThreadAfterSwitch().scheduler))
            if (Heap* heap = sched->heapPtr()) heap->flushThreadBarriers();
        return error;
    }
    // 进入生成代码。已在语言栈上则直接调用；否则记下入口，回到调度器再切栈。
    // 调度器在 g0 上，不能把这次调用的 C++ 帧冻在线程栈里。
    template<class F>
    static Action callGenerated(F&& fn, size_t frameBytes = 8 * 1024) {
        using Fn = typename std::decay<F>::type;
        StackThread& thread = stackThreadAfterSwitch();
        if (thread.onLanguage) {
            // 语言栈上压着运行时 C++ 帧：这些帧里可能有指向语言栈的指针，
            // 所以这段生成代码执行期间禁止搬迁（只能原地扩窗）。
            PinnedFrames pinned(thread);
            fn();
            return Action{Action::Done};
        }
        auto* task = static_cast<Task*>(thread.task);
        if (!task || !thread.scheduler) return Action{Action::Failed};
        Fn* box = new Fn(std::forward<Fn>(fn));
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
            PinnedFrames pinned(thread);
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
        auto* task = static_cast<Task*>(stackThreadAfterSwitch().task);
        return task && task->langDone;
    }
    static void markLanguageDone() {
        auto* task = static_cast<Task*>(stackThreadAfterSwitch().task);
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
        if (stackThreadAfterSwitch().onLanguage) {
            if (auto* task = static_cast<Task*>(stackThreadAfterSwitch().task)) {
                if (task->host) useHostStackBounds(task->host);
            }
            useLanguageStackBounds(stackThreadAfterSwitch());
        }
#endif
        callOnSystem(run, &passed);
        return passed.error;
    }
    struct Stats {
        size_t localSubmits = 0, globalSubmits = 0, steals = 0, globalPulls = 0;
        size_t nativeHandoffs = 0, yields = 0, machines = 0;
        size_t slicePreempts = 0;   // 时间片让出；无竞争负载应恒为 0
    };
private:
    static const size_t localCap = 512;
    static const size_t localBlockFreeCap = 64;
#if CM_ASYNC_PREEMPT
    // 异步停靠的任务没有可用的帧链：从保存的 rsp 往上整栈保守扫描，再扫全部 GPR/XMM。
    template <class Visit>
    static void visitAsyncRoots(const Task* task, Visit&& visit);
#if defined(__x86_64__)
    template <class Visit>
    static bool visitPreciseAsyncStack(const Task* task, Visit&& visit);
#endif
    static void shadeAsyncTask(Heap* heap, Scheduler* scheduler, Task* task, uint64_t epoch);
    // 监控线程执行：为需要交帧/让出的运行任务投递信号，并推进被纯计算拖住的标记。
    void pollAsyncPreemption();
#endif
    // 固定环，主人放尾，主人/窃贼都从头部取。容量 2 的幂。
    // 取走一段任务时，主人不能再向被取走的槽位写入；这里用每 P 的小锁
    // 保护 push/pop/steal 的整个操作，避免偷窃者尚未读取槽位时主人把新任务
    // 覆盖进去，造成任务从所有队列消失。
    struct RunQueue {
        mutable sync::SpinLock mu;
        Task* slots[localCap]{};
        std::atomic<uint32_t> head{0};
        std::atomic<uint32_t> tail{0};
        bool empty() const {
            std::lock_guard<sync::SpinLock> lock(mu);
            return head.load(std::memory_order_relaxed) == tail.load(std::memory_order_relaxed);
        }
        size_t size() const {
            std::lock_guard<sync::SpinLock> lock(mu);
            return sizeUnlocked();
        }
        size_t sizeUnlocked() const {
            uint32_t h = head.load(std::memory_order_relaxed);
            uint32_t t = tail.load(std::memory_order_relaxed);
            return static_cast<size_t>(t - h);
        }
        // 仅主人调用：无竞争写尾。
        bool push_back(Task* task) {
            std::lock_guard<sync::SpinLock> lock(mu);
            return pushBackUnlocked(task);
        }
        bool pushBackUnlocked(Task* task) {
            uint32_t h = head.load(std::memory_order_relaxed);
            uint32_t t = tail.load(std::memory_order_relaxed);
            if (t - h >= localCap) return false;
            slots[t & (localCap - 1)] = task;
            tail.store(t + 1, std::memory_order_release);
            return true;
        }
        Task* pop_front() {
            std::lock_guard<sync::SpinLock> lock(mu);
            for (;;) {
                uint32_t h = head.load(std::memory_order_acquire);
                uint32_t t = tail.load(std::memory_order_acquire);
                if (h == t) return nullptr;
                Task* task = slots[h & (localCap - 1)];
                if (head.compare_exchange_weak(h, h + 1, std::memory_order_acq_rel, std::memory_order_relaxed))
                    return task;
            }
        }
        // 从头部一次 CAS 取走至多 maxTake 个；成功则 first 返回，其余推进 dst。
        Task* stealTo(RunQueue& dst, uint32_t maxTake, Task** overflow, size_t* overflowN, size_t overflowCap) {
            if (this == &dst) return nullptr;
            std::unique_lock<sync::SpinLock> srcLock(mu, std::defer_lock);
            std::unique_lock<sync::SpinLock> dstLock(dst.mu, std::defer_lock);
            std::lock(srcLock, dstLock);
            uint32_t h = head.load(std::memory_order_acquire);
            uint32_t t = tail.load(std::memory_order_acquire);
            uint32_t n = t - h;
            if (n == 0 || maxTake == 0) return nullptr;
            // 不要一次偷走目标队列装不下的任务。stealTo 的 overflow 只有 64 格，
            // 大批量搬运时超出的任务会被静默丢掉（高扇出时表现为任务状态停在
            // Queued 但所有队列都为空、worker 全部 parkIdle）。
            const size_t dstSize = dst.sizeUnlocked();
            const size_t space = dstSize < localCap ? localCap - dstSize : 0;
            uint32_t take = std::min(maxTake, n);
            take = std::min<uint32_t>(take, static_cast<uint32_t>(space + 1));
            if (take == 0) return nullptr;
            if (!head.compare_exchange_strong(h, h + take, std::memory_order_acq_rel, std::memory_order_relaxed))
                return nullptr;
            Task* first = slots[h & (localCap - 1)];
            for (uint32_t i = 1; i < take; ++i) {
                Task* task = slots[(h + i) & (localCap - 1)];
                if (dst.pushBackUnlocked(task)) continue;
                if (*overflowN < overflowCap) overflow[(*overflowN)++] = task;
            }
            return first;
        }
    };
    static_assert((localCap & (localCap - 1)) == 0, "localCap must be a power of two");
    struct PollTimer {
        int64_t deadlineNs;
        PollDesc* pd;
        uint64_t gen;
        short dir;
    };
    struct Machine;
    struct Processor {
        std::mutex mu; // 主要护 barrier；本地环已无锁
        RunQueue runq;
        std::atomic<Task*> inboxPending{nullptr}; // 仅本 P 消费；监控只读空/非空
        std::atomic<Task*> runnext{nullptr};
        std::vector<void*> barrier;
        // 值级 remembered set 的每 P 目标缓冲区；由 Heap::rememberValue 加锁写入。
        std::vector<void*> remembered;
        Heap::AllocCache allocCache;
        std::atomic<Task*> inbox{nullptr};
        std::atomic<Machine*> bound{nullptr}; // 正拿着这个 P 的 worker，没有就是空的
        size_t index = 0; // 在 processors_ 里的下标，用来选内核队列
        size_t ticks = 0;
        size_t stealCursor = 0; // 仅持有此 P 的 worker 更新
        std::vector<PollTimer> timers;
        size_t timerCompactCap = 512;
        std::atomic<int64_t> nextTimerNs{INT64_MAX};
        std::atomic<size_t> localSubmits{0};
        // submit/deallocate 的每 P 小 freelist，避开 BlockPool 全局锁。
        void* blockFree[localBlockFreeCap]{};
        size_t blockFreeN = 0;
        size_t blockFreeBytes = 0;
    };
    struct Machine {
        G0Thread thread;
        Scheduler* owner = nullptr;
        Processor* p = nullptr;
        // 跨线程读取时用这份原子镜像；p 本身仍只由拥有它的 worker 写。
        std::atomic<Processor*> publishedP{nullptr};
        // 停泊只用这把锁。不碰全局队列锁，两把锁也不许套在一起。
        std::mutex sleepMu;
        bool parked = false;
        bool notified = false;
        std::atomic<bool> sleeping{false}; // 停在条件变量上时为 true，分活时廉价可读
        std::condition_variable note;
        bool searching = false;
        // 调用 runExclusive 的线程。不另起 G0Thread，也不执行别的任务。
        bool exclusive = false;
        std::deque<Task*> pinned;
        std::atomic<size_t> pinnedCount{0};
        StackBlock* cachedStacks[kMachineStackCache]{};
        size_t cachedStackCount = 0;
        HostBlock* hostCache = nullptr;
        uintptr_t g0Sp = 0;
        // 本 M 的系统栈 fiber。从语言栈回到 g0 前切回这里。
        void* tsanG0Fiber = nullptr;
        std::atomic<uint64_t> sliceGeneration{0};
        // 拥有线程在 bind/unbind 时写；监控先登记 reader，再读取任务。
        std::atomic<Task*> runningTask{nullptr};
        std::atomic<int> runningTaskReaders{0};
        std::atomic<bool> inLanguage{false};
        // 该 M 已完成备用信号栈/解除 SIGURG 屏蔽，监控线程可以安全投递抢占信号。
        std::atomic<bool> signalReady{false};
        std::atomic<uintptr_t> interruptThread{};
        std::atomic<int64_t> sliceDeadlineNs{0};
        static constexpr size_t kCachedAsyncContexts = 4;
        CmAsyncContext* cachedAsyncContexts[kCachedAsyncContexts]{};
        size_t cachedAsyncContextCount = 0;
        ~Machine() {
            for (size_t i = 0; i < cachedAsyncContextCount; ++i)
                delete cachedAsyncContexts[i];
        }
        // 本机器上正在执行的任务数。只在停止时被外部读取，平时只有本线程写：
        // 独占缓存行，避免所有核在同一个全局计数器上互相弹缓存行。
        alignas(64) std::atomic<int> busyLocal{0};
    };
    template <typename Fn>
    static bool withRunningTask(Machine& machine, Fn&& fn) {
        struct ReaderGuard {
            std::atomic<int>& count;
            explicit ReaderGuard(std::atomic<int>& c) : count(c) {
                count.fetch_add(1, std::memory_order_seq_cst);
            }
            ~ReaderGuard() {
                count.fetch_sub(1, std::memory_order_seq_cst);
            }
        } guard{machine.runningTaskReaders};
        Task* task = machine.runningTask.load(std::memory_order_seq_cst);
        if (!task) return false;
        fn(task);
        return true;
    }
#if CM_ASYNC_PREEMPT && defined(_WIN32)
    // 监控线程挂起一个 M，读取并改写它的上下文，把 PC 注入异步落地区。
    // 定义在 runtime_async_entry.cpp；只在目标停泊在语言代码时执行。
    static void interruptWindowsThread(Machine* machine, Task* task, uintptr_t thread);
#endif
    mutable std::mutex mutex_; // 全局运行队列、空闲 P、等待者登记。不保护 timers_，也不保护 worker 停泊
    mutable std::mutex sleepListMu_;   // 只保护 machines_ 的增减和停泊扫描。先于 sleepMu，不和 mutex_ 反着拿
    std::condition_variable changed_;
    std::atomic<int> sleepers_{0};
    std::atomic<int> searchers_{0};
    std::deque<Task*> global_;
    std::atomic<size_t> globalSize_{0};
    std::deque<Processor> processors_;
    std::deque<Processor*> idlePs_;
    std::deque<Processor*> dormantPs_;
    std::atomic<size_t> idlePCount_{0};
    std::atomic<size_t> submits_{0};
    std::deque<Machine> machines_;
    // sleep 到期表。不得在持有 mutex_ 时获取，也不得在持有它时获取 mutex_。
    std::multimap<int64_t, Task*> timers_;
    // 无锁提示：绝大多数函数入口/循环检查不需要为了空定时器表去读时钟和拿锁。
    std::atomic<size_t> sleepTimerCount_{0};
    mutable std::mutex timerMutex_;
    mutable std::atomic<int64_t> approxNowNs_{fastSteadyNs()};
    mutable std::array<LiveShard, kLiveShardCount> liveShards_;
    std::shared_ptr<std::atomic<size_t>> stackfulCount_{std::make_shared<std::atomic<size_t>>(0)};
    size_t maxStackful_ = 64;
    std::mutex stackfulMutex_;
    std::deque<std::weak_ptr<Task>> stackfulActive_;
    std::deque<std::weak_ptr<int>> stackfulQueue_;
    std::shared_ptr<BlockPool> blocks_{std::make_shared<BlockPool>()};
    ExecutionGate unattachedGate_;
    ExecutionGate& executionGate() { return heapPtr() ? heapPtr()->executionGate() : unattachedGate_; }
    StackPool stacks_;
    // 暂用一条内核事件队列，由唯一收割者等待并向全部 P 分发。
    struct PollShard {
        std::unique_ptr<EventPoller> events;
        std::mutex harvestMu;
        std::atomic<bool> harvesting{false}; // 已有人翻这本账本时，其他人直接走开
        std::atomic<Machine*> waiter{nullptr};
        std::atomic<int64_t> deadlineNs{0}; // 0 表示没人堵在这条队列上；INT64_MAX 表示无限等
        std::atomic<PollDesc*> retire{nullptr};
        PollDesc* quarantine = nullptr; // 只在持有 harvestMu 时碰
    };
    std::vector<std::unique_ptr<PollShard>> pollShards_;
    std::atomic<size_t> pollAssign_{0};
    std::mutex pollAllocMu_;
    std::vector<PollDesc*> pollChunks_;
    PollDesc* pollFree_ = nullptr;
    const bool cooperativePreemption_;
    const bool startWorker_;
    std::atomic<Task*> callerStop_{nullptr};
    std::atomic<size_t> interruptSetupDone_{0};
    std::mutex hostMu_;
    HostBlock* hostFree_ = nullptr;
    std::vector<HostBlock*> hostAll_;
    std::atomic<Heap*> heap_{nullptr};
    mutable std::mutex lifecycleMutex_;
    bool lifecycleAlive_ = true;
    Heap* heapPtr() const { return heap_.load(std::memory_order_acquire); }
    StackScanner stackScanner_{};
    // 最近一次栈扫描有没有跳过正在跑的任务。跳过时不能因为工作栈为空就清扫。
    std::atomic<int> stackScanHoles_{0};
    PollSubscriber pollSubscriber_{};
    std::atomic<Heap*> pollHeap_{nullptr};
    size_t maxM_ = 1;
    std::vector<Machine*> nativeWaiters_;
    std::atomic<bool> nativeReturnPending_{false};
    std::atomic<bool> stopping_{false};
    // 短 STW 的基本状态：worldState_ 的高位由非任务线程（后续的 GC worker）
    // 置位，低位是 execute 中的任务数。execute 用一次 CAS 把「检查停止位 +
    // 计数 +1」做成一个不可分割的入门握手，保证停止位发布后不可能开始新的
    // 语言执行。监控线程向所有运行任务投递 AsyncYield，任务在根点停住。
    static constexpr uint32_t kWorldStopped = uint32_t{1} << 31;
    static constexpr uint32_t kWorldActiveMask = ~kWorldStopped;
    std::atomic<uint32_t> worldState_{0};
    bool worldStopRequested() const {
        return (worldState_.load(std::memory_order_acquire) & kWorldStopped) != 0;
    }
    bool executingTasks() const {
        return (worldState_.load(std::memory_order_acquire) & kWorldActiveMask) != 0;
    }
    std::mutex worldMutex_;
    std::condition_variable worldStopCv_;
    std::condition_variable worldDrainedCv_;
    std::thread sysmon_;
    std::thread gcWorker_;
    std::atomic<void*> cancelSentinel_{nullptr};
    std::mutex backgroundMu_;
    int64_t bornNs_ = 0;
    std::mutex gcWorkerWakeMutex_;
    std::condition_variable gcWorkerWake_;
    std::atomic<bool> sysmonActive_{false};
    std::atomic<bool> gcWorkerActive_{false};
    std::atomic<bool> sealed_{false};
    std::atomic<bool> release_{false};
    std::atomic<int> busy_{0};
    // 有任务正在 execute() 中时 worldState_ 的低位非零。sysmon 空闲时用条件变量
    // 等待，任务开始时立即唤醒；没有执行者时无需每秒 1000 次扫描 runningTask
    // 和加锁 bump epoch。
    std::atomic<bool> sysmonWaiting_{false};
    std::mutex sysmonWaitMutex_;
    std::condition_variable sysmonWaitCv_;
    uint64_t sysmonWakeSeq_ = 0;
    Machine* exclusive_ = nullptr;
    std::mutex stopMutex_;
    std::atomic<size_t> submitCursor_{0};
    // 宿主提交的任务交给已在轮询的工作线程，使其他
    // 机器可以保持休眠，而不是为一个生产者全部唤醒。
    std::atomic<Processor*> awake_{nullptr};
    std::atomic<size_t> steals_{0}, globalPulls_{0};
    std::atomic<size_t> globalSubmits_{0};
    std::atomic<size_t> nativeHandoffs_{0}, yields_{0};
    // 因时间片到期而让出的次数。验收「无竞争时为零」就是看这个。
    std::atomic<size_t> slicePreempts_{0};
    CM_OPAQUE_TLS static Machine*& tls() { CM_TLS_FENCE(); static thread_local Machine* current = nullptr; return current; }
    // 另一个调度器的工作线程与本线程共享线程，但不共享此运行队列。
    Machine* here() const {
        Machine* machine = tls();
        return machine && machine->owner == this ? machine : nullptr;
    }

    bool validate(const Handle& task) const { return task && task->owner == this; }
    bool queuedNow() {
        if (!global_.empty()) return true;
        bool anyTimer = false;
        for (auto& p : processors_) {
            if (p.runnext.load(std::memory_order_acquire) || !p.runq.empty()) return true;
            if (p.nextTimerNs.load(std::memory_order_acquire) != INT64_MAX) anyTimer = true;
        }
        if (!anyTimer) return false;
        int64_t nowNs = nowSteadyNs();
        for (auto& p : processors_) {
            if (p.nextTimerNs.load(std::memory_order_acquire) <= nowNs) return true;
        }
        return false;
    }
    // 持全局锁时的轻量探测：不扫每把 P.mu；本地环稍后再看。
    bool queuedLikely() const {
        if (globalSize_.load(std::memory_order_acquire) > 0) return true;
        for (auto& p : processors_) {
            if (p.inbox.load(std::memory_order_acquire)) return true;
            if (p.nextTimerNs.load(std::memory_order_acquire) != INT64_MAX) return true;
        }
        return false;
    }
    bool readyWorkLocked() {
        if (queuedNow()) return true;
        for (auto& p : processors_) if (p.inbox.load(std::memory_order_acquire)) return true;
        return false;
    }
    bool hasWork() { return readyWorkLocked(); }
    // 不拿全局锁。关停时用：没有待运行的任务、也没有还没到期的 sleep，就可以退出。
    bool shouldExit() {
        if (!release_.load(std::memory_order_acquire)) return false;
        if (globalSize_.load(std::memory_order_acquire) > 0) return false;
        for (auto& p : processors_) {
            if (p.inbox.load(std::memory_order_acquire)) return false;
            if (p.runnext.load(std::memory_order_acquire) || !p.runq.empty()) return false;
        }
        int64_t now = nowSteadyNs();
        for (auto& p : processors_) {
            if (p.nextTimerNs.load(std::memory_order_acquire) <= now) return false;
        }
        if (sleepTimersPending()) return false;
        return release_.load(std::memory_order_acquire);
    }
    bool sleepTimersPending() const {
        return sleepTimerCount_.load(std::memory_order_acquire) > 0;
    }
    int64_t nextSleepDeadlineNs() const {
        std::lock_guard<std::mutex> timers(timerMutex_);
        return timers_.empty() ? INT64_MAX : timers_.begin()->first;
    }
    // 套接字到期看每个 P 的 nextTimerNs，sleep 到期看 timers_。两边都不用 mutex_。
    int64_t earliestDeadlineNs() const {
        int64_t earliest = nextSleepDeadlineNs();
        for (const auto& p : processors_) {
            int64_t ns = p.nextTimerNs.load(std::memory_order_acquire);
            if (ns < earliest) earliest = ns;
        }
        return earliest;
    }
    std::vector<Task*> takeDueSleepers() {
        std::vector<Task*> due;
        std::lock_guard<std::mutex> timers(timerMutex_);
        if (timers_.empty()) return due;
        int64_t approx = approxNowNs_.load(std::memory_order_relaxed);
        if (timers_.begin()->first > approx + 4000000LL) return due;
        int64_t now = nowSteadyNs();
        while (!timers_.empty() && timers_.begin()->first <= now) {
            Task* task = timers_.begin()->second;
            timers_.erase(timers_.begin());
            sleepTimerCount_.fetch_sub(1, std::memory_order_release);
            if (task) task->timerArmed = false;
            task->state.store(Task::Queued, std::memory_order_release);
            due.push_back(task);
        }
        return due;
    }
    bool eraseSleepTimer(Task* task) {
        if (!task) return false;
        std::lock_guard<std::mutex> timers(timerMutex_);
        if (!task->timerArmed) return false;
        timers_.erase(task->timerIt);
        sleepTimerCount_.fetch_sub(1, std::memory_order_release);
        task->timerArmed = false;
        return true;
    }
    std::vector<Task*> takeAllSleepers() {
        std::vector<Task*> all;
        std::lock_guard<std::mutex> timers(timerMutex_);
        while (!timers_.empty()) {
            Task* task = timers_.begin()->second;
            all.push_back(task);
            timers_.erase(timers_.begin());
            if (task) task->timerArmed = false;
        }
        sleepTimerCount_.store(0, std::memory_order_release);
        return all;
    }
    void enqueueDue(const std::vector<Task*>& due) {
        if (due.empty()) return;
        // 到期 sleep 必须进已绑定 P 的收件箱。只放全局队列时，单工人上的
        // 自旋任务要等满 61 个调度节拍才看全局队列；异步抢占若很少落到
        // 生成代码，cancelSoon 会一直排着，atomic_*_1proc 就会撞上看门狗。
        distributeReady(const_cast<Task**>(due.data()), due.size());
        // 工人可能已看见空定时器并进入 kevent；只入队不唤醒会永远睡死。
        notifyWaiters();
    }
    // 先放开队列锁，再摘到期的 sleep，然后重新拿队列锁把它们放进全局队列。
    void deliverDueSleepers(std::unique_lock<std::mutex>& lock) {
        lock.unlock();
        std::vector<Task*> due = takeDueSleepers();
        lock.lock();
        enqueueDue(due);
    }
    Processor* acquireP(Machine* self) {
        if (idlePs_.empty()) return nullptr;
        auto* p = idlePs_.back(); idlePs_.pop_back(); idlePCount_.fetch_sub(1,std::memory_order_release);
        p->bound.store(self, std::memory_order_release);
        self->p = p;
        self->publishedP.store(p, std::memory_order_release);
        return p;
    }
    bool queuedWork() { return hasWork(); }
    void releaseP(Machine* self) {
        if (!self->p) return;
        Processor* released = self->p;
        Processor* published = released;
        awake_.compare_exchange_strong(published, nullptr, std::memory_order_release,
                                       std::memory_order_relaxed);
        if (Heap* heap = heapPtr()) heapPtr()->unbindBarrier();
        self->p = nullptr;
        self->publishedP.store(nullptr, std::memory_order_release);
        released->bound.store(nullptr, std::memory_order_release);
        if (!nativeWaiters_.empty()) {
            // The recipient is waiting on changed_ under mutex_. Keeping
            // this P out of the idle list prevents a searching M from
            // taking the handoff before the native caller can run.
            auto* recipient = nativeWaiters_.front();
            nativeWaiters_.erase(nativeWaiters_.begin());
            recipient->p = released;
            recipient->publishedP.store(released, std::memory_order_release);
            released->bound.store(recipient, std::memory_order_release);
            nativeReturnPending_.store(!nativeWaiters_.empty(), std::memory_order_release);
            changed_.notify_all();
            return;
        }
        idlePs_.push_back(released);
        idlePCount_.fetch_add(1, std::memory_order_release);
    }
    void startMachine() {
        std::lock_guard<std::mutex> list(sleepListMu_);
        if (machines_.size() >= maxM_ || stopping_) return;
        machines_.emplace_back();
        Machine* created = &machines_.back();
        created->owner = this;
        try {
            // 在锁内启动，保证失败 pop_back 之前没有别的线程能拿到这个地址。
            created->thread.start([this, created] { run(created); });
        } catch (...) {
            machines_.pop_back();
            throw;
        }
    }
    // 监控/通知线程取得稳定指针快照；deque 增减仍由 sleepListMu_ 串行化。
    std::vector<Machine*> machineSnapshot() const {
        std::lock_guard<std::mutex> list(sleepListMu_);
        std::vector<Machine*> snapshot;
        snapshot.reserve(machines_.size());
        for (const auto& machine : machines_)
            snapshot.push_back(const_cast<Machine*>(&machine));
        return snapshot;
    }
    bool anyMachineNeedsNotification() {
        std::lock_guard<std::mutex> list(sleepListMu_);
        for (auto& machine : machines_)
            if (hasRunCompetition(&machine)) return true;
        return false;
    }
    // 监控/GC 通知只读当前任务代号；reader 计数保证读取期间不会被
    // bind/unbind 释放。
    void bumpRunningTaskEpochs() {
        std::lock_guard<std::mutex> list(sleepListMu_);
        for (auto& machine : machines_) {
            withRunningTask(machine, [](Task* task) {
                task->pollEpoch.fetch_add(1, std::memory_order_release);
            });
        }
    }
    // 调用线程自己成为一台 M。不创建 G0Thread，g0 就是这条线程的系统栈。
    Machine* ensureExclusive() {
        if (exclusive_) return exclusive_;
        std::lock_guard<std::mutex> list(sleepListMu_);
        if (exclusive_) return exclusive_;
        machines_.emplace_back();
        Machine* created = &machines_.back();
        created->owner = this;
        created->exclusive = true;
        exclusive_ = created;
        return created;
    }
    // 调用方已持有 mutex_。把独占任务放回它自己的线程，不进全局队列。
    void pinExclusive(Task* task) {
        Machine* home = static_cast<Machine*>(task->boundMachine.load(std::memory_order_acquire));
        task->state.store(Task::Queued, std::memory_order_release);
        if (!home) {
            global_.push_back(task);
            globalSize_.fetch_add(1, std::memory_order_release);
            notifyWaiters();
            return;
        }
        home->pinned.push_back(task);
        home->pinnedCount.fetch_add(1, std::memory_order_release);
        wakeMachine(home);
    }
    // 没有空闲 P 时，叫醒持有 P 的工人，等他们交出来。
    bool borrowP(Machine* self) {
        std::unique_lock<std::mutex> lock(mutex_);
        if (!self->p) acquireP(self);
        if (self->p) return true;
        nativeWaiters_.push_back(self);
        nativeReturnPending_.store(true, std::memory_order_release);
        lock.unlock();
        for (auto& processor : processors_) {
            if (Machine* owner = processor.bound.load(std::memory_order_acquire))
                wakeMachine(owner);
        }
        lock.lock();
        changed_.wait(lock, [&] {
            return self->p != nullptr || stopping_.load(std::memory_order_acquire);
        });
        if (!self->p) {
            auto it = std::find(nativeWaiters_.begin(), nativeWaiters_.end(), self);
            if (it != nativeWaiters_.end()) nativeWaiters_.erase(it);
            nativeReturnPending_.store(!nativeWaiters_.empty(), std::memory_order_release);
            return false;
        }
        return true;
    }
    void waitExclusive(Machine* self) {
        std::unique_lock<std::mutex> lock(self->sleepMu);
        self->parked = true;
        self->sleeping.store(true, std::memory_order_release);
        self->note.wait(lock, [&] { return self->notified; });
        self->parked = false;
        self->notified = false;
        self->sleeping.store(false, std::memory_order_release);
    }
    size_t pollGroup(size_t processorIndex) const {
        if (pollShards_.empty()) return 0;
        size_t shard = processorIndex / 4;
        return shard < pollShards_.size() ? shard : pollShards_.size() - 1;
    }
    size_t pollGroupOf(Machine* machine) const {
        if (machine) {
            if (Processor* p = machine->publishedP.load(std::memory_order_acquire))
                return pollGroup(p->index);
        }
        return 0;
    }
    void breakShardWaiters() {
        for (auto& shard : pollShards_) {
            if (shard && shard->waiter.load(std::memory_order_acquire) && shard->events)
                shard->events->breakWait();
        }
    }
    void breakShardIfEarlier(int64_t whenNs) {
        for (auto& shard : pollShards_) {
            if (!shard || !shard->events) continue;
            int64_t cur = shard->deadlineNs.load(std::memory_order_acquire);
            if (cur != 0 && whenNs < cur) shard->events->breakWait();
        }
    }
    void wakeMachine(Machine* machine) {
        if (!machine) return;
        {
            std::lock_guard<std::mutex> lock(machine->sleepMu);
            machine->notified = true;
            machine->note.notify_one();
        }
        for (auto& shard : pollShards_) {
            if (shard && shard->waiter.load(std::memory_order_acquire) == machine && shard->events)
                shard->events->breakWait();
        }
    }
    void unpark(Machine* machine) {
        std::lock_guard<std::mutex> lock(machine->sleepMu);
        machine->parked = false;
        machine->notified = false;
        machine->sleeping.store(false, std::memory_order_release);
    }
    // 有人在睡时，一次最多放进 worker*100 个就绪请求；没人睡就少问一点。
    size_t idleAdmitCap() const {
        return std::max(size_t(1), processors_.size()) * 100;
    }
    size_t pollAdmitCap() const {
        if (sleepers_.load(std::memory_order_acquire) > 0) return idleAdmitCap();
        return 64;
    }
    bool machineSleeping(Machine* machine) const {
        return machine && machine->sleeping.load(std::memory_order_acquire);
    }
    // 有睡觉的 worker 时，优先把活塞给他们并叫醒；否则仍轮流分。
    void distributeAmong(Processor** targets, size_t ntargets, Task** batch, size_t count) {
        if (count == 0 || !targets || ntargets == 0) return;
        Processor* idle[64];
        size_t nidle = 0;
        size_t idleCap = sizeof(idle) / sizeof(idle[0]);
        for (size_t i = 0; i < ntargets && nidle < idleCap; ++i) {
            Processor* p = targets[i];
            if (!p) continue;
            Machine* owner = p->bound.load(std::memory_order_acquire);
            if (machineSleeping(owner)) idle[nidle++] = p;
        }
        Processor** dest = nidle ? idle : targets;
        size_t ndest = nidle ? nidle : ntargets;
        size_t start = pollAssign_.fetch_add(count, std::memory_order_relaxed);
        for (size_t i = 0; i < count; ++i)
            pushInbox(dest[(start + i) % ndest], batch[i]);
        bool unbound = false;
        for (size_t i = 0; i < ndest; ++i) {
            Processor* p = dest[i];
            if (!p->inbox.load(std::memory_order_acquire)) continue;
            if (Machine* owner = p->bound.load(std::memory_order_acquire)) wakeMachine(owner);
            else unbound = true;
        }
        if (unbound) wakeAnySleeper();
    }
    bool notifyParked() {
        std::lock_guard<std::mutex> list(sleepListMu_);
        for (auto& machine : machines_) {
            std::lock_guard<std::mutex> lock(machine.sleepMu);
            if (machine.exclusive || !machine.parked || machine.notified) continue;
            machine.notified = true;
            machine.note.notify_one();
            return true;
        }
        return false;
    }
    // 全局队列有活时优先唤醒持有 P 的 worker。只唤醒一个没有 P 的停泊
    // worker 并不能消费全局队列：它会在 acquireP 上继续等待，而真正持有 P
    // 的 worker 仍在 sleep。容量队列压力下这是一个真实的丢失唤醒。
    bool notifyParkedWithP() {
        std::lock_guard<std::mutex> list(sleepListMu_);
        for (auto& machine : machines_) {
            if (!machine.publishedP.load(std::memory_order_acquire)) continue;
            std::lock_guard<std::mutex> lock(machine.sleepMu);
            if (machine.exclusive || !machine.parked || machine.notified) continue;
            machine.notified = true;
            machine.note.notify_one();
            return true;
        }
        return false;
    }
    bool pollWaiterWithP() const {
        for (auto& shard : pollShards_) {
            if (!shard) continue;
            Machine* waiter = shard->waiter.load(std::memory_order_acquire);
            if (waiter && waiter->publishedP.load(std::memory_order_acquire)) return true;
        }
        return false;
    }
    // 停泊标记归 sleepMu。这里可以另持 mutex_，但不要反过来先拿 sleepMu 再拿 mutex_。
    void notifyWaiters() {
        changed_.notify_all(); // 宿主 join、原生 P 等待者与关闭协调者
        if (stopping_.load(std::memory_order_acquire)) {
            {
                std::lock_guard<std::mutex> list(sleepListMu_);
                for (auto& machine : machines_) {
                    std::lock_guard<std::mutex> lock(machine.sleepMu);
                    if (!machine.parked) continue;
                    machine.notified = true;
                    machine.note.notify_one();
                }
            }
            breakShardWaiters();
        } else {
            if (notifyParkedWithP()) return;
            // P 持有者可能正在 epoll/kevent 里守账本；只通知条件变量到不了它。
            if (pollWaiterWithP()) {
                breakShardWaiters();
                return;
            }
            if (!notifyParked()) breakShardWaiters();
        }
    }
    void wakeSomeone() {
        {
            std::lock_guard<std::mutex> list(sleepListMu_);
            for (auto& machine : machines_) {
                std::lock_guard<std::mutex> lock(machine.sleepMu);
                if (machine.exclusive) continue;
                if (machine.parked && machine.notified) return;
            }
        }
        if (notifyParked()) return;
        if ([&] {
                for (auto& shard : pollShards_)
                    if (shard && shard->waiter.load(std::memory_order_acquire)) return true;
                return false;
            }()) {
            breakShardWaiters();
            return;
        }
        startMachine();
    }
    void wakeAnySleeper() {
        if (notifyParked()) return;
        breakShardWaiters();
    }
    // 必须存在一个备用 M，使原生调用期间提交的工作能够运行。
    // 队列为空时唤醒它，只会让 P 来回弹跳，没有实际收益。
    void ensureSpareExists() {
        Machine* self = here();
        {
            std::lock_guard<std::mutex> list(sleepListMu_);
            for (auto& machine : machines_) {
                if (&machine == self || machine.exclusive) continue;
                if (machine.publishedP.load(std::memory_order_acquire)) return;
                std::lock_guard<std::mutex> lock(machine.sleepMu);
                if (machine.parked) return;
            }
        }
        startMachine();
    }
    void beginSearch(Machine* machine) {
        if (!machine->searching) {
            machine->searching=true;
            searchers_.fetch_add(1, std::memory_order_acq_rel);
        }
    }
    void endSearch(Machine* machine) {
        if (machine->searching) {
            machine->searching=false;
            searchers_.fetch_sub(1, std::memory_order_release);
            std::atomic_thread_fence(std::memory_order_seq_cst);
        }
    }
    // 工作先放进队列，再看有没有人正在找。最后一个找的人在睡觉前会先把自己摘掉。
    Processor* boundProcessor() {
        if (Processor* awake = awake_.load(std::memory_order_acquire)) {
            if (awake->bound.load(std::memory_order_acquire)) return awake;
        }
        for (auto& processor : processors_) {
            if (processor.bound.load(std::memory_order_acquire)) return &processor;
        }
        return processors_.empty() ? nullptr : &processors_[0];
    }
    void activateDormantProcessor() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (dormantPs_.empty() || stopping_.load(std::memory_order_acquire)) return;
            Processor* processor = dormantPs_.back();
            dormantPs_.pop_back();
            idlePs_.push_back(processor);
            idlePCount_.fetch_add(1, std::memory_order_release);
        }
        // 新放出的 P 需要一台 M 来跑。已有停泊线程只能接走一个 P，
        // 所以这里先保证有备用 M，再叫醒等待中的工人。
        ensureSpareExists();
        wakeSomeone();
    }
    void ensureSysmon() {
        std::lock_guard<std::mutex> lock(backgroundMu_);
        if (stopping_.load(std::memory_order_acquire) || sysmon_.joinable()) return;
        sysmon_ = std::thread([this] { sysmonLoop(); });
        sysmonActive_.store(true, std::memory_order_release);
    }
    void ensureGcWorker() {
#if CM_ASYNC_PREEMPT
        std::lock_guard<std::mutex> lock(backgroundMu_);
        if (stopping_.load(std::memory_order_acquire) || gcWorker_.joinable()) return;
        gcWorker_ = std::thread([this] { gcWorkerLoop(); });
        gcWorkerActive_.store(true, std::memory_order_release);
#endif
    }
    void maybeStartBackground() {
        // std::thread 本身不是原子对象。工人循环里不能无锁读 joinable()，
        // 否则会和 attach/submit 路径上的线程启动形成数据竞争。
        const bool sysmonReady = sysmonActive_.load(std::memory_order_acquire);
#if CM_ASYNC_PREEMPT
        const bool gcReady = !heapPtr() || gcWorkerActive_.load(std::memory_order_acquire);
#else
        const bool gcReady = true;
#endif
        if (sysmonReady && gcReady) return;
        if (!executingTasks() && !heapPtr()) return;
        if (nowSteadyNs() - bornNs_ < 25 * 1000000LL) return;
        ensureSysmon();
        ensureGcWorker();
    }
    void noteSubmit() {
        if (submits_.fetch_add(1, std::memory_order_relaxed) > 0) {
            activateDormantProcessor();
            ensureSysmon();
        }
    }
    void publishWork() {
        if (!idlePCount_.load(std::memory_order_acquire)) return;
        std::atomic_thread_fence(std::memory_order_seq_cst);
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
    // 把内核叫醒的任务放进 worker 收件箱。有人在睡就优先塞给他，上限见 pollAdmitCap。
    void distributeReady(Task** batch, size_t count) {
        if (count == 0 || processors_.empty()) return;
        Processor* targets[64];
        size_t n = 0;
        const size_t cap = sizeof(targets) / sizeof(targets[0]);
        for (auto& processor : processors_) {
            if (n >= cap) break;
            if (processor.bound.load(std::memory_order_acquire))
                targets[n++] = &processor;
        }
        if (n == 0) {
            targets[0] = &processors_[0];
            n = 1;
        }
        distributeAmong(targets, n, batch, count);
    }
    // 账本可以有多本、并行问内核；问到的请求分给全部工人，不锁死在本组。
    void distributeToShard(size_t /*shard*/, Task** batch, size_t count) {
        distributeReady(batch, count);
    }
    // 自己的队列空了就停在自己的条件变量上，P 留着。
    // 全局锁只在别处真有全局队列任务时才拿。大家都空闲时，才有一个线程去等内核事件。
    void parkIdle(Machine* self) {
        endSearch(self);
        // 闲下来先帮 GC 收尾，避免标记完却一直等不到 finishMark。
        if (Heap* heap = heapPtr()) {
            heapPtr()->flushThreadBarriers();
            tryFinishMark();
        }
        if (self->p) {
            Processor* mine = self->p;
            awake_.compare_exchange_strong(mine, nullptr, std::memory_order_release, std::memory_order_relaxed);
        }
        if (stopping_.load(std::memory_order_acquire)) return;
        if (nativeReturnPending_.load(std::memory_order_acquire)) return;
        if (self->pinnedCount.load(std::memory_order_acquire) > 0) return;
        if (self->p && self->p->inbox.load(std::memory_order_acquire)) return;
        // inboxPending 只能由本 P 的 owner 搬运，窃贼取不到；非空时不能睡。
        if (self->p && self->p->inboxPending.load(std::memory_order_acquire)) return;
        if (globalSize_.load(std::memory_order_acquire) > 0) return;

        if (!pollShards_.empty()) {
            size_t shardIndex = pollGroupOf(self);
            PollShard& shard = *pollShards_[shardIndex];
            if (shard.events) {
            Machine* expected = nullptr;
            if (shard.waiter.compare_exchange_strong(expected, self,
                    std::memory_order_acq_rel, std::memory_order_acquire)) {
                struct ClearWaiter {
                    PollShard* shard;
                    ~ClearWaiter() {
                        shard->deadlineNs.store(0, std::memory_order_relaxed);
                        // 最后释放资格，后续不得再修改新收割者的状态。
                        shard->waiter.store(nullptr, std::memory_order_release);
                    }
                } clear{&shard};
                shard.events->clearWake();
                shard.deadlineNs.store(INT64_MAX, std::memory_order_seq_cst);
                // nativeReturnPending_ 可能在发布 shard.waiter 之前就已置位并
                // 调用过 wakeMachine；那时没有 poll waiter 可打断。注册 waiter
                // 后再查一次，否则持有 P 的线程会带着 P 睡死在 kevent 里，
                // leaveNative() 的原生调用者永远等不到 P。
                if (stopping_.load(std::memory_order_acquire) ||
                    nativeReturnPending_.load(std::memory_order_acquire) ||
                    self->pinnedCount.load(std::memory_order_acquire) > 0 ||
                    (self->p && self->p->inbox.load(std::memory_order_acquire)) ||
                    (self->p && self->p->inboxPending.load(std::memory_order_acquire)) ||
                    globalSize_.load(std::memory_order_acquire) > 0) return;
                int64_t earliestNs = earliestDeadlineNs();
                shard.deadlineNs.store(earliestNs, std::memory_order_seq_cst);
                int timeoutMs = -1;
                if (earliestNs != INT64_MAX) {
                    int64_t nowNs = nowSteadyNs();
                    if (earliestNs <= nowNs) timeoutMs = 0;
                    else {
                        int64_t ms = (earliestNs - nowNs + 999999) / 1000000;
                        timeoutMs = ms > 2147483647LL ? 2147483647 : static_cast<int>(ms);
                    }
                }
                sleepers_.fetch_add(1, std::memory_order_acq_rel);
                size_t cap = idleAdmitCap();
                std::vector<Task*> batch(cap);
                size_t count = 0;
                try { count = harvestPollBatch(shard, timeoutMs, batch.data(), cap); }
                catch (...) {}
                sleepers_.fetch_sub(1, std::memory_order_acq_rel);
                // 投递完成后由 ClearWaiter 统一释放资格。
                std::vector<Task*> due = takeDueSleepers();
                if (!due.empty()) distributeReady(due.data(), due.size());
                pumpAllPollTimers();
                if (count) distributeToShard(shardIndex, batch.data(), count);
                return;
            }
            }
        }

        {
            std::lock_guard<std::mutex> lock(self->sleepMu);
            self->parked = true;
            self->sleeping.store(true, std::memory_order_release);
        }
        if (stopping_.load(std::memory_order_acquire) ||
            nativeReturnPending_.load(std::memory_order_acquire) ||
            self->pinnedCount.load(std::memory_order_acquire) > 0 ||
            globalSize_.load(std::memory_order_acquire) > 0 ||
            (self->p && self->p->inbox.load(std::memory_order_acquire)) ||
            (self->p && self->p->inboxPending.load(std::memory_order_acquire))) {
            unpark(self);
            return;
        }
        for (auto& p : processors_) {
            if (!p.inbox.load(std::memory_order_acquire)) continue;
            unpark(self);
            return;
        }
        int64_t deadline = nextSleepDeadlineNs();
        if (self->p) {
            int64_t ns = self->p->nextTimerNs.load(std::memory_order_acquire);
            if (ns < deadline) deadline = ns;
        }
        std::unique_lock<std::mutex> lock(self->sleepMu);
        if (self->notified || stopping_.load(std::memory_order_acquire)) {
            self->notified = false;
            self->parked = false;
            self->sleeping.store(false, std::memory_order_release);
            return;
        }
        sleepers_.fetch_add(1, std::memory_order_acq_rel);
        bool foreignReady = false;
        for (auto& p : processors_) {
            if (!p.runq.empty() || p.runnext.load(std::memory_order_acquire)) {
                foreignReady = true;
                break;
            }
        }
        if (foreignReady) {
            sleepers_.fetch_sub(1, std::memory_order_acq_rel);
            self->notified = false;
            self->parked = false;
            self->sleeping.store(false, std::memory_order_release);
            lock.unlock();
            return;
        }
        if (deadline != INT64_MAX) {
            int64_t waitNs = deadline - nowSteadyNs();
            if (waitNs < 0) waitNs = 0;
            self->note.wait_for(lock, std::chrono::nanoseconds(waitNs), [&] {
                return self->notified || stopping_.load(std::memory_order_acquire);
            });
        } else {
            self->note.wait(lock, [&] {
                return self->notified || stopping_.load(std::memory_order_acquire);
            });
        }
        self->notified = false;
        self->parked = false;
        self->sleeping.store(false, std::memory_order_release);
        sleepers_.fetch_sub(1, std::memory_order_acq_rel);
    }
    static void unlinkLiveLocked(LiveShard& shard, Task* task) {
        size_t index = task->liveIndex;
        size_t last = shard.tasks.size() - 1;
        if (index != last) {
            shard.tasks[last]->liveIndex = index;
            shard.tasks[index] = std::move(shard.tasks[last]);
        }
        shard.tasks.pop_back();
    }
    static void drainShard(LiveShard& shard) {
        Task* head = shard.retired.exchange(nullptr, std::memory_order_acquire);
        if (!head) return;
        Task* deferred = nullptr;
        std::lock_guard<sync::SpinLock> lock(shard.lock);
        while (head) {
            Task* next = head->retiredNext;
            // execute 可以在一个旧执行尚未离开 frame-scan 守护时被另一个
            // worker 重新进入。此时 retired 已可见，但旧守护仍可能访问
            // Task；必须等所有守护释放后再撤销 live_ 的强引用。
            if (head->frameScanState.load(std::memory_order_acquire) != 0) {
                head->retiredNext = deferred;
                deferred = head;
            } else {
                unlinkLiveLocked(shard, head);
            }
            head = next;
        }
        while (deferred) {
            Task* next = deferred->retiredNext;
            Task* current = shard.retired.load(std::memory_order_acquire);
            do {
                deferred->retiredNext = current;
            } while (!shard.retired.compare_exchange_weak(
                         current, deferred, std::memory_order_release,
                         std::memory_order_acquire));
            deferred = next;
        }
    }
    void drainRetired() {
        for (auto& shard : liveShards_) drainShard(shard);
    }
    std::vector<Handle> snapshotLive() {
        std::vector<Handle> out;
        for (auto& shard : liveShards_) {
            std::lock_guard<sync::SpinLock> lock(shard.lock);
            out.insert(out.end(), shard.tasks.begin(), shard.tasks.end());
        }
        return out;
    }
    size_t liveTaskCount() {
        size_t count = 0;
        for (auto& shard : liveShards_) {
            std::lock_guard<sync::SpinLock> lock(shard.lock);
            count += shard.tasks.size();
        }
        return count;
    }
    void enqueueGlobal(Task* task) {
        if (task->exclusive) {
            pinExclusive(task);
            return;
        }
        task->state.store(Task::Queued, std::memory_order_release);
        global_.push_back(task);
        globalSize_.fetch_add(1, std::memory_order_release);
        globalSubmits_.fetch_add(1, std::memory_order_relaxed);
        notifyWaiters();
    }
    static Task* takeRunnext(Processor* p) {
        return p->runnext.exchange(nullptr, std::memory_order_acq_rel);
    }
    static bool putRunnext(Processor* p, Task* task) {
        Task* expected = nullptr;
        return p->runnext.compare_exchange_strong(expected, task, std::memory_order_release, std::memory_order_relaxed);
    }
    void wakeLocal(Machine* self, Task* task) {
        if (task->exclusive || (self && self->exclusive)) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (task->exclusive) pinExclusive(task);
            else enqueueGlobal(task);
            return;
        }
        task->state.store(Task::Queued, std::memory_order_release);
        if (self && self->p) {
            if (putRunnext(self->p, task) || self->p->runq.push_back(task)) return;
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
        while (n-- > 1 && !global_.empty()) {
            if (!p->runq.push_back(global_.front())) break;
            global_.pop_front();
            globalSize_.fetch_sub(1, std::memory_order_relaxed);
        }
        return first;
    }
    // 仅主人可调用：inbox 摘链后推进本 P 环（push_back 只能本 P 写）。
    void drainInbox(Processor* p) {
        if (!p->inboxPending.load(std::memory_order_relaxed)) {
            Task* head = p->inbox.exchange(nullptr, std::memory_order_acquire);
            Task* pending = p->inboxPending.load(std::memory_order_relaxed);
            while (head) {
                Task* next = head->inboxNext;
                head->inboxNext = pending;
                pending = head;
                head = next;
            }
            p->inboxPending.store(pending, std::memory_order_release);
        }
        size_t drained = 0;
        for (;;) {
            Task* task = p->inboxPending.load(std::memory_order_relaxed);
            if (!task) break;
            Task* next = task->inboxNext;
            if (!p->runq.push_back(task)) break;
            p->inboxPending.store(next, std::memory_order_release);
            ++drained;
        }
        if (drained) globalPulls_.fetch_add(1, std::memory_order_relaxed);
    }
    // 窃贼把别人的 inbox 搬到自己环上，绝不写对方 runq。
    Task* takeInboxTo(Processor* src, Processor* dst) {
        Task* head = src->inbox.exchange(nullptr, std::memory_order_acquire);
        if (!head) return nullptr;
        Task* reversed = nullptr;
        while (head) {
            Task* next = head->inboxNext;
            head->inboxNext = reversed;
            reversed = head;
            head = next;
        }
        Task* first = reversed;
        reversed = reversed->inboxNext;
        first->inboxNext = nullptr;
        size_t moved = 0;
        while (reversed) {
            Task* next = reversed->inboxNext;
            if (!dst->runq.push_back(reversed)) {
                pushInbox(src, reversed);
                while (next) {
                    Task* n2 = next->inboxNext;
                    pushInbox(src, next);
                    next = n2;
                }
                break;
            }
            reversed = next;
            ++moved;
        }
        if (moved) globalPulls_.fetch_add(1, std::memory_order_relaxed);
        return first;
    }
    Task* pollLocal(Processor* p) {
        for (;;) {
            drainInbox(p);
            if (Task* task = takeRunnext(p)) return task;
            if (Task* task = p->runq.pop_front()) return task;
            // 窃贼可能在 drainInbox 搬运完 inboxPending、但本线程 pop 之前
            // 把 runq 清空。此时 runq 为空，inboxPending 里仍有只有本 P
            // 的 owner 才能搬运的任务；不能当作无活停车。
            if (!p->inboxPending.load(std::memory_order_acquire)) return nullptr;
        }
    }
    Task* steal(Processor* self) {
        Task* overflow[64];
        const size_t count = processors_.size();
        const size_t start = (self->index + 1 + self->stealCursor++) % count;
        for (size_t offset = 0; offset < count; ++offset) {
            auto& other = processors_[(start + offset) % count];
            if (&other == self) continue;
            Machine* owner = other.bound.load(std::memory_order_acquire);
            // 正在跑语言代码的所有者算忙；调度环上或未绑定算闲。
            const bool ownerIdle = !owner || !owner->inLanguage.load(std::memory_order_acquire);
            // 先看对方有没有可运行任务。队列空时连 inbox 都不碰：
            // takeInboxTo 会对对方的 inbox 做一次 exchange（一次跨核缓存行写），
            // 而对方正在 drain 自己的 inbox 时这还会制造 CAS 冲突。
            // 对方 inbox 有货说明它还没处理自己的投递，抢过来反而更差。
            size_t n = other.runq.size() + (other.runnext.load(std::memory_order_acquire) ? 1 : 0);
            if (n == 0) continue;
            // 搬对方的 inbox（跨 P 投递的溢出批次）。
            Task* first = takeInboxTo(&other, self);
            // 繁忙所有者留短队列；不抢他的 runnext。
            if (!first && !n) continue;
            if (!ownerIdle && n <= 1 && !first) continue;
            if (ownerIdle) {
                if (Task* next = takeRunnext(&other)) {
                    if (!first) first = next;
                    else if (!self->runq.push_back(next)) {
                        // 塞不回自己就放回对方 runnext（原子空槽）或全局。
                        if (!putRunnext(&other, next)) {
                            std::lock_guard<std::mutex> lock(mutex_);
                            global_.push_back(next);
                            globalSize_.fetch_add(1, std::memory_order_release);
                            notifyWaiters();
                        }
                    }
                }
            }
            uint32_t want = static_cast<uint32_t>(std::max(size_t(1), n / 2));
            if (!ownerIdle) {
                size_t leave = other.runq.size();
                if (leave <= 1) want = 0;
                else want = std::min(want, static_cast<uint32_t>(leave - 1));
            }
            size_t overflowN = 0;
            if (want) {
                Task* stolen = other.runq.stealTo(self->runq, want, overflow, &overflowN, 64);
                if (!first) first = stolen;
                else if (stolen && !self->runq.push_back(stolen)) {
                    if (overflowN < 64) overflow[overflowN++] = stolen;
                }
            }
            if (overflowN) {
                std::lock_guard<std::mutex> lock(mutex_);
                for (size_t i = 0; i < overflowN; ++i) {
                    global_.push_back(overflow[i]);
                    globalSize_.fetch_add(1, std::memory_order_release);
                }
                notifyWaiters();
            }
            if (first) { steals_.fetch_add(1, std::memory_order_relaxed); return first; }
        }
        return nullptr;
    }
    Task* spinLocal(Machine* self) {
        if (!self->p) return nullptr;
        // 只等收件箱；不问内核。问内核只由守账本的那个人在 parkIdle 里做。
        for (int spins = 0; spins < 48; ++spins) {
            if (self->p->inbox.load(std::memory_order_acquire)) return pollLocal(self->p);
            if (globalSize_.load(std::memory_order_acquire) > 0) return nullptr;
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
        task->scanFp = 0;
        tsanDestroyFiber(task->tsanFiber);
        bool cancelled = task->cancelled.load(std::memory_order_acquire);
        try { if (task->callbacks && task->callbacks->cleanup) (*task->callbacks->cleanup)(); }
        catch (...) { if (!error) error = std::current_exception(); }
        try { task->invokeCompleted(error, cancelled); }
        catch (...) { if (!error) error = std::current_exception(); }
        task->callbacks.reset();
        task->fastResume = nullptr; task->fastCompleted = nullptr; task->fastCtx = nullptr;
        task->error = error;
        task->completionStatus = error ? ResumeStatus::Failed :
            (cancelled ? ResumeStatus::Cancelled : ResumeStatus::Completed);
        task->state.store(Task::Completed, std::memory_order_seq_cst);
        task->done.store(true, std::memory_order_seq_cst);
        {
            std::unique_ptr<std::vector<Task::Waiter>> waiterOverflow;
            Task::Waiter inlineWaiter;
            bool hasInlineWaiter = false;
            {
                std::lock_guard<sync::SpinLock> lock(task->waitLock);
                if (task->inlineWaiterLive) {
                    inlineWaiter = std::move(task->inlineWaiter);
                    task->inlineWaiterLive = false;
                    hasInlineWaiter = true;
                }
                waiterOverflow = std::move(task->waiterOverflow);
            }
            Handle inlineReady;
            bool hasInlineReady = false;
            std::vector<Handle> ready;
            const auto wakeOne = [&](Task::Waiter& registration) {
                if (auto waiter = registration.task.lock()) {
                    bool wake = false;
                    {
                        std::lock_guard<sync::SpinLock> lock(waiter->waitLock);
                        if (waiter->waitGeneration != registration.generation) return;
                        unsigned waiting = Task::Waiting;
                        if (waiter->state.compare_exchange_strong(waiting, Task::Queued,
                                                                  std::memory_order_acq_rel))
                            wake = true;
                    }
                    if (wake) {
                        if (!hasInlineReady) {
                            inlineReady = std::move(waiter);
                            hasInlineReady = true;
                        } else {
                            ready.push_back(std::move(waiter));
                        }
                    }
                }
            };
            if (hasInlineWaiter) wakeOne(inlineWaiter);
            if (waiterOverflow)
                for (auto& registration : *waiterOverflow) wakeOne(registration);
            if (hasInlineReady) wakeLocal(self, inlineReady.get());
            for (auto& waiter : ready) wakeLocal(self, waiter.get());
        }
    }
    void retireTask(Task* task) {
        const bool notifyJoin = task->joinWaiters.load(std::memory_order_seq_cst) > 0;
        Task* published = task;
        auto& retired = liveShards_[task->liveShard].retired;
        published->retiredNext = retired.load(std::memory_order_relaxed);
        while (!retired.compare_exchange_weak(published->retiredNext, published,
                                              std::memory_order_release, std::memory_order_relaxed)) {}
        if (notifyJoin) {
            std::lock_guard<std::mutex> lock(mutex_);
            notifyWaiters();
        }
    }
    void ensureSelfWeak(Task* task) {
        if (!task || !task->selfWeak.expired()) return;
        auto& shard = liveShards_[task->liveShard];
        std::lock_guard<sync::SpinLock> live(shard.lock);
        size_t index = task->liveIndex;
        if (index < shard.tasks.size() && shard.tasks[index].get() == task)
            task->selfWeak = shard.tasks[index];
    }
    void suspendAwaitTask(Machine* self, Task* task, Task* dep) {
        ensureSelfWeak(task);
        // 等待者登记只涉及两个 Task 的 waitLock；按地址顺序加锁避免等待图
        // 出现环时把整个调度器锁死。等待者发布、完成通知与取消/停止的状态
        // 转换走同一把 per-task 锁，不再占用调度器的全局 mutex_。
        Task* first = std::less<Task*>()(task, dep) ? task : dep;
        Task* second = first == task ? dep : task;
        first->waitLock.lock();
        if (second != first) second->waitLock.lock();
        bool wakeNow = false;
        bool needEnqueue = false;
        if (stopping_.load(std::memory_order_seq_cst) || task->cancelledNow()) {
            needEnqueue = true;
        } else if (dep->state.load(std::memory_order_seq_cst) == Task::Completed ||
                   dep->done.load(std::memory_order_seq_cst)) {
            wakeNow = true;
        } else {
            if (!dep->inlineWaiterLive) {
                dep->inlineWaiter = {task->selfWeak, ++task->waitGeneration};
                dep->inlineWaiterLive = true;
            } else {
                if (!dep->waiterOverflow)
                    dep->waiterOverflow = std::make_unique<std::vector<Task::Waiter>>();
                dep->waiterOverflow->push_back({task->selfWeak, ++task->waitGeneration});
            }
            task->state.store(Task::Waiting, std::memory_order_seq_cst);
        }
        if (second != first) second->waitLock.unlock();
        first->waitLock.unlock();
        if (needEnqueue) {
            std::lock_guard<std::mutex> lock(mutex_);
            task->requestCancel(std::memory_order_relaxed);
            enqueueGlobal(task);
            return;
        }
        if (wakeNow) wakeLocal(self, task);
    }
    void suspendAwait(Machine* self, Task* task, const Handle& dependency) {
        suspendAwaitTask(self, task, dependency.get());
    }
    void suspendAwait(Machine* self, Task* task, Task* dependency) {
        suspendAwaitTask(self, task, dependency);
    }
    void suspendSleep(Task* task, std::chrono::milliseconds delay) {
        ensureSysmon();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            {
                std::lock_guard<sync::SpinLock> waitLock(task->waitLock);
                ++task->waitGeneration;
            }
            if (stopping_.load(std::memory_order_acquire) || task->cancelledNow()) {
                task->requestCancel(std::memory_order_release);
                enqueueGlobal(task);
                return;
            }
        }
        int64_t wakeAt = nowSteadyNs() + delay.count() * 1000000LL;
        bool armed = false;
        {
            std::lock_guard<std::mutex> timers(timerMutex_);
            std::lock_guard<sync::SpinLock> waitLock(task->waitLock);
            if (!stopping_.load(std::memory_order_acquire) && !task->cancelledNow()) {
                task->state.store(Task::Waiting, std::memory_order_seq_cst);
                // 计数先于定时器表发布，使无锁读者不会看到“表里有定时器、
                // 计数仍为零”的反向窗口。
                sleepTimerCount_.fetch_add(1, std::memory_order_release);
                try {
                    task->timerIt = timers_.emplace(wakeAt, task);
                } catch (...) {
                    sleepTimerCount_.fetch_sub(1, std::memory_order_release);
                    throw;
                }
                task->timerArmed = true;
                armed = true;
            }
        }
        if (!armed) {
            std::lock_guard<std::mutex> lock(mutex_);
            task->requestCancel(std::memory_order_release);
            enqueueGlobal(task);
            return;
        }
        breakShardIfEarlier(wakeAt);
    }
    void suspendPark(Task* task,
                     std::unique_ptr<std::function<void(std::function<void()>)>> registerWake) {
        ensureSelfWeak(task);
        uint64_t gen = 0;
        Handle handle;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopping_.load(std::memory_order_acquire) || task->cancelledNow()) {
                task->requestCancel(std::memory_order_release);
                enqueueGlobal(task);
                return;
            }
            {
                std::lock_guard<sync::SpinLock> waitLock(task->waitLock);
                gen = ++task->waitGeneration;
                task->state.store(Task::Waiting, std::memory_order_seq_cst);
            }
            handle = task->selfHandle();
        }
        auto wake = [this, handle, gen]() {
            bool wakeNow = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                std::lock_guard<sync::SpinLock> waitLock(handle->waitLock);
                if (handle->waitGeneration != gen) return;
                unsigned waiting = Task::Waiting;
                wakeNow = handle->state.compare_exchange_strong(waiting, Task::Queued,
                                                               std::memory_order_acq_rel);
            }
            if (!wakeNow) return;
            if (auto* worker = here()) {
                if (worker->p) {
                    // Hand a released resource to its waiter promptly.
                    // External notifications still use the global queue.
                    wakeLocal(worker, handle.get());
                    return;
                }
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                enqueueGlobal(handle.get());
                if (!idlePs_.empty() && !searchers_.load(std::memory_order_seq_cst)) wakeSomeone();
            }
        };
        if (registerWake) (*registerWake)(std::move(wake));
        else wake();
    }
    void requeueReady(Machine* self, Task* task) {
        if (task->exclusive || (self && self->exclusive)) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (task->exclusive) pinExclusive(task);
            else enqueueGlobal(task);
            return;
        }
        task->state.store(Task::Queued, std::memory_order_release);
        if (self->p) {
            bool wasEmpty = self->p->runq.empty() && !self->p->runnext.load(std::memory_order_relaxed);
            if (!wasEmpty) yields_.fetch_add(1, std::memory_order_relaxed);
            if (self->p->runq.push_back(task)) {
                if (self->p->runq.size() >= 2 && sleepers_.load(std::memory_order_acquire) > 0)
                    notifyParked();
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
    // bytes：进入生成代码时显式要求的栈量（原生调用者给的预算）。直接体现为
    // 初始预留，这样入口检查能原地扩窗，不必先搬迁。
    StackBlock* takeStack(Machine* machine, size_t bytes = 0) {
        if (bytes < kStackMin) bytes = kStackMin;
        bytes += kStackGuard + kGrowReserve;
        if (machine && machine->cachedStackCount) {
            size_t found = machine->cachedStackCount;
            for (size_t i = 0; i < machine->cachedStackCount; ++i) {
                if (machine->cachedStacks[i]->reserved >= bytes) {
                    found = i;
                    break;
                }
            }
            if (found < machine->cachedStackCount) {
                StackBlock* block = machine->cachedStacks[found];
                machine->cachedStacks[found] =
                    machine->cachedStacks[--machine->cachedStackCount];
                machine->cachedStacks[machine->cachedStackCount] = nullptr;
                if (static_cast<size_t>(block->hi - block->lo) < bytes)
                    StackPool::resizeWindow(block, bytes);
                block->initial = bytes;
                return block;
            }
        }
        return stacks_.alloc(bytes);
    }
    void releaseStack(Machine* machine, StackBlock* block) {
        if (!block) return;
        // 搬迁留下的旧块到这一刻才真正归还（它们此前还垫在执行栈下面）。
        stacks_.drainRetired();
        if (machine && machine->cachedStackCount < kMachineStackCache) {
            // 机器缓存保留最小入口窗口，只撤回超过它的部分。缩到 kStackMin 会把
            // 保护区和增长储备也丢掉，下次入口立刻再扩窗，每个任务多一次撤销/提交。
            StackPool::normalize(block, kStackMinWindow);
            machine->cachedStacks[machine->cachedStackCount++] = block;
            return;
        }
        // 归还到池中时可进一步缩到最小可用窗口；块上的 normalize 由 release 做。
        stacks_.release(block);
    }
    void bindStack(Machine* machine, Task* task) {
        StackThread& thread = stackThread();
        thread.stack = task->stack;
        thread.pool = &stacks_;
        thread.scheduler = this;
        thread.machine = machine;
        thread.task = task;
        thread.rootsDirty = &task->rootsDirty;
        thread.pendingSlot = task->pendingSlot;
        task->fastContext.pendingSlot = task->pendingSlot;
        task->fastContext.stackThread = &thread;
        refreshStackLimit(thread);
        task->refreshEntryLimit();
        machine->runningTask.store(task, std::memory_order_seq_cst);
        task->pollEpoch.fetch_add(1, std::memory_order_release);
        thread.frames = task->stackFrames.load(std::memory_order_acquire);
        thread.grow = &Scheduler::growCallback;
        thread.failed = nullptr;
        thread.onLanguage = 0;
        thread.systemSp = nullptr;
        thread.heldSp = 0;
        thread.need = 0;
        thread.growSp = 0;
        thread.growFp = 0;
        thread.growEntry = 0;
        thread.rootFp = 0;
        thread.pinned = 0;
    }
    void unbindStack() {
        StackThread& thread = stackThread();
        auto* boundTask = static_cast<Task*>(thread.task);
        if (auto* machine = static_cast<Machine*>(thread.machine)) {
            machine->runningTask.store(nullptr, std::memory_order_seq_cst);
            while (machine->runningTaskReaders.load(std::memory_order_seq_cst) != 0)
                sync::relax();
        }
        thread.stack = nullptr;
        thread.task = nullptr;
        thread.frames = nullptr;
        thread.systemSp = nullptr;
        thread.onLanguage = 0;
        thread.scheduler = nullptr;
        thread.grow = nullptr;
        thread.stackLimit = 0;
        thread.pendingSlot = nullptr;
        thread.rootsDirty = nullptr;
        if (boundTask) boundTask->fastContext.stackThread = nullptr;
    }
    // 栈里记录的指针按搬迁增量修正。
    static void shiftStackPointer(uintptr_t& value, uintptr_t lo, uintptr_t hi, uintptr_t delta) {
        if (value >= lo && value < hi) value += delta;
    }
    // 自定义语言栈不在 ASan 的栈模型里。ASan 的 memcpy 拦截器仍会
    // 检查整块复制区间，把合法的栈搬迁误报成 stack-buffer-underflow；用
    // volatile 字节循环直接复制，既不触发拦截器，也不会被优化回 memcpy。
    static CM_NO_RAW_STACK_ASAN void copyRawStack(void* dst, const void* src, size_t bytes) {
#if defined(__SANITIZE_ADDRESS__)
#  define CM_RAW_STACK_COPY_BYTE_LOOP 1
#elif defined(__clang__)
#  if __has_feature(address_sanitizer)
#    define CM_RAW_STACK_COPY_BYTE_LOOP 1
#  endif
#endif
#if defined(CM_RAW_STACK_COPY_BYTE_LOOP)
        auto* d = static_cast<volatile unsigned char*>(dst);
        const auto* s = static_cast<const volatile unsigned char*>(src);
        for (size_t i = 0; i < bytes; ++i) d[i] = s[i];
#else
        // 普通构建不需要绕过拦截器，保持 memcpy 的正常性能。
        std::memcpy(dst, src, bytes);
#endif
#undef CM_RAW_STACK_COPY_BYTE_LOOP
    }
    // 扩栈：优先原地扩窗（地址不变、不复制）；窗口已经到预留上限时搬迁到更大的块。
    // 两种路径都不会改写在语言栈上的 C++ 帧里的局部指针 —— 所以「运行时回调里
    // 进了生成代码」（pinned）时只允许原地扩窗，需要搬迁则干净地报栈溢出。
    void performGrow(StackThread* thread) {
        thread->failed = nullptr;
        thread->growFailed = false;
        try {
            StackBlock* block = thread->stack;
            if (!block || !thread->pool) {
                thread->growFailed = true;
                return;
            }
            // growSp 是生成代码入口处的 sp（返回地址所在）。没有它（例如从 C++
            // 里直接 ensureLanguage）就只能原地扩窗，不能搬迁。
            uintptr_t sp = thread->growSp;
            const bool anchored = sp >= block->lo && sp < block->hi;
            if (!anchored) {
                sp = currentSp();
                if (sp < block->lo || sp > block->hi) {
                    thread->growFailed = true;
                    return;
                }
            }
            const size_t used = static_cast<size_t>(block->hi - sp);
            // 需要的窗口 = 已用 + 保护区 + 即将进入的帧 + 扩容路径自身余量
            const size_t need = used + kStackGuard + thread->need + kGrowReserve;
            if (need <= block->reserved) {
                size_t bytes = static_cast<size_t>(block->hi - block->lo);
                while (bytes < need) bytes *= 2;
                if (bytes > block->reserved) bytes = block->reserved;
                thread->pool->resizeWindow(block, bytes);
                refreshStackLimit(*thread);
                if (auto* task = static_cast<Task*>(thread->task)) task->refreshEntryLimit();
                useLanguageStackBounds(*thread);
                return;
            }
            if (!anchored || thread->pinned || !thread->growFp || need > kStackMax) {
                thread->growFailed = true;
                return;
            }
            relocateStack(thread, block, sp, thread->growFp, thread->growEntry, used, need);
        } catch (...) {
            thread->failed = std::current_exception();
            thread->growFailed = true;
        }
    }
    // 搬迁语言栈：复制到更大的块，沿 RBP 链修正帧指针，然后切到新栈继续执行。
    //
    // 这个函数**绝不返回**：调用它的 C++ 帧都压在旧栈上，随旧栈一起作废。
    // 因此调用前必须确认没有需要析构/解锁的状态（执行到这里的路上没有持锁）。
    // 整块语言栈复制走 copyRawStack；函数内其余仍由 ASan 检查。
    [[noreturn]] void relocateStack(StackThread* thread, StackBlock* old, uintptr_t sp,
                                    uintptr_t fp, uintptr_t entry, size_t used, size_t need) {
        StackPool* pool = thread->pool;
        // 旧块上的东西都还在用，先归还更早退休的块。
        pool->drainRetired();
        StackBlock* fresh = pool->alloc(need);
        const uintptr_t delta = fresh->hi - old->hi;
        copyRawStack(reinterpret_cast<void*>(fresh->hi - used),
                     reinterpret_cast<const void*>(sp), used);
        // RBP 链：生成代码的每一帧都把调用者的帧指针存在 [rbp]。
        // 步长严格向上（地址递增），走到最外层生成帧为止 —— 再往上就是
        // 语言栈根部的 C++ 跳板帧，它的帧指针由最外层生成帧保存的那一格修正。
        uintptr_t cursor = fp;
        while (cursor >= old->lo && cursor < old->hi) {
            if (cursor >= sp) {
                const uintptr_t moved = cursor + delta;
                uintptr_t next = 0;
                copyRawStack(&next, reinterpret_cast<const void*>(moved), sizeof(next));
                if (next >= old->lo && next < old->hi && next > cursor) {
                    const uintptr_t shifted = next + delta;
                    copyRawStack(reinterpret_cast<void*>(moved), &shifted, sizeof(shifted));
                }
                if (next <= cursor || next >= old->hi || next == thread->rootFp) break;
                cursor = next;
            } else {
                break;
            }
        }
        shiftStackPointer(thread->growSp, old->lo, old->hi, delta);
        shiftStackPointer(thread->sp, old->lo, old->hi, delta);
        shiftStackPointer(thread->fp, old->lo, old->hi, delta);
        shiftStackPointer(thread->gcWalkFp, old->lo, old->hi, delta);
        shiftStackPointer(thread->heldSp, old->lo, old->hi, delta);
        shiftStackPointer(thread->rootFp, old->lo, old->hi, delta);
        for (StackFrame* frame = thread->frames; frame; frame = frame->parent)
            shiftStackPointer(frame->base, old->lo, old->hi, delta);
        if (auto* task = static_cast<Task*>(thread->task)) {
            shiftStackPointer(task->savedHeldSp, old->lo, old->hi, delta);
            shiftStackPointer(task->savedFp, old->lo, old->hi, delta);
            shiftStackPointer(task->scanFp, old->lo, old->hi, delta);
        }
        thread->stack = fresh;
        refreshStackLimit(*thread);
        // 任务自己记录的栈块也必须跟着换：任务结束/挂起时按它归还。
        if (auto* task = static_cast<Task*>(thread->task)) {
            task->stack = fresh;
            task->refreshEntryLimit();
        }
        // 旧块此刻还在执行（就在本函数里），交给池延迟归还。
        pool->retire(old);
        useLanguageStackBounds(*thread);
        cm_stack_relocated_return(reinterpret_cast<void*>(sp + delta),
                                  reinterpret_cast<void*>(fp + delta),
                                  reinterpret_cast<void*>(entry));
    }
    static uintptr_t resumeLanguageSp(StackThread& thread) {
        auto inside = [&](uintptr_t sp) {
            return thread.stack && sp >= thread.stack->lo && sp <= thread.stack->hi;
        };
        if (inside(thread.heldSp)) return thread.heldSp;
        if (inside(thread.sp)) return thread.sp;
        return thread.stack->hi;
    }
    // 把当前语言栈缩到 bytes（至少 kStackMin）。已用的部分放不下就保持原样。
    // 只收回窗口并丢弃那部分页面，地址不变，调用方不需要做任何修正。
    void shrinkLanguageTo(size_t bytes) {
        StackThread& thread = stackThread();
        if (!thread.onLanguage || !thread.stack || !thread.pool) return;
        if (bytes < kStackMin) bytes = kStackMin;
        size_t size = static_cast<size_t>(thread.stack->hi - thread.stack->lo);
        if (size <= bytes) return;
        uintptr_t sp = resumeLanguageSp(thread);
        if (sp < thread.stack->lo || sp > thread.stack->hi) return;
        size_t used = static_cast<size_t>(thread.stack->hi - sp);
        if (bytes <= used + kStackGuard) return;
        thread.pool->resizeWindow(thread.stack, bytes);
        useLanguageStackBounds(thread);
        if (auto* task = static_cast<Task*>(thread.task)) task->refreshEntryLimit();
    }
    void shadeFrame(StackFrame* frame) {
        if (!heapPtr() || !frame) return;
        // 指针进 Heap 线程暂存；由 noteCurrentFrames / flushThreadBarriers 一次性合并。
        StackThread& thread = stackThread();
        const uint32_t gen = beginRootScan(thread);
        void* batch[64];
        size_t count = 0;
        auto flush = [&] {
            if (count) {
                heapPtr()->shadeStackBatch(batch, count);
                count = 0;
            }
        };
        for (uint32_t i = 0; i < frame->nbits; ++i) {
            if (!frame->ptrbit(i) && !frame->valuebit(i)) continue;
            uintptr_t addr = frame->base + static_cast<uintptr_t>(i) * sizeof(uintptr_t);
            if (addr % sizeof(uintptr_t)) continue;
            uintptr_t value = 0;
            if (frame->valuebit(i)) {
                value = reinterpret_cast<uintptr_t>(frame->taggedValue(i).reference());
            } else std::memcpy(&value, reinterpret_cast<void*>(addr), sizeof(value));
            if (!value) continue;
            if (rootScanSeen(thread, gen, value)) continue;
            batch[count++] = reinterpret_cast<void*>(value);
            if (count == 64) flush();
        }
        flush();
    }
    StackFrame* pushFrame(StackMap map) {
        ExecutionGate::Read world(executionGate());
        if (!map.nbits || !map.bits) return nullptr;
        if (map.nbits > (1u << 20)) throw std::bad_alloc();
        size_t nbytes = (static_cast<size_t>(map.nbits) + 7) / 8;
        StackThread& thread = stackThread();
        auto* task = static_cast<Task*>(thread.task);
        void* mem = std::malloc(sizeof(StackFrame) + 2 * nbytes);
        if (!mem) throw std::bad_alloc();
        StackFrame* frame = static_cast<StackFrame*>(mem);
        frame->fromInline = 0;
        frame->bits = reinterpret_cast<uint8_t*>(frame + 1);
        frame->values = frame->bits + nbytes;
        frame->base = map.base;
        frame->nbits = map.nbits;
        frame->parent = nullptr;
        std::memcpy(frame->bits, map.bits, nbytes);
        if (map.values) std::memcpy(frame->values, map.values, nbytes);
        else std::memset(frame->values, 0, nbytes);
        frame->parent = thread.frames;
        thread.frames = frame;
        if (task) task->stackFrames.store(frame, std::memory_order_release);
        __atomic_store_n(&frame->markEpoch, 0, __ATOMIC_RELAXED);
        // 整链发布作废。标记期间先把这一帧当前槽上色，返回前再补一次。
        if (task) task->frameScanEpoch.store(0, std::memory_order_release);
        if (heapPtr() && heapPtr()->stackScanRequested()) {
            shadeFrame(frame);
            __atomic_store_n(&frame->markEpoch, heapPtr()->publishedEpoch(), __ATOMIC_RELEASE);
            if (task) task->rootsDirty.store(1, std::memory_order_release);
        } else if (task) {
            task->rootsDirty.store(0, std::memory_order_release);
        }
        return frame;
    }
    void popFrame(StackFrame* frame) {
        ExecutionGate::Read world(executionGate());
        if (!frame) return;
        if (heapPtr() && heapPtr()->stackScanRequested()) {
            const uint64_t epoch = heapPtr()->publishedEpoch();
            if (__atomic_load_n(&frame->markEpoch, __ATOMIC_ACQUIRE) != epoch) {
                shadeFrame(frame);
                __atomic_store_n(&frame->markEpoch, epoch, __ATOMIC_RELEASE);
            }
        }
        StackThread& thread = stackThread();
        StackFrame** link = &thread.frames;
        while (*link && *link != frame) link = &(*link)->parent;
        if (*link) *link = frame->parent;
        auto* task = static_cast<Task*>(thread.task);
        if (task) task->stackFrames.store(thread.frames, std::memory_order_release);
        if (frame->fromInline == 2 && task) {
            frame->parent = task->frameFree;
            task->frameFree = frame;
        } else {
            std::free(frame);
        }
    }
    void clearFrames() {
        StackThread& thread = stackThread();
        while (thread.frames) popFrame(thread.frames);
    }
    static void cooperativeCollect(void* ctx) {
        Scheduler* scheduler = static_cast<Scheduler*>(ctx);
        std::lock_guard<std::mutex> lifecycle(scheduler->lifecycleMutex_);
        if (!scheduler->lifecycleAlive_) return;
        scheduler->collect();
    }
    static bool stackScanIncomplete(void* ctx) {
        return static_cast<Scheduler*>(ctx)->stackScanHoles_.load(std::memory_order_acquire) != 0;
    }
    static void scanStackFrames(void* ctx, void (*visit)(void*, void*), void* visitCtx) {
        Scheduler* self = static_cast<Scheduler*>(ctx);
        bool hole = false;
        for (auto& shard : self->liveShards_) {
            std::lock_guard<sync::SpinLock> lock(shard.lock);
            for (auto& task : shard.tasks) {
            if (!task) continue;
            // 已完成任务的语言栈/帧已释放，不存在待交的根。它可能仍停在
            // execute 的 frame-scan 守护里等待返回；若把这种任务算成扫描
            // 空洞，rootsReadyForSweep 会一直等它，GC 便无法收尾。
            if (task->state.load(std::memory_order_acquire) == Task::Completed)
                continue;
            // 任务正在跑时帧链会摘、会复用。这里不跟过去，交给它自己的交帧。
            int idle = 0;
            if (!task->frameScanState.compare_exchange_strong(idle, -1,
                    std::memory_order_acq_rel, std::memory_order_acquire)) {
                // 从 Running 跌到 Completed 的窗口里也会 CAS 失败；完成后
                // 没有根，不应再留空洞。
                if (task->state.load(std::memory_order_acquire) != Task::Completed)
                    hole = true;
                continue;
            }
            struct FrameScanGuard {
                std::atomic<int>& state;
                ~FrameScanGuard() { state.store(0, std::memory_order_release); }
            } frameOwner{task->frameScanState};
#if CM_ASYNC_PREEMPT
            if (task->asyncStopped.load(std::memory_order_acquire) && task->stack) {
                visitAsyncRoots(task.get(), [&](uintptr_t value) {
                    visit(visitCtx, reinterpret_cast<void*>(value));
                });
            } else
#endif
            if (task->stack && task->scanFp) {
                visitLanguageStack(task->scanFp, task->stack->lo, task->stack->hi,
                    [&](uintptr_t value) { visit(visitCtx, reinterpret_cast<void*>(value)); });
            }
            for (StackFrame* frame = task->stackFrames.load(std::memory_order_acquire); frame; frame = frame->parent) {
                for (uint32_t i = 0; i < frame->nbits; ++i) {
                    if (!frame->ptrbit(i) && !frame->valuebit(i)) continue;
                    uintptr_t addr = frame->base + static_cast<uintptr_t>(i) * sizeof(uintptr_t);
                    if (addr % sizeof(uintptr_t)) continue;
                    uintptr_t value = 0;
                    if (frame->valuebit(i)) {
                        value = reinterpret_cast<uintptr_t>(frame->taggedValue(i).reference());
                    } else std::memcpy(&value, reinterpret_cast<void*>(addr), sizeof(value));
                    if (value) visit(visitCtx, reinterpret_cast<void*>(value));
                }
            }
            }
        }
        self->stackScanHoles_.store(hole ? 1 : 0, std::memory_order_release);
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
    // 给本工人盖 10ms 时间片。只写自己 Machine 上的原子字段，不拿全局锁：
    // 别的工人改的是他们自己的 Machine，不会和这里打架。
    static constexpr int64_t kSliceNs = 10000000LL;
    static void armSlice(Machine* machine) {
        if (!machine) return;
        machine->sliceDeadlineNs.store(steadyNs() + kSliceNs, std::memory_order_release);
        machine->sliceGeneration.fetch_add(1, std::memory_order_release);
    }
    // 有没有别的任务在等这个核？
    //
    // 这是「无竞争就不切换」的唯一判据：纯计算场景（矩阵分块、大数组遍历）
    // 里 runnable <= cores，每次让出都是纯损耗 —— 换栈、换核、working set
    // 从 L2/L3 掉出去，回来要重新拉。实测一次切换 210~250 ns，但真正贵的是
    // 切走之后的重热（10~100 µs）。
    //
    // 无竞争时只检查队列，不读时钟。
    bool hasRunCompetition(Machine* machine) const {
        // 独占线程只跑 main，不因为别的任务在等就让出。
        if (machine && machine->exclusive) return false;
        // 某台 M 没有 P、却拿着 pinned 续体（或刚从原生调用返回），会在
        // borrowP()/nativeWaiters_ 中等待 P。持有 P 的纯计算循环看不到它自己
        // 队列为空，也不会回到 worker 循环顶部的 releaseP 检查；这里必须把
        // native 等待算作竞争，才能触发异步抢占把 P 交出来。
        if (nativeReturnPending_.load(std::memory_order_acquire)) return true;
        // 全局积压：宿主线程提交、唤醒后回投的任务。
        if (globalSize_.load(std::memory_order_acquire) > 0) return true;
        if (!machine) return false;
        Processor* p = machine->publishedP.load(std::memory_order_acquire);
        if (!p) return false;
        // Windows 上被其他 M 捞到的续体会转入所属 M 的 pinned 队列。
        // 只有当前 M 能恢复它，漏判会让自旋任务饿死负责取消它的续体。
        if (machine->pinnedCount.load(std::memory_order_acquire)) return true;
        if (p->inboxPending.load(std::memory_order_acquire)) return true;
        // 本 P 的收件箱：submit 在宿主线程上无 P 时走的正是这条路径，
        // 它**不计入** globalSize_，漏掉它会让「有人在等」看不见（会导致饿死）。
        if (p->inbox.load(std::memory_order_acquire) != nullptr) return true;
        // 本 P 的可运行队列 / 单槽。
        if (p->runnext.load(std::memory_order_acquire) != nullptr) return true;
        return !p->runq.empty();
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
    static CM_NO_RAW_STACK_ASAN uintptr_t fabricateEntry(uintptr_t hi, void (*entry)()) {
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
        hi -= 176;
        std::memset(reinterpret_cast<void*>(hi), 0, 176);
        uint64_t fpcr = 0, fpsr = 0;
        asm volatile("mrs %0, fpcr" : "=r"(fpcr));
        asm volatile("mrs %0, fpsr" : "=r"(fpsr));
        reinterpret_cast<uint64_t*>(hi)[0] = fpcr;
        reinterpret_cast<uint64_t*>(hi)[1] = fpsr;
        reinterpret_cast<uintptr_t*>(hi)[21] = reinterpret_cast<uintptr_t>(entry);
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
        entered.onLanguage = 1;
        entered.hostActive = 0;
        if (machine) {
            entered.systemSp = reinterpret_cast<void*>(machine->g0Sp);
            machine->inLanguage.store(true, std::memory_order_release);
        }
        useLanguageStackBounds(entered);
        bool entryFailed = false;
        if (task) {
            // Generated code checks each frame. Native callers explicitly
            // request their frame capacity; neither path reserves unwind room.
            size_t reserve = task->langBytes;
            if (!reserve || ensureLanguage(reserve)) {
                if (task->langFn) {
                    // 最外层生成帧保存的调用者帧指针就是这里的 rbp；栈搬迁用它
                    // 结束 RBP 链遍历（链的尽头是 fabricateEntry 造出的 0 帧）。
                    entered.rootFp = currentFp();
                    task->langFn(task->langArg);
                    // langFn 内可能挂起并在另一个 OS 线程恢复；这时局部 entered
                    // 指向旧线程的 TLS。重新取当前线程的 StackThread 再清零根帧。
                    stackThreadAfterSwitch().rootFp = 0;
                }
            } else entryFailed = true;
        }
        // resume 可能已在另一个 OS 线程上挂起并再次进入。切回 g0 前重新读取。
        StackThread& thread = stackThreadAfterSwitch();
        task = static_cast<Task*>(thread.task);
        machine = static_cast<Machine*>(thread.machine);
        // No addressable local Action may survive (or be hoisted across) growth.
        // Finish through the stable task object; g0 consumes its fields.
        if (task) task->parkedAction.kind = entryFailed ? Action::Failed : Action::Done;
        thread.yieldKind = 2;
        thread.onLanguage = 0;
        if (machine) machine->inLanguage.store(false, std::memory_order_release);
#if defined(__x86_64__) || defined(__aarch64__)
        useOsStackBounds(thread);
        if (machine) stackSwapFiber(machine->tsanG0Fiber, &task->hostSp, machine->g0Sp);
#else
        (void)machine;
#endif
    }
    static void hostTrampoline() {
        stackThread().hostActive = 1;
        auto* task = static_cast<Task*>(stackThread().task);
        Action action{Action::Done};
        action = task->invokeResume();
        // resume() 可能已在另一个 OS 线程上挂起并结束。该线程
        // 及其机器必须重新读取；g0 上下文属于那台机器。
        StackThread& thread = stackThreadAfterSwitch();
        thread.hostActive = 0;
        task->parkedAction = std::move(action);
        thread.yieldKind = 2;
        auto* machine = static_cast<Machine*>(thread.machine);
#if defined(__x86_64__) || defined(__aarch64__)
        useOsStackBounds(thread);
        stackSwapFiber(machine->tsanG0Fiber, &task->hostSp, machine->g0Sp);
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
        // 挂起前记下帧指针。别的线程只在任务停住时从这里往上读。
        if (thread.onLanguage && thread.stack) {
            const uintptr_t here = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
            if (here >= thread.stack->lo && here + 16 <= thread.stack->hi)
                task->scanFp = here;
        }
        // 挂起前交齐本代的栈根。连接堵在读上时，回收不用一直等到下一个请求。
        // 异步落地区已经用整栈 + 全寄存器快照交过根，而且当前寄存器帧位于
        // 桥帧下面，不能用常规帧链再扫一次；此时跳过。
        if (!(task && task->asyncStopped.load(std::memory_order_acquire)))
            noteCurrentFrames();
        task->savedSystemSp = thread.systemSp;
        task->savedHeldSp = thread.heldSp;
        task->savedFp = thread.fp;
        task->savedHost = thread.hostActive;
        task->savedOnLanguage = thread.onLanguage;
#if defined(_WIN32) || defined(__aarch64__) || CM_THREAD_SANITIZER
        // Windows 的 TEB/宿主栈需要固定，AArch64 上编译器可能缓存 tpidr_el0。
        // TSan 不能把同一条语言栈 fiber 迁到另一台 OS 线程上恢复。
        task->boundMachine.store(machine, std::memory_order_release);
#endif
        // 语言栈上避免整颗 Action 的 move-assign：std::function 析构在紧栈/
        // 栈损坏时会落到空指针（SIGSEGV at 0）。按字段搬，非 Park 不动 registerWake。
        {
            Action& dst = task->parkedAction;
            dst.kind = action.kind;
            dst.delayOrRaw = action.delayOrRaw;
            dst.fd = action.fd;
            dst.events = action.events;
            dst.pollDesc = action.pollDesc;
            dst.deadlineNs = action.deadlineNs;
            dst.dependency = std::move(action.dependency);
            dst.error = std::move(action.error);
            if (action.kind == Action::Park)
                dst.registerWake.swap(action.registerWake);
        }
        thread.yieldKind = 1;
        thread.failed = nullptr;
        task->savedGate = &scheduler->executionGate();
        task->savedGateReads = task->savedGate->dropShared();
        // 挂起后只保留当前活帧和增长储备。已经扩过的窗口继续占着，
        // 百万浅任务叠在一起时会把常驻页抬上去。
        if (thread.onLanguage && thread.stack) {
            uintptr_t sp = thread.heldSp ? thread.heldSp : currentSp();
            if (sp >= thread.stack->lo && sp <= thread.stack->hi) {
                size_t used = static_cast<size_t>(thread.stack->hi - sp);
                size_t keep = used + kStackGuard + kGrowReserve;
                if (keep < kStackMinWindow) keep = kStackMinWindow;
                scheduler->shrinkLanguageTo(keep);
            }
        }
        if (machine) machine->inLanguage.store(false, std::memory_order_release);
#if defined(__x86_64__) || defined(__aarch64__)
        useOsStackBounds(thread);
        stackSwapFiber(machine->tsanG0Fiber, &task->hostSp, machine->g0Sp);
#else
        std::fputs("fatal runtime error: unsupported stack architecture\n", stderr);
    std::abort();
#endif
        // 任务可能已在另一个 OS 线程上恢复。须重新读取线程与
        // 机器：上面的引用属于挂起时所在的那个线程。
        StackThread& resumed = stackThreadAfterSwitch();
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
        if (scheduler->stopping_.load(std::memory_order_acquire)) return ResumeStatus::Stopped;
        if (task->cancelledNow()) return ResumeStatus::Cancelled;
        if (task->pollFailed) {
            task->pollFailed = false;
            return ResumeStatus::WaitFailed;
        }
        return ResumeStatus::Completed;
    }
public:
    // 短 STW 原语：只能由不执行任务的外部线程调用（后续由独立 GC worker 使用）。
    // 返回 true 时所有执行中的任务都已停在异步根点，且 execute 门闩拒绝新任务；
    // 之后必须调用 resumeTheWorld。超时返回 false 并自动恢复。
    bool stopTheWorld(std::chrono::milliseconds timeout = std::chrono::milliseconds(-1)) {
#if CM_ASYNC_PREEMPT
        if (stackThread().task) return false;
        const uint32_t previous =
            worldState_.fetch_or(kWorldStopped, std::memory_order_seq_cst);
        if (previous & kWorldStopped) return false;
        auto empty = [&] {
            return (worldState_.load(std::memory_order_acquire) &
                    kWorldActiveMask) == 0;
        };
        bool stopped = false;
        {
            std::unique_lock<std::mutex> lock(worldMutex_);
            if (timeout.count() < 0) {
                worldDrainedCv_.wait(lock, empty);
                stopped = true;
            } else {
                stopped = worldDrainedCv_.wait_for(lock, timeout, empty);
            }
            if (!stopped)
                worldState_.fetch_and(~kWorldStopped, std::memory_order_acq_rel);
        }
        if (!stopped) worldStopCv_.notify_all();
        return stopped;
#else
        (void)timeout;
        return false;
#endif
    }
    void resumeTheWorld() {
#if CM_ASYNC_PREEMPT
        {
            std::lock_guard<std::mutex> lock(worldMutex_);
            worldState_.fetch_and(~kWorldStopped, std::memory_order_acq_rel);
        }
        worldStopCv_.notify_all();
#endif
    }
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
        if (!pollShards_.empty()) {
            size_t shard = pollAssign_.fetch_add(1, std::memory_order_relaxed) % pollShards_.size();
            pd->shard = static_cast<uint16_t>(shard);
            int err = pollShards_[shard]->events->add(fd, ev, pd);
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
        PollShard* shard = pd->shard < pollShards_.size() ? pollShards_[pd->shard].get() : nullptr;
        if (shard && shard->events && fd >= 0) shard->events->remove(fd, ev);
        Task* rTask = netpollUnblock(pd, pd->rg, pd->rGen, false, true, false);
        Task* wTask = netpollUnblock(pd, pd->wg, pd->wGen, false, true, false);
        Machine* self = here();
        if (rTask) dispatchReadyTask(self, rTask);
        if (wTask && wTask != rTask) dispatchReadyTask(self, wTask);
        purgePollTimers(pd);
        if (!shard) return;
        PollDesc* head = shard->retire.load(std::memory_order_relaxed);
        do {
            pd->nextFree = head;
        } while (!shard->retire.compare_exchange_weak(head, pd,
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
            if (putRunnext(self->p, task) || self->p->runq.push_back(task)) {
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
            while (pushedLocal < count) {
                if (putRunnext(self->p, batch[pushedLocal])) {
                    ++pushedLocal;
                    continue;
                }
                if (self->p->runq.push_back(batch[pushedLocal])) {
                    ++pushedLocal;
                    continue;
                }
                break;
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

    void pumpAllPollTimers() {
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
                if (n) distributeReady(batch, n);
                if (n < 64) break;
            }
        }
    }

    size_t harvestPollBatch(PollShard& shard, int timeoutMs, Task** out, size_t outCap) {
        if (!shard.events || outCap == 0) return 0;
        // 无论等待超时如何，都不排队争抢收割资格。
        bool expected = false;
        if (!shard.harvesting.compare_exchange_strong(expected, true,
                std::memory_order_acq_rel, std::memory_order_acquire)) return 0;
        struct ClearHarvesting {
            std::atomic<bool>* flag;
            ~ClearHarvesting() { flag->store(false, std::memory_order_release); }
        } clearHarvesting{&shard.harvesting};
        std::unique_lock<std::mutex> harvestLock(shard.harvestMu, std::try_to_lock);
        if (!harvestLock.owns_lock()) return 0;
        size_t woken = 0;
        int wait = timeoutMs;
        while (woken < outCap) {
            PollEvent events[128];
            size_t room = outCap - woken;
            size_t evCap = std::min<size_t>(128, room);
            int n = 0;
            try { n = shard.events->poll(wait, events, evCap); }
            catch (...) { break; }
            wait = 0; // 后续只非阻塞把账本掏到上限
            if (n <= 0) break;
            size_t before = woken;
            for (int i = 0; i < n && woken < outCap; ++i) {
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
                if (rTask && woken < outCap) out[woken++] = rTask;
                if (wTask && wTask != rTask && woken < outCap) out[woken++] = wTask;
            }
            // 电平触发后端（WSAPoll）会对已投递但尚未运行的描述符反复报就绪。
            // 这一轮没有唤出新任务，继续问只会拿到同一批旧事件：必须收工，
            // 否则批次永远填不满，已唤醒的任务也永远发不出去。
            if (woken == before) break;
            if (static_cast<size_t>(n) < evCap) break;
        }
        // 这条队列自己的双代隔离。别的队列正在收割的描述符不会出现在这里。
        PollDesc* freshRetired = shard.retire.exchange(nullptr, std::memory_order_acq_rel);
        if (shard.quarantine || freshRetired) {
            if (shard.quarantine) {
                std::lock_guard<std::mutex> allocLock(pollAllocMu_);
                PollDesc* cur = shard.quarantine;
                while (cur) {
                    PollDesc* next = cur->nextFree;
                    cur->nextFree = pollFree_;
                    pollFree_ = cur;
                    cur = next;
                }
            }
            shard.quarantine = freshRetired;
        }
        return woken;
    }

    // 只泵本 P 到期的套接字定时器。kevent 只在 parkIdle 里由守账本的人调用。
    Task* tryPumpPollTimers(Machine* self) {
        if (!self || !self->p) return nullptr;
        int64_t nextNs = self->p->nextTimerNs.load(std::memory_order_relaxed);
        if (nextNs == INT64_MAX || nextNs > approxNowNs_.load(std::memory_order_relaxed) + 4000000LL)
            return nullptr;
        Task* batch[64];
        int64_t nowNs = nowSteadyNs();
        size_t count = pumpProcessorTimers(self->p, nowNs, batch, 64);
        if (count == 0) return nullptr;
        if (count > 1) distributeReady(batch + 1, count - 1);
        return batch[0];
    }

    void notifyTask(Task* task) {
        // 协作路径只靠 pollEpoch / 时间片；不再从外部打断正在跑的协程。
        task->pollEpoch.fetch_add(1, std::memory_order_release);
        // 异步目标的循环默认不插 poll，调用点只看 pending。取消写进当前
        // 任务的 pending 槽后，下一次运行时调用返回就能展开 atomic/defer。
        if (!task->cancelledNow() || !task->pendingSlot) return;
        void* sentinel = cancelSentinel_.load(std::memory_order_acquire);
        if (!sentinel) return;
        void* current = __atomic_load_n(task->pendingSlot, __ATOMIC_ACQUIRE);
        if (!current)
            __atomic_store_n(task->pendingSlot, sentinel, __ATOMIC_RELEASE);
    }

    // 单工人上的空循环不会自己进函数入口。任务 sleep 挂在 timers_ 上，
    // 此时工人仍在跑自旋任务，sleepers_（空闲机器计数）仍是 0。
    // 必须看见 timers_ / 套接字到期，并在到期后把任务放回队列，再抬 pollEpoch，
    // 让 --safepoints=poll 和写过根槽的循环进入 cm_safepoint 去收割并让出。
    void notifySysmonOnExecutionStart(bool first) {
        if (!first) return;
        if (sysmonWaiting_.load(std::memory_order_seq_cst)) {
            std::lock_guard<std::mutex> lock(sysmonWaitMutex_);
            ++sysmonWakeSeq_;
            sysmonWaitCv_.notify_one();
        }
    }

    void sysmonLoop() {
        while (!stopping_.load(std::memory_order_acquire)) {
            if (!executingTasks()) {
                std::unique_lock<std::mutex> wait(sysmonWaitMutex_);
                const uint64_t seq = sysmonWakeSeq_;
                sysmonWaiting_.store(true, std::memory_order_seq_cst);
                if (!executingTasks()) {
                    sysmonWaitCv_.wait_for(wait, std::chrono::milliseconds(10), [&] {
                        return stopping_.load(std::memory_order_acquire) ||
                               sysmonWakeSeq_ != seq;
                    });
                }
                sysmonWaiting_.store(false, std::memory_order_seq_cst);
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (stopping_.load(std::memory_order_acquire)) break;
            const bool taskSleepers = sleepTimersPending();
            if (taskSleepers) {
                nowSteadyNs();
                std::vector<Task*> due = takeDueSleepers();
                if (!due.empty()) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    enqueueDue(due);
                }
            }
            Heap* heap = heapPtr();
            const bool sweeping = heap && heap->sweeping();
            const bool stackScan = heap && heap->stackScanRequested();
            const bool finalizers = heap && heap->pendingFinalizers() > 0;
            const bool gcNeed = heap && (sweeping || stackScan ||
                heap->markStartCheckpointPending() || heap->shouldFinishMark() || finalizers);
            bool need = taskSleepers || sleepers_.load(std::memory_order_acquire) > 0;
            if (!need) {
                need = stackScan;
            }
            if (!need) {
                need = finalizers;
            }
            if (!need && sweeping) need = true;
            if (!need) need = anyMachineNeedsNotification();
            if (!need) need = executionGate().exclusivePending();
            if (!need) need = worldStopRequested();
            if (!need) {
                for (auto& p : processors_) {
                    if (p.nextTimerNs.load(std::memory_order_acquire) != INT64_MAX) {
                        need = true;
                        break;
                    }
                }
            }
            if (gcNeed && gcWorkerActive_.load(std::memory_order_acquire))
                gcWorkerWake_.notify_one();
            if (!need) continue;
#if CM_ASYNC_PREEMPT
            pollAsyncPreemption();
#endif
            // 标记结束后即使没有新分配，也由监控线程把清扫推进到收尾并归还空 span。
            // 异步目标的独立 GC worker 存活时由它独占后台推进，监控线程不再
            // 重复 step，CPU 限速才有意义。
            if (sweeping && heap && !gcWorkerActive_.load(std::memory_order_acquire)) {
                Heap::GcCpuScope gcCpu(*heap, Heap::GcCpuRole::Monitor);
                heap->step(4096, false);
            }
            if (heap) {
                Heap::GcCpuScope gcCpu(*heap, Heap::GcCpuRole::Monitor);
                heap->runFinalizers(8);
            }
            bumpRunningTaskEpochs();
        }
    }

    // 独立 GC 驱动线程：推进标记/清扫，并在自动标记终结时通过短 STW 强制
    // 尚未交帧的语言任务停在根点，扫描完根后再收尾。显式 gcCollect 仍可直接
    // 走协作路径；停世界超时则回退到 rootsReadyForSweep 的协作收尾。
    bool gcWorkerHasWork(Heap* heap) {
        if (!heap) return false;
        return heap->stackScanRequested() || heap->sweeping() ||
               heap->markStartCheckpointPending() || heap->shouldFinishMark() ||
               heap->pendingFinalizers() > 0;
    }

    void gcWorkerLoop() {
#if CM_ASYNC_PREEMPT
        while (!stopping_.load(std::memory_order_acquire)) {
            if (!gcWorkerHasWork(heapPtr())) {
                std::unique_lock<std::mutex> wait(gcWorkerWakeMutex_);
                gcWorkerWake_.wait_for(wait, std::chrono::milliseconds(50), [&] {
                    return stopping_.load(std::memory_order_acquire);
                });
                continue;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            if (stopping_.load(std::memory_order_acquire)) break;
            try {
                Heap* heap = heapPtr();
                if (!heap) continue;
                Heap::GcCpuScope gcCpu(*heap, Heap::GcCpuRole::Worker);
                heap->runFinalizers(8);
                if (heap->stackScanRequested() || heap->sweeping()) {
                    const int64_t workStart = nowSteadyNs();
                    heap->step(4096, false);
                    const unsigned cpu = heap->gcCpuPercent();
                    if (cpu > 0 && cpu < 100) {
                        const int64_t work =
                            std::max<int64_t>(1, nowSteadyNs() - workStart);
                        const int64_t target = work * 100 / cpu;
                        const int64_t extra = target - work - 1000000;
                        if (extra > 0)
                            std::this_thread::sleep_for(
                                std::chrono::nanoseconds(extra));
                    }
                }
                if (heap->markStartCheckpointPending()) {
                    if (!heap->markBeginComplete() ||
                        stopping_.load(std::memory_order_acquire))
                        continue;
                    const int64_t waitStart = nowSteadyNs();
                    if (stopTheWorld(std::chrono::milliseconds(20))) {
                        const int64_t stopDone = nowSteadyNs();
                        rootsReadyForSweep();
                        heap->finishMarkStartCheckpoint();
                        resumeTheWorld();
                        const int64_t pauseEnd = nowSteadyNs();
                        heap->noteMarkStartStw(
                            true, static_cast<uint64_t>(stopDone - waitStart),
                            static_cast<uint64_t>(pauseEnd - stopDone));
                    } else {
                        // 超时也执行一次协作的根扫描后放行标记，避免开始边界
                        // 在原生长调用下永久卡住整个标记阶段。
                        rootsReadyForSweep();
                        heap->finishMarkStartCheckpoint();
                        heap->noteMarkStartStw(
                            false, static_cast<uint64_t>(nowSteadyNs() - waitStart), 0);
                    }
                    continue;
                }
                if (!heap->shouldFinishMark() ||
                    stopping_.load(std::memory_order_acquire))
                    continue;
                // 20ms 只是兜底上限；正常语言任务在下一个根点停住后立即返回。
                const int64_t waitStart = nowSteadyNs();
                if (stopTheWorld(std::chrono::milliseconds(20))) {
                    const int64_t stopDone = nowSteadyNs();
                    const bool finish =
                        !stopping_.load(std::memory_order_acquire) &&
                        rootsReadyForSweep();
                    if (finish) heap->finishMark();
                    resumeTheWorld();
                    const int64_t pauseEnd = nowSteadyNs();
                    const uint64_t waitNs = static_cast<uint64_t>(stopDone - waitStart);
                    const uint64_t pauseNs = static_cast<uint64_t>(pauseEnd - stopDone);
                    if (finish) heap->noteMarkFinishStw(true, waitNs, pauseNs);
                    else heap->noteMarkFinishStwLatencyOnly(waitNs, pauseNs);
                    continue;
                }
                const uint64_t waitNs = static_cast<uint64_t>(nowSteadyNs() - waitStart);
                if (stopping_.load(std::memory_order_acquire)) continue;
                heap->noteMarkFinishStw(false, waitNs, 0);
                if (rootsReadyForSweep()) heap->finishMark();
            } catch (...) {
                // 扫描/收尾期间异常时必须解除停世界，不能让任务永久停在
                // execute 门闩外。异常留给正常调度路径在下一轮重试。
                if (worldStopRequested()) resumeTheWorld();
            }
        }
#endif
    }

    // 独占门闩 / 堆事件：只抬本调度器正在跑的任务代际，供 Poll 进慢路径。
    static void epochNotify(void* context, const void* source) {
        auto* scheduler = static_cast<Scheduler*>(context);
        auto* heap = scheduler->pollHeap_.load(std::memory_order_acquire);
        if (source && source != heap &&
            source != (heap ? &heap->executionGate() : &scheduler->unattachedGate_))
            return;
        scheduler->bumpRunningTaskEpochs();
    }

    void suspendNetPoll(Machine* self, Task* task, PollDesc* pd, short events, int64_t deadlineNs) {
        if (!pd || pd->closing.load(std::memory_order_acquire) ||
            stopping_.load(std::memory_order_acquire) || task->cancelledNow()) {
            if (stopping_.load(std::memory_order_acquire) || task->cancelledNow())
                task->requestCancel(std::memory_order_release);
            wakeLocal(self, task);
            return;
        }
        if (deadlineNs > 0 && nowSteadyNs() >= deadlineNs) {
            wakeLocal(self, task);
            return;
        }
        ensureSelfWeak(task);
        Handle keepAlive = task->selfHandle();
        short ev = events ? events : static_cast<short>(POLLIN);
        task->pollFailed = false;
        task->pollDesc.store(pd, std::memory_order_relaxed);
        {
            std::lock_guard<sync::SpinLock> waitLock(task->waitLock);
            ++task->waitGeneration;
            task->state.store(Task::Waiting, std::memory_order_seq_cst);
        }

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
                    keepAlive->requestCancel(std::memory_order_release);
                dispatchReadyTask(self, task);
            }
            return;
        }

        if (deadlineNs > 0) {
            Processor* timerP = (self && self->p) ? self->p : &processors_[0];
            if (rArmed) pushPollTimer(timerP, PollTimer{deadlineNs, pd, rArmedGen, POLLIN});
            if (wArmed) pushPollTimer(timerP, PollTimer{deadlineNs, pd, wArmedGen, POLLOUT});
            breakShardIfEarlier(deadlineNs);
        }
    }

    void suspendPoll(Machine* self, Task* task, const Action& action) {
        short ev = action.events ? action.events : static_cast<short>(POLLIN);
        if (action.pollDesc) {
            suspendNetPoll(self, task, action.pollDesc, ev, action.deadlineNs);
            return;
        }
        if (stopping_.load(std::memory_order_acquire) || task->cancelledNow()) {
            task->requestCancel(std::memory_order_release);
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
        if (action.delayOrRaw.delay.count() == 0) {
            closePoll(pd);
            wakeLocal(self, task);
            return;
        }
        task->oneshotPoll = pd;
        int64_t deadlineNs = action.delayOrRaw.delay.count() < 0
            ? 0
            : nowSteadyNs() + action.delayOrRaw.delay.count() * 1000000LL;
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
        task->scanFp = 0;
        task->hostSp = 0;
        stackThread().stack = nullptr;
        stackThread().onLanguage = 0;
        stackThread().frames = nullptr;
        stackThread().systemSp = nullptr;
        releaseStack(self, block);
        tsanDestroyFiber(task->tsanFiber);
    }
    // 从 g0 切到语言栈。resume 为真时回到挂起的语言帧，否则从栈顶进入生成代码。
#if CM_ASYNC_PREEMPT
    CmAsyncContext* acquireAsyncContext(Machine* self) {
        if (self) {
            if (self->cachedAsyncContextCount)
                return self->cachedAsyncContexts[--self->cachedAsyncContextCount];
        }
        return new CmAsyncContext{};
    }
    void releaseAsyncContext(Machine* self, CmAsyncContext* context) {
        if (!context) return;
        if (self && self->cachedAsyncContextCount < Machine::kCachedAsyncContexts) {
            self->cachedAsyncContexts[self->cachedAsyncContextCount++] = context;
            return;
        }
        delete context;
    }
#endif
    void driveLanguage(Machine* self, Task* task, bool resume, Action& action, std::exception_ptr& error, bool& yielded) {
        if (!task->stack) task->stack = takeStack(self, task->langBytes);
#if CM_ASYNC_PREEMPT
        if (!task->asyncContext) task->asyncContext = acquireAsyncContext(self);
#endif
        bindStack(self, task);
        if (!self->tsanG0Fiber) self->tsanG0Fiber = tsanCurrentFiber();
        if (!task->tsanFiber) task->tsanFiber = tsanCreateFiber();
        // 时间片惰性武装：只有确认存在竞争时才读时钟（见 yieldIfSliceExpired）。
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
#if defined(__aarch64__) && !defined(_WIN32)
        if (resume) stackSwapFiber(task->tsanFiber, &self->g0Sp, task->hostSp);
        else stackSwapEnterFiber(task->tsanFiber, &self->g0Sp, task->hostSp);
#else
        stackSwapFiber(task->tsanFiber, &self->g0Sp, task->hostSp);
#endif
        useOsStackBounds(stackThread());
        {
            Action& parked = task->parkedAction;
            action.kind = parked.kind;
            action.delayOrRaw = parked.delayOrRaw;
            action.dependency = std::move(parked.dependency);
            action.error = std::move(parked.error);
            action.fd = parked.fd;
            action.events = parked.events;
            action.pollDesc = parked.pollDesc;
            action.deadlineNs = parked.deadlineNs;
            if (parked.kind == Action::Park)
                action.registerWake.swap(parked.registerWake);
            parked.kind = Action::Done;
        }
        error = stackThread().failed;
        stackThread().failed = nullptr;
        yielded = stackThread().yieldKind == 1;
        stackThread().hostActive = 0;
#else
        (void)self; (void)resume;
        action = task->invokeResume();
        error = nullptr;
        yielded = false;
#endif
#if CM_ASYNC_PREEMPT
        // Async-stopped tasks need the snapshot until they resume (GC scans the
        // saved registers). Otherwise the task is back on g0 and the context can
        // be recycled immediately.
        if (task->asyncContext && !task->asyncStopped.load(std::memory_order_acquire)) {
            releaseAsyncContext(self, task->asyncContext);
            task->asyncContext = nullptr;
        }
#endif
    }
    void leaveWorldExecution() {
        const uint32_t previous = worldState_.fetch_sub(
            1, std::memory_order_acq_rel);
        if ((previous & kWorldStopped) &&
            (previous & kWorldActiveMask) == 1) {
            std::lock_guard<std::mutex> lock(worldMutex_);
            worldDrainedCv_.notify_all();
        }
    }
    void waitWhileWorldStopped(Machine* self) {
        if (self && self->p) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (self->p) releaseP(self);
        }
        std::unique_lock<std::mutex> lock(worldMutex_);
        worldStopCv_.wait(lock, [&] {
            return (worldState_.load(std::memory_order_acquire) &
                    kWorldStopped) == 0 ||
                   stopping_.load(std::memory_order_acquire);
        });
    }
    void execute(Machine* self, Task* task) {
        auto* owner=static_cast<Machine*>(task->boundMachine.load(std::memory_order_acquire));
        if (owner && owner != self) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                owner->pinned.push_back(task);
                owner->pinnedCount.fetch_add(1, std::memory_order_release);
            }
            wakeMachine(owner);
            return;
        }
        struct WorldExecution {
            Scheduler* scheduler;
            ~WorldExecution() { scheduler->leaveWorldExecution(); }
        };
        uint32_t worldState = worldState_.load(std::memory_order_acquire);
        for (;;) {
#if CM_ASYNC_PREEMPT
            if (worldState & kWorldStopped) {
                requeueReady(self, task);
                waitWhileWorldStopped(self);
                return;
            }
#endif
            if (worldState_.compare_exchange_weak(
                    worldState, worldState + 1, std::memory_order_acq_rel,
                    std::memory_order_acquire))
                break;
        }
        const bool firstExecution = (worldState & kWorldActiveMask) == 0;
        WorldExecution worldExecution{this};
        notifySysmonOnExecutionStart(firstExecution);
        unsigned queued = Task::Queued;
        if (!task->state.compare_exchange_strong(queued, Task::Running, std::memory_order_acq_rel)) return;
        // 任务在最后一个 frame-scan 守护释放之后才撤销 live_ 的强引用；
        // drainShard 会暂缓仍带守护的 retired 节点，因此无需每次 execute
        // 再 lock 一次自弱句柄。
        struct RetireGuard {
            Scheduler* scheduler;
            Task* task;
            ~RetireGuard() {
                if (task) scheduler->retireTask(task);
            }
        } retireGuard{this, nullptr};
        // 进入执行：深度 +1。仅当扫描者独占时短暂自旋。
        // 扫描者可能在其他核上等待 CPU；长时间自旋时让出时间片，避免
        // 抢占式调度下把扫描者饿死，也避免把整台机器烧在一个等待上。
        unsigned scanSpins = 0;
        for (;;) {
            int cur = task->frameScanState.load(std::memory_order_acquire);
            if (cur >= 0) {
                if (task->frameScanState.compare_exchange_weak(cur, cur + 1,
                        std::memory_order_acq_rel, std::memory_order_acquire)) break;
                continue;
            }
            if ((++scanSpins & 63u) == 0) std::this_thread::yield();
            sync::relax();
        }
        struct FrameScanGuard {
            std::atomic<int>& state;
            ~FrameScanGuard() { state.fetch_sub(1, std::memory_order_release); }
        } frameOwner{task->frameScanState};

        struct Running {
            explicit Running(Scheduler* s, Machine* m) : scheduler(s), machine(m) {
                if (machine) machine->busyLocal.fetch_add(1, std::memory_order_relaxed);
                else scheduler->busy_.fetch_add(1, std::memory_order_acq_rel);
            }
            ~Running() {
                if (machine) {
                    // 归零且正在停止时才付全局代价（每机器一次，不是每任务一次）。
                    if (machine->busyLocal.fetch_sub(1, std::memory_order_release) == 1 &&
                        scheduler->stopping_.load(std::memory_order_acquire)) {
                        std::lock_guard<std::mutex> lock(scheduler->mutex_);
                        scheduler->notifyWaiters();
                    }
                } else if (scheduler->busy_.fetch_sub(1, std::memory_order_acq_rel) == 1 &&
                           scheduler->stopping_.load(std::memory_order_acquire)) {
                    std::lock_guard<std::mutex> lock(scheduler->mutex_);
                    scheduler->notifyWaiters();
                }
            }
            Scheduler* scheduler;
            Machine* machine;
        } running(this, self);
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
                noteCurrentFrames();
                self->inLanguage.store(false, std::memory_order_release);
                for (;;) {
                    bool resumeLang = resumeParked && task->savedOnLanguage && task->stack;
                    bool freshLang = task->langFn && !task->langDone;
                    if (resumeLang || freshLang) {
#if defined(_WIN32) || defined(__aarch64__) || CM_THREAD_SANITIZER
                        // Windows 的 TEB/宿主栈需要固定，AArch64 上编译器可能缓存
                        // tpidr_el0；带 C++ 帧的语言栈必须回到同一个 M 恢复。
                        // TSan 的 fiber 也不能迁到另一台 OS 线程上。
                        task->boundMachine.store(self, std::memory_order_release);
#endif
                        driveLanguage(self, task, resumeLang, action, error, yielded);
                        if (yielded) break;
                        if (!error && !task->exclusive) task->boundMachine = nullptr;
                        retireLanguage(self, task);
                        resumeParked = false;
                        if (error || action.kind == Action::Failed) {
                            if (!error) error = std::make_exception_ptr(std::runtime_error("language stack entry failed"));
                            break;
                        }
                        continue;
                    }
                    action = task->invokeResume();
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
            task->scanFp = 0;
            task->hostSp = 0;
            tsanDestroyFiber(task->tsanFiber);
        }
        if (!self->p) {
            std::unique_lock<std::mutex> lock(mutex_);
            while (!self->p) {
                if (acquireP(self)) break;
                if (stopping_.load(std::memory_order_acquire)) break;
                changed_.wait(lock);
            }
        }
        if (!error && !task->cancelledNow() && action.kind == Action::Await &&
            (!action.dependency || action.dependency->owner != this || action.dependency.get() == task))
            error = std::make_exception_ptr(std::invalid_argument("invalid await dependency"));
        else if (!error && !task->cancelledNow() && action.kind == Action::AwaitRaw) {
            Task* dependency = action.delayOrRaw.raw;
            if (!dependency || dependency->owner != this || dependency == task)
                error = std::make_exception_ptr(std::invalid_argument("invalid await dependency"));
        }
        if (!yielded && (error || task->cancelled.load(std::memory_order_acquire) || action.kind == Action::Done)) {
            finishTask(self, task, error);
            retireGuard.task = task;
        }
        else if (action.kind == Action::Await) suspendAwait(self, task, action.dependency);
        else if (action.kind == Action::AwaitRaw) suspendAwait(self, task, action.delayOrRaw.raw);
        else if (action.kind == Action::Sleep) suspendSleep(task, action.delayOrRaw.delay);
        else if (action.kind == Action::Poll) suspendPoll(self, task, action);
        else if (action.kind == Action::Park) suspendPark(task, std::move(action.registerWake));
        else if (action.kind == Action::Preempted) {
            // 丢本地环尾，让本轮还能先看定时器 / 收件箱，再回头跑它。
            // 独占任务只回到自己的线程，不进这条共享队列。
            slicePreempts_.fetch_add(1, std::memory_order_relaxed);
            if (task->exclusive) {
                std::lock_guard<std::mutex> lock(mutex_);
                pinExclusive(task);
            } else {
                task->state.store(Task::Queued, std::memory_order_release);
                if (!(self->p && self->p->runq.push_back(task))) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    enqueueGlobal(task);
                }
            }
        } else requeueReady(self, task);
        // 必须在 resume 同一线程上倒空暂存；放到 run() 循环里时 O2 下可能已看不到 TLS。
        if (Heap* heap = heapPtr()) heapPtr()->flushThreadBarriers();
    }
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
        prepareSystemStack();
#endif
        tls() = self;
        self->tsanG0Fiber = tsanCurrentFiber();
#if CM_ASYNC_PREEMPT
        bool asyncSignalReady = false;
        void* asyncSignalHandle = asyncPreemptThreadPrepare(asyncSignalReady);
        struct AsyncSignalExit {
            Machine* machine;
            void* handle;
            ~AsyncSignalExit() {
                if (machine) machine->signalReady.store(false, std::memory_order_release);
                if (machine) machine->interruptThread.store(0, std::memory_order_release);
                if (handle) asyncPreemptThreadCleanup(handle);
            }
        } asyncSignalExit{self, asyncSignalHandle};
        self->interruptThread.store(asyncThreadHandle(), std::memory_order_release);
        self->signalReady.store(asyncSignalReady, std::memory_order_release);
#endif
        interruptSetupDone_.fetch_add(1, std::memory_order_release);
        // 离开循环时解除本线程的 P 绑定，使之后的存储无法记录到 P 缓冲区。
        struct Unbind { Scheduler* owner; ~Unbind() { if (Heap* heap = owner->heapPtr()) heap->unbindBarrier(); } } unbind{this};
        for (;;) {
            maybeStartBackground();
            if (self->p && nativeReturnPending_.load(std::memory_order_acquire)) {
                std::lock_guard<std::mutex> lock(mutex_);
                if (!nativeWaiters_.empty()) releaseP(self);
            }
            if (!self->p) {
                std::lock_guard<std::mutex> lock(mutex_);
                if (!self->p) acquireP(self);
            }
            if (!self->p && self->pinnedCount.load(std::memory_order_acquire) > 0) {
                // A machine can own a pinned continuation while it has no P
                // (for example after a native handoff or a world stop). It
                // cannot park idle because there is pinned work, but it also
                // cannot run that work without a P; borrow one instead of
                // spinning forever while other idle machines hold their Ps.
                (void)borrowP(self);
            }
            if (!self->p) {
                if (shouldExit()) break;
                parkIdle(self);
                if (shouldExit()) break;
                continue;
            }
            if (self->p &&
                (idlePCount_.load(std::memory_order_relaxed) > 0 ||
                 awake_.load(std::memory_order_relaxed) == nullptr)) {
                awake_.store(self->p, std::memory_order_release);
            }
            Heap* heap = heapPtr();
            if (heap && self->p && heap->stackScanRequested()) {
                heap->flushThreadBarriers();
                std::vector<void*> buffered;
                {
                    std::lock_guard<std::mutex> local(self->p->mu);
                    buffered.swap(self->p->barrier);
                }
                if (!buffered.empty()) heap->flushBuffer(buffered);
            }
            Task* task = nullptr;
            if(self->pinnedCount.load(std::memory_order_acquire)) {
                std::lock_guard<std::mutex> lock(mutex_);
                task=self->pinned.front();self->pinned.pop_front();self->pinnedCount.fetch_sub(1,std::memory_order_release);
            }
            if (!task && self->p) {
                size_t tick = ++self->p->ticks;
                if (tick % 61 == 0) {
                    std::vector<Task*> due = takeDueSleepers();
                    if (!due.empty()) distributeReady(due.data(), due.size());
                    if (!task && globalSize_.load(std::memory_order_acquire) > 0) {
                        std::lock_guard<std::mutex> lock(mutex_);
                        task = pullGlobal(self->p, 1);
                    }
                }
                if (!task && (tick & 31) == 0) task = tryPumpPollTimers(self);
            }
            // 本地有活先跑；搜人计数只在本地空了之后抬。
            if (!task && self->p) task = pollLocal(self->p);
            if (!task) beginSearch(self);
            if (!task && self->p) task = steal(self->p);
            if (!task && self->p) task = spinLocal(self);
            if (!task && self->p && globalSize_.load(std::memory_order_acquire) > 0) {
                std::lock_guard<std::mutex> lock(mutex_);
                size_t batch = std::max(size_t(1), global_.size() / std::max(processors_.size(), size_t(1)));
                task = pullGlobal(self->p, batch);
            }
            if (!task) {
                if (shouldExit()) break;
                parkIdle(self);
                continue;
            }
            endSearch(self);
            // 本 M 即将运行用户代码，不再搜索队列。
            // 进入该代码之前，先移交发现工作的职责。
            publishWork();
            // 搜索之后再绑定：本轮搜索期间可能已发生 attach。
            if (Heap* heap = heapPtr()) {
                if (self->p) heapPtr()->bindBarrier(&self->p->barrier, &self->p->mu,
                                                     &self->p->allocCache, &self->p->remembered);
                else heapPtr()->unbindBarrier();
            }
            execute(self, task);
            // execute 末尾已倒 TLS 暂存；这里只在标记期再清一次并尝试收尾。
            if (heapPtr() && heapPtr()->stackScanRequested()) heapPtr()->flushThreadBarriers();
            tryFinishMark();
            if (Task* stop = callerStop_.load(std::memory_order_acquire)) {
                if (stop->done.load(std::memory_order_acquire)) break;
            }
        }
        std::lock_guard<std::mutex> lock(mutex_);
        endSearch(self);
        releaseP(self);
        tls() = nullptr;
    }
public:
    void setCancelSentinel(void* sentinel) {
        cancelSentinel_.store(sentinel, std::memory_order_release);
    }
    explicit Scheduler(size_t parallelism = std::thread::hardware_concurrency(),
                       bool cooperativePreemption = true,
                       bool startWorker = true)
        : cooperativePreemption_(cooperativePreemption),
          startWorker_(CM_THREAD_SANITIZER ? true : startWorker) {
#if CM_ASYNC_PREEMPT
        // 信号必须早于任何 M 线程开始执行；冲突时 M 仍会运行，但 signalReady
        // 会保持为假，监控线程不会投递抢占信号。
        (void)installAsyncPreemptSignal();
#endif
        size_t n = std::max(size_t(1), parallelism);
        processors_.resize(n);
        for (size_t i = 0; i < n; ++i) processors_[i].index = i;
        maxM_ = std::max(n * 2, n + 4);
        nativeWaiters_.reserve(maxM_);
        try {
            size_t shards = 1;
            pollShards_.reserve(shards);
            for (size_t i = 0; i < shards; ++i) {
                std::unique_ptr<PollShard> shard(new PollShard());
                shard->events.reset(new EventPoller());
                pollShards_.push_back(std::move(shard));
            }
            // 先只拉起第一台 M。单线程程序不必在启动时创建 hardware_concurrency
            // 条工人线程；后续 go/submit 再按需把休眠的 P 交给新的 M。
            machines_.emplace_back();
            auto& m = machines_.back();
            m.owner = this;
            m.p = &processors_[0];
            m.publishedP.store(&processors_[0], std::memory_order_release);
            processors_[0].bound.store(&m, std::memory_order_release);
            for (size_t i = 1; i < n; ++i) dormantPs_.push_back(&processors_[i]);
            // 进程入口可以把第一台 M 放在调用线程上跑，省掉一次 pthread 创建。
            // 测试和嵌入宿主仍默认另起工人线程，构造返回后即可 submit/join。
            // TSan 不能在进程主线程上切换语言栈，检测构建始终另起工人线程。
            if (startWorker_) {
                m.thread.start([this, &m] { run(&m); });
                while (interruptSetupDone_.load(std::memory_order_acquire) < 1) std::this_thread::yield();
            }
            bornNs_ = nowSteadyNs();
            // 监控线程延后到休眠、并行任务或长时间运行时再拉起，避免短程序
            // 在启动阶段额外创建线程。
            // 只订阅代际通知（独占门闩 / Poll）；不在这里做异步打断。
            pollSubscriber_.context = this;
            pollSubscriber_.notify = &Scheduler::epochNotify;
            std::lock_guard<std::mutex> registry(pollSubscribersMutex());
            pollSubscriber_.next = pollSubscribers();
            pollSubscribers() = &pollSubscriber_;
        } catch (...) { stop(); throw; }
    }
    ~Scheduler() {
        {
            std::lock_guard<std::mutex> lifecycle(lifecycleMutex_);
            lifecycleAlive_ = false;
        }
        {
            std::lock_guard<std::mutex> registry(pollSubscribersMutex());
            auto** link = &pollSubscribers();
            while (*link && *link != &pollSubscriber_) link = &(*link)->next;
            if (*link) *link = pollSubscriber_.next;
        }
        stop();
        flushProcessorBlockCaches();
        if (Heap* heap = heapPtr()) {
            for (auto& p : processors_) {
                heapPtr()->removeAllocCache(&p.allocCache);
                heapPtr()->removeBarrierBuffer(&p.barrier);
                heapPtr()->removeRememberedBuffer(&p.remembered, &p.mu);
            }
            heapPtr()->removeStackScanner(&stackScanner_);
            stackScanner_.collect = nullptr;
            stackScanner_.fn = nullptr;
            stackScanner_.incomplete = nullptr;
        }
        for (auto& machine : machines_) {
            for (size_t i = 0; i < machine.cachedStackCount; ++i)
                stacks_.release(machine.cachedStacks[i]);
            machine.cachedStackCount = 0;
        }
        for (auto& machine : machines_) machine.hostCache = nullptr;
        for (HostBlock* block : hostAll_) destroyHost(block);
        hostAll_.clear();
        hostFree_ = nullptr;
        for (auto& shard : pollShards_) {
            if (!shard) continue;
            shard->retire.store(nullptr, std::memory_order_relaxed);
            shard->quarantine = nullptr;
        }
        for (PollDesc* chunk : pollChunks_) delete[] chunk;
        pollChunks_.clear();
        pollFree_ = nullptr;
    }
    void attach(Heap& heap) {
        std::lock_guard<std::mutex> lifecycle(lifecycleMutex_);
        if (!lifecycleAlive_) return;
        std::lock_guard<std::mutex> lock(mutex_);
        if (heapPtr() != &heap) {
            if (Heap* heap = heapPtr()) {
                heap->disableMarkStartStw();
                for (auto& p : processors_) {
                    heapPtr()->removeAllocCache(&p.allocCache);
                    heapPtr()->removeBarrierBuffer(&p.barrier);
                    heapPtr()->removeRememberedBuffer(&p.remembered, &p.mu);
                }
                heapPtr()->removeStackScanner(&stackScanner_);
                stackScanner_.collect = nullptr;
                stackScanner_.fn = nullptr;
                stackScanner_.incomplete = nullptr;
            }
            heap_.store(&heap, std::memory_order_release);
            pollHeap_.store(&heap, std::memory_order_release);
#if CM_ASYNC_PREEMPT
            heap.enableMarkStartStw();
#endif
            // 栈扫描器用于读取已挂起帧；自动标记开始/终结的短 STW 由 GC worker 申请。
            stackScanner_.fn = &Scheduler::scanStackFrames;
            stackScanner_.collect = &Scheduler::cooperativeCollect;
            stackScanner_.incomplete = &Scheduler::stackScanIncomplete;
            stackScanner_.ctx = this;
            stackScanner_.next = nullptr;
            heap.addStackScanner(&stackScanner_);
        }
#if CM_ASYNC_PREEMPT
        // 没有堆的调度器不需要后台 GC 线程；边等边测空闲 CPU 的用例也会
        // 被每毫秒醒来的 GC worker 拖过阈值。堆附上之后再启动它。
        ensureGcWorker();
#endif
        for (auto& p : processors_) {
            heap.addBarrierBuffer(&p.barrier, &p.mu);
            heap.addRememberedBuffer(&p.remembered, &p.mu);
            heap.addAllocCache(&p.allocCache);
        }
    }
    // 在阻塞的原生调用周围释放 P；其他 M 可以一直运行到 leaveNative。
    void enterNative() {
        Machine* self = here();
        if (!self || !self->p) return;
        // 离开语言/进入原生前先交帧并倒屏障，阻塞期间按「停住帧」处理。
        noteCurrentFrames();
        if (Heap* heap = heapPtr()) heapPtr()->flushThreadBarriers();
        std::unique_lock<std::mutex> lock(mutex_);
        if (!self->p) return;
        nativeHandoffs_.fetch_add(1, std::memory_order_relaxed);
        bool work = queuedLikely();
        releaseP(self);
        if (!work) {
            lock.unlock();
            work = sleepTimersPending() || queuedNow();
            lock.lock();
        }
        if (work) wakeSomeone();
        else ensureSpareExists();
    }
    ResumeStatus leaveNative() {
        Machine* self = here();
        if (!self) return ResumeStatus::InvalidContext;
        std::unique_lock<std::mutex> lock(mutex_);
        if (!self->p) acquireP(self);
        if (!self->p && !stopping_.load(std::memory_order_acquire)) {
            nativeWaiters_.push_back(self);
            nativeReturnPending_.store(true, std::memory_order_release);
            lock.unlock();
            for (auto& processor : processors_) {
                if (Machine* owner = processor.bound.load(std::memory_order_acquire)) wakeMachine(owner);
            }
            lock.lock();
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
        if (Heap* heap = heapPtr())
            heapPtr()->bindBarrier(&self->p->barrier, &self->p->mu, &self->p->allocCache,
                                   &self->p->remembered);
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
            // 独占任务在阻塞调用期间也不能丢掉线程归属，否则返回后会被别的 M 接走。
            void* savedBound = nullptr;
            if (boundTask && !boundTask->exclusive)
                savedBound = boundTask->boundMachine.exchange(nullptr, std::memory_order_acq_rel);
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
    void* allocBlock(size_t bytes) {
        bytes = (bytes + 15) & ~size_t(15);
        if (Machine* worker = here()) {
            if (Processor* p = worker->p) {
                if (p->blockFreeN && p->blockFreeBytes == bytes)
                    return p->blockFree[--p->blockFreeN];
            }
        }
        return blocks_->alloc(bytes);
    }
    void releaseBlock(void* ptr, size_t bytes) {
        bytes = (bytes + 15) & ~size_t(15);
        if (Machine* worker = here()) {
            if (Processor* p = worker->p) {
                if (p->blockFreeN < localBlockFreeCap &&
                    (p->blockFreeN == 0 || p->blockFreeBytes == bytes)) {
                    p->blockFreeBytes = bytes;
                    p->blockFree[p->blockFreeN++] = ptr;
                    return;
                }
            }
        }
        blocks_->release(ptr, bytes);
    }
    void flushProcessorBlockCaches() {
        for (auto& p : processors_) {
            while (p.blockFreeN) {
                void* ptr = p.blockFree[--p.blockFreeN];
                blocks_->release(ptr, p.blockFreeBytes);
            }
            p.blockFreeBytes = 0;
        }
    }
    // 调度器侧池快照：语言栈映射、任务控制块池和存活任务句柄。
    // 任务块池的保留量在调度器生命周期内不归还系统，只能复用。
    struct MemoryPools {
        size_t stackSpans = 0, stackReservedBytes = 0, stackLiveBytes = 0, stackFreeBytes = 0;
        size_t poolChunks = 0, poolReservedBytes = 0, poolFreeBytes = 0;
        size_t tasksLive = 0;
    };
    MemoryPools memoryPools() {
        MemoryPools out;
        StackPool::Stats stacks = stacks_.stats();
        out.stackSpans = stacks.spans;
        out.stackReservedBytes = stacks.reservedBytes;
        out.stackLiveBytes = stacks.liveBytes;
        out.stackFreeBytes = stacks.freeBytes;
        BlockPool::Stats blocks = blocks_->stats();
        out.poolChunks = blocks.chunks;
        out.poolReservedBytes = blocks.reservedBytes;
        out.poolFreeBytes = blocks.freeBytes;
        drainRetired();
        out.tasksLive = liveTaskCount();
        return out;
    }
    // 把 main 钉在随后 runExclusive 的那条线程上。挂起后仍只在这里恢复。
    Handle submitExclusive(Continuation resume, std::function<void()> cleanup = {},
                           std::function<void(std::exception_ptr, bool)> completed = {}) {
        return submit(std::move(resume), std::move(cleanup), std::move(completed), false, true);
    }
    // 在当前线程上执行 task，直到它结束。这条线程不取别的任务。
    // 在当前线程上跑第一台 M，直到 stopTask 完成。进程入口用它避开启动工人线程。
    void runCaller(const Handle& stopWhenDone) {
        if (startWorker_ || machines_.empty() || !validate(stopWhenDone)) return;
        callerStop_.store(stopWhenDone.get(), std::memory_order_release);
        run(&machines_.front());
        callerStop_.store(nullptr, std::memory_order_release);
    }
    // 在当前线程上执行 task，直到它结束。这条线程不取别的任务。
    void runExclusive(const Handle& task) {
        if (!validate(task) || !task->exclusive) return;
        Machine* self = static_cast<Machine*>(task->boundMachine.load(std::memory_order_acquire));
        if (!self || !self->exclusive) return;
#if defined(_WIN32)
        prepareSystemStack();
#endif
        tls() = self;
        self->tsanG0Fiber = tsanCurrentFiber();
#if CM_ASYNC_PREEMPT
        bool asyncSignalReady = false;
        void* asyncSignalHandle = asyncPreemptThreadPrepare(asyncSignalReady);
        struct AsyncSignalExit {
            Machine* machine;
            void* handle;
            ~AsyncSignalExit() {
                if (machine) machine->signalReady.store(false, std::memory_order_release);
                if (machine) machine->interruptThread.store(0, std::memory_order_release);
                if (handle) asyncPreemptThreadCleanup(handle);
            }
        } asyncSignalExit{self, asyncSignalHandle};
        self->interruptThread.store(asyncThreadHandle(), std::memory_order_release);
        self->signalReady.store(asyncSignalReady, std::memory_order_release);
#endif
        struct Unbind { Scheduler* owner; ~Unbind() { if (Heap* heap = owner->heapPtr()) heap->unbindBarrier(); } } unbind{this};
        for (;;) {
            if (task->done.load(std::memory_order_acquire)) break;
            Task* next = nullptr;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (!self->pinned.empty()) {
                    next = self->pinned.front();
                    self->pinned.pop_front();
                    self->pinnedCount.fetch_sub(1, std::memory_order_release);
                }
            }
            if (!next) {
                if (task->done.load(std::memory_order_acquire)) break;
                if (self->p) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    releaseP(self);
                }
                wakeAnySleeper();
                waitExclusive(self);
                continue;
            }
            {
                std::lock_guard<std::mutex> lock(self->sleepMu);
                self->notified = false;
            }
            if (!self->p && !borrowP(self)) {
                std::lock_guard<std::mutex> lock(mutex_);
                self->pinned.push_front(next);
                self->pinnedCount.fetch_add(1, std::memory_order_release);
                waitExclusive(self);
                continue;
            }
            if (Heap* heap = heapPtr()) {
                if (self->p) heap->bindBarrier(&self->p->barrier, &self->p->mu,
                                               &self->p->allocCache, &self->p->remembered);
                else heap->unbindBarrier();
            }
            execute(self, next);
            if (heapPtr() && heapPtr()->stackScanRequested()) heapPtr()->flushThreadBarriers();
            tryFinishMark();
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            releaseP(self);
        }
        wakeAnySleeper();
        tls() = nullptr;
    }
    // 提交一个已经构造好的 Task。标量 fast path 用它把 TaskCtx 和 Task
    // 放进同一个分配块；普通路径只在 submit() 里分配 Task 后调用它。
    Handle submitPrepared(Handle task, Continuation resume,
                          std::function<void()> cleanup = {},
                          std::function<void(std::exception_ptr, bool)> completed = {},
                          bool capacityPending = false, bool exclusiveTask = false,
                          bool suppressIdleWake = false) {
        if (!task) return {};
        task->capacityPending.store(capacityPending);
        if (!task->fastResume) {
            auto callbacks = std::make_unique<Task::Callbacks>();
            callbacks->resume = std::move(resume);
            if (cleanup)
                callbacks->cleanup =
                    std::make_unique<std::function<void()>>(std::move(cleanup));
            callbacks->completed = std::move(completed);
            task->callbacks = std::move(callbacks);
        }
        task->owner = this;
        task->state.store(Task::Queued, std::memory_order_relaxed);
        noteSubmit();
        Machine* worker = here();
        size_t shardIndex = kLiveGlobalShard;
        if (task->fastResume && worker && worker->p)
            shardIndex = worker->p->index % kLiveWorkerShards;
        LiveShard& shard = liveShards_[shardIndex];
        drainShard(shard);
        {
            std::lock_guard<sync::SpinLock> live(shard.lock);
            if (stopping_.load(std::memory_order_acquire)) return {};
            task->liveShard = static_cast<uint8_t>(shardIndex);
            task->liveIndex = shard.tasks.size();
            shard.tasks.push_back(task);
        }
        if (exclusiveTask) {
            Machine* home = ensureExclusive();
            task->exclusive = true;
            task->boundMachine.store(home, std::memory_order_release);
            std::lock_guard<std::mutex> lock(mutex_);
            pinExclusive(task.get());
            return task;
        }
        // 独占线程持有的 P 不会被它自己的循环取走。go 出去的任务交给工人。
        if (worker && worker->exclusive) {
            std::lock_guard<std::mutex> lock(mutex_);
            enqueueGlobal(task.get());
            return task;
        }
        if (worker && worker->p) {
            if (worker->p->runq.push_back(task.get())) {
                worker->p->localSubmits.fetch_add(1, std::memory_order_relaxed);
                publishWork();
                // 本 P 正在跑不能主动让出的代码时，新任务只在本地队列里。
                // 已经睡下的 M 仍握着自己的 P，不会出现在 idlePs_，publishWork 叫不醒它们。
                // await f(...) 的父任务马上会挂起并把 P 让给这个本地任务，
                // 不需要再为它唤醒一个持有 P 的停泊线程。
                if (!suppressIdleWake && sleepers_.load(std::memory_order_acquire) > 0)
                    wakeAnySleeper();
                return task;
            }
        }
        Processor* home = boundProcessor();
        if (!home) home = &processors_[submitCursor_.fetch_add(1, std::memory_order_relaxed) % processors_.size()];
        pushInbox(home, task.get());
        globalSubmits_.fetch_add(1, std::memory_order_relaxed);
        if (Machine* owner = home->bound.load(std::memory_order_acquire)) wakeMachine(owner);
        else wakeAnySleeper();
        publishWork();
        return task;
    }
    // fast 任务的专用提交路径：没有 std::function 回调、cleanup 或
    // capacityPending 设置；其余 live_ 登记和队列投递与通用路径一致。
    bool submitFast(Handle task, bool suppressIdleWake) {
        if (!task) return false;
        Task* rawTask = task.get();
        rawTask->owner = this;
        rawTask->state.store(Task::Queued, std::memory_order_relaxed);
        noteSubmit();
        Machine* worker = here();
        const size_t shardIndex =
            (worker && worker->p) ? worker->p->index % kLiveWorkerShards : kLiveGlobalShard;
        LiveShard& shard = liveShards_[shardIndex];
        drainShard(shard);
        {
            std::lock_guard<sync::SpinLock> live(shard.lock);
            if (stopping_.load(std::memory_order_acquire)) return false;
            rawTask->liveShard = static_cast<uint8_t>(shardIndex);
            rawTask->liveIndex = shard.tasks.size();
            shard.tasks.push_back(std::move(task));
        }
        if (worker && worker->exclusive) {
            std::lock_guard<std::mutex> lock(mutex_);
            enqueueGlobal(rawTask);
            return true;
        }
        if (worker && worker->p) {
            if (putRunnext(worker->p, rawTask) || worker->p->runq.push_back(rawTask)) {
                worker->p->localSubmits.fetch_add(1, std::memory_order_relaxed);
                publishWork();
                if (!suppressIdleWake && sleepers_.load(std::memory_order_acquire) > 0)
                    wakeAnySleeper();
                return true;
            }
        }
        Processor* home = boundProcessor();
        if (!home) home = &processors_[submitCursor_.fetch_add(1, std::memory_order_relaxed) % processors_.size()];
        pushInbox(home, rawTask);
        globalSubmits_.fetch_add(1, std::memory_order_relaxed);
        if (Machine* owner = home->bound.load(std::memory_order_acquire)) wakeMachine(owner);
        else wakeAnySleeper();
        publishWork();
        return true;
    }
    Handle submit(Continuation resume, std::function<void()> cleanup = {},
                  std::function<void(std::exception_ptr, bool)> completed = {},
                  bool capacityPending = false, bool exclusiveTask = false,
                  bool suppressIdleWake = false) {
        auto task = std::allocate_shared<Task>(PoolAlloc<Task>(blocks_, this));
        return submitPrepared(std::move(task), std::move(resume), std::move(cleanup),
                              std::move(completed), capacityPending, exclusiveTask,
                              suppressIdleWake);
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
        std::unique_lock<std::mutex> lock(mutex_);
        if (!validate(task)) return ResumeStatus::InvalidContext;
        if (task->done.load(std::memory_order_acquire)) return ResumeStatus::Completed;
        task->requestCancel(std::memory_order_seq_cst);
        if (task->cancelShield.load(std::memory_order_seq_cst) == 0) {
            lock.unlock();
            eraseSleepTimer(task.get());
            lock.lock();
            std::lock_guard<sync::SpinLock> waitLock(task->waitLock);
            if (task->cancelShield.load(std::memory_order_seq_cst) == 0 &&
                task->state.load(std::memory_order_seq_cst) == Task::Waiting) {
                detachTaskPoll(task.get());
                unsigned waiting = Task::Waiting;
                if (task->state.compare_exchange_strong(waiting, Task::Queued, std::memory_order_acq_rel)) {
                    global_.push_back(task.get());
                    globalSize_.fetch_add(1, std::memory_order_release);
                    globalSubmits_.fetch_add(1, std::memory_order_relaxed);
                }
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
        task->joinWaiters.fetch_add(1, std::memory_order_seq_cst);
        try {
            while (!task->done.load(std::memory_order_seq_cst)) changed_.wait(lock);
        } catch (...) {
            task->joinWaiters.fetch_sub(1, std::memory_order_seq_cst);
            return {ResumeStatus::Failed, std::current_exception()};
        }
        task->joinWaiters.fetch_sub(1, std::memory_order_seq_cst);
        return result();
    }
    Stats stats() const {
        Stats s;
        {
            std::lock_guard<std::mutex> list(sleepListMu_);
            s.machines = machines_.size();
        }
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& p : processors_)
            s.localSubmits += p.localSubmits.load(std::memory_order_relaxed);
        s.globalSubmits = globalSubmits_.load(std::memory_order_relaxed);
        s.steals = steals_.load(std::memory_order_relaxed);
        s.globalPulls = globalPulls_.load(std::memory_order_relaxed);
        s.nativeHandoffs = nativeHandoffs_.load(std::memory_order_relaxed);
        s.yields = yields_.load(std::memory_order_relaxed);
        s.slicePreempts = slicePreempts_.load(std::memory_order_relaxed);
        return s;
    }
    // 挂起/超时诊断用的无阻塞快照。只读原子量与 try_lock 保护的结构，
    // 不等待调度器互斥锁：调用线程可能是 watchdog，而目标线程恰好卡在锁上。
    std::string diagnosticSnapshot() const {
        std::string out;
        out.reserve(1024);
        auto add = [&](const char* key, long long value) {
            out += key;
            out += '=';
            out += std::to_string(value);
            out += '\n';
        };
        auto addPtr = [&](const char* key, const void* value) {
            add(key, static_cast<long long>(reinterpret_cast<uintptr_t>(value)));
        };
        add("world_state", static_cast<long long>(worldState_.load(std::memory_order_acquire)));
        add("stopping", stopping_.load(std::memory_order_acquire) ? 1 : 0);
        add("native_return_pending", nativeReturnPending_.load(std::memory_order_acquire) ? 1 : 0);
        add("sleepers", sleepers_.load(std::memory_order_acquire));
        add("searchers", searchers_.load(std::memory_order_acquire));
        add("idle_processors", idlePCount_.load(std::memory_order_acquire));
        add("global_size", static_cast<long long>(globalSize_.load(std::memory_order_acquire)));
        addPtr("awake_processor", awake_.load(std::memory_order_acquire));
        add("busy", busy_.load(std::memory_order_acquire));
        add("gc_worker_active", gcWorkerActive_.load(std::memory_order_acquire) ? 1 : 0);
        add("stack_scan_holes", stackScanHoles_.load(std::memory_order_acquire));
        {
            size_t localSubmits = 0;
            for (const auto& p : processors_) {
                localSubmits += p.localSubmits.load(std::memory_order_relaxed);
            }
            add("local_submits", localSubmits);
        }
        add("global_submits", globalSubmits_.load(std::memory_order_relaxed));
        add("steals", steals_.load(std::memory_order_relaxed));
        add("native_handoffs", nativeHandoffs_.load(std::memory_order_relaxed));
        add("yields", yields_.load(std::memory_order_relaxed));
        add("slice_preempts", slicePreempts_.load(std::memory_order_relaxed));
        addPtr("heap", heapPtr());
        {
            std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
            if (!lock.owns_lock()) {
                out += "scheduler_mutex=busy\n";
            } else {
                add("processors", static_cast<long long>(processors_.size()));
                add("global_queue", static_cast<long long>(global_.size()));
                add("native_waiters", static_cast<long long>(nativeWaiters_.size()));
                for (size_t i = 0; i < processors_.size(); ++i) {
                    auto& p = processors_[i];
                    out += "processor[";
                    out += std::to_string(i);
                    out += "]: runq=";
                    out += std::to_string(p.runq.size());
                    out += " inbox=";
                    out += (p.inbox.load(std::memory_order_acquire) ? '1' : '0');
                    out += " inbox_pending=";
                    out += (p.inboxPending.load(std::memory_order_acquire) ? '1' : '0');
                    out += " runnext=";
                    out += (p.runnext.load(std::memory_order_acquire) ? '1' : '0');
                    out += " bound=";
                    out += std::to_string(static_cast<long long>(
                        reinterpret_cast<uintptr_t>(p.bound.load(std::memory_order_acquire))));
                    out += '\n';
                }
            }
        }
        {
            std::unique_lock<std::mutex> lock(sleepListMu_, std::try_to_lock);
            if (!lock.owns_lock()) {
                out += "machine_list_mutex=busy\n";
            } else {
                add("machines", static_cast<long long>(machines_.size()));
                for (size_t i = 0; i < machines_.size(); ++i) {
                    auto& m = machines_[i];
                    out += "machine[";
                    out += std::to_string(i);
                    out += "]: running_task=";
                    out += std::to_string(static_cast<long long>(
                        reinterpret_cast<uintptr_t>(m.runningTask.load(std::memory_order_acquire))));
                    out += " p=";
                    out += std::to_string(static_cast<long long>(
                        reinterpret_cast<uintptr_t>(m.publishedP.load(std::memory_order_acquire))));
                    out += " in_language=";
                    out += (m.inLanguage.load(std::memory_order_acquire) ? '1' : '0');
                    out += " sleeping=";
                    out += (m.sleeping.load(std::memory_order_acquire) ? '1' : '0');
                    out += " pinned=";
                    out += std::to_string(m.pinnedCount.load(std::memory_order_acquire));
                    out += " signal_ready=";
                    out += (m.signalReady.load(std::memory_order_acquire) ? '1' : '0');
                    out += '\n';
                }
            }
        }
        {
            bool busy = false;
            size_t total = 0;
            size_t frameBusy = 0, rootsDirty = 0, epochStale = 0;
            size_t detailCount = 0;
            std::string detail;
            long long queued = 0, running = 0, waiting = 0, completed = 0;
            const uint64_t published = heapPtr() ? heapPtr()->publishedEpoch() : 0;
            for (auto& shard : liveShards_) {
                std::unique_lock<sync::SpinLock> live(shard.lock, std::try_to_lock);
                if (!live.owns_lock()) {
                    busy = true;
                    break;
                }
                total += shard.tasks.size();
                for (const auto& task : shard.tasks) {
                    if (!task) continue;
                    const int state = task->state.load(std::memory_order_acquire);
                    switch (state) {
                        case Task::Queued: ++queued; break;
                        case Task::Running: ++running; break;
                        case Task::Waiting: ++waiting; break;
                        case Task::Completed: ++completed; break;
                    }
                    const int frameState =
                        task->frameScanState.load(std::memory_order_acquire);
                    const bool dirty =
                        task->rootsDirty.load(std::memory_order_acquire) != 0;
                    const uint64_t frameEpoch =
                        task->frameScanEpoch.load(std::memory_order_acquire);
                    if (frameState != 0) ++frameBusy;
                    if (dirty) ++rootsDirty;
                    if (frameEpoch != published) ++epochStale;
                    if (detailCount < 8) {
                        detail += "live_task[";
                        detail += std::to_string(detailCount);
                        detail += "]: state=";
                        detail += std::to_string(state);
                        detail += " frame_scan=";
                        detail += std::to_string(frameState);
                        detail += " roots_dirty=";
                        detail += dirty ? '1' : '0';
                        detail += " frame_epoch=";
                        detail += std::to_string(frameEpoch);
                        detail += " published_epoch=";
                        detail += std::to_string(published);
                        detail += '\n';
                    }
                    ++detailCount;
                }
            }
            if (busy) {
                out += "live_tasks_mutex=busy\n";
            } else {
                add("live_tasks", static_cast<long long>(total));
                add("live_queued", queued);
                add("live_running", running);
                add("live_waiting", waiting);
                add("live_completed", completed);
                add("live_frame_scan_busy", static_cast<long long>(frameBusy));
                add("live_roots_dirty", static_cast<long long>(rootsDirty));
                add("live_epoch_stale", static_cast<long long>(epochStale));
                if (total <= 8) out += detail;
            }
        }
        if (Heap* heap = heapPtr()) {
            out += "heap diagnostic:\n";
            out += heap->diagnosticSnapshot();
        }
        return out;
    }
    // 执行中的任务总数：各机器本地计数之和（停止路径专用，不在热路径调用）。
    size_t totalBusy() const {
        size_t n = busy_.load(std::memory_order_acquire);
        std::lock_guard<std::mutex> list(sleepListMu_);
        for (const auto& m : machines_) n += static_cast<size_t>(m.busyLocal.load(std::memory_order_acquire));
        return n;
    }
    void stop() {
        {
            std::lock_guard<std::mutex> lifecycle(lifecycleMutex_);
            lifecycleAlive_ = false;
        }
        std::lock_guard<std::mutex> stopLock(stopMutex_);
        std::vector<Handle> alive;
        stopping_.store(true, std::memory_order_seq_cst);
        {
            std::lock_guard<std::mutex> wait(sysmonWaitMutex_);
            ++sysmonWakeSeq_;
        }
        sysmonWaitCv_.notify_all();
        {
            std::lock_guard<std::mutex> wake(gcWorkerWakeMutex_);
            gcWorkerWake_.notify_all();
        }
        {
            std::lock_guard<std::mutex> lock(worldMutex_);
            worldState_.fetch_and(~kWorldStopped, std::memory_order_acq_rel);
        }
        worldStopCv_.notify_all();
        worldDrainedCv_.notify_all();
        std::thread gcWorker;
        std::thread sysmon;
        {
            std::lock_guard<std::mutex> lock(backgroundMu_);
            gcWorkerActive_.store(false, std::memory_order_release);
            sysmonActive_.store(false, std::memory_order_release);
            gcWorker = std::move(gcWorker_);
            sysmon = std::move(sysmon_);
        }
        if (gcWorker.joinable()) gcWorker.join();
        if (Heap* heap = heapPtr()) heap->disableMarkStartStw();
        if (sysmon.joinable()) sysmon.join();
        std::vector<Task*> sleeping = takeAllSleepers();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (Task* task : sleeping) {
                task->requestCancel(std::memory_order_release);
                std::lock_guard<sync::SpinLock> waitLock(task->waitLock);
                unsigned waiting = Task::Waiting;
                if (task->state.compare_exchange_strong(waiting, Task::Queued, std::memory_order_acq_rel)) {
                    global_.push_back(task);
                    globalSize_.fetch_add(1, std::memory_order_release);
                }
            }
            notifyWaiters();
        }
        alive = snapshotLive();
        for (auto& task : alive) {
            task->requestCancel(std::memory_order_seq_cst);
            if (task->state.load(std::memory_order_seq_cst) == Task::Waiting)
                eraseSleepTimer(task.get());
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto& task : alive) {
                std::lock_guard<sync::SpinLock> waitLock(task->waitLock);
                if (task->state.load(std::memory_order_seq_cst) != Task::Waiting) continue;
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
        // 工作线程会一直运行，直到所有存活任务完成。取消期间离开队列的任务
        // 会被重新发布；第二个副本会在运行状态竞争中失败，
        // 因此不会重复清理。
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(mutex_);
                while (totalBusy() != 0) changed_.wait(lock);
            }
            alive.clear();
            drainRetired();
            alive = snapshotLive();
            std::vector<Handle> pending;
            for (auto& task : alive) {
                if (!task) continue;
                task->requestCancel(std::memory_order_seq_cst);
                if (task->state.load(std::memory_order_acquire) != Task::Completed) pending.push_back(task);
            }
            if (pending.empty()) {
                std::lock_guard<std::mutex> lock(mutex_);
                if (totalBusy() != 0) continue;
                release_.store(true, std::memory_order_release);
                notifyWaiters();
                break;
            }
            for (auto& task : pending) {
                if (task->state.load(std::memory_order_seq_cst) == Task::Waiting)
                    eraseSleepTimer(task.get());
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                for (auto& task : pending) {
                    std::lock_guard<sync::SpinLock> waitLock(task->waitLock);
                    unsigned state = task->state.load(std::memory_order_seq_cst);
                    if (state == Task::Completed || state == Task::Running) continue;
                    if (state == Task::Waiting) {
                        detachTaskPoll(task.get());
                        unsigned waiting = Task::Waiting;
                        if (task->state.compare_exchange_strong(waiting, Task::Queued, std::memory_order_acq_rel)) {
                            global_.push_back(task.get());
                            globalSize_.fetch_add(1, std::memory_order_release);
                        }
                    } else if (state == Task::Queued) {
                        global_.push_back(task.get());
                        globalSize_.fetch_add(1, std::memory_order_release);
                    }
                }
                notifyWaiters();
            }
        }
        for (Machine* worker : machineSnapshot())
            if (worker->thread.joinable()) worker->thread.join();
    }
};

inline bool Scheduler::safepoint() { return safepointQuiet(); }
inline Scheduler::ResumeStatus Scheduler::suspend(Action action) {
    StackThread& thread = stackThreadAfterSwitch();
    ResumeStatus status;
    if ((thread.onLanguage || thread.hostActive) && thread.scheduler) {
        status = parkHere(std::move(action));
        if (auto* task = static_cast<Task*>(stackThreadAfterSwitch().task)) task->lastResume = status;
    } else status = StackfulBody::suspend(std::move(action));
    return status;
}
inline bool Scheduler::suspendQuiet(Action action) {
    return suspend(std::move(action)) == ResumeStatus::Completed;
}
__attribute__((noinline)) inline bool Scheduler::waitPollQuietFallback(PollDesc* pd, short events, int64_t deadlineNs) {
    if (Machine* self = tls())
        if (self->owner) self->owner->ensureSysmon();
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
    Action action{Action::Park};
    action.registerWake =
        std::make_unique<std::function<void(std::function<void()>)>>(std::forward<RegisterFn>(reg));
    return suspendQuiet(std::move(action));
}
inline void Scheduler::refillFramePool(Task* task) {
    constexpr int kBatch = 16;
    for (int i = 0; i < kBatch; ++i) {
        void* mem = std::malloc(sizeof(StackFrame));
        if (!mem) throw std::bad_alloc();
        auto* frame = static_cast<StackFrame*>(mem);
        std::memset(frame, 0, sizeof(StackFrame));
        frame->fromInline = 2;
        frame->bits = frame->inlineBits;
        frame->values = frame->inlineValues;
        frame->parent = task->frameFree;
        task->frameFree = frame;
    }
}
inline StackFrame* Scheduler::takeFrameSlot(Task* task) {
    if (!task->frameFree) {
        std::exception_ptr error = systemCall([&] { refillFramePool(task); });
        if (error) std::rethrow_exception(error);
    }
    StackFrame* frame = task->frameFree;
    if (!frame) return nullptr;
    task->frameFree = frame->parent;
    frame->parent = nullptr;
    frame->fromInline = 2;
    frame->bits = frame->inlineBits;
    frame->values = frame->inlineValues;
    return frame;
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
    // 位图放得进槽里就在语言栈上交表，不再为每一层切到系统栈。标记期间不上色。
    if (thread.onLanguage && task && nbits <= kInlineFrameBits) {
        StackFrame* frame = takeFrameSlot(task);
        if (frame) {
            frame->base = base;
            frame->nbits = nbits;
            size_t nbytes = (static_cast<size_t>(nbits) + 7) / 8;
            std::memcpy(frame->bits, bits, nbytes);
            if (values) std::memcpy(frame->values, values, nbytes);
            else std::memset(frame->values, 0, nbytes);
            frame->parent = thread.frames;
            __atomic_store_n(&frame->markEpoch, 0, __ATOMIC_RELAXED);
            thread.frames = frame;
            task->stackFrames.store(frame, std::memory_order_release);
            task->frameScanEpoch.store(0, std::memory_order_release);
            if (scheduler->heapPtr() && scheduler->heapPtr()->stackScanRequested()) {
                task->rootsDirty.store(1, std::memory_order_release);
                // 入口参数已经在槽里。先上色，避免这一帧在下次整链交帧之前返回。
                scheduler->shadeFrame(frame);
                __atomic_store_n(&frame->markEpoch, scheduler->heapPtr()->publishedEpoch(), __ATOMIC_RELEASE);
            }
            return frame;
        }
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
    // 摘表不补扫。还活着的指针在更外层的槽里，本代发布已经作废。
        if (thread.onLanguage && task && thread.frames == frame &&
            frame->fromInline == 2) {
        Heap* marking = scheduler->heapPtr();
        if (marking && marking->stackScanRequested() &&
            __atomic_load_n(&frame->markEpoch, __ATOMIC_ACQUIRE) != marking->publishedEpoch()) {
            scheduler->shadeFrame(frame);
            __atomic_store_n(&frame->markEpoch, marking->publishedEpoch(), __ATOMIC_RELEASE);
        }
        thread.frames = frame->parent;
        task->stackFrames.store(thread.frames, std::memory_order_release);
        frame->parent = task->frameFree;
        task->frameFree = frame;
        return;
    }
    unpublishFrameSlow(scheduler, frame);
}
inline void Scheduler::tryFinishMark() {
    Heap* heap = heapPtr();
    if (!heap || !heap->shouldFinishMark()) return;
#if CM_ASYNC_PREEMPT
    // 异步目标上 GC worker 存活时，自动标记终结由它在短 STW 中完成；
    // 调度器停止后 GC worker 已退出，此时恢复协作收尾，避免让标记永久悬空。
    if (gcWorkerActive_.load(std::memory_order_acquire)) return;
#endif
    if (!rootsReadyForSweep()) return;
    heap->finishMark();
}
inline void Scheduler::collect() {
    Heap* heap = heapPtr();
    if (!heap) return;
    ensureGcWorker();
    // 显式回收仍按帧协作推进，不申请 STW；帧未交齐时本次只推进到协作预算上限。
    heap->flushThreadBarriers();
    heap->begin();
    // 显式回收从系统栈进来。语言帧指针是切走之前记下的。
    {
        StackThread& thread = stackThread();
        if (thread.gcWalkFp && thread.stack) {
            shadeLanguageStack(heap, thread.gcWalkFp, thread.stack->lo, thread.stack->hi);
            if (auto* task = static_cast<Task*>(thread.task)) {
                task->rootsDirty.store(0, std::memory_order_release);
                task->frameScanEpoch.store(heap->publishedEpoch(), std::memory_order_release);
            }
            heap->flushThreadBarriers();
        }
        thread.gcWalkFp = 0;
    }
    noteCurrentFrames();
    // 其他任务可能正在阻塞的原生调用中。yield 的耗时取决于系统负载，
    // 等待交帧最多用一个调度时间片，未交齐时保留标记状态供后续推进。
    int64_t frameWaitStart = 0;
    for (int spins = 0; spins < 100000; ++spins) {
        // 自动回收在异步目标上可能留下 mark-start checkpoint，等待 GC
        // worker 的短 STW；显式回收不能假设后台线程何时被调度。这里直接走
        // 同一套协作根扫描，避免 checkpoint 未清时空转并和 worker 抢堆锁。
        if (heap->markStartCheckpointPending()) {
            if (heap->markBeginComplete() && (spins & 15) == 0) {
                if (rootsReadyForSweep()) {
                    heap->finishMarkStartCheckpoint();
                    frameWaitStart = 0;
                    continue;
                }
                const int64_t now = steadyNs();
                if (!frameWaitStart) frameWaitStart = now;
                else if (now - frameWaitStart >= kSliceNs) return;
            }
            if ((spins & 63) == 63) std::this_thread::yield();
            continue;
        }
        if (heap->step(4096, false)) return;
        if (heap->shouldFinishMark() && (spins & 15) == 0) {
            if (rootsReadyForSweep()) {
                heap->finishMark();
                continue;
            }
            const int64_t now = steadyNs();
            if (!frameWaitStart) frameWaitStart = now;
            else if (now - frameWaitStart >= kSliceNs) return;
        }
        if ((spins & 63) == 63) std::this_thread::yield();
    }
    // 未交齐的任务留在下一次分配、函数入口或显式请求继续推进，不做全局停顿兜底。
}
inline void Scheduler::markStackRootsDirty() {
    StackThread& thread = stackThread();
    if (thread.rootsDirty) {
        thread.rootsDirty->store(1, std::memory_order_release);
        return;
    }
    auto* task = static_cast<Task*>(thread.task);
    if (task) task->rootsDirty.store(1, std::memory_order_release);
}
inline void Scheduler::publishCurrentStatepoint() {
    StackThread& thread = stackThread();
    auto* scheduler = static_cast<Scheduler*>(thread.scheduler);
    if (!scheduler || !scheduler->heapPtr()) return;
    Heap* heap = scheduler->heapPtr();
    auto* task = static_cast<Task*>(thread.task);
    if (!heap->stackScanRequested()) {
        if (task) task->rootsDirty.store(0, std::memory_order_release);
        return;
    }
    const uint64_t epoch = heap->publishedEpoch();
    if (thread.onLanguage && thread.stack) {
        const uintptr_t here = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
        // 人已经在系统栈上时，这里的帧指针不属于语言栈。不能把「没扫到」记成这一代已交。
        if (here < thread.stack->lo || here + 16 > thread.stack->hi) return;
        shadeLanguageStack(heap, here, thread.stack->lo, thread.stack->hi);
    }
    for (StackFrame* frame = thread.frames; frame; frame = frame->parent) {
        scheduler->shadeFrame(frame);
        __atomic_store_n(&frame->markEpoch, epoch, __ATOMIC_RELEASE);
    }
    heap->flushThreadBarriers();
    if (task) {
        task->rootsDirty.store(0, std::memory_order_release);
        task->frameScanEpoch.store(epoch, std::memory_order_release);
    }
}
inline void Scheduler::noteCurrentFrames() {
    publishCurrentStatepoint();
}
inline void Scheduler::checkpointGateIfNeeded() {
    StackThread& thread = stackThread();
    auto* scheduler = static_cast<Scheduler*>(thread.scheduler);
    if (!scheduler) return;
    if (scheduler->executionGate().exclusivePending())
        scheduler->executionGate().checkpoint();
}
inline void Scheduler::cooperateGcAtCall() {
    StackThread& thread = stackThread();
    auto* scheduler = static_cast<Scheduler*>(thread.scheduler);
    if (!scheduler || !scheduler->heapPtr()) {
        return;
    }
    Heap* heap = scheduler->heapPtr();
    if (heap->stackScanRequested()) {
        // 本 call 交帧并倒屏障；收尾交给 run/parkIdle，避免每个 call 扫全表。
        const uint64_t epoch = heap->publishedEpoch();
        auto* task = static_cast<Task*>(thread.task);
        // I7：本代已发布且未改根可见槽、暂存为空 → 跳过；否则重发布。
        const bool dirty = task && task->rootsDirty.load(std::memory_order_acquire) != 0;
        if (!dirty && task && task->frameScanEpoch.load(std::memory_order_acquire) == epoch &&
            Heap::threadScratchEmpty()) {
            return;
        }
        publishCurrentStatepoint();
        return;
    }
    // 空闲：只放下 burst 写旗帜，不碰 scratch TLS（多数 call 上为空）。
    heap->disarmMutator();
}
inline void Scheduler::yieldIfSliceExpired() {
    StackThread& thread = stackThread();
    auto* machine = static_cast<Machine*>(thread.machine);
    auto* scheduler = static_cast<Scheduler*>(thread.scheduler);
    if (!machine || !scheduler || !thread.onLanguage) return;

    // --- 判据一：有没有别的任务在等？没有就永远不切。---
    // 不读时钟。纯计算负载（runnable <= cores）走这里直接返回，
    // 一次切换都不发生，每核的 working set 全程留在 cache 里。
    if (!scheduler->hasRunCompetition(machine)) return;

    // --- 判据二：时间片限速。---
    // 有竞争时不能让出得太频繁（否则每个函数调用都切一次，抖动比收益大）。
    // 时间片惰性武装：第一次确认存在竞争时才读时钟，之后按 10 ms 轮转。
    const int64_t deadline = machine->sliceDeadlineNs.load(std::memory_order_acquire);
    if (!deadline) {
        armSlice(machine);
        return;
    }
    // 快路径不刷共享 approxNowNs_；接近截止再读一次真时钟。
    const int64_t approx = scheduler->approxNowNs_.load(std::memory_order_relaxed);
    if (deadline > approx + 2000000LL) return;
    if (steadyNs() < deadline) return;
    // 让出前重置时间片，保证回来后至少还能跑满一个完整片。
    armSlice(machine);
    uintptr_t sp = currentSp();
    if (!thread.stack || sp < thread.stack->guard + CM_ASYNC_LANDING_MIN) {
        if (!growStack(CM_ASYNC_LANDING_MIN)) return;
    }
    suspendQuiet(Action{Action::Preempted});
}
inline bool Scheduler::rootsReadyForSweep() {
    if (!heapPtr() || !heapPtr()->stackScanRequested()) return true;
    noteCurrentFrames();
    const uint64_t epoch = heapPtr()->publishedEpoch();
    std::vector<Handle> tasks;
    tasks = snapshotLive();
    for (auto& task : tasks) {
        if (!task) continue;
        // Completed 任务不持有语言根；不能让已经结束、只剩执行线程退出
        // execute 的任务阻塞根扫描收尾。
        if (task->state.load(std::memory_order_acquire) == Task::Completed)
            continue;
        // 状态快照不能固定栈：Queued/Waiting 可随时恢复并弹帧或搬栈。
        // 执行者持有此锁；拿不到时只读它发布的整链扫描代际。
        int idle = 0;
        if (!task->frameScanState.compare_exchange_strong(idle, -1,
                std::memory_order_acq_rel, std::memory_order_acquire)) {
            // 执行者正在跑：只能读它发布的整链扫描代际；脏则本代发布已失效（I7）。
            if (task->state.load(std::memory_order_acquire) == Task::Completed)
                continue;
            if (task->rootsDirty.load(std::memory_order_acquire) != 0) return false;
            if (task->frameScanEpoch.load(std::memory_order_acquire) != epoch) return false;
            continue;
        }
        struct FrameScanGuard {
            std::atomic<int>& state;
            ~FrameScanGuard() { state.store(0, std::memory_order_release); }
        } frameOwner{task->frameScanState};
        const bool dirty = task->rootsDirty.load(std::memory_order_acquire) != 0;
        bool shaded = false;
        bool framesHandled = false;
#if CM_ASYNC_PREEMPT
        if (task->asyncStopped.load(std::memory_order_acquire) && task->stack &&
            (dirty || task->frameScanEpoch.load(std::memory_order_acquire) != epoch)) {
            shadeAsyncTask(heapPtr(), this, task.get(), epoch);
            shaded = true;
            framesHandled = true;
        } else
#endif
        if (task->stack && task->scanFp &&
            (dirty || task->frameScanEpoch.load(std::memory_order_acquire) != epoch)) {
            shadeLanguageStack(heapPtr(), task->scanFp, task->stack->lo, task->stack->hi);
            shaded = true;
        }
        if (!framesHandled) {
            for (StackFrame* frame = task->stackFrames.load(std::memory_order_acquire);
                 frame; frame = frame->parent) {
                if (dirty || __atomic_load_n(&frame->markEpoch, __ATOMIC_ACQUIRE) != epoch) {
                    shadeFrame(frame);
                    __atomic_store_n(&frame->markEpoch, epoch, __ATOMIC_RELEASE);
                    shaded = true;
                }
            }
        }
        if (shaded) heapPtr()->flushThreadBarriers();
        task->rootsDirty.store(0, std::memory_order_release);
        task->frameScanEpoch.store(epoch, std::memory_order_release);
    }
    return true;
}
inline bool Scheduler::safepointQuiet(bool asynchronous, bool deliverCancellation) {
    StackThread& thread = stackThreadAfterSwitch();
    if (thread.onLanguage && thread.scheduler) {
        auto* task = static_cast<Task*>(thread.task);
        if (deliverCancellation && task && task->cancelledNow()) { recordResumeStatus(ResumeStatus::Cancelled); return false; }
        auto* scheduler = static_cast<Scheduler*>(thread.scheduler);
        // 与 cm_function_enter 同一套 GC 协作：租约、读帧、可收尾则 finishMark。
        checkpointGateIfNeeded();
        cooperateGcAtCall();
        if (auto* owner = static_cast<Scheduler*>(thread.scheduler)) owner->tryFinishMark();
        if (deliverCancellation && task && task->cancelledNow()) { recordResumeStatus(ResumeStatus::Cancelled); return false; }
        auto* machine = static_cast<Machine*>(thread.machine);
        if (!machine) return true;
        // 单 worker 自旋时也要捞到期 sleep：否则定时器永不进队，cancelSoon 等
        // 唤醒任务会饿死（atomic_*_1proc / canceller 一类）。
        // 无竞争且没有 sleep 定时器时直接走快路径；有定时器时才刷新
        // approx 并收割，避免每个函数入口都读时钟和拿 timerMutex_。
        if (!scheduler->hasRunCompetition(machine)) {
            if (scheduler->sleepTimersPending()) {
                scheduler->nowSteadyNs();
                std::vector<Task*> due = scheduler->takeDueSleepers();
                if (!due.empty()) {
                    std::lock_guard<std::mutex> lock(scheduler->mutex_);
                    scheduler->enqueueDue(due);
                }
            }
            if (!scheduler->hasRunCompetition(machine)) return true;
        }
        // 判据二：时间片限速，惰性武装。
        const int64_t deadline = machine->sliceDeadlineNs.load(std::memory_order_acquire);
        if (!deadline) {
            armSlice(machine);
            return true;
        }
        // 时间片由当前协程自己和截止时间比较，不靠别的线程来踢。
        bool sliceDue = false;
        if (scheduler->nowSteadyNs() >= deadline) sliceDue = true;
        if ((!asynchronous && !scheduler->cooperativePreemption_) || !sliceDue)
            return true;
        armSlice(machine);
        // parkHere 切 g0 前的 C++ 仍压在语言栈上。
        uintptr_t sp = currentSp();
        if (!thread.stack || sp < thread.stack->guard + CM_ASYNC_LANDING_MIN) {
            if (!growStack(CM_ASYNC_LANDING_MIN)) {
                if (!asynchronous) return false;
                return true; // 余量不够则跳过本轮，避免写穿
            }
        }
        bool completed = suspendQuiet(Action{Action::Preempted});
        return !deliverCancellation || completed;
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
    }
    // 先扩栈再考虑让出：suspend 的 C++ 帧不能压穿当前语言栈。
    uintptr_t sp = currentSp();
    if (sp < thread.stack->guard || frameBytes + kGrowReserve > sp - thread.stack->guard) {
        if (!growStack(frameBytes, map)) return false;
    }
    return true;
}
inline void preemptPoint() {
#if !CM_ASYNC_PREEMPT
    Scheduler::safepoint();
#else
    // 异步目标的时间片、GC 交帧和执行门闩由 SIGURG 监控处理；
    // 分配路径不再重复进入 safepointQuiet。
#endif
}

template<class T>
T* PoolAlloc<T>::allocate(size_t n) {
    size_t bytes = sizeof(T) * n;
    if (scheduler) return static_cast<T*>(scheduler->allocBlock(bytes));
    return static_cast<T*>(pool->alloc(bytes));
}
template<class T>
void PoolAlloc<T>::deallocate(T* p, size_t n) {
    size_t bytes = sizeof(T) * n;
    if (scheduler) scheduler->releaseBlock(p, bytes);
    else pool->release(p, bytes);
}

#if CM_ASYNC_PREEMPT
inline bool Scheduler::asyncSignalContextMatches(const Task* task, const StackThread* thread) {
    if (!task || !thread) return false;
    auto* machine = static_cast<Machine*>(thread->machine);
    return machine && machine->runningTask.load(std::memory_order_acquire) == task;
}

#if defined(__x86_64__)
// 静态断言绑定运行时上下文布局和汇编恢复块偏移。
static_assert(offsetof(CmAsyncContext, gpr) == 0, "async GPR block offset changed");
static_assert(offsetof(CmAsyncContext, rsp) == 120, "async RSP offset changed");
static_assert(offsetof(CmAsyncContext, rip) == 128, "async RIP offset changed");
static_assert(offsetof(CmAsyncContext, rflags) == 136, "async flags offset changed");
static_assert(offsetof(CmAsyncContext, mxcsr) == 144, "async MXCSR offset changed");
static_assert(offsetof(CmAsyncContext, xmm) == 160, "async XMM offset changed");
static_assert(sizeof(CmAsyncContext) == 416, "async context layout changed");

// 沿 rbp 链逐帧扫描精确帧图；C++/运行时帧不在表里，跳过它们的栈槽。
// 一旦遇到有保守帧图却没有精确帧图的生成函数，或帧尺寸校验失败，就返回
// false，让调用方回退到整栈保守扫描。
template <class Visit>
inline bool Scheduler::visitPreciseAsyncStack(const Task* task, Visit&& visit) {
    if (!task || !task->stack || !task->asyncContext || !cm_gc_precise_frame_count) return false;
    const StackBlock* stack = task->stack;
    const uintptr_t lo = stack->lo;
    const uintptr_t hi = stack->hi;
    uintptr_t fp = static_cast<uintptr_t>(task->asyncContext->gpr[CM_ASYNC_GPR_RBP]);
    uintptr_t pc = task->asyncContext->rip;
    if (!fp || fp < lo || fp + 16 > hi ||
        (fp % sizeof(uintptr_t)) != 0)
        return false;
    int guard = 0;
    bool currentFrame = true;
    while (fp >= lo && fp + 16 <= hi &&
           (fp % sizeof(uintptr_t)) == 0 && guard++ < 100000) {
        if (pc) {
            const CmGcFrameInfo* precise = findPreciseFrame(pc);
            if (precise) {
                if (!visitPreciseFrame(fp, precise, lo, hi, visit)) return false;
            } else if (findGcFrame(pc)) {
                return false;
            }
            if (findGcRootFunc(pc) &&
                !visitPreciseSpillRoots(pc, currentFrame, fp, lo, hi, visit))
                return false;
        }
        currentFrame = false;
        uintptr_t next = 0;
        uintptr_t ret = 0;
        std::memcpy(&next, reinterpret_cast<const void*>(fp), sizeof(next));
        std::memcpy(&ret, reinterpret_cast<const void*>(fp + 8), sizeof(ret));
        if (next <= fp) break;
        fp = next;
        pc = ret;
    }
    return true;
}
#endif

template <class Visit>
inline void Scheduler::visitAsyncRoots(const Task* task, Visit&& visit) {
    if (!task || !task->stack) return;
    const StackBlock* stack = task->stack;
    const CmAsyncContext* context = task->asyncContext;
    if (!context) return;
#if defined(__aarch64__) && defined(__APPLE__)
    const auto& ss = context->mc.__ss;
    const auto& ns = context->mc.__ns;
    const uintptr_t sp = static_cast<uintptr_t>(ss.__sp);
    if (!sp || sp < stack->lo || sp > stack->hi) return;
    uintptr_t start = sp & ~uintptr_t(sizeof(uintptr_t) - 1);
    if (start < stack->lo) start = stack->lo;
    for (uintptr_t addr = start; addr + sizeof(uintptr_t) <= stack->hi;
         addr += sizeof(uintptr_t)) {
        uintptr_t value = 0;
        std::memcpy(&value, reinterpret_cast<const void*>(addr), sizeof(value));
        if (value) visit(value);
    }
    for (unsigned i = 0; i < 29; ++i) {
        const uintptr_t value = static_cast<uintptr_t>(ss.__x[i]);
        if (value) visit(value);
    }
    if (ss.__fp) visit(static_cast<uintptr_t>(ss.__fp));
    if (ss.__lr) visit(static_cast<uintptr_t>(ss.__lr));
    for (unsigned i = 0; i < 32; ++i) {
        uintptr_t words[2] = {0, 0};
        std::memcpy(words, &ns.__v[i], sizeof(words));
        if (words[0]) visit(words[0]);
        if (words[1]) visit(words[1]);
    }
#elif defined(__aarch64__) && defined(__linux__)
    const auto& mc = context->uc.uc_mcontext;
    const uintptr_t sp = static_cast<uintptr_t>(mc.sp);
    if (!sp || sp < stack->lo || sp > stack->hi) return;
    uintptr_t start = sp & ~uintptr_t(sizeof(uintptr_t) - 1);
    if (start < stack->lo) start = stack->lo;
    for (uintptr_t addr = start; addr + sizeof(uintptr_t) <= stack->hi;
         addr += sizeof(uintptr_t)) {
        uintptr_t value = 0;
        std::memcpy(&value, reinterpret_cast<const void*>(addr), sizeof(value));
        if (value) visit(value);
    }
    for (unsigned i = 0; i < 31; ++i) {
        const uintptr_t value = static_cast<uintptr_t>(mc.regs[i]);
        if (value) visit(value);
    }
    // FP/SIMD 状态位于 __reserved 的 fpsimd 记录里；按整字保守扫描，宁可多保留。
    const auto* reserved = reinterpret_cast<const unsigned char*>(mc.__reserved);
    for (size_t off = 0; off + sizeof(uintptr_t) <= sizeof(mc.__reserved);
         off += sizeof(uintptr_t)) {
        uintptr_t value = 0;
        std::memcpy(&value, reserved + off, sizeof(value));
        if (value) visit(value);
    }
#elif defined(__aarch64__) && defined(_WIN32)
    const uintptr_t sp = static_cast<uintptr_t>(context->sp);
    if (!sp || sp < stack->lo || sp > stack->hi) return;
    uintptr_t start = sp & ~uintptr_t(sizeof(uintptr_t) - 1);
    if (start < stack->lo) start = stack->lo;
    for (uintptr_t addr = start; addr + sizeof(uintptr_t) <= stack->hi;
         addr += sizeof(uintptr_t)) {
        uintptr_t value = 0;
        std::memcpy(&value, reinterpret_cast<const void*>(addr), sizeof(value));
        if (value) visit(value);
    }
    for (unsigned i = 0; i < 31; ++i) {
        const uintptr_t value = static_cast<uintptr_t>(context->x[i]);
        if (value) visit(value);
    }
    for (size_t off = 0; off + sizeof(uintptr_t) <= sizeof(context->v);
         off += sizeof(uintptr_t)) {
        uintptr_t value = 0;
        std::memcpy(&value, context->v + off, sizeof(value));
        if (value) visit(value);
    }
#else
    const uintptr_t sp = context->rsp;
    if (!sp || sp < stack->lo || sp > stack->hi) return;
    uint32_t registerMask = 0;
    const bool hasPrecisePoint =
        gcRootRegisterMask(context->rip, registerMask);
    bool preciseStack = false;
    if (hasPrecisePoint && cm_gc_precise_frame_count)
        preciseStack = visitPreciseAsyncStack(task, visit);
    if (!preciseStack) {
        uintptr_t start = sp & ~uintptr_t(sizeof(uintptr_t) - 1);
        if (start < stack->lo) start = stack->lo;
        for (uintptr_t addr = start; addr + sizeof(uintptr_t) <= stack->hi;
             addr += sizeof(uintptr_t)) {
            uintptr_t value = 0;
            std::memcpy(&value, reinterpret_cast<const void*>(addr), sizeof(value));
            if (value) visit(value);
        }
    }
    if (hasPrecisePoint) {
        // 调用者可能把指针留在被调用者保存寄存器里跨调用存活；这些寄存器
        // 若没有被当前函数覆盖或保存，仍带着调用者的根，必须保守扫描。
        // var/string/按值聚合函数已按根点存活 vreg 记录 GPR（宽 vreg
        // 落 GPR 的点仍为全 GPR）；其余函数按 AS1 指针 vreg 的根点掩码裁剪。
        registerMask |= (uint32_t{1} << CM_ASYNC_GPR_RBX) |
                        (uint32_t{1} << CM_ASYNC_GPR_R12) |
                        (uint32_t{1} << CM_ASYNC_GPR_R13) |
                        (uint32_t{1} << CM_ASYNC_GPR_R14) |
                        (uint32_t{1} << CM_ASYNC_GPR_R15);
    }
    for (unsigned i = 0; i < CM_ASYNC_GPR_COUNT; ++i) {
        if (hasPrecisePoint && (registerMask & (uint32_t{1} << i)) == 0) continue;
        const uintptr_t value = static_cast<uintptr_t>(context->gpr[i]);
        if (value) visit(value);
    }
    for (unsigned i = 0; i < 32; ++i) {
        uintptr_t value = 0;
        std::memcpy(&value, context->xmm + i * sizeof(uint64_t), sizeof(value));
        if (value) visit(value);
    }
#endif
}

inline void Scheduler::shadeAsyncTask(Heap* heap, Scheduler* scheduler, Task* task,
                                      uint64_t epoch) {
    if (!heap || !task) return;
    void* batch[64];
    size_t count = 0;
    auto flush = [&] {
        if (count) {
            heap->shadeStackBatch(batch, count);
            count = 0;
        }
    };
    visitAsyncRoots(task, [&](uintptr_t value) {
        batch[count++] = reinterpret_cast<void*>(value);
        if (count == 64) flush();
    });
    flush();
    if (scheduler) {
        for (StackFrame* frame = task->stackFrames.load(std::memory_order_acquire);
             frame; frame = frame->parent) {
            scheduler->shadeFrame(frame);
            __atomic_store_n(&frame->markEpoch, epoch, __ATOMIC_RELEASE);
        }
    }
}

inline __attribute__((noinline)) void Scheduler::asyncPreemptHook() {
    StackThread& thread = stackThread();
    auto* task = static_cast<Task*>(thread.task);
    auto* scheduler = static_cast<Scheduler*>(thread.scheduler);
    if (!task || !scheduler) return;
    // 取走本次请求。监控线程可能在落地区执行期间再置新位，那些位留给下一轮。
    const uint32_t requests = task->asyncRequests.exchange(0, std::memory_order_acq_rel);
    Heap* heap = scheduler->heapPtr();
    if (heap && heap->stackScanRequested()) {
        const uint64_t epoch = heap->publishedEpoch();
        const bool dirty = task->rootsDirty.load(std::memory_order_acquire) != 0;
        const bool stale = task->frameScanEpoch.load(std::memory_order_acquire) != epoch;
        if (dirty || stale || (requests & Task::AsyncGcPublish)) {
            // 异步停点用整栈 + 保存的全部寄存器，不依赖逐点栈图。
            shadeAsyncTask(heap, scheduler, task, epoch);
            heap->flushThreadBarriers();
            task->rootsDirty.store(0, std::memory_order_release);
            task->frameScanEpoch.store(epoch, std::memory_order_release);
        }
    }
    if (requests & Task::AsyncYield) {
        task->asyncStopped.store(true, std::memory_order_release);
        parkHere(Action{Action::Preempted});
        // parkHere 可能在另一台 M 上恢复；重新取 TLS 中的任务。
        auto* resumed = static_cast<Task*>(stackThreadAfterSwitch().task);
        if (resumed == task) resumed->asyncStopped.store(false, std::memory_order_release);
        else task->asyncStopped.store(false, std::memory_order_release);
    }
#if defined(__x86_64__)
    prepareAsyncRestore();
#endif
}

#if defined(__x86_64__)
inline void Scheduler::prepareAsyncRestore() {
    // 调用点位于异步抢占落地区：parkHere 后任务可能已经换到另一台 M，
    // 不能用内联 TLS 的旧线程地址解析当前任务。
    auto* task = static_cast<Task*>(stackThreadAfterSwitch().task);
    if (!task || !task->asyncContext) return;
    CmAsyncContext& context = *task->asyncContext;
    if (context.rsp < 512) return;
    auto* block = reinterpret_cast<unsigned char*>(context.rsp - 512);
    // 恢复块布局与 CmAsyncContext 前 416 字节一致；末 8 字节是 ret 目标。
    std::memcpy(block, context.gpr, sizeof(context.gpr));
    std::memcpy(block + 120, &context.rsp, sizeof(context.rsp));
    std::memcpy(block + 128, &context.rip, sizeof(context.rip));
    std::memcpy(block + 136, &context.rflags, sizeof(context.rflags));
    std::memcpy(block + 144, &context.mxcsr, sizeof(context.mxcsr));
    std::memcpy(block + 160, context.xmm, sizeof(context.xmm));
    std::memcpy(block + 504, &context.rip, sizeof(context.rip));
}
#endif

inline void Scheduler::pollAsyncPreemption() {
    Heap* heap = heapPtr();
    const bool marking = heap && heap->stackScanRequested();
    const uint64_t epoch = heap ? heap->publishedEpoch() : 0;
    const bool gate = executionGate().exclusivePending();
    const bool worldStop = worldStopRequested();
    const int64_t now = nowSteadyNs();
    const uint32_t baseRequest =
        (gate || worldStop) ? Task::AsyncYield : 0;
    struct AsyncTarget { Machine* machine; Task* task; uintptr_t thread; };
    std::vector<AsyncTarget> targets;
    {
        std::lock_guard<std::mutex> list(sleepListMu_);
        for (auto& machine : machines_) {
            if (!machine.signalReady.load(std::memory_order_acquire)) continue;
            withRunningTask(machine, [&](Task* task) {
                const bool competition = !machine.exclusive && hasRunCompetition(&machine);
                uint32_t request = baseRequest;
                if (competition) {
                    const int64_t deadline = machine.sliceDeadlineNs.load(std::memory_order_acquire);
                    if (!deadline) {
                        machine.sliceDeadlineNs.store(now + kSliceNs, std::memory_order_release);
                    } else if (now >= deadline) {
                        request |= Task::AsyncYield;
                        machine.sliceDeadlineNs.store(now + kSliceNs, std::memory_order_release);
                    }
                }
                if (marking &&
                    (task->rootsDirty.load(std::memory_order_acquire) != 0 ||
                     task->frameScanEpoch.load(std::memory_order_acquire) != epoch))
                    request |= Task::AsyncGcPublish;
                if (request) {
                    task->asyncRequests.fetch_or(request, std::memory_order_release);
                    const uintptr_t target = machine.interruptThread.load(std::memory_order_acquire);
                    if (target) targets.push_back({&machine, task, target});
                }
            });
        }
    }
    for (const auto& target : targets) {
#if defined(_WIN32)
        interruptWindowsThread(target.machine, target.task, target.thread);
#else
        pthread_kill(asyncThreadHandleFromUint(target.thread), SIGURG);
#endif
    }
    if (marking && !gcWorkerActive_.load(std::memory_order_acquire)) {
        // 纯计算任务不再在分配点进入标记；没有独立 GC worker 时监控线程
        // 自己推进工作队列，否则只会空等任务交帧而没有人消费标记栈。
        heap->step(4096, false);
        tryFinishMark();
    }
}
#endif

}  // namespace runtime

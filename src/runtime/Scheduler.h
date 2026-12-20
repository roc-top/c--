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

namespace runtime {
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

// G/M/P 调度器。语言续体只在其 M 持有 P 时运行。
// 本地运行队列、全局队列与半队列窃取共同分担工作。
// 原生调用会释放 P，使其他 M 能继续运行；调用者
// 在续体返回调度循环之前重新获取一个 P。
// submitPinned 把任务钉在随后 runOnCaller 的那条线程上，挂起后也不迁走。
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
        if (auto* task = static_cast<Task*>(stackThread().task)) {
            task->cancelShield.fetch_sub(1, std::memory_order_acq_rel);
            if (task->cancelledNow()) task->owner->notifyTask(task);
        }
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

    struct Task : std::enable_shared_from_this<Task> {
        enum State { Queued, Running, Waiting, Completed };
        std::atomic<bool> capacityPending{false};
        std::atomic<void*> boundMachine{nullptr};
        // 为真时 boundMachine 在任务整个生命周期内有效，语言栈返回后也不解除。
        // 别的 M 拿到它时交回那台机器的 pinned 队列。
        bool pinMachine = false;
        std::atomic<uint64_t> pollEpoch{1};
        // 入口快路径：上次处理过的 pollEpoch，以及还能跳过多少次交帧/让出。
        // 只由正在跑这个任务的工人写。取消和独占门闩会抬 pollEpoch，下一次入口走慢路径。
        uint64_t seenPollEpoch = 0;
        uint32_t enterBudget = 0;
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
        void requestCancel(std::memory_order order = std::memory_order_release) {
            cancelled.store(true, order);
            if (owner) owner->notifyTask(this);
            else pollEpoch.fetch_add(1, std::memory_order_release);
        }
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
        // 前几层用任务内的空表。再深的层从 frameFree 取，归还时放回，不按次 malloc。
        // 链空了才一次做一批。32 张常驻表是 3.5 KB，不预置在每个任务上。
        static constexpr size_t kInlineFrameCap = 4;
        size_t inlineFrameTop = 0;
        StackFrame inlineFrames[kInlineFrameCap];
        StackFrame* frameFree = nullptr;
        ~Task() { freeFramePool(); }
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
        case Action::Sleep: return action.delay.count() >= 0;
        case Action::Await:
            return task && action.dependency && action.dependency.get() != task &&
                   action.dependency->owner == task->owner;
        case Action::Poll: return action.pollDesc || action.fd >= 0;
        case Action::Park: return bool(action.registerWake);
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
        StackBlock* block = stackThread().stack;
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
        StackThread& thread = stackThread();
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
        StackThread& thread = stackThread();
        if (!thread.stack || !thread.onLanguage || !thread.systemSp || !thread.grow) return false;
        uintptr_t sp = currentSp();
        if (sp < thread.stack->guard || frameBytes + kGrowReserve > sp - thread.stack->guard)
            return growStack(frameBytes);
        return true;
    }
    // C++ 续体在 g0 上运行。frameBytes 与 map 不再把这段 C++ 放进语言栈。
    template<class F>
    static std::exception_ptr callOnLanguage(size_t, StackMap, F&& fn) {
        if (stackThread().onLanguage) return systemCall(std::forward<F>(fn));
        std::exception_ptr error;
        try { fn(); } catch (...) { error = std::current_exception(); }
        // g0 上跑的「语言」辅助仍可能写了屏障暂存；回到调度前倒空。
        if (auto* sched = static_cast<Scheduler*>(stackThread().scheduler))
            if (Heap* heap = sched->heapPtr()) heap->flushThreadBarriers();
        return error;
    }
    // 进入生成代码。已在语言栈上则直接调用；否则记下入口，回到调度器再切栈。
    // 调度器在 g0 上，不能把这次调用的 C++ 帧冻在线程栈里。
    template<class F>
    static Action callGenerated(F&& fn, size_t frameBytes = 8 * 1024) {
        using Fn = typename std::decay<F>::type;
        StackThread& thread = stackThread();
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
        size_t slicePreempts = 0;   // 时间片让出；无竞争负载应恒为 0
    };
private:
    static const size_t localCap = 512;
    static const size_t localBlockFreeCap = 64;
    // 固定环，Go 风格无锁：主人放尾，主人/窃贼都从头部 CAS 取。容量 2 的幂。
    struct RunQueue {
        Task* slots[localCap]{};
        std::atomic<uint32_t> head{0};
        std::atomic<uint32_t> tail{0};
        bool empty() const {
            return head.load(std::memory_order_relaxed) == tail.load(std::memory_order_relaxed);
        }
        size_t size() const {
            uint32_t h = head.load(std::memory_order_relaxed);
            uint32_t t = tail.load(std::memory_order_relaxed);
            return static_cast<size_t>(t - h);
        }
        // 仅主人调用：无竞争写尾。
        bool push_back(Task* task) {
            uint32_t h = head.load(std::memory_order_relaxed);
            uint32_t t = tail.load(std::memory_order_relaxed);
            if (t - h >= localCap) return false;
            slots[t & (localCap - 1)] = task;
            tail.store(t + 1, std::memory_order_release);
            return true;
        }
        Task* pop_front() {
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
            uint32_t h = head.load(std::memory_order_acquire);
            uint32_t t = tail.load(std::memory_order_acquire);
            uint32_t n = t - h;
            if (n == 0 || maxTake == 0) return nullptr;
            uint32_t take = std::min(maxTake, n);
            if (!head.compare_exchange_strong(h, h + take, std::memory_order_acq_rel, std::memory_order_relaxed))
                return nullptr;
            Task* first = slots[h & (localCap - 1)];
            for (uint32_t i = 1; i < take; ++i) {
                Task* task = slots[(h + i) & (localCap - 1)];
                if (dst.push_back(task)) continue;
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
        Task* inboxPending = nullptr; // 仅本 P 消费，溢出批次不反复回灌收件箱
        std::atomic<Task*> runnext{nullptr};
        std::vector<void*> barrier;
        Heap::AllocCache allocCache;
        std::atomic<Task*> inbox{nullptr};
        std::atomic<Machine*> bound{nullptr}; // 正拿着这个 P 的 worker，没有就是空的
        size_t index = 0; // 在 processors_ 里的下标，用来选内核队列
        size_t ticks = 0;
        size_t stealCursor = 0; // 仅持有此 P 的 worker 更新
        std::vector<PollTimer> timers;
        size_t timerCompactCap = 512;
        std::atomic<int64_t> nextTimerNs{INT64_MAX};
        // submit/deallocate 的每 P 小 freelist，避开 BlockPool 全局锁。
        void* blockFree[localBlockFreeCap]{};
        size_t blockFreeN = 0;
        size_t blockFreeBytes = 0;
    };
    struct Machine {
        G0Thread thread;
        Scheduler* owner = nullptr;
        Processor* p = nullptr;
        // 停泊只用这把锁。不碰全局队列锁，两把锁也不许套在一起。
        std::mutex sleepMu;
        bool parked = false;
        bool notified = false;
        std::atomic<bool> sleeping{false}; // 停在条件变量上时为 true，分活时廉价可读
        std::condition_variable note;
        bool searching = false;
        std::deque<Task*> pinned;
        std::atomic<size_t> pinnedCount{0};
        // 调用 runOnCaller 的线程，不另起 G0Thread。钉在它上面的任务只在这里恢复；
        // 这些任务挂起时，这条线程也运行别的任务。
        bool adopted = false;
        StackBlock* cached = nullptr;
        HostBlock* hostCache = nullptr;
        uintptr_t g0Sp = 0;
        std::atomic<uint64_t> sliceGeneration{0};
        // 只由拥有本 Machine 的工人线程读写；通知路径用原子加载。
        std::atomic<Task*> runningTask{nullptr};
        std::atomic<bool> inLanguage{false};
        std::atomic<int64_t> sliceDeadlineNs{0};
        // 本机器上正在执行的任务数。只在停止时被外部读取，平时只有本线程写：
        // 独占缓存行，避免所有核在同一个全局计数器上互相弹缓存行。
        alignas(64) std::atomic<int> busyLocal{0};
    };
    mutable std::mutex mutex_; // 全局运行队列、空闲 P、等待者登记。不保护 timers_，也不保护 worker 停泊
    std::mutex sleepListMu_;   // 只保护 machines_ 的增减和停泊扫描。先于 sleepMu，不和 mutex_ 反着拿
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
    // sleep 到期表。不得在持有 mutex_ 时获取，也不得在持有它时获取 mutex_。
    std::multimap<int64_t, Task*> timers_;
    mutable std::mutex timerMutex_;
    mutable std::atomic<int64_t> approxNowNs_{fastSteadyNs()};
    std::vector<Handle> live_;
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
    std::atomic<size_t> interruptSetupDone_{0};
    std::mutex hostMu_;
    HostBlock* hostFree_ = nullptr;
    std::vector<HostBlock*> hostAll_;
    std::atomic<Task*> retired_{nullptr};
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
    std::atomic<bool> sealed_{false};
    std::atomic<bool> release_{false};
    std::atomic<int> busy_{0};
    std::atomic<size_t> joiners_{0};
    Machine* adopted_ = nullptr;
    std::atomic<Task*> adoptedUntil_{nullptr};
    std::atomic<bool> adoptedRunning_{false};
    std::mutex stopMutex_;
    std::atomic<size_t> submitCursor_{0};
    // 宿主提交的任务交给已在轮询的工作线程，使其他
    // 机器可以保持休眠，而不是为一个生产者全部唤醒。
    std::atomic<Processor*> awake_{nullptr};
    std::atomic<size_t> localSubmits_{0}, steals_{0}, globalPulls_{0};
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
        std::lock_guard<std::mutex> timers(timerMutex_);
        return !timers_.empty();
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
        return all;
    }
    void enqueueDue(const std::vector<Task*>& due) {
        for (Task* task : due) {
            global_.push_back(task);
            globalSize_.fetch_add(1, std::memory_order_release);
        }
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
        released->bound.store(nullptr, std::memory_order_release);
        if (!nativeWaiters_.empty()) {
            // The recipient is waiting on changed_ under mutex_. Keeping
            // this P out of the idle list prevents a searching M from
            // taking the handoff before the native caller can run.
            auto* recipient = nativeWaiters_.front();
            nativeWaiters_.erase(nativeWaiters_.begin());
            recipient->p = released;
            released->bound.store(recipient, std::memory_order_release);
            nativeReturnPending_.store(!nativeWaiters_.empty(), std::memory_order_release);
            changed_.notify_all();
            return;
        }
        idlePs_.push_back(released);
        idlePCount_.fetch_add(1, std::memory_order_release);
    }
    void startMachine() {
        if (machines_.size() >= maxM_ || stopping_) return;
        Machine* created = nullptr;
        {
            std::lock_guard<std::mutex> list(sleepListMu_);
            machines_.emplace_back();
            created = &machines_.back();
            created->owner = this;
        }
        try { created->thread.start([this, created] { run(created); }); }
        catch (...) {
            std::lock_guard<std::mutex> list(sleepListMu_);
            // 失败窗口里可能又登记了调用线程，不能把队尾的另一台机器弹掉。
            if (!machines_.empty() && &machines_.back() == created) {
                if (adopted_ == created) adopted_ = nullptr;
                machines_.pop_back();
            }
            throw;
        }
    }
    // 调用线程自己成为一台 M。不创建 G0Thread，g0 就是这条线程的系统栈。
    Machine* ensureAdopted() {
        if (adopted_) return adopted_;
        std::lock_guard<std::mutex> list(sleepListMu_);
        if (adopted_) return adopted_;
        machines_.emplace_back();
        Machine* created = &machines_.back();
        created->owner = this;
        created->adopted = true;
        adopted_ = created;
        return created;
    }
    // 没有 P 时借一个。普通工人只试一次；钉住 main 的线程会叫醒持有 P 的工人，等他们交出来。
    bool takeP(Machine* self) {
        std::unique_lock<std::mutex> lock(mutex_);
        if (!self->p) acquireP(self);
        if (self->p || !self->adopted || stopping_.load(std::memory_order_acquire))
            return self->p != nullptr;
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
            auto waiter = std::find(nativeWaiters_.begin(), nativeWaiters_.end(), self);
            if (waiter != nativeWaiters_.end()) nativeWaiters_.erase(waiter);
            nativeReturnPending_.store(!nativeWaiters_.empty(), std::memory_order_release);
        }
        return self->p != nullptr;
    }
    size_t pollGroup(size_t processorIndex) const {
        if (pollShards_.empty()) return 0;
        size_t shard = processorIndex / 4;
        return shard < pollShards_.size() ? shard : pollShards_.size() - 1;
    }
    size_t pollGroupOf(Machine* machine) const {
        if (machine && machine->p) return pollGroup(machine->p->index);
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
            if (!machine.parked || machine.notified) continue;
            machine.notified = true;
            machine.note.notify_one();
            return true;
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
        } else if (!notifyParked()) {
            breakShardWaiters();
        }
    }
    void wakeSomeone() {
        {
            std::lock_guard<std::mutex> list(sleepListMu_);
            for (auto& machine : machines_) {
                std::lock_guard<std::mutex> lock(machine.sleepMu);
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
        for (auto& machine : machines_) {
            if (&machine == self) continue;
            if (machine.p) return;
            std::lock_guard<std::mutex> lock(machine.sleepMu);
            if (machine.parked) return;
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
        size_t n = std::min(processors_.size(), sizeof(targets) / sizeof(targets[0]));
        for (size_t i = 0; i < n; ++i) targets[i] = &processors_[i];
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
                if (stopping_.load(std::memory_order_acquire) ||
                    self->pinnedCount.load(std::memory_order_acquire) > 0 ||
                    (self->p && self->p->inbox.load(std::memory_order_acquire)) ||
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
            (self->p && self->p->inbox.load(std::memory_order_acquire))) {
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
    static Task* takeRunnext(Processor* p) {
        return p->runnext.exchange(nullptr, std::memory_order_acq_rel);
    }
    static bool putRunnext(Processor* p, Task* task) {
        Task* expected = nullptr;
        return p->runnext.compare_exchange_strong(expected, task, std::memory_order_release, std::memory_order_relaxed);
    }
    void wakeLocal(Machine* self, Task* task) {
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
        if (!p->inboxPending) {
            Task* head = p->inbox.exchange(nullptr, std::memory_order_acquire);
            while (head) {
                Task* next = head->inboxNext;
                head->inboxNext = p->inboxPending;
                p->inboxPending = head;
                head = next;
            }
        }
        size_t drained = 0;
        while (p->inboxPending) {
            Task* task = p->inboxPending;
            Task* next = task->inboxNext;
            if (!p->runq.push_back(task)) break;
            p->inboxPending = next;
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
        drainInbox(p);
        if (Task* task = takeRunnext(p)) return task;
        return p->runq.pop_front();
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
                task->requestCancel(std::memory_order_release);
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
            else {
                task->state.store(Task::Waiting, std::memory_order_seq_cst);
            }
        }
        if (wakeNow) wakeLocal(self, task);
    }
    void suspendSleep(Task* task, std::chrono::milliseconds delay) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++task->waitGeneration;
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
            if (!stopping_.load(std::memory_order_acquire) && !task->cancelledNow()) {
                task->state.store(Task::Waiting, std::memory_order_release);
                task->timerIt = timers_.emplace(wakeAt, task);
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
    void suspendPark(Task* task, std::function<void(std::function<void()>)> registerWake) {
        uint64_t gen = 0;
        Handle handle;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopping_.load(std::memory_order_acquire) || task->cancelledNow()) {
                task->requestCancel(std::memory_order_release);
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
                        // Hand a released resource to its waiter promptly.
                        // External notifications still use the global queue.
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
        if (machine && machine->cached) {
            StackBlock* block = machine->cached;
            machine->cached = nullptr;
            if (block->reserved >= bytes) {
                if (static_cast<size_t>(block->hi - block->lo) < bytes)
                    StackPool::resizeWindow(block, bytes);
                block->initial = bytes;
                return block;
            }
            // 缓存的块装不下这次预算：还给池，重新借一块。
            stacks_.release(block);
        }
        return stacks_.alloc(bytes);
    }
    void releaseStack(Machine* machine, StackBlock* block) {
        if (!block) return;
        // 搬迁留下的旧块到这一刻才真正归还（它们此前还垫在执行栈下面）。
        stacks_.drainRetired();
        // 任务结束：把运行期长出来的窗口还掉，只保留初始大小。
        StackPool::normalize(block);
        if (machine && !machine->cached) {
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
        machine->runningTask.store(task, std::memory_order_release);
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
        if (auto* machine = static_cast<Machine*>(thread.machine))
            machine->runningTask.store(nullptr, std::memory_order_release);
        thread.stack = nullptr;
        thread.task = nullptr;
        thread.frames = nullptr;
        thread.systemSp = nullptr;
        thread.onLanguage = 0;
        thread.scheduler = nullptr;
        thread.grow = nullptr;
    }
    // 栈里记录的指针按搬迁增量修正。
    static void shiftStackPointer(uintptr_t& value, uintptr_t lo, uintptr_t hi, uintptr_t delta) {
        if (value >= lo && value < hi) value += delta;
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
    [[noreturn]] void relocateStack(StackThread* thread, StackBlock* old, uintptr_t sp,
                                    uintptr_t fp, uintptr_t entry, size_t used, size_t need) {
        StackPool* pool = thread->pool;
        // 旧块上的东西都还在用，先归还更早退休的块。
        pool->drainRetired();
        StackBlock* fresh = pool->alloc(need);
        const uintptr_t delta = fresh->hi - old->hi;
        std::memcpy(reinterpret_cast<void*>(fresh->hi - used),
                    reinterpret_cast<const void*>(sp), used);
        // RBP 链：生成代码的每一帧都把调用者的帧指针存在 [rbp]。
        // 步长严格向上（地址递增），走到最外层生成帧为止 —— 再往上就是
        // 语言栈根部的 C++ 跳板帧，它的帧指针由最外层生成帧保存的那一格修正。
        uintptr_t cursor = fp;
        while (cursor >= old->lo && cursor < old->hi) {
            if (cursor >= sp) {
                const uintptr_t moved = cursor + delta;
                uintptr_t next = 0;
                std::memcpy(&next, reinterpret_cast<const void*>(moved), sizeof(next));
                if (next >= old->lo && next < old->hi && next > cursor) {
                    const uintptr_t shifted = next + delta;
                    std::memcpy(reinterpret_cast<void*>(moved), &shifted, sizeof(shifted));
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
        shiftStackPointer(thread->heldSp, old->lo, old->hi, delta);
        shiftStackPointer(thread->rootFp, old->lo, old->hi, delta);
        for (StackFrame* frame = thread->frames; frame; frame = frame->parent)
            shiftStackPointer(frame->base, old->lo, old->hi, delta);
        if (auto* task = static_cast<Task*>(thread->task)) {
            shiftStackPointer(task->savedHeldSp, old->lo, old->hi, delta);
            shiftStackPointer(task->savedFp, old->lo, old->hi, delta);
        }
        thread->stack = fresh;
        // 任务自己记录的栈块也必须跟着换：任务结束/挂起时按它归还。
        if (auto* task = static_cast<Task*>(thread->task)) task->stack = fresh;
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
        uintptr_t sp = currentSp();
        if (sp < thread.stack->lo || sp > thread.stack->hi) return;
        size_t used = static_cast<size_t>(thread.stack->hi - sp);
        if (bytes <= used + kStackGuard) return;
        thread.pool->resizeWindow(thread.stack, bytes);
        useLanguageStackBounds(thread);
    }
    void shadeFrame(StackFrame* frame) {
        if (!heapPtr() || !frame) return;
        // 指针进 Heap 线程暂存；由 noteCurrentFrames / flushThreadBarriers 一次性合并。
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
        StackFrame* frame = nullptr;
        if (task && map.nbits <= kInlineFrameBits && task->inlineFrameTop < Task::kInlineFrameCap) {
            frame = &task->inlineFrames[task->inlineFrameTop++];
            frame->fromInline = 1;
            frame->bits = frame->inlineBits;
            frame->values = frame->inlineValues;
        } else {
            void* mem = std::malloc(sizeof(StackFrame) + 2 * nbytes);
            if (!mem) throw std::bad_alloc();
            frame = static_cast<StackFrame*>(mem);
            frame->fromInline = 0;
            frame->bits = reinterpret_cast<uint8_t*>(frame + 1);
            frame->values = frame->bits + nbytes;
        }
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
        if (frame->fromInline == 1) {
            if (task) {
                if (!thread.frames) task->inlineFrameTop = 0;
                else if (task->inlineFrameTop > 0 && frame == &task->inlineFrames[task->inlineFrameTop - 1])
                    --task->inlineFrameTop;
            }
        } else if (frame->fromInline == 2 && task) {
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
        std::lock_guard<std::mutex> live(self->liveMutex_);
        bool hole = false;
        for (auto& task : self->live_) {
            if (!task) continue;
            // 任务正在跑时帧链会摘、会复用。这里不跟过去，交给它自己的交帧。
            int idle = 0;
            if (!task->frameScanState.compare_exchange_strong(idle, -1,
                    std::memory_order_acq_rel, std::memory_order_acquire)) {
                hole = true;
                continue;
            }
            struct FrameScanGuard {
                std::atomic<int>& state;
                ~FrameScanGuard() { state.store(0, std::memory_order_release); }
            } frameOwner{task->frameScanState};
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
        // 全局积压：宿主线程提交、唤醒后回投的任务。
        if (globalSize_.load(std::memory_order_acquire) > 0) return true;
        if (!machine || !machine->p) return false;
        // Windows 上被其他 M 捞到的续体会转入所属 M 的 pinned 队列。
        // 只有当前 M 能恢复它，漏判会让自旋任务饿死负责取消它的续体。
        if (machine->pinnedCount.load(std::memory_order_acquire)) return true;
        if (machine->p->inboxPending) return true;
        // 本 P 的收件箱：submit 在宿主线程上无 P 时走的正是这条路径，
        // 它**不计入** globalSize_，漏掉它会让「有人在等」看不见（会导致饿死）。
        if (machine->p->inbox.load(std::memory_order_acquire) != nullptr) return true;
        // 本 P 的可运行队列 / 单槽。
        if (machine->p->runnext.load(std::memory_order_acquire) != nullptr) return true;
        return !machine->p->runq.empty();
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
                    entered.rootFp = 0;
                }
            } else entryFailed = true;
        }
        // resume 可能已在另一个 OS 线程上挂起并再次进入。切回 g0 前重新读取。
        StackThread& thread = stackThread();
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
        // 挂起前交齐本代的栈根。连接堵在读上时，回收不用一直等到下一个请求。
        noteCurrentFrames();
        task->savedSystemSp = thread.systemSp;
        task->savedHeldSp = thread.heldSp;
        task->savedFp = thread.fp;
        task->savedHost = thread.hostActive;
        task->savedOnLanguage = thread.onLanguage;
#if defined(_WIN32)
        // A suspended C++ language/host frame must resume on its original M.
        task->boundMachine.store(machine, std::memory_order_release);
#endif
        // 语言栈上避免整颗 Action 的 move-assign：std::function 析构在紧栈/
        // 栈损坏时会落到空指针（SIGSEGV at 0）。按字段搬，非 Park 不动 registerWake。
        {
            Action& dst = task->parkedAction;
            dst.kind = action.kind;
            dst.delay = action.delay;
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
    }

    // 独占门闩 / 堆事件：只抬本调度器正在跑的任务代际，供 Poll 进慢路径。
    static void epochNotify(void* context, const void* source) {
        auto* scheduler = static_cast<Scheduler*>(context);
        auto* heap = scheduler->pollHeap_.load(std::memory_order_acquire);
        if (source && source != heap &&
            source != (heap ? &heap->executionGate() : &scheduler->unattachedGate_))
            return;
        for (auto& machine : scheduler->machines_) {
            if (auto* task = machine.runningTask.load(std::memory_order_acquire))
                task->pollEpoch.fetch_add(1, std::memory_order_release);
        }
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
        if (!task->stack) task->stack = takeStack(self, task->langBytes);
        bindStack(self, task);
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
                action.registerWake.swap(parked.registerWake);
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
            Machine* dest = nullptr;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                owner = static_cast<Machine*>(task->boundMachine.load(std::memory_order_acquire));
                // 调用线程已经离开调度循环时，不能再把任务送回没人收的 pinned 队列。
                bool ownerGone = owner && owner->adopted &&
                    !adoptedRunning_.load(std::memory_order_acquire);
                if (owner && owner != self && !ownerGone) {
                    owner->pinned.push_back(task);
                    owner->pinnedCount.fetch_add(1, std::memory_order_release);
                    dest = owner;
                } else if (task->pinMachine && (!owner || ownerGone)) {
                    task->pinMachine = false;
                    task->boundMachine.store(nullptr, std::memory_order_release);
                }
            }
            if (dest) {
                wakeMachine(dest);
                return;
            }
        }
        unsigned queued = Task::Queued;
        if (!task->state.compare_exchange_strong(queued, Task::Running, std::memory_order_acq_rel)) return;
        // finishTask 发布 retired 后，其他线程可移除 live_ 中的最后一个引用。
        // 必须让任务存活到扫描锁释放之后。
        Handle executionLifetime = task->shared_from_this();
        // 进入执行：深度 +1。仅当扫描者独占时短暂自旋。
        for (;;) {
            int cur = task->frameScanState.load(std::memory_order_acquire);
            if (cur >= 0) {
                if (task->frameScanState.compare_exchange_weak(cur, cur + 1,
                        std::memory_order_acq_rel, std::memory_order_acquire)) break;
                continue;
            }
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
#if defined(_WIN32)
                        // Only a live language/host stack needs Windows thread affinity.
                        // Pinning native continuations can strand capacity waiters on an
                        // M which has handed its P to another blocked continuation.
                        task->boundMachine.store(self, std::memory_order_release);
#endif
                        driveLanguage(self, task, resumeLang, action, error, yielded);
                        if (yielded) break;
                        // 钉住的任务在语言栈返回后仍要留在原线程上，接着跑 g0 续体和之后的挂起。
                        if (!error && !task->pinMachine) task->boundMachine.store(nullptr, std::memory_order_release);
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
                if (acquireP(self)) break;
                if (stopping_.load(std::memory_order_acquire)) break;
                changed_.wait(lock);
            }
        }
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
            // 丢本地环尾，让本轮还能先看定时器 / 收件箱，再回头跑它。
            slicePreempts_.fetch_add(1, std::memory_order_relaxed);
            task->state.store(Task::Queued, std::memory_order_release);
            if (!(self->p && self->p->runq.push_back(task))) {
                std::lock_guard<std::mutex> lock(mutex_);
                enqueueGlobal(task);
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
        if (!self->adopted)
            interruptSetupDone_.fetch_add(1, std::memory_order_release);
        // 离开循环时解除本线程的 P 绑定，使之后的存储无法记录到 P 缓冲区。
        struct Unbind { Scheduler* owner; ~Unbind() { if (Heap* heap = owner->heapPtr()) heap->unbindBarrier(); } } unbind{this};
        for (;;) {
            if (self->adopted) {
                if (Task* until = adoptedUntil_.load(std::memory_order_acquire)) {
                    if (until->done.load(std::memory_order_acquire)) break;
                }
            }
            if (self->p && nativeReturnPending_.load(std::memory_order_acquire)) {
                std::lock_guard<std::mutex> lock(mutex_);
                if (!nativeWaiters_.empty()) releaseP(self);
            }
            if (!self->p && !takeP(self)) {
                if (self->adopted) {
                    if (Task* until = adoptedUntil_.load(std::memory_order_acquire)) {
                        if (until->done.load(std::memory_order_acquire)) break;
                    }
                }
                if (shouldExit()) break;
                parkIdle(self);
                if (shouldExit()) break;
                continue;
            }
            if (self->p) awake_.store(self->p, std::memory_order_release);
            Heap* heap = heapPtr();
            if (heap && self->p && heap->stackScanRequested()) {
                heap->flushThreadBarriers();
                if (!self->p->barrier.empty()) {
                    std::vector<void*> buffered;
                    {
                        std::lock_guard<std::mutex> local(self->p->mu);
                        buffered.swap(self->p->barrier);
                    }
                    if (!buffered.empty()) heap->flushBuffer(buffered);
                }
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
                if (self->p) heapPtr()->bindBarrier(&self->p->barrier, &self->p->mu, &self->p->allocCache);
                else heapPtr()->unbindBarrier();
            }
            execute(self, task);
            // execute 末尾已倒 TLS 暂存；这里只在标记期再清一次并尝试收尾。
            if (heapPtr() && heapPtr()->stackScanRequested()) heapPtr()->flushThreadBarriers();
            tryFinishMark();
        }
        std::lock_guard<std::mutex> lock(mutex_);
        endSearch(self);
        releaseP(self);
        tls() = nullptr;
    }
public:
    explicit Scheduler(size_t parallelism = std::thread::hardware_concurrency(),
                       bool cooperativePreemption = true)
        : cooperativePreemption_(cooperativePreemption) {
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
            for (size_t i = 0; i < n; ++i) {
                machines_.emplace_back();
                auto& m = machines_.back();
                m.owner = this;
                m.p = &processors_[i];
                processors_[i].bound.store(&m, std::memory_order_release);
                m.thread.start([this, &m] { run(&m); });
            }
            while (interruptSetupDone_.load(std::memory_order_acquire) < n) std::this_thread::yield();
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
            }
            heapPtr()->removeStackScanner(&stackScanner_);
            stackScanner_.collect = nullptr;
            stackScanner_.fn = nullptr;
            stackScanner_.incomplete = nullptr;
        }
        for (auto& machine : machines_) {
            if (machine.cached) stacks_.release(machine.cached);
            machine.cached = nullptr;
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
                for (auto& p : processors_) {
                    heapPtr()->removeAllocCache(&p.allocCache);
                    heapPtr()->removeBarrierBuffer(&p.barrier);
                }
                heapPtr()->removeStackScanner(&stackScanner_);
                stackScanner_.collect = nullptr;
                stackScanner_.fn = nullptr;
                stackScanner_.incomplete = nullptr;
            }
            heap_.store(&heap, std::memory_order_release);
            pollHeap_.store(&heap, std::memory_order_release);
            // 栈扫描器用于读取已挂起帧；自动和显式收尾都不通过 STW 停顿进程。
            stackScanner_.fn = &Scheduler::scanStackFrames;
            stackScanner_.collect = &Scheduler::cooperativeCollect;
            stackScanner_.incomplete = &Scheduler::stackScanIncomplete;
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
        if (Heap* heap = heapPtr()) heapPtr()->bindBarrier(&self->p->barrier, &self->p->mu, &self->p->allocCache);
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
            // 钉住的任务在阻塞调用期间也不能丢掉线程归属，否则返回后会被别的 M 接走。
            void* savedBound = nullptr;
            if (boundTask && !boundTask->pinMachine)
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
        {
            std::lock_guard<std::mutex> live(liveMutex_);
            drainRetired();
            out.tasksLive = live_.size();
        }
        return out;
    }
    // 钉在调用 runOnCaller 的线程上。必须先于 runOnCaller，并且两者在同一条线程上。
    Handle submitPinned(Continuation resume, std::function<void()> cleanup = {},
                        std::function<void(std::exception_ptr, bool)> completed = {}) {
        return submit(std::move(resume), std::move(cleanup), std::move(completed), false, true);
    }
    // 在当前线程上进入调度循环，直到 task 结束。task 须由 submitPinned 提交。
    void runOnCaller(const Handle& task) {
        if (!validate(task) || !adopted_ || !task->pinMachine) return;
        adoptedUntil_.store(task.get(), std::memory_order_release);
        adoptedRunning_.store(true, std::memory_order_release);
        struct StopAdopted {
            Scheduler* scheduler;
            ~StopAdopted() {
                scheduler->adoptedRunning_.store(false, std::memory_order_release);
                scheduler->adoptedUntil_.store(nullptr, std::memory_order_release);
            }
        } stopAdopted{this};
        run(adopted_);
    }
    Handle submit(Continuation resume, std::function<void()> cleanup = {},
                  std::function<void(std::exception_ptr, bool)> completed = {},
                  bool capacityPending = false, bool pinToCaller = false) {
        Machine* pinHome = pinToCaller ? ensureAdopted() : nullptr;
        auto task = std::allocate_shared<Task>(PoolAlloc<Task>(blocks_, this));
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
        if (pinHome) {
            task->pinMachine = true;
            task->boundMachine.store(pinHome, std::memory_order_release);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                pinHome->pinned.push_back(task.get());
                pinHome->pinnedCount.fetch_add(1, std::memory_order_release);
            }
            wakeMachine(pinHome);
            return task;
        }
        if (worker && worker->p) {
            if (worker->p->runq.push_back(task.get())) {
                localSubmits_.fetch_add(1, std::memory_order_relaxed);
                publishWork();
                // 本 P 正在跑不能主动让出的代码时，新任务只在本地队列里。
                // 已经睡下的 M 仍握着自己的 P，不会出现在 idlePs_，publishWork 叫不醒它们。
                if (sleepers_.load(std::memory_order_acquire) > 0) wakeAnySleeper();
                return task;
            }
        }
        Processor* home = awake_.load(std::memory_order_acquire);
        if (!home) home = &processors_[submitCursor_.fetch_add(1, std::memory_order_relaxed) % processors_.size()];
        pushInbox(home, task.get());
        globalSubmits_.fetch_add(1, std::memory_order_relaxed);
        if (Machine* owner = home->bound.load(std::memory_order_acquire)) wakeMachine(owner);
        else wakeAnySleeper();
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
        std::unique_lock<std::mutex> lock(mutex_);
        if (!validate(task)) return ResumeStatus::InvalidContext;
        if (task->done.load(std::memory_order_acquire)) return ResumeStatus::Completed;
        task->requestCancel(std::memory_order_seq_cst);
        if (task->cancelShield.load(std::memory_order_seq_cst) == 0) {
            lock.unlock();
            eraseSleepTimer(task.get());
            lock.lock();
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
        s.slicePreempts = slicePreempts_.load(std::memory_order_relaxed);
        s.machines = machines_.size();
        return s;
    }
    // 执行中的任务总数：各机器本地计数之和（停止路径专用，不在热路径调用）。
    size_t totalBusy() const {
        size_t n = busy_.load(std::memory_order_acquire);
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
        // 调用线程已经不在调度循环里时，钉住的任务没有人再从 pinned 取。交回全局队列，让工人把它跑完。
        if (adopted_ && !adoptedRunning_.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> lock(mutex_);
            while (!adopted_->pinned.empty()) {
                Task* queued = adopted_->pinned.front();
                adopted_->pinned.pop_front();
                adopted_->pinnedCount.fetch_sub(1, std::memory_order_release);
                queued->pinMachine = false;
                queued->boundMachine.store(nullptr, std::memory_order_release);
                if (queued->state.load(std::memory_order_acquire) == Task::Queued) {
                    global_.push_back(queued);
                    globalSize_.fetch_add(1, std::memory_order_release);
                }
            }
        }
        std::vector<Task*> sleeping = takeAllSleepers();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (Task* task : sleeping) {
                task->requestCancel(std::memory_order_release);
                unsigned waiting = Task::Waiting;
                if (task->state.compare_exchange_strong(waiting, Task::Queued, std::memory_order_acq_rel)) {
                    global_.push_back(task);
                    globalSize_.fetch_add(1, std::memory_order_release);
                }
            }
            notifyWaiters();
        }
        { std::lock_guard<std::mutex> live(liveMutex_); alive = live_; }
        for (auto& task : alive) {
            task->requestCancel(std::memory_order_seq_cst);
            if (task->state.load(std::memory_order_seq_cst) == Task::Waiting)
                eraseSleepTimer(task.get());
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto& task : alive) {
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
            { std::lock_guard<std::mutex> live(liveMutex_); drainRetired(); alive = live_; }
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
        for (auto& worker : machines_) if (worker.thread.joinable()) worker.thread.join();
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
    if (task->inlineFrameTop < Task::kInlineFrameCap) {
        StackFrame* frame = &task->inlineFrames[task->inlineFrameTop++];
        frame->fromInline = 1;
        frame->bits = frame->inlineBits;
        frame->values = frame->inlineValues;
        return frame;
    }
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
        (frame->fromInline == 1 || frame->fromInline == 2)) {
        Heap* marking = scheduler->heapPtr();
        if (marking && marking->stackScanRequested() &&
            __atomic_load_n(&frame->markEpoch, __ATOMIC_ACQUIRE) != marking->publishedEpoch()) {
            scheduler->shadeFrame(frame);
            __atomic_store_n(&frame->markEpoch, marking->publishedEpoch(), __ATOMIC_RELEASE);
        }
        thread.frames = frame->parent;
        task->stackFrames.store(thread.frames, std::memory_order_release);
        if (frame->fromInline == 1) {
            if (!thread.frames) task->inlineFrameTop = 0;
            else if (task->inlineFrameTop > 0 && frame == &task->inlineFrames[task->inlineFrameTop - 1])
                --task->inlineFrameTop;
        } else {
            frame->parent = task->frameFree;
            task->frameFree = frame;
        }
        return;
    }
    unpublishFrameSlow(scheduler, frame);
}
inline void Scheduler::tryFinishMark() {
    Heap* heap = heapPtr();
    if (!heap || !heap->shouldFinishMark()) return;
    if (!rootsReadyForSweep()) return;
    heap->finishMark();
}
inline void Scheduler::collect() {
    Heap* heap = heapPtr();
    if (!heap) return;
    // 显式回收仍按帧协作推进，不申请 STW；帧未交齐时本次只推进到协作预算上限。
    heap->flushThreadBarriers();
    noteCurrentFrames();
    heap->begin();
    // 其他任务可能正在阻塞的原生调用中。yield 的耗时取决于系统负载，
    // 等待交帧最多用一个调度时间片，未交齐时保留标记状态供后续推进。
    int64_t frameWaitStart = 0;
    for (int spins = 0; spins < 100000; ++spins) {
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
    auto* task = static_cast<Task*>(stackThread().task);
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
    {
        std::lock_guard<std::mutex> live(liveMutex_);
        tasks = live_;
    }
    for (auto& task : tasks) {
        if (!task) continue;
        // 状态快照不能固定栈：Queued/Waiting 可随时恢复并弹帧或搬栈。
        // 执行者持有此锁；拿不到时只读它发布的整链扫描代际。
        int idle = 0;
        if (!task->frameScanState.compare_exchange_strong(idle, -1,
                std::memory_order_acq_rel, std::memory_order_acquire)) {
            // 执行者正在跑：只能读它发布的整链扫描代际；脏则本代发布已失效（I7）。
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
        for (StackFrame* frame = task->stackFrames.load(std::memory_order_acquire);
             frame; frame = frame->parent) {
            if (dirty || __atomic_load_n(&frame->markEpoch, __ATOMIC_ACQUIRE) != epoch) {
                shadeFrame(frame);
                __atomic_store_n(&frame->markEpoch, epoch, __ATOMIC_RELEASE);
                shaded = true;
            }
        }
        if (shaded) heapPtr()->flushThreadBarriers();
        task->rootsDirty.store(0, std::memory_order_release);
        task->frameScanEpoch.store(epoch, std::memory_order_release);
    }
    return true;
}
inline bool Scheduler::safepointQuiet(bool asynchronous, bool deliverCancellation) {
    StackThread& thread = stackThread();
    if (thread.onLanguage && thread.scheduler) {
        auto* task = static_cast<Task*>(thread.task);
        if (deliverCancellation && task && task->cancelledNow()) { recordResumeStatus(ResumeStatus::Cancelled); return false; }
        auto* scheduler = static_cast<Scheduler*>(thread.scheduler);
        // 与 cm_function_enter 同一套 GC 协作：租约、读帧、可收尾则 finishMark。
        checkpointGateIfNeeded();
        cooperateGcAtCall();
        if (deliverCancellation && task && task->cancelledNow()) { recordResumeStatus(ResumeStatus::Cancelled); return false; }
        auto* machine = static_cast<Machine*>(thread.machine);
        if (!machine) return true;
        // 单 worker 自旋时也要捞到期 sleep：否则定时器永不进队，cancelSoon 等
        // 唤醒任务会饿死（atomic_*_1proc / canceller 一类）。
        // 无竞争时不会走 yield 刷时钟；这里必须先 nowSteadyNs，否则
        // takeDueSleepers 的 approx 快路径会把早已到期的 sleep 永远判成「还早」。
        if (!scheduler->hasRunCompetition(machine)) {
            scheduler->nowSteadyNs();
            std::vector<Task*> due = scheduler->takeDueSleepers();
            if (!due.empty()) {
                std::lock_guard<std::mutex> lock(scheduler->mutex_);
                scheduler->enqueueDue(due);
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
inline void preemptPoint() { Scheduler::safepoint(); }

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
}  // namespace runtime

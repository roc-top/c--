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
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <condition_variable>
#include <memory>
#include <mutex>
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
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__linux__)
#include <sys/random.h>
#endif
#endif
#include <sys/stat.h>
#include <sys/types.h>

using runtime::AtomicDomain;
using runtime::Heap;
using runtime::Scheduler;
using runtime::StackMap;

namespace {

// x64 上，生成代码会在调用点先检查原生桥的空间够不够，
// 所以这里进入 C ABI 时不必再预留（预算为 0）。
// ARM 后端还没完成验证，暂时保留原来的 8KB 进入预算。
#if defined(__x86_64__)
constexpr size_t kLanguageEntryBudget = 0;
#else
constexpr size_t kLanguageEntryBudget = 8 * 1024;
#endif

#ifdef CMINUS_RUNTIME_TESTING
std::atomic<bool> g_asyncPreempted{false};
#endif

Heap* g_heap = nullptr;
Scheduler* g_sched = nullptr;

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
        (action.kind == Scheduler::Action::Await && testFault("await"))) {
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

// ---- 位图扫描器 -----------------------------------------------------------

inline bool bitSet(const uint8_t* bits, uint32_t i) { return (bits[i >> 3] >> (i & 7)) & 1; }

void visitWords(void* payload, const CmTypeDesc* desc, const std::function<void(void*)>& visit) {
    auto* words = static_cast<void**>(payload);
    const uint8_t* values = (desc->reserved & 1) ? desc->bits + (desc->nbits+7)/8 : nullptr;
    for (uint32_t i = 0; i < desc->nbits; ++i) {
        if (values && bitSet(values,i)) {
            auto v = runtime::value::SlotAccess::load(reinterpret_cast<runtime::value::Value*>(words+i));
            if (void* ref = v.reference()) visit(ref);
            ++i; continue;
        }
        if (!bitSet(desc->bits, i)) continue;
        void* value = __atomic_load_n(&words[i], __ATOMIC_RELAXED);
        if (value) visit(value);
    }
}

Heap::Scanner objectScanner(const CmTypeDesc* desc) {
    if (!desc || desc->nbits == 0) return {};
    return [desc](void* payload, const std::function<void(void*)>& visit) {
        visitWords(payload, desc, visit);
    };
}

Heap::Scanner arrayScanner(uint64_t elemSize, uint64_t count, const CmTypeDesc* elem) {
    if (!elem || elem->nbits == 0 || count == 0) return {};
    return [=](void* payload, const std::function<void(void*)>& visit) {
        auto* base = static_cast<char*>(payload);
        for (uint64_t i = 0; i < count; ++i) visitWords(base + i * elemSize, elem, visit);
    };
}

void* makeLanguageError(const CmClassInfo* info, const char* message) {
    if (!g_heap || !info) fatal("language exception machinery unavailable");
    size_t len = message ? std::strlen(message) : 0;
    void* obj = g_heap->allocate(24, objectScanner(&info->layout));
    Heap::Root guard(*g_heap, obj);
    void* buf = len ? g_heap->allocate(len, {}) : nullptr;
    if (len) std::memcpy(buf, message, len);
    auto* words = static_cast<void**>(obj);
    words[0] = const_cast<CmClassInfo*>(info);
    if (buf) g_heap->store(words[1], buf);
    reinterpret_cast<int64_t*>(words)[2] = static_cast<int64_t>(len);
    return obj;
}

// ---- 异常记录与任务上下文 -------------------------------------------------

struct SingleError {
    void* exception = nullptr;
    const CmSrcLoc* origin = nullptr;
    const CmSrcLoc* created = nullptr;   // 协程创建来源(go 或 await 语句位置)
    std::vector<const CmSrcLoc*> trace;
    std::unique_ptr<Heap::Root> root;

    SingleError() = default;
    SingleError(const SingleError&) = delete;
    SingleError& operator=(const SingleError&) = delete;

    void ensureRoot() {
        if (exception && exception != g_cancelSentinel) {
            if (!root && g_heap) root.reset(new Heap::Root(*g_heap, exception));
        }
    }
    void set(void* exc, const CmSrcLoc* loc = nullptr, std::vector<const CmSrcLoc*> tr = {}) {
        exception = exc;
        origin = loc;
        trace = std::move(tr);
        ensureRoot();
    }
    void copyFrom(const SingleError& other) {
        set(other.exception, other.origin, other.trace);
        created = other.created;
    }
    std::unique_ptr<SingleError> clone() const {
        std::unique_ptr<SingleError> out(new SingleError());
        out->copyFrom(*this);
        return out;
    }
    void clear() {
        exception = nullptr;
        origin = nullptr;
        created = nullptr;
        trace.clear();
        root.reset();
    }
};

struct PendingState {
    SingleError primary;
    std::vector<std::unique_ptr<SingleError>> secondary;

    bool hasRealError() const {
        return primary.exception && primary.exception != g_cancelSentinel;
    }
    void clearAll() {
        primary.clear();
        secondary.clear();
    }
    void moveFrom(PendingState& other) {
        primary.copyFrom(other.primary);
        secondary = std::move(other.secondary);
        other.clearAll();
    }
    void addSecondaryFrom(const PendingState& other) {
        if (other.hasRealError()) secondary.push_back(other.primary.clone());
        for (const auto& s : other.secondary) {
            if (s && s->exception && s->exception != g_cancelSentinel) secondary.push_back(s->clone());
        }
    }
    void mergeIncoming(const PendingState& incoming) {
        if (!incoming.primary.exception) return;
        if (!hasRealError()) {
            // 当前无真实异常(为空或仅为取消哨兵)：传入的真实异常升格为主异常。
            if (incoming.hasRealError()) {
                primary.copyFrom(incoming.primary);
                for (const auto& s : incoming.secondary) {
                    if (s && s->exception && s->exception != g_cancelSentinel) secondary.push_back(s->clone());
                }
            } else if (!primary.exception) {
                primary.copyFrom(incoming.primary);
            }
        } else {
            addSecondaryFrom(incoming);
        }
    }
};

struct TaskCtx;
struct GroupCtx;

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

struct GroupCtx {
    TaskCtx* owner = nullptr;
    bool shielded = false;
    bool stopped = false;
    bool timedOut = false;
    bool closed = false;
    bool committed = false;
    void* canceller = nullptr;
    std::unique_ptr<Heap::Root> cancellerRoot;
    bool hasDeadline = false;
    std::chrono::steady_clock::time_point deadline{};
    Scheduler::Handle timerHandle;
    std::vector<std::shared_ptr<TaskCtx>> children;
    PendingState failure;
};

struct TaskCtx {
    CmTaskFn fn = nullptr;
    void* arg = nullptr;
    const CmSrcLoc* createdAt = nullptr;
    std::unique_ptr<Heap::Root> argRoot;
    Scheduler::Handle handle;
    std::weak_ptr<GroupCtx> parentGroup;
    bool atEntry = true;
    bool implicitJoined = false;
    bool joinShield = false;
    bool done = false;
    bool observed = false;
    bool cancelledEnded = false;
    PendingState pendingState;
    PendingState unhandled;
    std::shared_ptr<GroupCtx> implicitGroup;
    std::vector<std::shared_ptr<GroupCtx>> activeGroups;
    std::shared_ptr<TaskCtx> singleAwaited;
    std::vector<std::unique_ptr<DeferFrame>> deferStack;
    std::unique_ptr<AtomicRegion> atomicRegion;
};

std::mutex g_groupMutex;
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
    state.secondary.clear();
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

void describeException(FILE* out, void* exception, const char* prefix = "uncaught ") {
    const auto* info = *static_cast<const CmClassInfo* const*>(exception);
    const auto* words = static_cast<void* const*>(exception);
    std::fprintf(out, "%s%s", prefix, info && info->name ? info->name : "exception");
    const char* text = static_cast<const char*>(words[1]);
    auto length = reinterpret_cast<intptr_t>(words[2]);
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
    printLocation(stderr, err.origin);
    std::fprintf(stderr, "\n");
    for (const CmSrcLoc* frame : err.trace) {
        std::fprintf(stderr, "    at ");
        printLocation(stderr, frame);
        std::fprintf(stderr, "\n");
    }
    if (err.created) {
        std::fprintf(stderr, "    created at ");
        printLocation(stderr, err.created);
        std::fprintf(stderr, "\n");
    }
}

void reportPendingBundle(const PendingState& bundle) {
    if (!bundle.primary.exception) return;
    std::fflush(stdout);
    reportSingleError(bundle.primary, "uncaught ");
    for (const auto& sec : bundle.secondary) {
        if (sec && sec->exception) reportSingleError(*sec, "suppressed ");
    }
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

void cancelTaskTreeLocked(const std::shared_ptr<TaskCtx>& task, std::vector<Scheduler::Handle>& toCancel) {
    if (!task || task->done) return;
    if (task->handle) toCancel.push_back(task->handle);
    if (task->singleAwaited && !task->singleAwaited->done)
        cancelTaskTreeLocked(task->singleAwaited, toCancel);
    if (task->implicitGroup && !task->implicitGroup->closed)
        cancelGroupLocked(task->implicitGroup, toCancel);
    for (const auto& g : task->activeGroups) {
        if (!g || g->closed) continue;
        if (g->shielded) break; // defer 清理保护区不承接外层取消
        cancelGroupLocked(g, toCancel);
    }
}

void cancelGroupLocked(const std::shared_ptr<GroupCtx>& group, std::vector<Scheduler::Handle>& toCancel) {
    if (!group || group->closed) return;
    group->stopped = true;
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
    if (group->owner) {
        auto& vec = group->owner->activeGroups;
        vec.erase(std::remove(vec.begin(), vec.end(), group), vec.end());
    }
    group->children.clear();
}

// 在语言栈上等待单个子任务完成；若调用方被取消，则先向子任务传播取消并屏蔽等待直到子任务清理完毕。
__attribute__((noinline))
bool taskFinished(const std::shared_ptr<TaskCtx>& child) {
    if (!child || !g_sched) return true;
    return child->handle ? g_sched->done(child->handle) : child->done;
}

void waitChildComplete(const std::shared_ptr<TaskCtx>& child, bool propagateCallerCancel) {
    if (!child || !g_sched) return;
    for (;;) {
        bool finished = false;
        bool callerCancelling = false;
        onSystem([&] {
            finished = taskFinished(child);
            if (!finished && propagateCallerCancel) {
                PendingState& st = pending();
                callerCancelling = (st.primary.exception != nullptr) || Scheduler::currentTaskCancelledNow();
                if (callerCancelling) {
                    std::vector<Scheduler::Handle> toCancel;
                    {
                        std::lock_guard<std::mutex> lock(g_groupMutex);
                        cancelTaskTreeLocked(child, toCancel);
                    }
                    applyCancels(toCancel);
                }
            }
        });
        if (finished) break;
        Scheduler::Action action{Scheduler::Action::Await};
        action.dependency = child->handle;
        if (callerCancelling || !propagateCallerCancel) {
            Scheduler::pushCancelShield();
            bool resumed = suspendLanguage(action);
            Scheduler::popCancelShield();
            if (!resumed) resumeFailure();
        } else {
            if (!suspendLanguage(action)) {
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
        std::shared_ptr<TaskCtx> nextChild;
        bool shieldedWait = group->shielded;
        onSystem([&] {
            std::vector<Scheduler::Handle> toCancel;
            {
                std::lock_guard<std::mutex> lock(g_groupMutex);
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
                        nextChild = c;
                        break;
                    }
                }
            }
            applyCancels(toCancel);
        });
        if (!nextChild) break;
        Scheduler::Action action{Scheduler::Action::Await};
        action.dependency = nextChild->handle;
        if (shieldedWait) {
            Scheduler::pushCancelShield();
            bool resumed = suspendLanguage(action);
            Scheduler::popCancelShield();
            if (!resumed) resumeFailure();
        } else {
            if (!suspendLanguage(action)) resumeFailure();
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
        std::shared_ptr<TaskCtx> nextChild;
        onSystem([&] {
            std::vector<Scheduler::Handle> toCancel;
            {
                std::lock_guard<std::mutex> lock(g_groupMutex);
                if (task->pendingState.primary.exception != nullptr || Scheduler::currentTaskCancelledNow()) {
                    cancelGroupLocked(group, toCancel);
                }
                for (const auto& c : group->children) {
                    if (c && !taskFinished(c)) {
                        nextChild = c;
                        break;
                    }
                }
            }
            applyCancels(toCancel);
        });
        if (!nextChild) break;
        Scheduler::Action action{Scheduler::Action::Await};
        action.dependency = nextChild->handle;
        if (group->stopped || task->pendingState.primary.exception != nullptr || Scheduler::currentTaskCancelledNow()) {
            Scheduler::pushCancelShield();
            bool resumed = suspendLanguage(action);
            Scheduler::popCancelShield();
            if (!resumed) resumeFailure();
        } else {
            if (!suspendLanguage(action)) resumeFailure();
        }
    }

    bool reportedAny = false;
    onSystem([&] {
        std::vector<Scheduler::Handle> toCancel;
        PendingState collected;
        {
            std::lock_guard<std::mutex> lock(g_groupMutex);
            for (const auto& c : group->children) {
                if (!c || c->observed) continue;
                c->observed = true;
                if (c->unhandled.hasRealError()) {
                    if (isRootMain) {
                        reportPendingBundle(c->unhandled);
                        reportedAny = true;
                    } else {
                        collected.mergeIncoming(c->unhandled);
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
    std::shared_ptr<TaskCtx> nextChild;
    bool shield = false;
    onSystem([&] {
        std::vector<Scheduler::Handle> toCancel;
        {
            std::lock_guard<std::mutex> lock(g_groupMutex);
            if (task->pendingState.primary.exception != nullptr || Scheduler::currentTaskCancelledNow())
                cancelGroupLocked(group, toCancel);
            for (const auto& c : group->children) {
                if (c && !taskFinished(c)) {
                    nextChild = c;
                    break;
                }
            }
        }
        applyCancels(toCancel);
    });
    if (nextChild) {
        shield = group->stopped || task->pendingState.primary.exception != nullptr || Scheduler::currentTaskCancelledNow();
        Scheduler::Action action{Scheduler::Action::Await};
        action.dependency = nextChild->handle;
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
            std::lock_guard<std::mutex> lock(g_groupMutex);
            for (const auto& c : group->children) {
                if (!c || c->observed) continue;
                c->observed = true;
                if (c->unhandled.hasRealError()) {
                    if (isRootMain) {
                        reportPendingBundle(c->unhandled);
                        reported = true;
                    } else {
                        collected.mergeIncoming(c->unhandled);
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

std::shared_ptr<TaskCtx> spawnTaskInternal(CmTaskFn fn, void* arg, const std::shared_ptr<GroupCtx>& group, bool singleAwait,
                                          const CmSrcLoc* createdAt) {
    auto child = std::make_shared<TaskCtx>();
    child->fn = fn;
    child->arg = arg;
    child->createdAt = createdAt;
    child->argRoot.reset(new Heap::Root(*g_heap, child->arg));
    child->implicitGroup = std::make_shared<GroupCtx>();
    child->implicitGroup->owner = child.get();
    if (group) child->parentGroup = group;

    bool preCancelled = false;
    std::weak_ptr<TaskCtx> weak = child;
    {
        std::lock_guard<std::mutex> lock(g_groupMutex);
        if (group) {
            group->children.push_back(child);
            if (group->stopped) preCancelled = true;
        }
        if (singleAwait) {
            if (TaskCtx* parent = currentTask()) {
                parent->singleAwaited = child;
                if (parent->pendingState.primary.exception != nullptr || Scheduler::currentTaskCancelledNow())
                    preCancelled = true;
            }
        }
        std::exception_ptr submitError;
        try {
#ifdef CMINUS_RUNTIME_TESTING
        if (testFault("spawn_alloc")) throw std::bad_alloc();
#endif
        if (!testFault("spawn")) child->handle = g_sched->submit(
            [weak]() -> Scheduler::Action {
                std::shared_ptr<TaskCtx> self = weak.lock();
                if (!self) return Scheduler::Action{Scheduler::Action::Done};
                Scheduler::setCurrentTaskContext(self.get());
                if (testFault("entry")) {
                    Scheduler::Action failed{Scheduler::Action::Failed};
                    failed.error = std::make_exception_ptr(std::runtime_error("native task entry failed"));
                    return failed;
                }
                if (!Scheduler::languageReturned()) {
                    self->atEntry = true;
                    if (!Scheduler::currentTaskCancelledNow()) {
                        // 生成代码在语言栈上。这个续体留在 g0，返回后再收尾。
                        return Scheduler::callGenerated([self] { self->fn(self->arg); }, kLanguageEntryBudget);
                    } else {
                        self->pendingState.primary.set(g_cancelSentinel);
                        Scheduler::markLanguageDone();
                    }
                }
                Scheduler::Action wait = pollImplicitJoin(self.get(), false, nullptr);
                if (wait.kind != Scheduler::Action::Done) return wait;
                onSystem([&] {
                    std::vector<Scheduler::Handle> toCancel;
                    {
                        std::lock_guard<std::mutex> lock(g_groupMutex);
                        if (self->pendingState.hasRealError()) {
                            self->unhandled.moveFrom(self->pendingState);
                            if (!self->unhandled.primary.created) self->unhandled.primary.created = self->createdAt;
                            if (auto pg = self->parentGroup.lock()) {
                                pg->failure.mergeIncoming(self->unhandled);
                                cancelGroupLocked(pg, toCancel);
                            }
                        } else if (self->pendingState.primary.exception == g_cancelSentinel ||
                                   Scheduler::currentTaskCancelledNow()) {
                            self->cancelledEnded = true;
                            self->pendingState.clearAll();
                        }
                        self->done = true;
                    }
                    applyCancels(toCancel);
                });
                Scheduler::setCurrentTaskContext(nullptr);
                return Scheduler::Action{Scheduler::Action::Done};
            },
            [weak] {
                if (auto self = weak.lock()) self->argRoot.reset();
            },
            [weak](std::exception_ptr nativeError, bool cancelled) {
                if (auto self = weak.lock()) {
                    std::vector<Scheduler::Handle> toCancel;
                    if (nativeError) {
                        reportRuntimeFailure(self->pendingState, "native coroutine operation failed", self->createdAt);
                    }
                    {
                        std::lock_guard<std::mutex> lock(g_groupMutex);
                        if (nativeError) {
                            self->unhandled.mergeIncoming(self->pendingState);
                            self->pendingState.clearAll();
                            self->unhandled.primary.created = self->createdAt;
                            if (auto pg = self->parentGroup.lock()) {
                                pg->failure.mergeIncoming(self->unhandled);
                                cancelGroupLocked(pg, toCancel);
                            }
                        }
                        if (!self->done) self->cancelledEnded = !nativeError && cancelled;
                        self->done = true;
                    }
                    applyCancels(toCancel);
                }
            });
        } catch (...) { submitError = std::current_exception(); }
        if (!child->handle) {
            child->done = true;
            child->argRoot.reset();
            if (group) {
                auto& children = group->children;
                children.erase(std::remove(children.begin(), children.end(), child), children.end());
            }
            if (auto* parent = currentTask()) {
                if (parent->singleAwaited == child) parent->singleAwaited.reset();
            }
            reportRuntimeFailure(pending(), submitError ? "coroutine creation failed" : "coroutine submission failed", createdAt);
            return {};
        }
    }

    if (preCancelled) g_sched->cancel(child->handle);
    return child;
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

struct ArrayObject {
    void* data;
    int64_t length;
    int64_t capacity;
};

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
    void* fastOut = nullptr;
    bool fastDone = false;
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
        void* hdr = g_heap->allocate(sizeof(ArrayObject), objectScanner(arr));
        rs.add(hdr);
        uint64_t total = elemSize * count;
        void* data = g_heap->allocate(static_cast<size_t>(total ? total : 1), arrayScanner(elemSize, count, elem));
        auto* out = static_cast<ArrayObject*>(hdr);
        g_heap->store(out->data, data);
        out->length = static_cast<int64_t>(count);
        out->capacity = static_cast<int64_t>(count);
        if (g_activeAtomicCount.load(std::memory_order_acquire) == 0) {
            if (left && na > 0) copyElements(static_cast<char*>(data), static_cast<char*>(la->data), elemSize, na, elem);
            if (right && nb > 0) copyElements(static_cast<char*>(data) + na * elemSize, static_cast<char*>(lb->data), elemSize, nb, elem);
            fastOut = hdr;
            rs.release();
            fastDone = true;
            return;
        }
        rs.add(data);
    });
    if (fastDone) return fastOut;
    if (left && na > 0) {
        if (!runCoordinated(reinterpret_cast<uintptr_t>(left), [&] {
                auto* la = static_cast<ArrayObject*>(rs.get(0));
                copyElements(static_cast<char*>(rs.get(3)), static_cast<char*>(la->data), elemSize, na, elem);
            })) {
            onSystem([&] { rs.release(); });
            return nullptr;
        }
    }
    if (right && nb > 0) {
        if (!runCoordinated(reinterpret_cast<uintptr_t>(right), [&] {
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
    alignas(8) unsigned char value[16] = {0};
    std::memcpy(value, inBuf, elemSize > sizeof(value) ? sizeof(value) : elemSize);
    // 快路径：没有原子域活动且容量足够；标量直接在语言栈写入，引用经一次写屏障写入。
    if (g_activeAtomicCount.load(std::memory_order_acquire) == 0) {
        if (isRef == 0) {
            if (appendIfRoom(arr, value, elemSize, 0)) return;
        } else {
            bool done = false;
            onSystem([&] { done = appendIfRoom(arr, value, elemSize, isRef); });
            if (done) return;
        }
    }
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
        bool ok = runCoordinated(reinterpret_cast<uintptr_t>(arr), [&] {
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
            rs.set(2, g_heap->allocate(static_cast<size_t>(freshCap * elemSize ? freshCap * elemSize : 1),
                                       arrayScanner(elemSize, freshCap, elem)));
        });
        if (overflow) {
            onSystem([&] { raiseRuntimeError("array capacity overflow", loc); });
            break;
        }
    }
    onSystem([&] { rs.release(); });
}

void* arraySlice(void* arr, int64_t lo, int64_t hi, uint64_t elemSize, const CmTypeDesc* elem,
                 const CmTypeDesc* arrDesc) {
    if (!g_heap) fatal("allocation outside a running program");
    RootSet rs;   // 0: 源数组 1: 新对象 2: 新数据
    uint64_t count = 0;
    bool overflow = false;
    void* fastOut = nullptr;
    bool fastDone = false;
    onSystem([&] {
        rs.add(arr);
        auto* src = static_cast<ArrayObject*>(arr);
        clampSlice(src->length, lo, hi);
        count = static_cast<uint64_t>(hi - lo);
        if (elemSize != 0 && count > UINT64_MAX / elemSize) { overflow = true; return; }
        void* hdr = g_heap->allocate(sizeof(ArrayObject), objectScanner(arrDesc));
        rs.add(hdr);
        void* data = g_heap->allocate(static_cast<size_t>(elemSize * count ? elemSize * count : 1),
                                      arrayScanner(elemSize, count, elem));
        auto* out = static_cast<ArrayObject*>(hdr);
        g_heap->store(out->data, data);
        out->length = static_cast<int64_t>(count);
        out->capacity = static_cast<int64_t>(count);
        if (g_activeAtomicCount.load(std::memory_order_acquire) == 0) {
            if (count > 0) {
                copyElements(static_cast<char*>(data),
                             static_cast<char*>(src->data) + static_cast<uint64_t>(lo) * elemSize,
                             elemSize, count, elem);
            }
            fastOut = hdr;
            rs.release();
            fastDone = true;
            return;
        }
        rs.add(data);
    });
    if (fastDone) return fastOut;
    if (overflow) {
        onSystem([&] { raiseRuntimeError("array capacity overflow", nullptr); rs.release(); });
        return nullptr;
    }
    if (count > 0) {
        if (!runCoordinated(reinterpret_cast<uintptr_t>(arr), [&] {
                auto* src = static_cast<ArrayObject*>(rs.get(0));
                copyElements(static_cast<char*>(rs.get(2)),
                             static_cast<char*>(src->data) + static_cast<uint64_t>(lo) * elemSize,
                             elemSize, count, elem);
            })) {
            onSystem([&] { rs.release(); });
            return nullptr;
        }
    }
    void* result = rs.get(1);
    onSystem([&] { rs.release(); });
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
        rs.set(2, g_heap->allocate(static_cast<size_t>(elemSize * count ? elemSize * count : 1),
                                   arrayScanner(elemSize, count, elem)));
    });
    if (mismatch) {
        onSystem([&] { raiseRuntimeError("slice assignment length mismatch", nullptr); rs.release(); });
        return;
    }
    if (count > 0) {
        // 先把右侧复制到临时存储，两边区间重叠时也不会边写边覆盖待读数据。
        if (!runCoordinated(reinterpret_cast<uintptr_t>(srcArr), [&] {
                auto* s = static_cast<ArrayObject*>(rs.get(1));
                copyElements(static_cast<char*>(rs.get(2)), static_cast<char*>(s->data), elemSize, count, elem);
            })) {
            onSystem([&] { rs.release(); });
            return;
        }
        if (!runCoordinated(reinterpret_cast<uintptr_t>(dst), [&] {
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
        size_t procs = std::thread::hardware_concurrency();
        const char* env = std::getenv("CMINUS_WORKERS");
        if (env) {
            long value = std::strtol(env, nullptr, 10);
            if (value >= 1 && value <= 256) procs = static_cast<size_t>(value);
        }
        runtime::platform::setStdioBinary();
        Heap heap;
        g_heap = &heap;
        attachRootPool(heap);
        bool cooperativePreemption = true;
#ifdef CMINUS_RUNTIME_TESTING
        cooperativePreemption = std::getenv("CMINUS_TEST_ASYNC_ONLY") == nullptr;
        g_asyncPreempted.store(false, std::memory_order_relaxed);
#endif
        Scheduler scheduler(procs ? procs : 1, sites, cooperativePreemption);
        if (asyncRequired && !scheduler.asyncPreemptionAvailable())
            throw std::runtime_error("asynchronous preemption unavailable; rebuild with --safepoints=poll");
        g_sched = &scheduler;
        scheduler.attach(heap);
        g_cancellers.clear();
        g_activeAtomicCount.store(0, std::memory_order_relaxed);

        auto mainCtx = std::make_shared<TaskCtx>();
        mainCtx->implicitGroup = std::make_shared<GroupCtx>();
        mainCtx->implicitGroup->owner = mainCtx.get();

        auto task = scheduler.submit([&]() -> Scheduler::Action {
            mainCtx->handle = Scheduler::Handle{};
            Scheduler::setCurrentTaskContext(mainCtx.get());
            if (!Scheduler::languageReturned()) {
                mainCtx->atEntry = true;
                return Scheduler::callGenerated([entry, &result] { result = entry(); }, kLanguageEntryBudget);
            }
            if (testFault("main")) return Scheduler::Action{Scheduler::Action::Failed};
            // main 返回即结束程序：不等待未 await 的 go 任务，也不执行它们的 defer(见 program-exit.md)。
            // 退出码是 main 的返回值；未处理异常时为 1。
            bool uncaught = false;
            onSystem([&] {
                uncaught = reportUncaught();
#ifdef CMINUS_RUNTIME_TESTING
                if (!cooperativePreemption && !g_asyncPreempted.load(std::memory_order_relaxed)) {
                    std::fputs("async preemption test reached process exit without a signal landing\n", stderr);
                    uncaught = true;
                }
#endif
                mainCtx->unhandled.clearAll();
                std::fflush(stdout);
                std::fflush(stderr);
                std::_Exit(uncaught ? 1 : result);
            });
            Scheduler::setCurrentTaskContext(nullptr);
            return Scheduler::Action{Scheduler::Action::Done};
        });
        mainCtx->handle = task;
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
        scheduler.stop();
        g_sched = nullptr;
        detachRootPool(heap);
        g_heap = nullptr;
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

static const size_t kProbeSlack = 512;

// 栈已超出可增长上限（已用部分 + 保护区 + 请求帧 > kStackMax）时，
// 直接在系统栈上终止，而不在语言栈上抛出 C++ 异常。语言栈上的展开会
// 穿过生成代码的帧，无法安全进行。
static void failIfCannotGrow(uint64_t frameBytes) {
    runtime::StackThread& thread = runtime::stackThread();
    if (!thread.stack || !thread.onLanguage) return;
    uintptr_t sp = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
    if (sp > thread.stack->hi) return;
    uint64_t used = static_cast<uint64_t>(thread.stack->hi - sp);
    if (frameBytes > runtime::kStackMax || used + runtime::kStackGuard + frameBytes > runtime::kStackMax) {
        onSystem([&] { fatal("stack overflow"); });
    }
}

void cm_stack_check(uint64_t frameBytes) {
    {
        runtime::StackThread& thread = runtime::stackThread();
        if (thread.stack && thread.onLanguage) {
            uintptr_t sp = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
            size_t size = static_cast<size_t>(thread.stack->hi - thread.stack->lo);
            if (size >= runtime::kStackMax &&
                (sp < thread.stack->guard + kProbeSlack || frameBytes + kProbeSlack > sp - thread.stack->guard)) {
                onSystem([&] { fatal("stack overflow"); });
            }
        }
    }
    failIfCannotGrow(frameBytes);
    if (!Scheduler::stackCheckLanguage(static_cast<size_t>(frameBytes)))
        onSystem([&] { fatal("stack check failed"); });
}

void* cm_function_enter(uint64_t frameBytes) {
    cm_stack_check(frameBytes);
    if (!Scheduler::currentTaskCancelledNow()) return nullptr;
    PendingState& state = pending();
    if (!state.hasRealError()) state.primary.set(g_cancelSentinel);
    return cm_exc_pending();
}

void cm_stack_grow(uint64_t frameBytes, uintptr_t base, uint32_t nbits, const uint8_t* bits) {
    failIfCannotGrow(frameBytes);
    if (!Scheduler::stackCheckLanguage(static_cast<size_t>(frameBytes), StackMap{base, nbits, bits}))
        onSystem([&] { fatal("stack growth failed"); });
}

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
    Scheduler::unpublishFrameFast(static_cast<runtime::StackFrame*>(frame));
}

// 仅由认证的可重启区间进入，所需栈余量已在函数入口保留。
// GC/调度在此处理；只有编译器允许展开且没有既有异常时才注入取消。
// 返回非空时进入编译器选定的清理链，否则重新执行被打断的 IR 指令。
void* cm_async_preempt(int deliverCancellation) {
#ifdef CMINUS_RUNTIME_TESTING
    g_asyncPreempted.store(true, std::memory_order_relaxed);
#endif
    // Never redirect the ordinary exception dispatch that was already in flight.
    const bool permitted = deliverCancellation && cm_exc_pending() == nullptr;
    if (!Scheduler::safepointQuiet(true, permitted)) {
        PendingState& state = pending();
        if (!state.hasRealError()) state.primary.set(g_cancelSentinel);
    }
    return permitted ? cm_exc_pending() : nullptr;
}

void* cm_poll_address(void) {
    auto* task = static_cast<Scheduler::Task*>(runtime::stackThread().task);
    return task ? static_cast<void*>(&task->pollEpoch) : static_cast<void*>(&cm_poll_epoch);
}

void cm_safepoint(void) {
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
    void* result = nullptr;
    onSystem([&] {
        if (desc && desc->nbits && static_cast<uint64_t>(desc->nbits) * sizeof(void*) > size)
            throw std::logic_error("type descriptor larger than object");
        result = g_heap->allocate(static_cast<size_t>(size ? size : 1), objectScanner(desc));
    });
    return result;
}

void* cm_alloc_array(uint64_t elemSize, uint64_t count, const CmTypeDesc* elem) {
    if (!g_heap) fatal("allocation outside a running program");
    if (elemSize != 0 && count > UINT64_MAX / elemSize) {
        cm_panic(CM_ERR_OVERFLOW, nullptr);
    }
    // 单个堆对象上限为 UINT32_MAX 字节（与 Heap::allocate 一致）。
    if (elemSize != 0 && count > UINT32_MAX / elemSize) cm_panic(CM_ERR_OVERFLOW, nullptr);
    void* result = nullptr;
    onSystem([&] {
        uint64_t total = elemSize * count;
        result = g_heap->allocate(static_cast<size_t>(total ? total : 1), arrayScanner(elemSize, count, elem));
    });
    return result;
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
    onSystem([&] { g_heap->store(*slot, value); });
}

void* cm_load_ref(void** slot) {
    return __atomic_load_n(slot, __ATOMIC_ACQUIRE);
}

void cm_root_register(void** slot) {
    if (!g_heap) fatal("root registration outside a running program");
    onSystem([&] { new Heap::Root(*g_heap, *slot); });
}

void cm_gc_collect(void) {
    if (!g_heap) return;
    onSystem([&] { g_heap->collect(); });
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
        state.secondary.clear();
    });
}

void* cm_exc_pending(void) { return pending().primary.exception; }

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
    onSystem([&] { pending().primary.trace.push_back(loc); });
}

void cm_exc_caught(void) {
    onSystem([&] { pending().secondary.clear(); });
}

int cm_catch_match(void* exception, const CmClassInfo* type) {
    if (!exception || exception == g_cancelSentinel) return 0;
    const auto* actual = *static_cast<const CmClassInfo* const*>(exception);
    for (const CmClassInfo* c = actual; c; c = c->base) {
        if (c == type) return 1;
    }
    return 0;
}

void cm_defer_enter(void) {
    Scheduler::pushCancelShield();
    onSystem([&] {
        TaskCtx* task = currentTask();
        if (!task) return;
        std::unique_ptr<DeferFrame> frame(new DeferFrame());
        frame->saved.moveFrom(task->pendingState);
        frame->shieldGroup = std::make_shared<GroupCtx>();
        frame->shieldGroup->owner = task;
        frame->shieldGroup->shielded = true;
        {
            std::lock_guard<std::mutex> lock(g_groupMutex);
            task->activeGroups.push_back(frame->shieldGroup);
        }
        task->deferStack.push_back(std::move(frame));
    });
}

void cm_defer_leave(void) {
    std::shared_ptr<GroupCtx> shieldGroup;
    onSystem([&] {
        TaskCtx* task = currentTask();
        if (task && !task->deferStack.empty()) {
            shieldGroup = task->deferStack.back()->shieldGroup;
        }
    });
    if (shieldGroup) waitGroupChildren(shieldGroup);
    onSystem([&] {
        TaskCtx* task = currentTask();
        if (!task || task->deferStack.empty()) return;
        std::unique_ptr<DeferFrame> frame = std::move(task->deferStack.back());
        task->deferStack.pop_back();

        PendingState cleanupErr;
        cleanupErr.moveFrom(task->pendingState);

        if (frame->shieldGroup) {
            std::vector<Scheduler::Handle> toCancel;
            {
                std::lock_guard<std::mutex> lock(g_groupMutex);
                for (const auto& c : frame->shieldGroup->children) {
                    if (!c || c->observed) continue;
                    c->observed = true;
                    if (c->unhandled.hasRealError()) cleanupErr.mergeIncoming(c->unhandled);
                }
                closeGroupLocked(frame->shieldGroup, toCancel);
            }
            applyCancels(toCancel);
        }

        // 合并规则：已有的真实主异常优先，清理期的异常作为次要异常保留；
        // 若进入 defer 前只是取消通知(或正常退出)，清理期的真实异常升格为主异常。
        task->pendingState.moveFrom(frame->saved);
        task->pendingState.mergeIncoming(cleanupErr);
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
        onSystem([&] { task->unhandled.primary.set(g_cancelSentinel); });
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
            if (!parent->deferStack.empty() && parent->deferStack.back()->shieldGroup)
                targetGroup = parent->deferStack.back()->shieldGroup;
            else
                targetGroup = parent->implicitGroup;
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
        *holder = spawnTaskInternal(fn, arg, nullptr, true, createdAt);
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
    std::shared_ptr<TaskCtx> child = *static_cast<std::shared_ptr<TaskCtx>*>(task);
    waitChildComplete(child, true);
    int failed = 0;
    onSystem([&] {
        TaskCtx* parent = currentTask();
        if (parent && parent->singleAwaited == child) parent->singleAwaited.reset();
        child->observed = true;
        if (child->unhandled.hasRealError()) {
            pending().mergeIncoming(child->unhandled);
            failed = 1;
        } else if (child->cancelledEnded || Scheduler::currentTaskCancelledNow() ||
                   pending().primary.exception != nullptr) {
            if (!pending().primary.exception) pending().primary.set(g_cancelSentinel);
            failed = 1;
        }
    });
    return failed;
}

void cm_task_cancel(void* task) {
    if (!task || !g_sched) return;
    std::shared_ptr<TaskCtx> child = *static_cast<std::shared_ptr<TaskCtx>*>(task);
    onSystem([&] {
        std::vector<Scheduler::Handle> toCancel;
        {
            std::lock_guard<std::mutex> lock(g_groupMutex);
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

        // 若没有传 canceller，但源代码显式写了 await (c) 且 c 为空?
        // 注意：无取消器语法 await { ... } 传入特殊的哨兵指针 (void*)1 区分“未提供取消器”与“取消器表达式求值为 null”！
        bool hasExplicitCanceller = (canceller != reinterpret_cast<void*>(1));
        void* cancObj = hasExplicitCanceller ? canceller : nullptr;
        if (hasExplicitCanceller && !cancObj) {
            raiseRuntimeError("null canceller", loc);
            return;
        }

        auto group = std::make_shared<GroupCtx>();
        group->owner = owner;
        if (owner && !owner->deferStack.empty()) group->shielded = true;

        if (cancObj) {
            std::lock_guard<std::mutex> lock(g_groupMutex);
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
                        std::lock_guard<std::mutex> gLock(g_groupMutex);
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
            std::lock_guard<std::mutex> lock(g_groupMutex);
            if (owner) {
                owner->activeGroups.push_back(group);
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
        std::vector<Scheduler::Handle> toCancel;
        {
            std::lock_guard<std::mutex> lock(g_groupMutex);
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
        std::vector<Scheduler::Handle> toCancel;
        bool skip = false;
        {
            std::lock_guard<std::mutex> lock(g_groupMutex);
            skip = checkGroupDeadlineLocked(group, toCancel);
        }
        applyCancels(toCancel);
        if (skip) return;
        spawnTaskInternal(fn, arg, group, false, createdAt);
    });
}

void cm_group_wait(void* groupHandle) {
    if (!groupHandle) return;
    std::shared_ptr<GroupCtx> group = *static_cast<std::shared_ptr<GroupCtx>*>(groupHandle);
    waitGroupChildren(group);
    onSystem([&] {
        std::vector<Scheduler::Handle> toCancel;
        PendingState groupFailure;
        {
            std::lock_guard<std::mutex> lock(g_groupMutex);
            checkGroupDeadlineLocked(group, toCancel);
            groupFailure.moveFrom(group->failure);
            if (groupFailure.hasRealError()) {
                closeGroupLocked(group, toCancel);
            }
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
        std::unique_ptr<std::shared_ptr<GroupCtx>> holder(static_cast<std::shared_ptr<GroupCtx>*>(groupHandle));
        std::shared_ptr<GroupCtx>& group = *holder;
        std::vector<Scheduler::Handle> toCancel;
        bool stopped = false;
        bool timedOut = false;
        bool outerCancelled = (!group->shielded && Scheduler::currentTaskCancelledNow());
        PendingState groupFailure;
        {
            std::lock_guard<std::mutex> lock(g_groupMutex);
            checkGroupDeadlineLocked(group, toCancel);
            groupFailure.moveFrom(group->failure);
            stopped = group->stopped;
            timedOut = group->timedOut;
            if (!stopped && !outerCancelled && !groupFailure.hasRealError()) {
                group->committed = true;
            }
            closeGroupLocked(group, toCancel);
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
    std::shared_ptr<GroupCtx> group;
    bool alreadyClosed = false;
    onSystem([&] {
        group = *static_cast<std::shared_ptr<GroupCtx>*>(groupHandle);
        std::vector<Scheduler::Handle> toCancel;
        {
            std::lock_guard<std::mutex> lock(g_groupMutex);
            alreadyClosed = group->closed;
            if (!alreadyClosed) cancelGroupLocked(group, toCancel);
        }
        applyCancels(toCancel);
    });
    if (!alreadyClosed && group) {
        waitGroupChildren(group);
    }
    onSystem([&] {
        std::unique_ptr<std::shared_ptr<GroupCtx>> holder(static_cast<std::shared_ptr<GroupCtx>*>(groupHandle));
        std::vector<Scheduler::Handle> toCancel;
        PendingState groupFailure;
        {
            std::lock_guard<std::mutex> lock(g_groupMutex);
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
            std::lock_guard<std::mutex> lock(g_groupMutex);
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
                t->atomicRegion->targets.push_back(reinterpret_cast<AtomicDomain::Target>(arr));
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
                t->atomicRegion->targets.push_back(reinterpret_cast<AtomicDomain::Target>(arr));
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
    runCoordinated(reinterpret_cast<uintptr_t>(arr), [&] {
        auto* a = static_cast<ArrayObject*>(arr);
        out = isCap ? a->capacity : a->length;
    });
    return out;
}

// 越界读(下标不小于长度)得到元素类型的零值。
void cm_shared_array_read(void* arr, int64_t index, void* outBuf, uint32_t elemSize, int isRef, const CmSrcLoc* loc) {
    if (!arr) { cm_panic(CM_ERR_NULL_REF, loc); return; }
    runCoordinated(reinterpret_cast<uintptr_t>(arr), [&] {
        auto* a = static_cast<ArrayObject*>(arr);
        if (index < 0 || index >= a->length) {
            std::memset(outBuf, 0, elemSize);
            return;
        }
        const char* elemPtr = static_cast<const char*>(a->data) + static_cast<uint64_t>(index) * elemSize;
        rawReadSlot(elemPtr, outBuf, elemSize, isRef);
    });
}

// 写入必须在容量以内；写到长度及之后会把长度扩到 index + 1。
void cm_shared_array_write(void* arr, int64_t index, const void* inBuf, uint32_t elemSize, int isRef, const CmSrcLoc* loc) {
    if (!arr) { cm_panic(CM_ERR_NULL_REF, loc); return; }
    bool oob = false;
    bool ok = runCoordinated(reinterpret_cast<uintptr_t>(arr), [&] {
        auto* a = static_cast<ArrayObject*>(arr);
        if (index < 0 || index >= a->capacity) { oob = true; return; }
        char* elemPtr = static_cast<char*>(a->data) + static_cast<uint64_t>(index) * elemSize;
        rawWriteSlot(elemPtr, inBuf, elemSize, isRef);
        if (index >= a->length) a->length = index + 1;
    });
    if (ok && oob) cm_panic(CM_ERR_BOUNDS, loc);
}

void cm_var_root_register(CmVar* slot) {
    onSystem([&] { g_heap->registerValueRoot(reinterpret_cast<runtime::value::Value*>(slot)); });
}
void cm_var_load(CmVar* out, const CmVar* slot) {
    runCoordinated(reinterpret_cast<uintptr_t>(slot),[&] { rawReadSlot(slot,out,sizeof(CmVar),3); });
}
void cm_var_store(CmVar* slot, uint64_t tag, uint64_t payload) {
    CmVar value{tag,payload};
    cm_shared_write(slot,&value,sizeof(CmVar),3,nullptr);
}
void cm_var_box_string(CmVar* out, const uint8_t* data, int64_t length) {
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
            text->length = length;
            value = runtime::value::Value::reference(runtime::value::Kind::String,object);
        }
        std::memcpy(out,&value,sizeof(value));
    });
}
void cm_var_unbox_string(CmStr* out, uint64_t tag, uint64_t payload, const CmSrcLoc* loc) {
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

// ---------------------------------------------------------------------------
// 输出与字符串
// ---------------------------------------------------------------------------

void cm_print_i64(int64_t value) { onSystem([&] { std::printf("%" PRId64, value); }); }
void cm_print_u64(uint64_t value) { onSystem([&] { std::printf("%" PRIu64, value); }); }
void cm_print_f64(double value) { onSystem([&] { std::printf("%.17g", value); }); }
void cm_print_bool(int value) { onSystem([&] { std::fputs(value ? "true" : "false", stdout); }); }
void cm_print_str(const uint8_t* data, int64_t length) {
    if (length <= 0) return;
    onSystem([&] { std::fwrite(data, 1, static_cast<size_t>(length), stdout); });
}
void cm_print_nl(void) { onSystem([&] { std::fputc('\n', stdout); }); }

void cm_str_concat(CmStr* out, const uint8_t* a, int64_t alen, const uint8_t* b, int64_t blen) {
    if (alen <= 0) { out->data = b; out->length = blen > 0 ? blen : 0; return; }
    if (blen <= 0) { out->data = a; out->length = alen; return; }
    if (alen > INT64_MAX - blen) cm_panic(CM_ERR_OVERFLOW, nullptr);
    auto* buffer = static_cast<uint8_t*>(cm_alloc(static_cast<uint64_t>(alen + blen), nullptr));
    onSystem([&] {
        std::memcpy(buffer, a, static_cast<size_t>(alen));
        std::memcpy(buffer + alen, b, static_cast<size_t>(blen));
    });
    out->data = buffer;
    out->length = alen + blen;
}

int cm_str_eq(const uint8_t* a, int64_t alen, const uint8_t* b, int64_t blen) {
    if (alen != blen) return 0;
    if (alen <= 0) return 1;
    return std::memcmp(a, b, static_cast<size_t>(alen)) == 0;
}

void cm_str_from_i64(CmStr* out, int64_t value) {
    char text[32];
    int length = 0;
    onSystem([&] { length = std::snprintf(text, sizeof(text), "%" PRId64, value); });
    auto* buffer = static_cast<uint8_t*>(cm_alloc(static_cast<uint64_t>(length), nullptr));
    std::memcpy(buffer, text, static_cast<size_t>(length));
    out->data = buffer;
    out->length = length;
}

// ---------------------------------------------------------------------------
// 字符串扩展与类型转换
// ---------------------------------------------------------------------------

namespace {
void makeText(CmStr* out, const char* text, size_t length) {
    if (length == 0) { out->data = nullptr; out->length = 0; return; }
    auto* buffer = static_cast<uint8_t*>(cm_alloc(length, nullptr));
    std::memcpy(buffer, text, length);
    out->data = buffer;
    out->length = static_cast<int64_t>(length);
}
} // 结束匿名命名空间

void cm_str_from_u64(CmStr* out, uint64_t value) {
    char text[32];
    int length = 0;
    onSystem([&] { length = std::snprintf(text, sizeof(text), "%" PRIu64, value); });
    makeText(out, text, static_cast<size_t>(length));
}

void cm_str_from_f64(CmStr* out, double value) {
    char text[64];
    int length = 0;
    onSystem([&] { length = std::snprintf(text, sizeof(text), "%.17g", value); });
    makeText(out, text, static_cast<size_t>(length));
}

void cm_str_from_bool(CmStr* out, int value) {
    out->data = reinterpret_cast<const uint8_t*>(value ? "true" : "false");
    out->length = value ? 4 : 5;
}

void cm_str_from_wchar(CmStr* out, uint32_t cp) {
    char text[4];
    size_t length = 0;
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0;
    if (cp < 0x80) { text[0] = static_cast<char>(cp); length = 1; }
    else if (cp < 0x800) {
        text[0] = static_cast<char>(0xC0 | (cp >> 6));
        text[1] = static_cast<char>(0x80 | (cp & 0x3F));
        length = 2;
    } else if (cp < 0x10000) {
        text[0] = static_cast<char>(0xE0 | (cp >> 12));
        text[1] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        text[2] = static_cast<char>(0x80 | (cp & 0x3F));
        length = 3;
    } else {
        text[0] = static_cast<char>(0xF0 | (cp >> 18));
        text[1] = static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        text[2] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        text[3] = static_cast<char>(0x80 | (cp & 0x3F));
        length = 4;
    }
    makeText(out, text, length);
}

void cm_str_dup(CmStr* out, const uint8_t* data, int64_t length) {
    if (length <= 0) { out->data = nullptr; out->length = 0; return; }
    makeText(out, reinterpret_cast<const char*>(data), static_cast<size_t>(length));
}

void cm_str_slice(CmStr* out, const uint8_t* data, int64_t length, int64_t lo, int64_t hi) {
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
    out->length = endByte - startByte;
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

// ---------------------------------------------------------------------------
// NFC：Unicode 规范合成，把等价的字符序列整理成统一形式。
// @std.text：UTF-8 校验/解码与 NFC 规范化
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

// 数组对象是 {data, length, capacity}；空引用按空数组处理。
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

int64_t cm_bytes_index_of(void* array, int64_t begin, int64_t byte) {
    int64_t n;
    const uint8_t* p = byteArrayView(array, &n);
    if (begin < 0) begin = 0;
    if (!p || begin >= n) return -1;
    const void* hit = std::memchr(p + begin, static_cast<int>(byte & 0xFF), static_cast<size_t>(n - begin));
    return hit ? static_cast<const uint8_t*>(hit) - p : -1;
}

// ignore 非零：跳过非法字节(逐字节)；否则假定已通过 cm_text_check，原样复制。
void cm_text_decode(CmStr* out, void* array, int64_t ignore) {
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

void cm_text_nfc(CmStr* out, const uint8_t* data, int64_t length) {
    out->data = data;
    out->length = length > 0 ? length : 0;
    if (length <= 0) { out->data = nullptr; return; }
    bool ascii = true;
    for (int64_t i = 0; i < length; ++i) if (data[i] >= 0x80) { ascii = false; break; }
    if (ascii) return;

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
    action.delay = std::chrono::milliseconds(-1);
    if (!suspendLanguage(action)) return resumeFailure();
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
    std::string text(s.buffer, s.pos);
    s.buffer.clear();
    s.pos = 0;
    s.scanned = 0;
    int64_t rc = finishText(s, std::move(text));
    return rc < 0 ? rc : static_cast<int64_t>(s.result.size());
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
    Use use(handle);
    if (use.error) return use.error;
    Stream& s = *use.stream;
    size_t want = static_cast<size_t>(count);
    return drive(s.fd, POLLIN, [&](bool& wait) { return stepRead(s, want, wait); });
}

void cm_io_take(CmStr* out, int64_t handle) {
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

// 字节数组的存储描述：对象头 {data, length, capacity}，data 是引用，元素是不含引用的字节。
const uint8_t kByteArrayRefBits[1] = {0x01};
const CmTypeDesc kByteArrayDesc = {3, 0, kByteArrayRefBits};

// 由运行时数据构造新的 char[]。必须已在系统栈上。
void* newByteArray(const char* data, size_t length) {
    void* header = g_heap->allocate(sizeof(ArrayObject), objectScanner(&kByteArrayDesc));
    RootSet rs;
    rs.add(header);
    void* buffer = g_heap->allocate(length ? length : 1, {});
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
    return runCoordinated(reinterpret_cast<uintptr_t>(array), [&] {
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
        state.secondary.clear();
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
    int64_t delay = -1;
    if (deadline != kNoDeadline) {
        int64_t left = deadline - monotonicNowMs();
        delay = left > 0 ? left : 0;
    }
    onSystem([&] {
        struct pollfd pfd{};
#if defined(_WIN32)
        pfd.fd = static_cast<SOCKET>(s.fd);
#else
        pfd.fd = s.fd;
#endif
        pfd.events = events;
        pfd.revents = 0;
        runtime::platform::poll(&pfd, 1, static_cast<int>(delay));
    });
    return s.closed.load(std::memory_order_acquire) ? Wait::Closed : Wait::Ready;
}

// 调度器挂起-唤醒等待：POSIX 的主路径。Windows 上经 CMINUS_WIN_POLLER=park
// 启用同一路径（绕过 waitNet 里 poll(0)+Sleep 的忙轮询），默认仍走 legacy。
Wait waitParked(NetSocket& s, short events, int64_t deadline) {
    Scheduler::PollDesc* pd = s.pd.load(std::memory_order_acquire);
    if (!pd) return s.closed.load(std::memory_order_acquire) ? Wait::Closed : Wait::Ready;
    int64_t deadlineNs = (deadline == kNoDeadline) ? 0 : deadline * 1000000LL;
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

// UDP 接收的大缓冲与来源地址放在堆上，不占用语言栈。
struct UdpReceive {
    std::vector<char> buffer = std::vector<char>(kUdpBufferBytes);
    sockaddr_storage from{};
};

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
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__linux__)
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
    if (!lease || lease->kind != NetSocket::Listener) return failNet(false, "套接字已关闭或不是监听套接字");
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
            std::lock_guard<runtime::sync::SpinLock> guard(g_atomicShards[atomicShardOf(reinterpret_cast<uintptr_t>(bytes))].lock);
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
        void* header = g_heap->allocate(sizeof(ArrayObject), objectScanner(&kByteArrayDesc));
        roots.add(header);
        void* data = g_heap->allocate(want, {});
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

    // 快速路径：在单次协调系统栈调用中直接从数组缓冲尝试非阻塞 send；
    // 只有遇到 EAGAIN 或短写时才为剩余字节分配堆快照，常见写操作零堆分配。
    int64_t fastSent = 0;
    int fastErr = 0;
    bool fastTimedOut = false;
    bool fastClosed = false;
    SysBox<std::string> remData;
    int64_t totalLen = 0;
    int64_t deadline = lease->writeDeadline.load(std::memory_order_acquire);
    bool coordinated = runCoordinated(reinterpret_cast<uintptr_t>(bytes), [&] {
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
    });
    if (!coordinated) return -1;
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
    SysBox<UdpReceive> rx;
    onSystem([&] { rx.adopt(new UdpReceive()); });
    int64_t got = runNet(*lease, false, POLLIN, "接收", [&](bool& wouldBlock) -> int64_t {
        for (;;) {
            socklen_t len = sizeof(rx->from);
            std::memset(&rx->from, 0, sizeof(rx->from));
            ssize_t n = runtime::platform::recvfromSocket(lease->fd, rx->buffer.data(), rx->buffer.size(), 0,
                                                         reinterpret_cast<sockaddr*>(&rx->from), &len);
            if (n >= 0) return static_cast<int64_t>(n);
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) { wouldBlock = true; return 0; }
            return -errno;
        }
    });
    hold.release();
    if (got < 0) return -1;
    if (got > maxBytes) return failNet(false, "接收的报文超过 maxBytes，已丢弃");
    int64_t token = 0;
    bool ok = false;
    onSystem([&] {
        PacketRec rec;
        rec.data.assign(rx->buffer.data(), static_cast<size_t>(got));
        ok = formatAddress(rx->from, rec.host, rec.port);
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

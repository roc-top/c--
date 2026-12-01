#pragma once
#include "Runtime.h"

namespace runtime {
class CancelledError : public std::runtime_error {
public: CancelledError() : std::runtime_error("task group cancelled") {}
};

// 宿主持有的结构化任务组。调度器的生命周期长于任务组。任务组的提交
// 与封口是串行化的；子任务完成时从不等待其他工作线程。
class TaskGroup {
    struct Shared {
        std::mutex mutex;
        Scheduler& scheduler;
        std::vector<Scheduler::Handle> children;
        std::exception_ptr primary;
        std::vector<std::exception_ptr> secondary;
        bool cancelled = false;
        bool sealed = false;
        bool committed = false;
        explicit Shared(Scheduler& s) : scheduler(s) {}
        void fail(std::exception_ptr error, bool wasCancelled) {
            std::lock_guard<std::mutex> lock(mutex);
            if (error) {
                if (!primary) primary = error; else secondary.push_back(error);
            }
            if (error || wasCancelled) {
                cancelled = true;
                for (auto& child : children) scheduler.cancel(child);
            }
        }
    };
    std::shared_ptr<Shared> state_;
public:
    explicit TaskGroup(Scheduler& s) : state_(std::make_shared<Shared>(s)) {}
    TaskGroup(const TaskGroup&) = delete;
    TaskGroup& operator=(const TaskGroup&) = delete;
    ~TaskGroup() {
        // 仅限宿主边界使用；不允许在工作线程内部销毁。
        cancel();
        try { wait(); } catch (...) {}
    }
    Scheduler::Handle spawn(Scheduler::Continuation body, std::function<void()> cleanup = {}) {
        auto state = state_;
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->sealed) throw std::logic_error("task group already sealed");
        if (state->cancelled) throw CancelledError();
        auto task = state->scheduler.submit(std::move(body), std::move(cleanup),
            [state](std::exception_ptr e, bool cancelled) { state->fail(e, cancelled); });
        state->children.push_back(task);
        return task;
    }
    void cancel() {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->committed) return;
        state_->cancelled = true;
        for (auto& child : state_->children) state_->scheduler.cancel(child);
    }
    void seal() {
        std::lock_guard<std::mutex> lock(state_->mutex); state_->sealed = true;
    }
    // 降级后的 await 会反复执行此动作，直到所有子任务完成。
    // 只有在此返回 Done 之后才调用 finish。此动作不占用工作线程。
    Scheduler::Action poll() {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->sealed = true;
        for (auto& child : state_->children) if (!state_->scheduler.done(child))
            return {Scheduler::Action::Await, {}, child};
        return {Scheduler::Action::Done};
    }
    void finish() {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (!state_->sealed) throw std::logic_error("unsealed task group");
        for (auto& child : state_->children) if (!state_->scheduler.done(child))
            throw std::logic_error("task group still running");
        if (state_->primary) std::rethrow_exception(state_->primary);
        if (state_->cancelled) throw CancelledError();
    }
    void wait() {
        seal();
        std::vector<Scheduler::Handle> children;
        { std::lock_guard<std::mutex> lock(state_->mutex); children = state_->children; }
        for (auto& child : children) try { state_->scheduler.join(child); } catch (...) {}
        finish();
    }
    // 编译器先准备好全部类型转换。提交阶段只能包含
    // 不抛出异常的存储；取消与成功提交共用同一把锁。
    void commit(const std::function<void()>& stores) {
        finish();
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->cancelled) throw CancelledError();
        if (state_->committed) throw std::logic_error("results already committed");
        stores(); state_->committed = true;
    }
};

// 编译器管理的 defer 栈：所有条目按注册的逆序执行；
// 后续清理失败绝不会替换主要失败。
class CleanupStack {
    std::vector<std::function<void()>> actions_;
public:
    void push(std::function<void()> action) { actions_.push_back(std::move(action)); }
    size_t depth() const { return actions_.size(); }
    std::exception_ptr unwind(size_t depth, std::exception_ptr primary = {},
                              std::vector<std::exception_ptr>* diagnostics = nullptr) {
        if (depth > actions_.size()) throw std::logic_error("invalid cleanup depth");
        while (actions_.size() > depth) {
            auto action = std::move(actions_.back()); actions_.pop_back();
            try { action(); } catch (...) {
                auto error = std::current_exception();
                if (!primary) primary = error;
                else if (diagnostics) diagnostics->push_back(error);
            }
        }
        return primary;
    }
};
}

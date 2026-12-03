#pragma once
#include "Runtime.h"

namespace runtime {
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
        wait();
    }
    Scheduler::Handle spawn(Scheduler::Continuation body, std::function<void()> cleanup = {}) {
        auto state = state_;
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->sealed || state->cancelled) return {};
        auto task = state->scheduler.submit(std::move(body), std::move(cleanup),
            [state](std::exception_ptr e, bool cancelled) { state->fail(e, cancelled); });
        if (!task) { state->cancelled = true; return {}; }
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
    Scheduler::Result finish() {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (!state_->sealed) return {Scheduler::ResumeStatus::InvalidContext, {}};
        for (auto& child : state_->children) if (!state_->scheduler.done(child))
            return {Scheduler::ResumeStatus::InvalidContext, {}};
        if (state_->primary) return {Scheduler::ResumeStatus::Failed, state_->primary};
        return {state_->cancelled ? Scheduler::ResumeStatus::Cancelled : Scheduler::ResumeStatus::Completed, {}};
    }
    Scheduler::Result wait() {
        seal();
        std::vector<Scheduler::Handle> children;
        { std::lock_guard<std::mutex> lock(state_->mutex); children = state_->children; }
        for (auto& child : children) state_->scheduler.join(child);
        return finish();
    }
    Scheduler::Result commit(const std::function<void()>& stores) {
        auto result = finish();
        if (!result) return result;
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->cancelled) return {Scheduler::ResumeStatus::Cancelled, {}};
        if (state_->committed) return {Scheduler::ResumeStatus::InvalidContext, {}};
        std::exception_ptr error;
        try { stores(); } catch (...) { error = std::current_exception(); }
        if (error) return {Scheduler::ResumeStatus::Failed, error};
        state_->committed = true;
        return {};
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
        if (depth > actions_.size()) return primary ? primary : std::make_exception_ptr(std::logic_error("invalid cleanup depth"));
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

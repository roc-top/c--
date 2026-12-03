#pragma once
#include "Runtime.h"
#include <functional>
#include <unordered_map>

namespace runtime {
// 以存储身份和协程身份为准，绝不以线程身份为准。失败的准入不占有任何资源。
// 重试的调用者通过调度器挂起。
class AtomicDomain {
public:
    using Owner = uint64_t;
    using Target = uintptr_t;
private:
    struct Request { Owner owner; std::vector<Target> targets; };
    struct PassiveWait { Owner viewer; std::function<void()> wake; };
    sync::SpinLock mutex_;
    std::unordered_map<Target, Owner> held_;
    std::unordered_map<Owner, std::vector<Target>> byOwner_;
    std::unordered_map<Target, std::deque<Owner>> waitByTarget_;
    std::unordered_map<Target, std::vector<PassiveWait>> passiveByTarget_;
    std::unordered_map<Owner, Request> waiting_;
    std::unordered_map<Owner, std::function<void()>> wake_;
    void remember(Owner owner, const std::vector<Target>& targets) {
        auto& owned = byOwner_[owner];
        owned.insert(owned.end(), targets.begin(), targets.end());
        std::sort(owned.begin(), owned.end());
        owned.erase(std::unique(owned.begin(), owned.end()), owned.end());
    }
    void indexWait(const Request& request) {
        for (auto target : request.targets) waitByTarget_[target].push_back(request.owner);
    }
    void unwait(const Request& request) {
        for (auto target : request.targets) {
            auto found = waitByTarget_.find(target);
            if (found == waitByTarget_.end()) continue;
            auto& owners = found->second;
            if (owners.front() == request.owner) owners.pop_front();
            else owners.erase(std::remove(owners.begin(), owners.end(), request.owner), owners.end());
            if (owners.empty()) waitByTarget_.erase(found);
        }
    }
    bool eligible(const Request& request) const {
        for (auto target : request.targets) {
            auto waiting = waitByTarget_.find(target);
            if (waiting != waitByTarget_.end() && waiting->second.front() != request.owner)
                return false;
            auto held = held_.find(target);
            if (held != held_.end() && held->second != request.owner)
                return false;
        }
        return true;
    }

    void collectReady(Target target, std::vector<std::function<void()>>& notify) {
        auto waiting = waitByTarget_.find(target);
        if (waiting == waitByTarget_.end()) return;
        const Owner first = waiting->second.front();
        auto wake = wake_.find(first);
        if (wake == wake_.end()) return;
        auto request = waiting_.find(first);
        if (request == waiting_.end() || !eligible(request->second)) return;
        notify.push_back(std::move(wake->second));
        wake_.erase(wake);
    }
public:
    bool acquire(Owner owner, std::vector<Target> targets) {
        if (!owner) throw std::invalid_argument("zero atomic owner");
        std::sort(targets.begin(),targets.end());
        targets.erase(std::unique(targets.begin(),targets.end()),targets.end());
        std::lock_guard<sync::SpinLock> lock(mutex_);
        if (waiting_.empty()) {
            for (auto target : targets) {
                auto it = held_.find(target);
                if (it != held_.end() && it->second != owner) goto queued;
            }
            for (auto target : targets) held_[target] = owner;
            remember(owner, targets);
            return true;
        }
        queued:
        auto own = waiting_.find(owner);
        if (own == waiting_.end()) {
            own = waiting_.emplace(owner, Request{owner, targets}).first;
            indexWait(own->second);
        } else if (own->second.targets != targets) {
            throw std::logic_error("changed pending atomic request");
        }
        if (!eligible(own->second)) return false;
        for(auto target:targets) held_[target]=owner;
        remember(owner, targets);
        unwait(own->second);
        waiting_.erase(own); return true;
    }
    // 仅唤醒目标与被释放集合有重叠的等待者。
    void watch(Owner owner, std::function<void()> wake) {
        if (!owner) throw std::invalid_argument("zero atomic owner");
        bool ready = true;
        {
            std::lock_guard<sync::SpinLock> lock(mutex_);
            const auto own = waiting_.find(owner);
            ready = own == waiting_.end() || eligible(own->second);
            if (!ready) wake_[owner] = std::move(wake);
        }
        if (ready && wake) wake();
    }

    // 在同一批地址上重试时的特殊处理：释放所有权，但保留它在等待队列中的位置。
    // 这样某次更新拿到的快照已经过时，也不用在每次更新成功后重新排到队尾、
    // 把整个队列再绕一圈。
    void release(Owner owner, bool retrySameTargets = false) {
        std::vector<std::function<void()>> notify;
        {
            std::lock_guard<sync::SpinLock> lock(mutex_);
            std::vector<Target> released;
            auto owned = byOwner_.find(owner);
            if (owned != byOwner_.end()) {
                if (retrySameTargets) {
                    waiting_.emplace(owner, Request{owner, owned->second});
                    for (auto target : owned->second) waitByTarget_[target].push_front(owner);
                }
                released = std::move(owned->second);
                byOwner_.erase(owned);
                for (auto target : released) {
                    auto it = held_.find(target);
                    if (it != held_.end() && it->second == owner) held_.erase(it);
                }
            } else {
                for (auto it = held_.begin(); it != held_.end(); ) {
                    if (it->second == owner) { released.push_back(it->first); it = held_.erase(it); }
                    else ++it;
                }
            }
            for (auto target : released) {
                auto passive = passiveByTarget_.find(target);
                if (passive != passiveByTarget_.end()) {
                    for (auto& pw : passive->second) notify.push_back(std::move(pw.wake));
                    passiveByTarget_.erase(passive);
                }
                collectReady(target, notify);
            }
        }
        for (auto& fn : notify) if (fn) fn();
    }
    bool conflictsWithHeld(Owner viewer, Target target) {
        std::lock_guard<sync::SpinLock> lock(mutex_);
        auto it = held_.find(target);
        return it != held_.end() && it->second != viewer;
    }
    void watchTarget(Owner viewer, Target target, std::function<void()> wake) {
        bool blocked = false;
        {
            std::lock_guard<sync::SpinLock> lock(mutex_);
            auto it = held_.find(target);
            blocked = (it != held_.end() && it->second != viewer);
            if (blocked) passiveByTarget_[target].push_back({viewer, std::move(wake)});
        }
        if (!blocked && wake) wake();
    }
    void cancel(Owner owner) {
        std::vector<std::function<void()>> notify;
        {
            std::lock_guard<sync::SpinLock> lock(mutex_);
            auto request = waiting_.find(owner);
            if (request != waiting_.end()) {
                unwait(request->second);
                auto targets = std::move(request->second.targets);
                waiting_.erase(request);
                for (auto target : targets) collectReady(target, notify);
            }
            for (auto it = passiveByTarget_.begin(); it != passiveByTarget_.end(); ) {
                auto& list = it->second;
                list.erase(std::remove_if(list.begin(), list.end(),
                           [owner](const PassiveWait& pw) { return pw.viewer == owner; }), list.end());
                if (list.empty()) it = passiveByTarget_.erase(it);
                else ++it;
            }
            wake_.erase(owner);
        }
        for (auto& fn : notify) if (fn) fn();
    }
};
}

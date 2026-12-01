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
    std::unordered_map<Target, std::vector<Owner>> waitByTarget_;
    std::unordered_map<Target, std::vector<PassiveWait>> passiveByTarget_;
    std::vector<Request> waiting_;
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
            owners.erase(std::remove(owners.begin(), owners.end(), request.owner), owners.end());
            if (owners.empty()) waitByTarget_.erase(found);
        }
    }
    static bool overlaps(const std::vector<Target>& a, const std::vector<Target>& b) {
        size_t i=0,j=0;
        while(i<a.size() && j<b.size()) {
            if(a[i]==b[j]) return true;
            if(a[i]<b[j]) ++i; else ++j;
        }
        return false;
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
        auto own = std::find_if(waiting_.begin(),waiting_.end(),[&](const Request& r){return r.owner==owner;});
        if(own==waiting_.end()) { waiting_.push_back({owner,targets}); own=std::prev(waiting_.end()); indexWait(*own); }
        else if(own->targets!=targets) throw std::logic_error("changed pending atomic request");
        for(auto it=waiting_.begin();it!=own;++it) if(overlaps(it->targets,targets)) return false;
        for(auto target:targets) {
            auto it=held_.find(target);
            if(it!=held_.end() && it->second!=owner) return false;
        }
        for(auto target:targets) held_[target]=owner;
        remember(owner, targets);
        unwait(*own);
        waiting_.erase(own); return true;
    }
    // 仅唤醒目标与被释放集合有重叠的等待者。
    void watch(Owner owner, std::function<void()> wake) {
        if (!owner) throw std::invalid_argument("zero atomic owner");
        bool ready = true;
        {
            std::lock_guard<sync::SpinLock> lock(mutex_);
            auto own = std::find_if(waiting_.begin(), waiting_.end(), [&](const Request& r) { return r.owner == owner; });
            if (own != waiting_.end()) {
                for (auto it = waiting_.begin(); it != own; ++it)
                    if (overlaps(it->targets, own->targets)) ready = false;
                for (auto target : own->targets) {
                    auto held = held_.find(target);
                    if (held != held_.end() && held->second != owner) ready = false;
                }
            }
            if (!ready) wake_[owner] = std::move(wake);
        }
        if (ready && wake) wake();
    }

    void release(Owner owner) {
        std::vector<std::function<void()>> notify;
        {
            std::lock_guard<sync::SpinLock> lock(mutex_);
            std::vector<Target> released;
            auto owned = byOwner_.find(owner);
            if (owned != byOwner_.end()) {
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
                auto waiting = waitByTarget_.find(target);
                if (waiting == waitByTarget_.end()) continue;
                for (auto waiter : waiting->second) {
                    auto found = wake_.find(waiter);
                    if (found == wake_.end()) continue;
                    notify.push_back(std::move(found->second));
                    wake_.erase(found);
                }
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
        std::lock_guard<sync::SpinLock> lock(mutex_);
        for (auto it = waiting_.begin(); it != waiting_.end(); ) {
            if (it->owner != owner) { ++it; continue; }
            unwait(*it);
            it = waiting_.erase(it);
        }
        for (auto it = passiveByTarget_.begin(); it != passiveByTarget_.end(); ) {
            auto& list = it->second;
            list.erase(std::remove_if(list.begin(), list.end(),
                       [&](const PassiveWait& pw) { return pw.viewer == owner; }), list.end());
            if (list.empty()) it = passiveByTarget_.erase(it);
            else ++it;
        }
        wake_.erase(owner);
    }
};
}

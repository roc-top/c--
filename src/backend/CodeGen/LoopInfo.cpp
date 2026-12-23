#include "LoopInfo.h"

#include "MachineFunction.h"

#include <algorithm>
#include <cstddef>
#include <unordered_set>

namespace backend {

namespace {

// 逆后序（RPO）编号。支配关系与自然循环都按这个顺序迭代。
// 用显式栈做 DFS，避免深 CFG 上递归爆栈（向量化内核、展开后的循环
// 可能有几千个块）。
bool computeRpo(const MachineFunction& function, std::vector<size_t>& rpo,
                std::vector<size_t>& rpoNumber) {
    const size_t n = function.blocks().size();
    rpo.clear();
    rpoNumber.assign(n, SIZE_MAX);
    if (n == 0) return false;

    std::vector<bool> visited(n, false);
    std::vector<size_t> postOrder;
    struct Frame { size_t block; size_t next; };
    std::vector<Frame> stack;
    stack.push_back({0, 0});
    visited[0] = true;
    while (!stack.empty()) {
        Frame& frame = stack.back();
        const auto& successors = function.blocks()[frame.block].successors();
        if (frame.next < successors.size()) {
            const size_t succ = successors[frame.next++];
            if (succ < n && !visited[succ]) {
                visited[succ] = true;
                stack.push_back({succ, 0});
            }
            continue;
        }
        postOrder.push_back(frame.block);
        stack.pop_back();
    }

    // 后序的逆序就是 RPO。不可达块（理论上不该出现）接在最后。
    rpo.assign(postOrder.rbegin(), postOrder.rend());
    for (size_t block = 0; block < n; ++block)
        if (!visited[block]) rpo.push_back(block);
    for (size_t i = 0; i < rpo.size(); ++i) rpoNumber[rpo[i]] = i;
    return true;
}

}  // namespace

bool LoopInfo::isLoopHeader(size_t block) const {
    for (const Loop& loop : loops_)
        if (loop.header == block) return true;
    return false;
}

bool LoopInfo::dominates(size_t a, size_t b) const {
    if (a >= dominators_.size() || b >= dominators_.size()) return false;
    if (dominators_[a].empty() || dominators_[b].empty()) return false;
    return ((dominators_[b][a / 64] >> (a % 64)) & 1ull) != 0;
}

size_t LoopInfo::immediateDominator(size_t block) const {
    return block < idom_.size() ? idom_[block] : SIZE_MAX;
}

size_t LoopInfo::headerAtDepth(size_t block, unsigned depth) const {
    if (!depth) return SIZE_MAX;
    for (const Loop& loop : loops_) {
        if (loop.header >= depths_.size() || depths_[loop.header] != depth) continue;
        for (size_t member : loop.blocks)
            if (member == block) return loop.header;
    }
    return SIZE_MAX;
}

bool LoopInfo::run(MachineFunction& function) {
    depths_.clear();
    frequencies_.clear();
    loops_.clear();
    dominators_.clear();
    idom_.clear();

    const size_t n = function.blocks().size();
    if (n == 0) return true;

    std::vector<size_t> rpo, rpoNumber;
    computeRpo(function, rpo, rpoNumber);

    // 只对可达块计算。直接支配者用 Cooper-Harvey-Kennedy：按逆后序
    // 对已处理前驱求交，再沿 idom 链展开支配位图。旧实现先迭代位图、
    // 再用三重循环找 idom，单函数块数到几千时会到立方级。
    const size_t words = (n + 63) / 64;
    std::vector<char> reachable(n, 0);
    {
        std::vector<size_t> work{0};
        reachable[0] = 1;
        while (!work.empty()) {
            const size_t block = work.back();
            work.pop_back();
            for (size_t succ : function.blocks()[block].successors()) {
                if (succ >= n || reachable[succ]) continue;
                reachable[succ] = 1;
                work.push_back(succ);
            }
        }
    }

    idom_.assign(n, SIZE_MAX);
    auto intersect = [&](size_t a, size_t b) {
        while (a != b) {
            while (a != SIZE_MAX && b != SIZE_MAX && rpoNumber[a] > rpoNumber[b])
                a = (a == 0) ? SIZE_MAX : idom_[a];
            while (a != SIZE_MAX && b != SIZE_MAX && rpoNumber[b] > rpoNumber[a])
                b = (b == 0) ? SIZE_MAX : idom_[b];
            if (a == SIZE_MAX || b == SIZE_MAX) return SIZE_MAX;
        }
        return a;
    };

    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t index = 1; index < rpo.size(); ++index) {
            const size_t block = rpo[index];
            if (!reachable[block]) continue;
            size_t newIdom = SIZE_MAX;
            for (size_t pred : function.blocks()[block].predecessors()) {
                if (pred >= n || !reachable[pred]) continue;
                if (pred != 0 && idom_[pred] == SIZE_MAX) continue;
                if (newIdom == SIZE_MAX) newIdom = pred;
                else newIdom = intersect(pred, newIdom);
            }
            if (newIdom != SIZE_MAX && idom_[block] != newIdom) {
                idom_[block] = newIdom;
                changed = true;
            }
        }
    }

    dominators_.assign(n, {});
    for (size_t block = 0; block < n; ++block) {
        if (!reachable[block]) continue;
        if (block != 0 && idom_[block] == SIZE_MAX) continue;
        dominators_[block].assign(words, 0);
        size_t walk = block;
        while (walk != SIZE_MAX) {
            dominators_[block][walk / 64] |= 1ull << (walk % 64);
            if (walk == 0) break;
            walk = idom_[walk];
        }
    }

    auto dominatesBit = [&](size_t a, size_t b) -> bool {
        if (a >= n || b >= n || dominators_[a].empty() || dominators_[b].empty()) return false;
        return ((dominators_[b][a / 64] >> (a % 64)) & 1ull) != 0;
    };

    // 回边 t -> h：h 支配 t。每条回边定义一条自然循环。
    for (size_t block = 0; block < n; ++block) {
        if (dominators_[block].empty()) continue;
        for (size_t succ : function.blocks()[block].successors()) {
            if (succ >= n || !dominatesBit(succ, block)) continue;

            Loop loop;
            loop.header = succ;
            std::unordered_set<size_t> members{succ};
            std::vector<size_t> work{block};
            while (!work.empty()) {
                const size_t current = work.back();
                work.pop_back();
                if (!members.insert(current).second) continue;
                for (size_t pred : function.blocks()[current].predecessors())
                    if (pred < n && !members.count(pred)) work.push_back(pred);
            }
            loop.blocks.assign(members.begin(), members.end());
            std::sort(loop.blocks.begin(), loop.blocks.end());
            loops_.push_back(std::move(loop));
        }
    }

    // 循环深度：一个块属于几条自然循环（含自身是 header 的循环）。
    depths_.assign(n, 0);
    for (const Loop& loop : loops_)
        for (size_t block : loop.blocks) ++depths_[block];

    // 块频度。先忽略回边做一次 RPO 传播，再按「由内到外」给循环体加权。
    // 分支概率未知，后继等分；这是 LLVM 在不做 profile 推断时的保守选择。
    frequencies_.assign(n, 0.0);
    frequencies_[0] = 1.0;
    std::vector<std::vector<bool>> backEdge(n);
    for (size_t block = 0; block < n; ++block) backEdge[block].assign(function.blocks()[block].successors().size(), false);
    for (size_t block = 0; block < n; ++block) {
        if (dominators_[block].empty()) continue;
        const auto& successors = function.blocks()[block].successors();
        for (size_t i = 0; i < successors.size(); ++i)
            if (successors[i] < n && dominatesBit(successors[i], block)) backEdge[block][i] = true;
    }
    for (size_t block : rpo) {
        if (block >= n || frequencies_[block] <= 0.0) continue;
        size_t forward = 0;
        for (size_t i = 0; i < function.blocks()[block].successors().size(); ++i)
            if (!backEdge[block][i] && function.blocks()[block].successors()[i] < n) ++forward;
        if (forward == 0) continue;
        const double share = frequencies_[block] / static_cast<double>(forward);
        for (size_t i = 0; i < function.blocks()[block].successors().size(); ++i) {
            if (backEdge[block][i]) continue;
            const size_t succ = function.blocks()[block].successors()[i];
            if (succ >= n) continue;
            frequencies_[succ] += share;
        }
    }

    // 由内到外加权：内层循环体先乘一次，外层再乘，嵌套自然累积。
    std::vector<size_t> order(loops_.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        return loops_[a].blocks.size() < loops_[b].blocks.size();
    });
    constexpr double kLoopMultiplier = 10.0;
    for (size_t index : order)
        for (size_t block : loops_[index].blocks)
            frequencies_[block] *= kLoopMultiplier;

    return true;
}

}  // namespace backend

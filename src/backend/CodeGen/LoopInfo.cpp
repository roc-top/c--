#include "LoopInfo.h"

#include "MachineFunction.h"

#include <algorithm>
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

bool LoopInfo::run(MachineFunction& function) {
    depths_.clear();
    frequencies_.clear();
    loops_.clear();

    const size_t n = function.blocks().size();
    if (n == 0) return true;

    std::vector<size_t> rpo, rpoNumber;
    computeRpo(function, rpo, rpoNumber);

    // 支配集合用位图表示。块数大时用 vector<bool>（每块 n 位），
    // 迭代到不动点。复杂度 O(n^2 / 64) per iteration，对单函数足够。
    // 只对可达块计算。
    std::vector<std::vector<uint64_t>> dominators(n);
    const size_t words = (n + 63) / 64;
    for (size_t block = 0; block < n; ++block) {
        if (rpoNumber[block] == SIZE_MAX) continue;
        dominators[block].assign(words, 0);
    }
    // 入口块只被自己支配。
    if (!dominators[0].empty()) dominators[0][0 / 64] |= (1ull << (0 % 64));

    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t index = 1; index < rpo.size(); ++index) {
            const size_t block = rpo[index];
            if (dominators[block].empty()) continue;
            bool first = true;
            std::vector<uint64_t> merged(words, 0);
            for (size_t pred : function.blocks()[block].predecessors()) {
                if (pred >= n || dominators[pred].empty()) continue;
                if (first) {
                    merged = dominators[pred];
                    first = false;
                    continue;
                }
                for (size_t w = 0; w < words; ++w) merged[w] &= dominators[pred][w];
            }
            if (first) {
                // 没有可达前驱：只有本身就不可达的块会这样，保持空集。
                continue;
            }
            merged[block / 64] |= (1ull << (block % 64));
            if (merged != dominators[block]) {
                dominators[block] = std::move(merged);
                changed = true;
            }
        }
    }

    auto dominates = [&](size_t a, size_t b) -> bool {
        if (a >= n || b >= n || dominators[a].empty()) return false;
        return ((dominators[b][a / 64] >> (a % 64)) & 1ull) != 0;
    };

    // 回边 t -> h：h 支配 t。每条回边定义一条自然循环。
    for (size_t block = 0; block < n; ++block) {
        if (dominators[block].empty()) continue;
        for (size_t succ : function.blocks()[block].successors()) {
            if (succ >= n || !dominates(succ, block)) continue;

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
        if (dominators[block].empty()) continue;
        const auto& successors = function.blocks()[block].successors();
        for (size_t i = 0; i < successors.size(); ++i)
            if (successors[i] < n && dominates(successors[i], block)) backEdge[block][i] = true;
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

#ifndef cminus_backend_LoopInfo_h
#define cminus_backend_LoopInfo_h

#include <cstddef>
#include <cstdint>
#include <vector>

namespace backend {

class MachineFunction;

// 循环信息与块频度。
//
// 寄存器分配需要知道「这块代码跑得多」。没有 PGO，用循环深度近似：
// 每进入一层自然循环，权重乘 10。这与 LLVM 在无 profile 时的
// StaticLikelyProb / getBlockFreq 近似是同一个思路，但只保留
// 「循环内更重要」这一个结论，不做分支概率推断。
class LoopInfo {
public:
    bool run(MachineFunction& function);

    // 每个块的循环深度（0 = 不在任何循环里）。
    unsigned depth(size_t block) const {
        return block < depths_.size() ? depths_[block] : 0;
    }
    // 每个块的相对执行频度，入口为 1。
    double frequency(size_t block) const {
        return block < frequencies_.size() ? frequencies_[block] : 1.0;
    }
    bool isLoopHeader(size_t block) const;
    // 包含 block、且循环头深度为 depth 的循环头。没有则返回 SIZE_MAX。
    size_t headerAtDepth(size_t block, unsigned depth) const;
    // a 是否支配 b。入口支配所有可达块。
    bool dominates(size_t a, size_t b) const;
    // b 的直接支配者。入口或不可达块返回 SIZE_MAX。
    size_t immediateDominator(size_t block) const;

private:
    // 一条自然循环：header + 回边集合。
    struct Loop {
        size_t header = 0;
        std::vector<size_t> blocks;   // 含 header
    };
    std::vector<unsigned> depths_;
    std::vector<double> frequencies_;
    std::vector<Loop> loops_;
    std::vector<std::vector<uint64_t>> dominators_;
    std::vector<size_t> idom_;
};

} // namespace backend

#endif

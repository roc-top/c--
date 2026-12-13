#ifndef cminus_backend_LiveIntervals_h
#define cminus_backend_LiveIntervals_h

#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace backend {

class MachineFunction;

// Half-open range in instruction layout order. Each instruction has its
// own slot, with separate block entry and exit positions around it.
struct LiveSegment {
    using Slot = uint64_t;
    static Slot instructionSlot(unsigned id) { return 3 * static_cast<Slot>(id) + 1; }

    Slot begin;
    Slot end;
};

struct LiveInterval {
    unsigned reg = 0;
    std::vector<LiveSegment> segments;
    double weight = 0.0;
};

// Compute block live-in/live-out to a fixed point, then scan each block
// backward to build the live segments for each virtual register.
class LiveIntervals {
public:
    bool run(MachineFunction& function);

    const std::unordered_map<unsigned, LiveInterval>& intervals() const { return intervals_; }
    const LiveInterval* get(unsigned reg) const;

    // 每块的 live-in / live-out（按 blocks() 下标）。
    const std::vector<std::unordered_set<unsigned>>& liveIn() const { return liveIn_; }
    const std::vector<std::unordered_set<unsigned>>& liveOut() const { return liveOut_; }

private:
    std::unordered_map<unsigned, LiveInterval> intervals_;
    std::vector<std::unordered_set<unsigned>> liveIn_;
    std::vector<std::unordered_set<unsigned>> liveOut_;
};

// 给每条指令分配全函数单调递增的编号，返回指令总数。
// 活跃区间与溢出代码插入都依赖这个编号。
unsigned numberInstructions(MachineFunction& function);

} // namespace backend

#endif

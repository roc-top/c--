#include "LiveIntervals.h"

#include "LoopInfo.h"
#include "MachineFunction.h"

#include <algorithm>
#include <deque>

namespace backend {

unsigned numberInstructions(MachineFunction& function) {
    unsigned next = 0;
    for (MachineBasicBlock& block : function.blocks())
        for (MachineInstr& inst : block.instrs())
            inst.setId(next++);
    return next;
}

const LiveInterval* LiveIntervals::get(unsigned reg) const {
    auto found = intervals_.find(reg);
    return found == intervals_.end() ? nullptr : &found->second;
}

bool LiveIntervals::run(MachineFunction& function) {
    intervals_.clear();
    liveIn_.clear();
    liveOut_.clear();

    const size_t numBlocks = function.blocks().size();
    if (numBlocks == 0) return true;

    liveIn_.resize(numBlocks);
    liveOut_.resize(numBlocks);

    // 编号必须在分析前确定：区间两端用的是全函数单调编号。
    numberInstructions(function);

    // 第一步：每块的 use / def。
    // use 是「在块内被使用、且尚未在本块内定义」的值；
    // def 是「在块内被定义」的值（不管之后是否再被使用）。
    std::vector<std::unordered_set<unsigned>> blockUse(numBlocks), blockDef(numBlocks);
    for (size_t bi = 0; bi < numBlocks; ++bi) {
        for (const MachineInstr& inst : function.blocks()[bi].instrs()) {
            for (const MachineOperand& op : inst.operands())
                if (op.isVirtualReg() && !op.isDef() && !blockDef[bi].count(op.reg()))
                    blockUse[bi].insert(op.reg());
            for (const MachineOperand& op : inst.operands())
                if (op.isVirtualReg() && op.isDef()) blockDef[bi].insert(op.reg());
        }
    }

    // Propagate a changed live-in set only to its predecessors.
    std::vector<std::vector<size_t>> predecessors(numBlocks);
    for (size_t bi = 0; bi < numBlocks; ++bi)
        for (size_t succ : function.blocks()[bi].successors())
            if (succ < numBlocks) predecessors[succ].push_back(bi);

    // Each newly live register is propagated once along each incoming edge.
    liveIn_ = std::move(blockUse);
    std::vector<std::vector<unsigned>> pending(numBlocks);
    std::deque<size_t> work;
    std::vector<bool> queued(numBlocks, false);
    for (size_t bi = numBlocks; bi-- > 0;) {
        pending[bi].assign(liveIn_[bi].begin(), liveIn_[bi].end());
        if (pending[bi].empty()) continue;
        queued[bi] = true;
        work.push_back(bi);
    }
    std::vector<unsigned> delta;
    while (!work.empty()) {
        const size_t bi = work.front();
        work.pop_front();
        queued[bi] = false;
        delta.swap(pending[bi]);
        for (size_t pred : predecessors[bi]) {
            for (unsigned reg : delta) {
                liveOut_[pred].insert(reg);
                if (!blockDef[pred].count(reg) && liveIn_[pred].insert(reg).second)
                    pending[pred].push_back(reg);
            }
            if (!queued[pred] && !pending[pred].empty()) {
                queued[pred] = true;
                work.push_back(pred);
            }
        }
        delta.clear();
    }

    using Slot = LiveSegment::Slot;
    auto addSegment = [&](unsigned reg, Slot begin, Slot end) {
        LiveInterval& interval = intervals_[reg];
        interval.reg = reg;
        interval.segments.push_back({begin, end});
    };

    // 块频度：循环体内的使用比冷路径的使用更值钱。没有 PGO，用循环深度
    // 近似（见 LoopInfo）。缺了这一步，分配器会把循环热值排到冷路径值之后
    // 溢出，这是最容易观测到的一类性能回退。
    LoopInfo loops;
    loops.run(function);

    for (size_t bi = 0; bi < numBlocks; ++bi) {
        const auto& instructions = function.blocks()[bi].instrs();
        if (instructions.empty()) continue;

        const double frequency = loops.frequency(bi);
        const Slot blockEntry = LiveSegment::instructionSlot(instructions.front().id()) - 1;
        const Slot blockExit = LiveSegment::instructionSlot(instructions.back().id()) + 2;
        std::unordered_map<unsigned, Slot> pendingEnds;
        for (unsigned reg : liveOut_[bi]) pendingEnds.emplace(reg, blockExit);

        // Process defs before uses when scanning backward. A dead def still
        // needs a slot since it writes its assigned register.
        for (auto inst = instructions.rbegin(); inst != instructions.rend(); ++inst) {
            const Slot slot = LiveSegment::instructionSlot(inst->id());
            for (const MachineOperand& op : inst->operands()) {
                if (!op.isVirtualReg() || !op.isDef()) continue;
                auto pending = pendingEnds.find(op.reg());
                if (pending == pendingEnds.end()) {
                    addSegment(op.reg(), slot, slot + 1);
                } else {
                    addSegment(op.reg(), slot, pending->second);
                    pendingEnds.erase(pending);
                }
            }
            for (const MachineOperand& op : inst->operands()) {
                if (!op.isVirtualReg() || op.isDef()) continue;
                pendingEnds.emplace(op.reg(), slot + 1);
                intervals_[op.reg()].weight += frequency;
            }
        }

        for (const auto& pending : pendingEnds)
            addSegment(pending.first, blockEntry, pending.second);
    }

    // Argument moves execute together in the prologue, even when the
    // arguments are only used on mutually exclusive CFG paths.
    for (unsigned reg : function.argumentRegisters()) {
        if (intervals_.count(reg)) addSegment(reg, 0, 1);
    }

    for (auto& entry : intervals_) {
        auto& segments = entry.second.segments;
        std::sort(segments.begin(), segments.end(),
                  [](const LiveSegment& lhs, const LiveSegment& rhs) {
                      return lhs.begin < rhs.begin;
                  });
        size_t count = 0;
        for (const LiveSegment segment : segments) {
            if (count != 0 && segment.begin <= segments[count - 1].end) {
                segments[count - 1].end = std::max(segments[count - 1].end, segment.end);
            } else {
                segments[count++] = segment;
            }
        }
        segments.resize(count);
    }

    return true;
}

} // namespace backend

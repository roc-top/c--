#include "LiveIntervals.h"

#include "LoopInfo.h"
#include "MachineFunction.h"

#include <algorithm>
#include <cstdint>
#include <deque>

namespace backend {

unsigned numberInstructions(MachineFunction& function) {
    unsigned next = 0;
    for (MachineBasicBlock& block : function.blocks())
        for (MachineInstr& inst : block.instrs()) {
            inst.setId(next);
            inst.setGcPointId(next);
            ++next;
        }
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

    auto eachVirt = [](const MachineInstr& inst, bool defs, auto&& fn) {
        for (const MachineOperand& op : inst.operands()) {
            if (op.isVirtualReg() && op.isDef() == defs) fn(op.reg());
            if (!defs && op.isMemory() && MachineOperand::isVirtualRegister(op.memoryBase()))
                fn(op.memoryBase());
        }
    };

    unsigned maxVirt = 0;
    for (size_t bi = 0; bi < numBlocks; ++bi) {
        for (const MachineInstr& inst : function.blocks()[bi].instrs()) {
            eachVirt(inst, true, [&](unsigned reg) {
                if (reg > maxVirt) maxVirt = reg;
            });
            eachVirt(inst, false, [&](unsigned reg) {
                if (reg > maxVirt) maxVirt = reg;
            });
        }
    }
    const unsigned virtCount = maxVirt + 1;
    const size_t words = (static_cast<size_t>(virtCount) + 63) / 64;
    auto bitIndex = [&](size_t bi, unsigned reg) { return bi * words + (reg >> 6); };
    auto bitMask = [](unsigned reg) { return 1ull << (reg & 63); };
    auto testBit = [&](const std::vector<uint64_t>& bits, size_t bi, unsigned reg) {
        return reg < virtCount && (bits[bitIndex(bi, reg)] & bitMask(reg)) != 0;
    };
    auto setBit = [&](std::vector<uint64_t>& bits, size_t bi, unsigned reg) {
        bits[bitIndex(bi, reg)] |= bitMask(reg);
    };

    // 第一步：每块的 use / def。整函数共用一块位图，避免按块分配 virtCount。
    std::vector<uint64_t> blockDefBits(numBlocks * words, 0);
    std::vector<uint64_t> liveInBits(numBlocks * words, 0);
    std::vector<uint64_t> liveOutBits(numBlocks * words, 0);
    std::vector<std::vector<unsigned>> liveInList(numBlocks);
    std::vector<std::vector<unsigned>> liveOutList(numBlocks);
    std::vector<uint64_t> seenDef(words, 0);
    for (size_t bi = 0; bi < numBlocks; ++bi) {
        std::fill(seenDef.begin(), seenDef.end(), 0);
        for (const MachineInstr& inst : function.blocks()[bi].instrs()) {
            eachVirt(inst, false, [&](unsigned reg) {
                if (reg >= virtCount) return;
                if ((seenDef[reg >> 6] & bitMask(reg)) || testBit(liveInBits, bi, reg)) return;
                setBit(liveInBits, bi, reg);
                liveInList[bi].push_back(reg);
            });
            eachVirt(inst, true, [&](unsigned reg) {
                if (reg >= virtCount) return;
                seenDef[reg >> 6] |= bitMask(reg);
                setBit(blockDefBits, bi, reg);
            });
        }
    }

    // Propagate a changed live-in set only to its predecessors.
    std::vector<std::vector<size_t>> predecessors(numBlocks);
    for (size_t bi = 0; bi < numBlocks; ++bi)
        for (size_t succ : function.blocks()[bi].successors())
            if (succ < numBlocks) predecessors[succ].push_back(bi);

    // Each newly live register is propagated once along each incoming edge.
    std::vector<std::vector<unsigned>> pending = liveInList;
    std::deque<size_t> work;
    std::vector<char> queued(numBlocks, 0);
    for (size_t bi = numBlocks; bi-- > 0;) {
        if (pending[bi].empty()) continue;
        queued[bi] = 1;
        work.push_back(bi);
    }
    std::vector<unsigned> delta;
    while (!work.empty()) {
        const size_t bi = work.front();
        work.pop_front();
        queued[bi] = 0;
        delta.swap(pending[bi]);
        for (size_t pred : predecessors[bi]) {
            for (unsigned reg : delta) {
                if (reg >= virtCount) continue;
                if (!testBit(liveOutBits, pred, reg)) {
                    setBit(liveOutBits, pred, reg);
                    liveOutList[pred].push_back(reg);
                }
                if (!testBit(blockDefBits, pred, reg) && !testBit(liveInBits, pred, reg)) {
                    setBit(liveInBits, pred, reg);
                    liveInList[pred].push_back(reg);
                    pending[pred].push_back(reg);
                }
            }
            if (!queued[pred] && !pending[pred].empty()) {
                queued[pred] = 1;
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
        for (unsigned reg : liveOutList[bi]) pendingEnds.emplace(reg, blockExit);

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
                unsigned used = 0;
                if (op.isVirtualReg() && !op.isDef()) used = op.reg();
                else if (op.isMemory() && MachineOperand::isVirtualRegister(op.memoryBase()))
                    used = op.memoryBase();
                if (!used) continue;
                pendingEnds.emplace(used, slot + 1);
                intervals_[used].weight += frequency;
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

#include "RegAllocGreedy.h"

#include "MachineFunction.h"

#include <algorithm>
#include <deque>
#include <functional>
#include <iterator>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace backend {

bool RAGreedy::run(MachineFunction& function, std::string& error) {
    error.clear();
    result_ = AllocationResult();

    if (!liveIntervals_.run(function)) {
        error = "活跃区间分析失败";
        return false;
    }

    // Prioritize frequent uses relative to the space the range occupies.
    struct Candidate {
        const LiveInterval* interval;
        double priority;
    };
    std::vector<Candidate> order;
    order.reserve(liveIntervals_.intervals().size());
    for (const auto& entry : liveIntervals_.intervals()) {
        const LiveInterval& interval = entry.second;
        LiveSegment::Slot length = 0;
        for (const LiveSegment& segment : interval.segments)
            length += segment.end - segment.begin;
        order.push_back({&interval, interval.weight / static_cast<double>(length)});
    }
    std::sort(order.begin(), order.end(), [](const Candidate& a, const Candidate& b) {
        if (a.priority != b.priority) return a.priority > b.priority;
        if (a.interval->weight != b.interval->weight)
            return a.interval->weight > b.interval->weight;
        return a.interval->reg < b.interval->reg;
    });

    const TargetRegisterClass& gpr = function.regInfo().generalPurpose();
    const TargetRegisterClass& xmm = function.regInfo().xmm();
    std::unordered_set<unsigned> xmmVirtual;
    std::unordered_set<unsigned> vectorVirtual;
    std::unordered_set<unsigned> wideVirtual;
    for (const auto& block : function.blocks()) {
        for (const auto& inst : block.instrs()) {
            for (const auto& op : inst.operands()) {
                if (!op.isVirtualReg()) continue;
                if (op.isVector()) vectorVirtual.insert(op.reg());
                if (op.isVar() || op.valueWidth() == 128)
                    wideVirtual.insert(op.reg());
                if (op.isFloat() || op.isVector() || op.inXmmClass())
                    xmmVirtual.insert(op.reg());
            }
        }
    }
    using Slot = LiveSegment::Slot;
    // Each physical register has an ordered union of non-overlapping segments.
    std::unordered_map<unsigned, std::map<Slot, Slot>> physOccupied;

    // 同一条指令上，被杀死的源和新生的目的可以共用寄存器：源在指令槽结束，
    // 目的从该槽开始。区间在这一槽重叠，但不妨碍复用。
    auto handoff = [](Slot leftBegin, Slot leftEnd, Slot rightBegin, Slot rightEnd) {
        (void)leftBegin;
        (void)leftEnd;
        (void)rightBegin;
        (void)rightEnd;
        return false;
    };

    struct CopySite {
        unsigned dst = 0;
        unsigned src = 0;
        Slot slot = 0;
    };
    std::vector<CopySite> copySites;
    std::unordered_map<unsigned, std::vector<Slot>> defSlots;
    for (const MachineBasicBlock& block : function.blocks()) {
        for (const MachineInstr& inst : block.instrs()) {
            const Slot slot = LiveSegment::instructionSlot(inst.id());
            for (const MachineOperand& op : inst.operands())
                if (op.isVirtualReg() && op.isDef()) defSlots[op.reg()].push_back(slot);
            if (inst.opcode() == MachineInstr::Opcode::Copy && inst.operands().size() == 2 &&
                inst.operands()[0].isVirtualReg() && inst.operands()[1].isVirtualReg() &&
                inst.operands()[0].reg() != inst.operands()[1].reg()) {
                copySites.push_back({inst.operands()[0].reg(), inst.operands()[1].reg(), slot});
            }
            // lea dst, [base+disp] 先读 base 再写 dst。base 在这条指令上被杀死时，
            // dst 可以复用 base 的寄存器，指针归纳就能留在同一个寄存器里。
            if (inst.opcode() == MachineInstr::Opcode::LEA && inst.operands().size() >= 2 &&
                inst.operands()[0].isVirtualReg() && inst.operands()[0].isDef() &&
                inst.operands()[1].isVirtualReg() &&
                inst.operands()[0].reg() != inst.operands()[1].reg()) {
                copySites.push_back({inst.operands()[0].reg(), inst.operands()[1].reg(), slot});
            }
        }
    }

    std::unordered_map<unsigned, std::unordered_map<unsigned, std::unordered_set<Slot>>> copyIndex;
    for (const CopySite& copy : copySites) copyIndex[copy.dst][copy.src].insert(copy.slot);
    auto covers = [](const LiveInterval& interval, Slot slot) {
        const auto& segments = interval.segments;
        auto it = std::upper_bound(segments.begin(), segments.end(), slot,
                                   [](Slot value, const LiveSegment& segment) {
                                       return value < segment.begin;
                                   });
        if (it == segments.begin()) return false;
        --it;
        return it->begin <= slot && slot < it->end;
    };
    auto copiedFrom = [&](unsigned dst, unsigned src, Slot slot) {
        auto dstIt = copyIndex.find(dst);
        if (dstIt == copyIndex.end()) return false;
        auto srcIt = dstIt->second.find(src);
        return srcIt != dstIt->second.end() && srcIt->second.count(slot);
    };
    auto stableAgainst = [&](unsigned reg, unsigned partner, const LiveInterval& partnerInterval) {
        auto found = defSlots.find(reg);
        if (found == defSlots.end()) return true;
        for (Slot slot : found->second) {
            if (!covers(partnerInterval, slot)) continue;
            if (!copiedFrom(reg, partner, slot)) return false;
        }
        return true;
    };
    auto beginsAtCopyFrom = [&](const LiveInterval& dest, unsigned src) {
        if (dest.segments.empty()) return false;
        const Slot start = dest.segments.front().begin;
        return copiedFrom(dest.reg, src, start);
    };
    auto segmentBeginsAt = [](const LiveInterval& interval, Slot slot) {
        const auto& segments = interval.segments;
        auto it = std::lower_bound(segments.begin(), segments.end(), slot,
                                   [](const LiveSegment& segment, Slot value) {
                                       return segment.begin < value;
                                   });
        return it != segments.end() && it->begin == slot;
    };
    auto segmentEndsAt = [](const LiveInterval& interval, Slot slot) {
        for (const LiveSegment& segment : interval.segments)
            if (segment.end == slot) return true;
        return false;
    };
    auto segmentsOverlap = [](const LiveInterval& left, const LiveInterval& right) {
        // Most previously assigned intervals lie completely outside the new
        // range. Reject them before walking individual (sorted) segments.
        if (left.segments.empty() || right.segments.empty() ||
            left.segments.back().end <= right.segments.front().begin ||
            right.segments.back().end <= left.segments.front().begin)
            return false;
        size_t i = 0, j = 0;
        while (i < left.segments.size() && j < right.segments.size()) {
            const LiveSegment& x = left.segments[i];
            const LiveSegment& y = right.segments[j];
            if (x.begin < y.end && y.begin < x.end) return true;
            if (x.end <= y.begin) ++i;
            else ++j;
        }
        return false;
    };
    auto canCoalesce = [&](const LiveInterval& left, const LiveInterval& right) {
        // 只合并复制两端：重叠只能发生在这条复制上，且源值在复制处被杀死、
        // 目的值在复制处写出。循环回边的 φ 复制属于这一类；源值复制后仍活
        // 着时不能并，否则后写会盖掉还要用的源。
        const bool linked =
            (copyIndex.count(left.reg) && copyIndex.find(left.reg)->second.count(right.reg)) ||
            (copyIndex.count(right.reg) && copyIndex.find(right.reg)->second.count(left.reg));
        if (!linked) return false;
        for (const LiveSegment& leftSeg : left.segments) {
            for (const LiveSegment& rightSeg : right.segments) {
                const Slot begin = std::max(leftSeg.begin, rightSeg.begin);
                const Slot end = std::min(leftSeg.end, rightSeg.end);
                if (begin >= end) continue;
                if (end != begin + 1) return false;
                const bool leftFromRight = copiedFrom(left.reg, right.reg, begin);
                const bool rightFromLeft = copiedFrom(right.reg, left.reg, begin);
                if (!leftFromRight && !rightFromLeft) return false;
                if (leftFromRight &&
                    !(segmentBeginsAt(left, begin) && segmentEndsAt(right, begin + 1)))
                    return false;
                if (rightFromLeft &&
                    !(segmentBeginsAt(right, begin) && segmentEndsAt(left, begin + 1)))
                    return false;
            }
        }
        if (!stableAgainst(left.reg, right.reg, right) ||
            !stableAgainst(right.reg, left.reg, left))
            return false;
        (void)beginsAtCopyFrom;
        return true;
    };

    std::unordered_map<unsigned, std::vector<const LiveInterval*>> physOwners;

    auto isFree = [&](unsigned physical, const LiveInterval& interval) {
        // 先看该物理寄存器已占用区间的并集。完全不重叠就可以直接分配，
        // 不必再逐个 owner 比段。聚合返回值的 rax/rdx 会先占住这段，
        // 即使还没有虚拟 owner 也不能把目标分到这些寄存器上。
        auto occupied = physOccupied.find(physical);
        bool overlapUnion = false;
        if (occupied != physOccupied.end()) {
            for (const LiveSegment& segment : interval.segments) {
                auto it = occupied->second.lower_bound(segment.begin);
                if (it != occupied->second.begin()) {
                    auto prev = std::prev(it);
                    if (prev->second > segment.begin) {
                        overlapUnion = true;
                        break;
                    }
                }
                if (it != occupied->second.end() && it->first < segment.end) {
                    overlapUnion = true;
                    break;
                }
            }
            if (!overlapUnion) return true;
        }
        auto found = physOwners.find(physical);
        if (found == physOwners.end()) return !overlapUnion;
        for (const LiveInterval* owner : found->second) {
            if (!segmentsOverlap(interval, *owner)) continue;
            if (!canCoalesce(interval, *owner)) return false;
        }
        return true;
    };

    auto occupy = [&](unsigned physical, const LiveInterval& interval) {
        auto& occupied = physOccupied[physical];
        for (const LiveSegment& segment : interval.segments) {
            Slot begin = segment.begin;
            Slot end = segment.end;
            for (auto it = occupied.begin(); it != occupied.end();) {
                if (it->first >= end) break;
                if (it->second <= begin ||
                    !handoff(begin, end, it->first, it->second)) {
                    ++it;
                    continue;
                }
                // 把交接槽留给后写入的区间，已占用区间让出这一槽。
                if (it->second == begin + 1 && it->first < begin) {
                    const Slot keptBegin = it->first;
                    it = occupied.erase(it);
                    if (keptBegin < begin) occupied.emplace(keptBegin, begin);
                } else if (it->first + 1 == end && begin < it->first) {
                    const Slot keptEnd = it->second;
                    const Slot keptBegin = end;
                    it = occupied.erase(it);
                    if (keptBegin < keptEnd) occupied.emplace(keptBegin, keptEnd);
                } else {
                    ++it;
                }
            }
            auto it = occupied.lower_bound(begin);
            if (it != occupied.begin()) {
                auto previous = std::prev(it);
                if (previous->second == begin) {
                    begin = previous->first;
                    occupied.erase(previous);
                }
            }
            if (it != occupied.end() && it->first == end) {
                end = it->second;
                it = occupied.erase(it);
            }
            occupied.emplace_hint(it, begin, end);
        }
        physOwners[physical].push_back(&interval);
    };

    // 小聚合按值返回后，字段从固定物理寄存器回收。这些 Copy 必须看成一组：
    // 前一条若把指针写进 rdx，后一条再读 rdx 拿到的就是指针，string 长度
    // 会变成地址。把源寄存器从第一条回收 Copy 占到最后一条。
    std::deque<LiveInterval> abiReturnHolds;
    std::vector<std::pair<unsigned, LiveSegment>> abiReturnSegments;
    auto isAbiReturnCopy = [](const MachineInstr& inst) {
        if (inst.opcode() != MachineInstr::Opcode::Copy || inst.operands().size() != 2 ||
            !inst.operands()[0].isVirtualReg() || !inst.operands()[1].isPhysicalReg())
            return false;
        const unsigned src = inst.operands()[1].reg();
        return src == MachineRegisterInfo::PHYS_RAX || src == MachineRegisterInfo::PHYS_RDX;
    };
    for (const MachineBasicBlock& block : function.blocks()) {
        const auto& instructions = block.instrs();
        for (size_t i = 0; i < instructions.size(); ++i) {
            if (!isAbiReturnCopy(instructions[i])) continue;
            size_t last = i;
            while (last + 1 < instructions.size() && isAbiReturnCopy(instructions[last + 1]))
                ++last;
            const Slot begin = LiveSegment::instructionSlot(instructions[i].id());
            const Slot end = LiveSegment::instructionSlot(instructions[last].id()) + 1;
            std::unordered_set<unsigned> sources;
            for (size_t k = i; k <= last; ++k)
                sources.insert(instructions[k].operands()[1].reg());
            for (unsigned physical : sources) {
                LiveInterval hold;
                hold.reg = physical;
                hold.segments.push_back({begin, end});
                abiReturnHolds.push_back(hold);
                occupy(physical, abiReturnHolds.back());
                abiReturnSegments.push_back({physical, {begin, end}});
            }
            i = last;
        }
    }

    auto rebuildOccupied = [&](unsigned physical) {
        auto& occupied = physOccupied[physical];
        occupied.clear();
        auto found = physOwners.find(physical);
        if (found == physOwners.end()) return;
        for (const LiveInterval* owner : found->second) {
            for (const LiveSegment& segment : owner->segments) {
                Slot begin = segment.begin;
                Slot end = segment.end;
                auto it = occupied.lower_bound(begin);
                if (it != occupied.begin()) {
                    auto previous = std::prev(it);
                    if (previous->second >= begin) {
                        begin = std::min(begin, previous->first);
                        end = std::max(end, previous->second);
                        occupied.erase(previous);
                        it = occupied.lower_bound(begin);
                    }
                }
                while (it != occupied.end() && it->first <= end) {
                    end = std::max(end, it->second);
                    it = occupied.erase(it);
                }
                occupied.emplace_hint(it, begin, end);
            }
        }
    };

    // Record clobber sites per physical register. An explicit mask applies
    // to its own call; only calls without clobber operands use the ABI default.
    std::unordered_map<unsigned, std::vector<Slot>> clobberSites;
    for (const MachineBasicBlock& block : function.blocks()) {
        for (const MachineInstr& inst : block.instrs()) {
            if (inst.opcode() != MachineInstr::Opcode::Call) continue;
            const Slot slot = LiveSegment::instructionSlot(inst.id());
            bool hasClobbers = false;
            for (const MachineOperand& op : inst.operands()) {
                if (!op.isPhysicalReg() || !op.isDef() || !op.isImplicit()) continue;
                clobberSites[op.reg()].push_back(slot);
                hasClobbers = true;
            }
            if (!hasClobbers) {
                for (unsigned reg : MachineRegisterInfo::kCallClobberedRegisters)
                    clobberSites[reg].push_back(slot);
                for (unsigned reg : MachineRegisterInfo::kFloatCallClobberedRegisters)
                    clobberSites[reg].push_back(slot);
            }
        }
    }

    auto crossesClobber = [&](const LiveInterval& interval, unsigned physical) {
        auto found = clobberSites.find(physical);
        if (found == clobberSites.end()) return false;
        const auto& sites = found->second;
        for (const LiveSegment& segment : interval.segments) {
            auto it = std::upper_bound(sites.begin(), sites.end(), segment.begin);
            if (it != sites.end() && *it + 1 < segment.end) return true;
        }
        return false;
    };

    // 形参集合：它们要从 ABI 参数寄存器搬出来，所以不能占用这些寄存器本身，
    // 否则多个形参的搬移会互相覆盖（arg0 -> rsi 会冲掉 arg1 的入参）。
    std::unordered_set<unsigned> argSet;
    for (unsigned r : function.argumentRegisters()) argSet.insert(r);

    auto satisfiesAbi = [&](const LiveInterval& interval, unsigned physical) {
        if (crossesClobber(interval, physical)) return false;
        if (argSet.count(interval.reg)) {
            if (xmmVirtual.count(interval.reg)) {
                for (unsigned i = 0; i < 8; ++i)
                    if (physical == MachineRegisterInfo::kFloatArgumentRegisters[i]) return false;
            } else {
                for (unsigned i = 0; i < 6; ++i)
                    if (physical == MachineRegisterInfo::kArgumentRegisters[i]) return false;
            }
        }
        return true;
    };

    // A single immediate definition can be regenerated at each use. Keep
    // call arguments on the regular spill path, which can read slots directly.
    std::unordered_map<unsigned, const MachineInstr*> immediateDefs;
    std::unordered_set<unsigned> cannotRematerialize = argSet;
    for (const MachineBasicBlock& block : function.blocks()) {
        for (const MachineInstr& inst : block.instrs()) {
            for (const MachineOperand& op : inst.operands()) {
                if (!op.isVirtualReg()) continue;
                if (op.isDef()) {
                    if (inst.opcode() != MachineInstr::Opcode::Copy ||
                        inst.operands().size() != 2 ||
                        inst.operands()[1].kind() != MachineOperand::Kind::Immediate ||
                        !immediateDefs.emplace(op.reg(), &inst).second)
                        cannotRematerialize.insert(op.reg());
                } else if (inst.opcode() == MachineInstr::Opcode::Call) {
                    cannotRematerialize.insert(op.reg());
                }
            }
        }
    }
    std::unordered_map<unsigned, MachineInstr> rematerialized;
    // 浮点值不能重物化：重物化把立即数写进通用寄存器的中转寄存器，而使用点
    // 需要的是 XMM 寄存器。这类值必须走普通溢出槽，由 Load 装进 XMM 临时寄存器。
    for (unsigned reg : xmmVirtual) cannotRematerialize.insert(reg);
    // 溢出槽延迟分配：先记下哪些虚拟寄存器需要栈槽，全部定下来之后再
    // 按活跃段冲突着色，让生命周期不重叠的值复用同一个槽（等价于 LLVM 的
    // StackSlotColoring）。逐个 allocateStackSlot 会让每个溢出值永久独占
    // 8 字节，是帧尺寸的主要来源。
    std::vector<unsigned> needsSlot;
    auto spill = [&](unsigned reg) {
        auto def = immediateDefs.find(reg);
        if (def != immediateDefs.end() && !cannotRematerialize.count(reg)) {
            rematerialized.emplace(reg, *def->second);
        } else {
            needsSlot.push_back(reg);
        }
    };

    // Copy 的同色偏好（LLVM 的 coalescing hint）。
    // Copy 的同色偏好（LLVM 的 coalescing hint）。
    //
    // 二地址化与 PHI 消除会生成大量 `Copy dst, src`。如果 dst 与 src 落在
    // 不同寄存器，每条都得真的发一条 mov；落在一起就能整条消掉。
    //
    // 做法：记录 dst -> src 的偏好，并把分配顺序改成「先分配被复制的那个」。
    // 只做偏好（best-effort），不做区间合并；偏好不成立时照旧分配，
    // 正确性不依赖它。
    std::unordered_map<unsigned, std::vector<unsigned>> hints;
    auto addHint = [&](unsigned reg, unsigned partner) {
        auto& list = hints[reg];
        if (std::find(list.begin(), list.end(), partner) == list.end()) list.push_back(partner);
    };
    for (const MachineBasicBlock& block : function.blocks())
        for (const MachineInstr& inst : block.instrs()) {
            if (inst.opcode() != MachineInstr::Opcode::Copy || inst.operands().size() != 2)
                continue;
            if (!inst.operands()[0].isVirtualReg() || !inst.operands()[1].isVirtualReg())
                continue;
            const unsigned dst = inst.operands()[0].reg();
            const unsigned src = inst.operands()[1].reg();
            if (dst == src) continue;
            addHint(dst, src);
            addHint(src, dst);
        }

    // 按「复制伙伴先于自身」重排分配顺序，让 hint 在分配时已经可用。
    std::vector<const Candidate*> allocationOrder;
    {
        std::unordered_map<unsigned, const Candidate*> candidateOf;
        for (const Candidate& candidate : order) candidateOf[candidate.interval->reg] = &candidate;
        std::unordered_set<unsigned> emitted, onStack;
        std::function<void(const Candidate*)> emit = [&](const Candidate* candidate) {
            const unsigned reg = candidate->interval->reg;
            if (emitted.count(reg) || onStack.count(reg)) return;
            onStack.insert(reg);
            auto hint = hints.find(reg);
            if (hint != hints.end()) {
                for (unsigned partner : hint->second) {
                    auto found = candidateOf.find(partner);
                    if (found != candidateOf.end()) emit(found->second);
                }
            }
            onStack.erase(reg);
            if (!emitted.insert(reg).second) return;
            allocationOrder.push_back(candidate);
        };
    for (const Candidate& candidate : order) emit(&candidate);
    }

    for (const Candidate* candidate : allocationOrder) {
        const LiveInterval& interval = *candidate->interval;
        unsigned chosen = 0;
        const TargetRegisterClass& rc = xmmVirtual.count(interval.reg) ? xmm : gpr;

        auto hint = hints.find(interval.reg);
        if (hint != hints.end()) {
            for (unsigned partnerReg : hint->second) {
                auto partner = result_.assigned.find(partnerReg);
                if (partner == result_.assigned.end()) continue;
                bool sameClass = false;
                for (unsigned physical : rc.registers())
                    if (physical == partner->second) { sameClass = true; break; }
                if (sameClass && satisfiesAbi(interval, partner->second) &&
                    isFree(partner->second, interval)) {
                    chosen = partner->second;
                    break;
                }
            }
        }

        if (!chosen)
            for (unsigned physical : rc.registers()) {
                if (!satisfiesAbi(interval, physical)) continue;
                if (!isFree(physical, interval)) continue;
                chosen = physical;
                break;
            }
        // 热值分不到寄存器时，挤掉一个权重更低的重叠值。循环归纳变量
        // 往往在长寿命冷值之后才分配，直接溢出就会让热环每轮读写栈。
        if (!chosen) {
            unsigned victim = 0;
            unsigned victimPhys = 0;
            double victimWeight = interval.weight;
            for (unsigned physical : rc.registers()) {
                if (!satisfiesAbi(interval, physical)) continue;
                auto found = physOwners.find(physical);
                if (found == physOwners.end()) continue;
                unsigned blocker = 0;
                unsigned blockers = 0;
                for (const LiveInterval* owner : found->second) {
                    if (!segmentsOverlap(interval, *owner) || canCoalesce(interval, *owner)) continue;
                    blocker = owner->reg;
                    ++blockers;
                    if (blockers > 1) break;
                }
                if (blockers != 1) continue;
                const LiveInterval* owner = liveIntervals_.get(blocker);
                if (!owner || owner->weight >= victimWeight) continue;
                victim = blocker;
                victimPhys = physical;
                victimWeight = owner->weight;
            }
            if (victim) {
                auto found = physOwners.find(victimPhys);
                if (found != physOwners.end()) {
                    auto& owners = found->second;
                    owners.erase(std::remove_if(owners.begin(), owners.end(),
                                                [&](const LiveInterval* owner) {
                                                    return owner->reg == victim;
                                                }),
                                 owners.end());
                }
                result_.assigned.erase(victim);
                rebuildOccupied(victimPhys);
                spill(victim);
                chosen = victimPhys;
            }
        }
        if (chosen) {
            occupy(chosen, interval);
            result_.assigned[interval.reg] = chosen;
        } else {
            spill(interval.reg);
        }
    }

    // 初次分配时，复制的一端可能先拿到与另一端冲突的寄存器。
    // 若两端可以合并，就把尚未定下来的那一端改到对方的寄存器上。
    auto forgetOwner = [&](unsigned physical, unsigned reg) {
        auto found = physOwners.find(physical);
        if (found == physOwners.end()) return;
        auto& owners = found->second;
        owners.erase(std::remove_if(owners.begin(), owners.end(),
                                    [&](const LiveInterval* owner) { return owner->reg == reg; }),
                     owners.end());
    };
    for (unsigned round = 0; round < 4; ++round) {
        bool moved = false;
        for (const CopySite& copy : copySites) {
            auto dst = result_.assigned.find(copy.dst);
            auto src = result_.assigned.find(copy.src);
            if (dst == result_.assigned.end() || src == result_.assigned.end()) continue;
            if (dst->second == src->second) continue;
            const LiveInterval* dstInterval = liveIntervals_.get(copy.dst);
            const LiveInterval* srcInterval = liveIntervals_.get(copy.src);
            if (!dstInterval || !srcInterval || !canCoalesce(*dstInterval, *srcInterval)) continue;
            auto tryRecolor = [&](unsigned moving, const LiveInterval& movingInterval,
                                  unsigned targetPhys) {
                if (!satisfiesAbi(movingInterval, targetPhys)) return false;
                if (!isFree(targetPhys, movingInterval)) return false;
                const unsigned oldPhys = result_.assigned[moving];
                forgetOwner(oldPhys, moving);
                result_.assigned[moving] = targetPhys;
                physOwners[targetPhys].push_back(&movingInterval);
                rebuildOccupied(oldPhys);
                rebuildOccupied(targetPhys);
                return true;
            };
            if (tryRecolor(copy.dst, *dstInterval, src->second) ||
                tryRecolor(copy.src, *srcInterval, dst->second))
                moved = true;
        }
        if (!moved) break;
    }

    // 溢出槽着色。两个溢出值的活跃段不重叠就可以共用同一个槽，
    // 因此帧尺寸取决于「峰值同时溢出数」而不是「溢出值总数」。
    //
    // 注意：这里复用的是溢出槽，不是 GC 根槽。GC 位图按「槽位置」描述
    // 引用（见 document/impl/frame-layout.md），因此根槽不能复用；溢出槽不在
    // 位图里，复用不会让扫描器看到两个不同的值。
    {
        std::sort(needsSlot.begin(), needsSlot.end());
        needsSlot.erase(std::unique(needsSlot.begin(), needsSlot.end()), needsSlot.end());

        auto overlaps = [&](unsigned a, unsigned b) {
            const LiveInterval* left = liveIntervals_.get(a);
            const LiveInterval* right = liveIntervals_.get(b);
            // 没有活跃区间的值不会被读写，但仍给它独立位置，
            // 避免「本来没有区间、后来却出现访存」这类假设失效。
            if (!left || !right) return true;
            if (left->segments.empty() || right->segments.empty()) return false;
            if (left->segments.back().end <= right->segments.front().begin ||
                right->segments.back().end <= left->segments.front().begin)
                return false;
            size_t i = 0, j = 0;
            while (i < left->segments.size() && j < right->segments.size()) {
                const LiveSegment& x = left->segments[i];
                const LiveSegment& y = right->segments[j];
                if (x.begin < y.end && y.begin < x.end) return true;
                if (x.end <= y.begin) ++i;
                else ++j;
            }
            return false;
        };

        // 冲突多的先着色（Welsh–Powell），颜色数接近最优。
        std::unordered_map<unsigned, unsigned> conflictCount;
        for (size_t i = 0; i < needsSlot.size(); ++i)
            for (size_t j = i + 1; j < needsSlot.size(); ++j)
                if (overlaps(needsSlot[i], needsSlot[j])) {
                    ++conflictCount[needsSlot[i]];
                    ++conflictCount[needsSlot[j]];
                }
        std::vector<unsigned> coloringOrder = needsSlot;
        std::stable_sort(coloringOrder.begin(), coloringOrder.end(), [&](unsigned a, unsigned b) {
            const unsigned ca = conflictCount.count(a) ? conflictCount[a] : 0;
            const unsigned cb = conflictCount.count(b) ? conflictCount[b] : 0;
            if (ca != cb) return ca > cb;
            return a < b;
        });

        std::unordered_map<unsigned, unsigned> colorOf;      // reg -> color
        std::unordered_map<unsigned, std::vector<unsigned>> colorMembers;
        for (unsigned reg : coloringOrder) {
            unsigned color = 0;
            for (;; ++color) {
                bool conflict = false;
                auto found = colorMembers.find(color);
                if (found != colorMembers.end())
                    for (unsigned other : found->second)
                        if (overlaps(reg, other)) { conflict = true; break; }
                if (!conflict) break;
            }
            colorOf[reg] = color;
            colorMembers[color].push_back(reg);
        }

        std::unordered_map<unsigned, unsigned> slotOfColor;
        for (const auto& entry : colorOf) {
            auto inserted = slotOfColor.emplace(entry.second, 0u);
            if (inserted.second) {
                bool vectorSlot = false;
                bool wideSlot = false;
                for (unsigned member : colorMembers[entry.second])
                    if (vectorVirtual.count(member)) vectorSlot = true;
                for (unsigned member : colorMembers[entry.second])
                    if (vectorVirtual.count(member) || wideVirtual.count(member))
                        wideSlot = true;
                inserted.first->second = function.allocateStackSlot(
                    vectorSlot ? 16u : 8u, vectorSlot ? 16u : 8u);
                function.markStackSlotGcPrecise(inserted.first->second,
                                                vectorSlot || wideSlot ? 2u : 1u);
            }
            result_.spilled[entry.first] = inserted.first->second;
        }
        result_.spillSlotsBefore = needsSlot.size();
        result_.spillSlotsAfter = slotOfColor.size();
    }

    // 溢出装卸用的中转寄存器。形参搬移和溢出访存共用它。
    const unsigned scratch = gpr.registers().front();

    // 中转寄存器不能被任何虚拟寄存器占用，否则溢出代码插入的 Load/Store
    // 会覆盖一个仍然存活的值（曾经在 7 参数调用里表现为段错误：
    // 读栈传入参用 rax 装卸，恰好覆盖了另一个局部变量的地址）。
    //
    // 分配器会把同一个物理寄存器复用给多个互不重叠的区间，所以这里必须
    // 处理**所有**占用 scratch 的条目，不能只改第一个。
    bool needsScratch = !result_.spilled.empty();
    if (!needsScratch && !rematerialized.empty()) {
        for (const auto& block : function.blocks()) {
            for (const auto& inst : block.instrs()) {
                if (inst.opcode() != MachineInstr::Opcode::Select) continue;
                std::unordered_set<unsigned> operands;
                for (const auto& op : inst.operands())
                    if (op.isVirtualReg() && !op.isDef() && rematerialized.count(op.reg()))
                        operands.insert(op.reg());
                needsScratch |= operands.size() > 2;
            }
        }
    }
    if (needsScratch) {
        std::vector<unsigned> usingScratch;
        usingScratch.reserve(result_.assigned.size());
        for (const auto& entry : result_.assigned)
            if (entry.second == scratch) usingScratch.push_back(entry.first);

        for (unsigned reg : usingScratch) {
            const LiveInterval* interval = liveIntervals_.get(reg);
            unsigned replacement = 0;
            for (unsigned physical : gpr.registers()) {
                if (physical == scratch) continue;
                // 已占用区间的并集里不包含 reg 自己（它原本在 scratch 上），
                // 所以这里不必像以前那样再排除自己一遍。
                if (!interval || !satisfiesAbi(*interval, physical) || !isFree(physical, *interval)) continue;
                replacement = physical;
                break;
            }
            if (replacement) {
                result_.assigned[reg] = replacement;
                if (interval) occupy(replacement, *interval);
            } else if (interval) {
                unsigned victim = 0;
                unsigned victimPhys = 0;
                double victimWeight = interval->weight;
                for (unsigned physical : gpr.registers()) {
                    if (physical == scratch) continue;
                    if (!satisfiesAbi(*interval, physical)) continue;
                    auto found = physOwners.find(physical);
                    if (found == physOwners.end()) continue;
                    unsigned blocker = 0;
                    unsigned blockers = 0;
                    for (const LiveInterval* owner : found->second) {
                        if (!segmentsOverlap(*interval, *owner) || canCoalesce(*interval, *owner)) continue;
                        blocker = owner->reg;
                        ++blockers;
                        if (blockers > 1) break;
                    }
                    if (blockers != 1) continue;
                    const LiveInterval* owner = liveIntervals_.get(blocker);
                    if (!owner || owner->weight >= victimWeight) continue;
                    victim = blocker;
                    victimPhys = physical;
                    victimWeight = owner->weight;
                }
                if (victim) {
                    forgetOwner(victimPhys, victim);
                    rebuildOccupied(victimPhys);
                    result_.assigned.erase(victim);
                    auto victimDef = immediateDefs.find(victim);
                    if (victimDef != immediateDefs.end() && !cannotRematerialize.count(victim)) {
                        rematerialized.emplace(victim, *victimDef->second);
                    } else if (!result_.spilled.count(victim)) {
                        const bool vectorSlot = vectorVirtual.count(victim) != 0;
                        const bool wideSlot = vectorSlot || wideVirtual.count(victim);
                        const unsigned slot = function.allocateStackSlot(
                            vectorSlot ? 16u : 8u, vectorSlot ? 16u : 8u);
                        function.markStackSlotGcPrecise(slot, wideSlot ? 2u : 1u);
                        result_.spilled[victim] = slot;
                        ++result_.spillSlotsAfter;
                    }
                    forgetOwner(scratch, reg);
                    result_.assigned[reg] = victimPhys;
                    occupy(victimPhys, *interval);
                    continue;
                }
                result_.assigned.erase(reg);
                auto def = immediateDefs.find(reg);
                if (def != immediateDefs.end() && !cannotRematerialize.count(reg)) {
                    rematerialized.emplace(reg, *def->second);
                } else if (!result_.spilled.count(reg)) {
                    const bool vectorSlot = vectorVirtual.count(reg) != 0;
                    const bool wideSlot = vectorSlot || wideVirtual.count(reg);
                    const unsigned slot = function.allocateStackSlot(
                        vectorSlot ? 16u : 8u, vectorSlot ? 16u : 8u);
                    function.markStackSlotGcPrecise(slot, wideSlot ? 2u : 1u);
                    result_.spilled[reg] = slot;
                    ++result_.spillSlotsAfter;
                }
            } else {
                // 着色已完成：不能再走 needsSlot 延迟路径，否则会丢掉
                // assigned 又进不了 result_.spilled，留下未解析虚拟寄存器
                // （ChaCha20::xor 等多参数热函数曾因此卡在 verify-register-allocation）。
                result_.assigned.erase(reg);
                auto def = immediateDefs.find(reg);
                if (def != immediateDefs.end() && !cannotRematerialize.count(reg)) {
                    rematerialized.emplace(reg, *def->second);
                } else if (!result_.spilled.count(reg)) {
                    const bool vectorSlot = vectorVirtual.count(reg) != 0;
                    const bool wideSlot = vectorSlot || wideVirtual.count(reg);
                    const unsigned slot = function.allocateStackSlot(
                        vectorSlot ? 16u : 8u, vectorSlot ? 16u : 8u);
                    function.markStackSlotGcPrecise(slot, wideSlot ? 2u : 1u);
                    result_.spilled[reg] = slot;
                    ++result_.spillSlotsAfter;
                }
            }
        }
    }

    // 局部拆分：溢出值在「调用之间」的只读热点区段提留到空闲寄存器。
    // 整块遇 Call 就放弃的旧策略几乎从不生效；按调用切开后，holes 才有用。
    // 栈槽仍是跨边与定义点的权威副本。
    struct LocalSplit {
        Slot first = 0;
        Slot last = 0;
        unsigned uses = 0;
        unsigned physical = 0;
        bool defined = false;
    };
    std::vector<std::unordered_map<unsigned, LocalSplit>> splitBlocks;
    if (!result_.spilled.empty()) {
        splitBlocks.resize(function.blocks().size());
        for (size_t index = 0; index < function.blocks().size(); ++index) {
            const auto& block = function.blocks()[index];
            auto& splits = splitBlocks[index];
            std::unordered_set<unsigned> explicitRegisters;
            std::unordered_map<unsigned, LocalSplit> region;
            auto flushRegion = [&] {
                for (auto& entry : region) {
                    if (entry.second.defined || entry.second.uses < 2) continue;
                    auto& best = splits[entry.first];
                    if (entry.second.uses > best.uses) best = entry.second;
                }
                region.clear();
            };
            for (const auto& inst : block.instrs()) {
                if (inst.opcode() == MachineInstr::Opcode::Call ||
                    inst.opcode() == MachineInstr::Opcode::RawMC) {
                    flushRegion();
                    continue;
                }
                const Slot position = LiveSegment::instructionSlot(inst.id());
                for (const auto& op : inst.operands()) {
                    if (op.isPhysicalReg()) explicitRegisters.insert(op.reg());
                    if (op.isMemory()) explicitRegisters.insert(op.memoryBase());
                    if (!op.isVirtualReg() || !result_.spilled.count(op.reg())) continue;
                    auto& split = region[op.reg()];
                    if (op.isDef()) {
                        split.defined = true;
                    } else if (!split.uses || split.last != position) {
                        if (!split.uses) split.first = position;
                        split.last = position;
                        ++split.uses;
                    }
                }
            }
            flushRegion();
            std::vector<unsigned> candidates;
            for (const auto& entry : splits)
                if (!entry.second.defined && entry.second.uses >= 2)
                    candidates.push_back(entry.first);
            std::sort(candidates.begin(), candidates.end(), [&](unsigned a, unsigned b) {
                if (splits[a].uses != splits[b].uses) return splits[a].uses > splits[b].uses;
                return a < b;
            });
            for (unsigned reg : candidates) {
                auto& split = splits[reg];
                LiveInterval range;
                range.reg = reg;
                range.segments.push_back({split.first, split.last + 1});
                const bool splitFloat = xmmVirtual.count(reg);
                const unsigned* splitClobbered = splitFloat
                    ? MachineRegisterInfo::kFloatCallClobberedRegisters
                    : MachineRegisterInfo::kCallClobberedRegisters;
                const unsigned splitClobberedCount = splitFloat ? 16u : 9u;
                for (unsigned ci = 0; ci < splitClobberedCount; ++ci) {
                    const unsigned physical = splitClobbered[ci];
                    if (physical == scratch || physical == MachineRegisterInfo::kFirstReloadRegister ||
                        physical == MachineRegisterInfo::kSecondReloadRegister ||
                        explicitRegisters.count(physical) || !isFree(physical, range)) continue;
                    split.physical = physical;
                    occupy(physical, range);
                    break;
                }
            }
        }
    }

    // 逐 PC 根图的第一层：在重写操作数之前，记录每个原始指令边界处仍存活的
    // GC 指针 vreg 位于哪个物理寄存器或溢出槽。指令 id 由 LiveIntervals 在
    // 分配前统一编号；后续阶段再把这张表映射到最终 PC 编码。
    {
        struct RootEvent {
            LiveSegment::Slot slot;
            const LiveInterval* interval;
            bool add;
        };
        std::vector<RootEvent> events;
        for (const auto& entry : liveIntervals_.intervals())
            for (const LiveSegment& segment : entry.second.segments) {
                events.push_back({segment.begin, &entry.second, true});
                events.push_back({segment.end, &entry.second, false});
            }
        std::sort(events.begin(), events.end(), [](const RootEvent& a, const RootEvent& b) {
            if (a.slot != b.slot) return a.slot < b.slot;
            return a.add < b.add; // 同一槽先移出结束段，再加入开始段
        });
        std::vector<const LiveInterval*> activeRoots;
        std::unordered_map<unsigned, size_t> activeRootPos;
        activeRoots.reserve(liveIntervals_.intervals().size());
        activeRootPos.reserve(liveIntervals_.intervals().size());
        size_t nextEvent = 0;
        auto applyEventsThrough = [&](LiveSegment::Slot slot) {
            while (nextEvent < events.size() && events[nextEvent].slot <= slot) {
                const RootEvent& event = events[nextEvent++];
                if (event.add) {
                    if (!activeRootPos.count(event.interval->reg)) {
                        activeRootPos.emplace(event.interval->reg, activeRoots.size());
                        activeRoots.push_back(event.interval);
                    }
                    continue;
                }
                auto found = activeRootPos.find(event.interval->reg);
                if (found == activeRootPos.end()) continue;
                const size_t pos = found->second;
                const LiveInterval* last = activeRoots.back();
                activeRoots[pos] = last;
                activeRoots.pop_back();
                if (last != event.interval)
                    activeRootPos[last->reg] = pos;
                activeRootPos.erase(found);
            }
        };

        std::unordered_set<unsigned> gprSet;
        for (unsigned physical : gpr.registers()) gprSet.insert(physical);
        std::vector<MachineFunction::GcRootPoint> points;
        points.reserve(function.blocks().size() * 8);
        const bool hasPointerRegs = !function.gcPointerRegs().empty();
        const bool hasAggregateRoots = function.hasGcAggregateValues();
        for (MachineBasicBlock& block : function.blocks()) {
            for (MachineInstr& inst : block.instrs()) {
                if (!inst.hasGcPoint()) continue;
                const LiveSegment::Slot before =
                    LiveSegment::instructionSlot(inst.id()) - 1;
                applyEventsThrough(before);
                MachineFunction::GcRootPoint point;
                point.gcPointId = inst.gcPointId();
                for (const LiveInterval* interval : activeRoots) {
                    const unsigned reg = interval->reg;
                    auto spilled = result_.spilled.find(reg);
                    auto assigned = result_.assigned.find(reg);
                    // var/string/按值聚合的字段可能以普通 i64 或宽 vreg 溢出，
                    // 仅按 AS1 指针 vreg 记录会漏掉这些条件载荷。对这类函数：
                    // - 把根点上所有仍存活的已分配 GPR 都写进逐 PC 寄存器根；
                    // - 宽 vreg 落在 GPR 时该点无法确定两个字的位置，标 allGpr；
                    // - 所有仍存活的溢出 vreg 都写进逐 PC 溢出槽表。
                    if (hasAggregateRoots) {
                        if (assigned != result_.assigned.end() &&
                            gprSet.count(assigned->second)) {
                            point.registers.push_back(assigned->second);
                            if (wideVirtual.count(reg)) point.allGpr = true;
                        }
                        if (spilled != result_.spilled.end())
                            point.stackSlots.push_back(spilled->second);
                    }
                    if (hasPointerRegs && function.gcPointerRegs().count(reg)) {
                        if (spilled != result_.spilled.end())
                            point.stackSlots.push_back(spilled->second);
                        else if (assigned != result_.assigned.end())
                            point.registers.push_back(assigned->second);
                    }
                }
                std::sort(point.registers.begin(), point.registers.end());
                point.registers.erase(
                    std::unique(point.registers.begin(), point.registers.end()),
                    point.registers.end());
                std::sort(point.stackSlots.begin(), point.stackSlots.end());
                point.stackSlots.erase(
                    std::unique(point.stackSlots.begin(), point.stackSlots.end()),
                    point.stackSlots.end());
                // 空根点也保留：它们定义“这里可以异步停靠”，运行时用空掩码。
                points.push_back(std::move(point));
            }
        }
        function.setGcRootPoints(std::move(points));
    }

    // 第二步：把已分配的操作数直接换成物理寄存器。
    // 溢出的先只记录，稍后统一插访存。
    for (MachineBasicBlock& block : function.blocks()) {
        for (MachineInstr& inst : block.instrs()) {
            for (MachineOperand& op : inst.operands()) {
                if (op.isVirtualReg()) {
                    auto assigned = result_.assigned.find(op.reg());
                    if (assigned != result_.assigned.end()) op.setReg(assigned->second);
                } else if (op.isMemory() &&
                           MachineOperand::isVirtualRegister(op.memoryBase())) {
                    auto assigned = result_.assigned.find(op.memoryBase());
                    if (assigned != result_.assigned.end())
                        op = MachineOperand::memory(assigned->second, op.memoryDisp());
                }
            }
        }
    }

    // 参数溢出：参数由 ABI 直接放进参数寄存器，机器 IR 里没有定义指令，
    // 所以入口块序言必须把它们存进各自的栈槽，否则后续 Load 读到未初始化内存。
    //
    // 参数顺序由 MachineFunction 记录（IRTranslator 按声明顺序登记）。
    // 只有前 6 个在寄存器里；第 7 个及以后由调用者放在栈上，需要读取
    // 调用者栈帧的参数保存区，尚未接入，这里明确报错。
    if (!function.blocks().empty()) {
        const std::vector<unsigned>& args = function.argumentRegisters();
        std::vector<MachineInstr> prologue;
        unsigned gprIndex = 0;
        unsigned xmmIndex = 0;
        unsigned stackIndex = 0;
        for (size_t i = 0; i < args.size(); ++i) {
            // 形参即使后来被二地址改写重新定义，入口仍要从 ABI 寄存器搬入。
            // 跳过有定义的形参会漏搬，还会让后续形参对错 ABI 寄存器。
            const bool isFloat = function.argumentIsFloat(i);
            const unsigned width = function.argumentWidth(i);
            auto assigned = result_.assigned.find(args[i]);
            if (isFloat) {
                if (xmmIndex < 8) {
                    const unsigned abi = MachineRegisterInfo::kFloatArgumentRegisters[xmmIndex++];
                    if (assigned != result_.assigned.end()) {
                        if (assigned->second != abi) {
                            MachineInstr mov(MachineInstr::Opcode::Copy, width);
                            MachineOperand dst = MachineOperand::reg(assigned->second).setDef().setFloat();
                            mov.addOperand(dst);
                            mov.addOperand(MachineOperand::reg(abi).setFloat().setValueWidth(width));
                            prologue.push_back(mov);
                        }
                    } else {
                        // 形参被溢出：ABI 寄存器里的值必须落进它自己的栈槽，
                        // 否则后续 Load 读到未初始化内存。
                        auto spill = result_.spilled.find(args[i]);
                        if (spill != result_.spilled.end()) {
                            MachineInstr store(MachineInstr::Opcode::Store, width);
                            store.addOperand(MachineOperand::reg(abi).setFloat().setValueWidth(width));
                            store.addOperand(MachineOperand::frameIndex(spill->second));
                            prologue.push_back(store);
                            result_.spillStores++;
                        }
                    }
                } else {
                    const int64_t offset = 16 + 8 * static_cast<int64_t>(stackIndex++);
                    if (assigned != result_.assigned.end()) {
                        MachineInstr load(MachineInstr::Opcode::Load, width);
                        load.addOperand(MachineOperand::reg(assigned->second).setDef().setFloat());
                        load.addOperand(MachineOperand::incomingStackArg(offset));
                        prologue.push_back(load);
                    } else {
                        auto spill = result_.spilled.find(args[i]);
                        if (spill == result_.spilled.end()) continue;
                        MachineInstr load(MachineInstr::Opcode::Load, width);
                        load.addOperand(MachineOperand::reg(MachineRegisterInfo::PHYS_XMM15).setDef().setFloat());
                        load.addOperand(MachineOperand::incomingStackArg(offset));
                        prologue.push_back(load);
                        MachineInstr store(MachineInstr::Opcode::Store, width);
                        store.addOperand(MachineOperand::reg(MachineRegisterInfo::PHYS_XMM15).setFloat());
                        store.addOperand(MachineOperand::frameIndex(spill->second));
                        prologue.push_back(store);
                        result_.spillStores++;
                    }
                }
                continue;
            }

            if (gprIndex < 6) {
                const unsigned abi = MachineRegisterInfo::kArgumentRegisters[gprIndex++];
                if (assigned != result_.assigned.end()) {
                    if (assigned->second != abi) {
                        MachineInstr mov(MachineInstr::Opcode::Copy, width);
                        mov.addOperand(MachineOperand::reg(assigned->second).setDef());
                        mov.addOperand(MachineOperand::reg(abi).setValueWidth(width));
                        prologue.push_back(mov);
                    }
                    continue;
                }
                auto spill = result_.spilled.find(args[i]);
                if (spill == result_.spilled.end()) continue;
                MachineInstr store(MachineInstr::Opcode::Store, width);
                store.addOperand(MachineOperand::reg(abi));
                store.addOperand(MachineOperand::frameIndex(spill->second));
                prologue.push_back(store);
                result_.spillStores++;
                continue;
            }

            const int64_t offset = 16 + 8 * static_cast<int64_t>(stackIndex++);
            if (assigned != result_.assigned.end()) {
                MachineInstr load(MachineInstr::Opcode::Load, width);
                load.addOperand(MachineOperand::reg(assigned->second).setDef());
                load.addOperand(MachineOperand::incomingStackArg(offset));
                prologue.push_back(load);
            } else {
                auto spill = result_.spilled.find(args[i]);
                if (spill == result_.spilled.end()) continue;
                MachineInstr load(MachineInstr::Opcode::Load, width);
                load.addOperand(MachineOperand::reg(scratch).setDef());
                load.addOperand(MachineOperand::incomingStackArg(offset));
                prologue.push_back(load);
                MachineInstr store(MachineInstr::Opcode::Store, width);
                store.addOperand(MachineOperand::reg(scratch));
                store.addOperand(MachineOperand::frameIndex(spill->second));
                prologue.push_back(store);
                result_.spillStores++;
            }
        }
        if (!prologue.empty()) {
            auto& instrs = function.blocks().front().instrs();
            instrs.insert(instrs.begin(), prologue.begin(), prologue.end());
        }
    }

    // 形参溢出按实参位宽落栈（i1 只写 1 字节）。重装必须用同一位宽并零扩展，
    // 否则会把槽里未写过的高位当成真值。
    std::unordered_map<unsigned, unsigned> spillWidth;
    for (size_t i = 0; i < function.argumentRegisters().size(); ++i) {
        const unsigned reg = function.argumentRegisters()[i];
        if (!result_.spilled.count(reg)) continue;
        const unsigned width = function.argumentWidth(i);
        spillWidth[reg] = width ? width : 64u;
    }
    for (const auto& block : function.blocks()) {
        for (const auto& inst : block.instrs()) {
            for (const auto& op : inst.operands()) {
                if (!op.isVirtualReg() || !op.isDef() || !result_.spilled.count(op.reg()))
                    continue;
                if (op.isVector() || op.valueWidth() == 128)
                    spillWidth[op.reg()] = 128;
                else if (op.valueWidth() && !spillWidth.count(op.reg()))
                    spillWidth[op.reg()] = op.valueWidth();
            }
        }
    }
    auto spilledWidth = [&](unsigned reg) -> unsigned {
        auto it = spillWidth.find(reg);
        if (it != spillWidth.end()) return it->second;
        return vectorVirtual.count(reg) ? 128u : 64u;
    };

    // 第三步：为溢出的虚拟寄存器插入真实的访存。
    //
    // 关键点：
    //   - 指令的**第一个定义**处插 Store（把寄存器里的结果落栈）；
    //   - 每个**使用**之前插 Load（把值装回临时寄存器，并把这个使用换成临时寄存器）；
    //   - 定义处还要把该操作数换成一个临时寄存器，否则写不进去。
    //
    // 临时寄存器用「段寄存器类之外」的编号会与已分配冲突，所以这里给每个
    // 溢出值固定分配一个通用寄存器作为装卸中转。当前每函数最多同时溢出
    // 少量值；中转寄存器在所有溢出点上复用同一个，靠指令顺序保证不冲突
    // （Load 紧接在对应使用之前，Store 紧接在定义之后）。
    if (result_.spilled.empty() && rematerialized.empty())
        return true;

    // A reload can stay resident across a straight-line CFG edge. At joins,
    // backedges and other entries there may be a different register state.
    const size_t blockCount = function.blocks().size();
    std::vector<size_t> predecessorCount(blockCount);
    for (const auto& block : function.blocks())
        for (size_t successor : block.successors())
            if (successor < blockCount) ++predecessorCount[successor];

    unsigned resident[2] = {};
    // 物理寄存器占用只跟分配结果有关，不必在每个块里重扫全部虚拟区间。
    std::unordered_map<unsigned, std::vector<LiveSegment>> physicalLive;
    for (const auto& entry : result_.assigned) {
        const LiveInterval* interval = liveIntervals_.get(entry.first);
        if (!interval) continue;
        auto& segments = physicalLive[entry.second];
        segments.insert(segments.end(), interval->segments.begin(), interval->segments.end());
    }
    for (auto& entry : physicalLive) {
        auto& segments = entry.second;
        std::sort(segments.begin(), segments.end(),
                  [](const LiveSegment& left, const LiveSegment& right) {
                      return left.begin < right.begin;
                  });
        size_t count = 0;
        for (const LiveSegment segment : segments) {
            if (count != 0 && segment.begin <= segments[count - 1].end)
                segments[count - 1].end = std::max(segments[count - 1].end, segment.end);
            else
                segments[count++] = segment;
        }
        segments.resize(count);
    }
    for (const auto& reserved : abiReturnSegments) {
        auto& segments = physicalLive[reserved.first];
        segments.push_back(reserved.second);
    }
    for (auto& entry : physicalLive) {
        auto& segments = entry.second;
        std::sort(segments.begin(), segments.end(),
                  [](const LiveSegment& left, const LiveSegment& right) {
                      return left.begin < right.begin;
                  });
        size_t count = 0;
        for (const LiveSegment segment : segments) {
            if (count != 0 && segment.begin <= segments[count - 1].end)
                segments[count - 1].end = std::max(segments[count - 1].end, segment.end);
            else
                segments[count++] = segment;
        }
        segments.resize(count);
    }
    for (size_t index = 0; index < blockCount; ++index) {
        auto& block = function.blocks()[index];
        if (index == 0 || predecessorCount[index] != 1 ||
            std::find(function.blocks()[index - 1].successors().begin(),
                      function.blocks()[index - 1].successors().end(), index) ==
                function.blocks()[index - 1].successors().end()) {
            resident[0] = resident[1] = 0;
        }
        std::vector<MachineInstr> rebuilt;
        rebuilt.reserve(block.instrs().size() * 2);

        const unsigned reloadRegs[] = {MachineRegisterInfo::kFirstReloadRegister,
                                       MachineRegisterInfo::kSecondReloadRegister};
        const unsigned floatReloadRegs[] = {MachineRegisterInfo::kFloatFirstReloadRegister,
                                            MachineRegisterInfo::kFloatSecondReloadRegister};

        // 一条指令同时有多个溢出输入时，每多一个就需要一个中转寄存器。前两个
        // 用保留的 R10/R11（XMM14/15），超出的按活跃区间动态挑一个在该指令
        // 点空闲的物理寄存器。早期实现硬限两个并在第三个时报错，等于拒绝
        // 合法程序；动态挑选把上限抬到「该点确实空闲的寄存器数」。
        //
        // 判据用 LiveIntervals：一个物理寄存器在槽 s 空闲 ⟺ 没有已分配区间
        // 覆盖 s。这样哪怕寄存器在全函数范围内被用过，只要不覆盖这一条指令
        // 就可以安全借用（Load 紧贴在指令前、指令读完后立即失效）。
        auto physicallyFreeAt = [&](unsigned physical, LiveSegment::Slot position) {
            auto found = physicalLive.find(physical);
            if (found == physicalLive.end()) return true;
            const auto& segments = found->second;
            auto it = std::upper_bound(segments.begin(), segments.end(), position,
                                       [](LiveSegment::Slot slot, const LiveSegment& segment) {
                                           return slot < segment.begin;
                                       });
            if (it == segments.begin()) return true;
            --it;
            return !(it->begin <= position && position < it->end);
        };

        for (const MachineInstr& inst : block.instrs()) {
            if (!inst.operands().empty() && inst.operands()[0].isVirtualReg() &&
                inst.operands()[0].isDef() && rematerialized.count(inst.operands()[0].reg()))
                continue;
            // 先处理使用：每个溢出值在使用前 Load 到中转寄存器。
            //
            // 必须排除 def 操作数：一个 spilled 值既可能出现在 def 位置也可能
            // 出现在 use 位置，把 def 当作 use 处理会把它的 def 标记覆盖掉，
            // 结果就是存储指令一条也插不出来（定义直接丢了）。
            std::vector<size_t> spilledUses;
            std::vector<size_t> spilledBases;
            for (size_t i = 0; i < inst.operands().size(); ++i) {
                const MachineOperand& op = inst.operands()[i];
                if (op.isMemory() && MachineOperand::isVirtualRegister(op.memoryBase()) &&
                    (result_.spilled.count(op.memoryBase()) ||
                     rematerialized.count(op.memoryBase())))
                    spilledBases.push_back(i);
                if (!op.isVirtualReg() || op.isDef()) continue;
                if (result_.spilled.count(op.reg()) || rematerialized.count(op.reg()))
                    spilledUses.push_back(i);
            }

            // 同一个值在同一条指令里被多次使用只 Load 一次。
            const bool isCall = inst.opcode() == MachineInstr::Opcode::Call;
            std::unordered_map<unsigned, unsigned> loaded;
            size_t scratchCount = 0;
            for (size_t operandIndex : spilledUses) {
                const MachineOperand& op = inst.operands()[operandIndex];
                if (isCall && operandIndex >= 2) continue;
                if (!loaded.count(op.reg())) {
                    if (!splitBlocks.empty()) {
                        const auto& splits = splitBlocks[index];
                        const auto found = splits.find(op.reg());
                        if (found != splits.end() && found->second.physical) {
                            const auto& split = found->second;
                            const Slot position = LiveSegment::instructionSlot(inst.id());
                            // 一块里只保留使用次数最多的那一段。段外的使用、以及
                            // 中间隔了 Call 之后的使用，都不能再假定拆分寄存器里
                            // 还是这个值：调用会毁掉 caller-saved，后面的指令也会
                            // 把同一物理寄存器派给别的地址。
                            if (position >= split.first && position <= split.last) {
                                if (split.first == position) {
                                    MachineInstr load(MachineInstr::Opcode::Load, spilledWidth(op.reg()));
                                    MachineOperand splitDest = MachineOperand::reg(split.physical).setDef();
                                    if (vectorVirtual.count(op.reg())) splitDest.setVector();
                                    else if (xmmVirtual.count(op.reg())) splitDest.setFloat();
                                    load.addOperand(splitDest);
                                    load.addOperand(MachineOperand::frameIndex(result_.spilled.at(op.reg())));
                                    rebuilt.push_back(std::move(load));
                                    ++result_.spillLoads;
                                }
                                loaded.emplace(op.reg(), split.physical);
                                continue;
                            }
                        }
                    }
                    const size_t slot = scratchCount++;
                    const bool selectSlot = slot == 2 && inst.opcode() == MachineInstr::Opcode::Select;
                    const bool floatValue = xmmVirtual.count(op.reg());
                    unsigned reload = 0;
                    if (slot < 2 || selectSlot) {
                        reload = selectSlot ? scratch
                            : (floatValue ? floatReloadRegs[slot] : reloadRegs[slot]);
                    } else {
                        // 超出保留的中转寄存器：挑一个在该指令点空闲的物理寄存器。
                        // 必须排除本指令已经用到的寄存器，否则会把同一指令的
                        // 另一个操作数冲掉。
                        std::unordered_set<unsigned> inUse;
                        for (const MachineOperand& other : inst.operands()) {
                            if (other.isPhysicalReg()) inUse.insert(other.reg());
                            if (other.isMemory() &&
                                MachineOperand::isPhysicalRegister(other.memoryBase()))
                                inUse.insert(other.memoryBase());
                        }
                        for (const auto& entry : loaded) inUse.insert(entry.second);
                        const unsigned firstReload = MachineRegisterInfo::kFirstReloadRegister;
                        const unsigned secondReload = MachineRegisterInfo::kSecondReloadRegister;
                        if (!floatValue) {
                            inUse.insert(firstReload);
                            inUse.insert(secondReload);
                        }
                        inUse.insert(MachineRegisterInfo::PHYS_RSP);
                        inUse.insert(MachineRegisterInfo::PHYS_RBP);
                        const LiveSegment::Slot position = LiveSegment::instructionSlot(inst.id());
                        for (unsigned candidate : (floatValue ? xmm : gpr).registers()) {
                            if (inUse.count(candidate)) continue;
                            if (!physicallyFreeAt(candidate, position)) continue;
                            reload = candidate;
                            break;
                        }
                        if (!reload) {
                            error = "寄存器分配: 指令的溢出输入超出可用中转寄存器";
                            return false;
                        }
                    }
                    if (!selectSlot && slot < 2) {
                        if (resident[slot] == op.reg()) {
                            loaded.emplace(op.reg(), reload);
                            continue;
                        }
                        resident[slot] = op.reg();
                    }
                    auto constant = rematerialized.find(op.reg());
                    if (constant != rematerialized.end()) {
                        MachineInstr materialize = constant->second;
                        materialize.operands()[0].setReg(reload);
                        rebuilt.push_back(std::move(materialize));
                    } else {
                        MachineInstr load(MachineInstr::Opcode::Load, spilledWidth(op.reg()));
                        MachineOperand dest = MachineOperand::reg(reload);
                        dest.setDef();
                        if (vectorVirtual.count(op.reg())) dest.setVector();
                        else if (floatValue) dest.setFloat();
                        load.addOperand(dest);
                        load.addOperand(MachineOperand::frameIndex(result_.spilled.at(op.reg())));
                        rebuilt.push_back(std::move(load));
                        loaded[op.reg()] = reload;
                        result_.spillLoads++;
                    }
                    if (!floatValue) loaded[op.reg()] = reload;
                }
            }

            for (size_t operandIndex : spilledBases) {
                const unsigned base = inst.operands()[operandIndex].memoryBase();
                if (loaded.count(base)) continue;
                const size_t slot = scratchCount++;
                unsigned reload = 0;
                if (slot < 2) {
                    reload = reloadRegs[slot];
                } else {
                    std::unordered_set<unsigned> inUse;
                    for (const MachineOperand& other : inst.operands()) {
                        if (other.isPhysicalReg()) inUse.insert(other.reg());
                        if (other.isMemory() &&
                            MachineOperand::isPhysicalRegister(other.memoryBase()))
                            inUse.insert(other.memoryBase());
                    }
                    for (const auto& entry : loaded) inUse.insert(entry.second);
                    inUse.insert(reloadRegs[0]);
                    inUse.insert(reloadRegs[1]);
                    inUse.insert(MachineRegisterInfo::PHYS_RSP);
                    inUse.insert(MachineRegisterInfo::PHYS_RBP);
                    const LiveSegment::Slot position = LiveSegment::instructionSlot(inst.id());
                    for (unsigned candidate : gpr.registers()) {
                        if (inUse.count(candidate)) continue;
                        if (!physicallyFreeAt(candidate, position)) continue;
                        reload = candidate;
                        break;
                    }
                    if (!reload) {
                        error = "寄存器分配: 指令的溢出地址超出可用中转寄存器";
                        return false;
                    }
                }
                if (slot < 2) resident[slot] = base;
                auto constant = rematerialized.find(base);
                if (constant != rematerialized.end()) {
                    MachineInstr materialize = constant->second;
                    materialize.operands()[0].setReg(reload);
                    rebuilt.push_back(std::move(materialize));
                } else {
                    MachineInstr load(MachineInstr::Opcode::Load, spilledWidth(base));
                    MachineOperand dest = MachineOperand::reg(reload);
                    dest.setDef();
                    load.addOperand(dest);
                    load.addOperand(MachineOperand::frameIndex(result_.spilled.at(base)));
                    rebuilt.push_back(std::move(load));
                    result_.spillLoads++;
                }
                loaded[base] = reload;
            }

            MachineInstr copy = inst;
            for (size_t index : spilledBases) {
                const MachineOperand& op = inst.operands()[index];
                copy.operands()[index] =
                    MachineOperand::memory(loaded.at(op.memoryBase()), op.memoryDisp());
            }
            for (size_t index : spilledUses) {
                const MachineOperand& op = inst.operands()[index];
                if (isCall && index >= 2)
                    copy.operands()[index] = MachineOperand::frameIndex(result_.spilled.at(op.reg()));
                else
                    copy.operands()[index].setReg(loaded.at(op.reg()));
            }

            // 定义：把结果先写进中转寄存器，指令之后再把中转寄存器落栈。
            //
            // 必须在改操作数**之前**从原始指令里取出被定义的值：
            // 改完之后它已经不是虚拟寄存器，再找就找不到了。
            std::vector<unsigned> spilledDefs;
            for (size_t i = 0; i < inst.operands().size(); ++i) {
                const MachineOperand& op = inst.operands()[i];
                if (!op.isVirtualReg() || !op.isDef()) continue;
                if (!result_.spilled.count(op.reg())) continue;
                spilledDefs.push_back(op.reg());
            }
            // 定义操作数按位置对应：spilledDefs 记录的是**原始**指令里
            // 哪些位置是溢出值的定义，copy 与原始指令的操作数顺序一致。
            {
                size_t defOrdinal = 0;
                for (size_t i = 0; i < copy.operands().size(); ++i) {
                    MachineOperand& op = copy.operands()[i];
                    if (!op.isDef()) continue;
                    // 找出这个位置在原始指令里是否是溢出的虚拟寄存器。
                    if (i < inst.operands().size() &&
                        inst.operands()[i].isVirtualReg() &&
                        result_.spilled.count(inst.operands()[i].reg())) {
                        op.setReg(xmmVirtual.count(inst.operands()[i].reg())
                            ? MachineRegisterInfo::PHYS_XMM15 : scratch);
                    }
                    ++defOrdinal;
                }
                (void)defOrdinal;
            }

            using Op = MachineInstr::Opcode;
            const Op opcode = inst.opcode();
            const bool clobbersSecondReload = opcode == Op::UDiv || opcode == Op::SDiv ||
                opcode == Op::URem || opcode == Op::SRem ||
                opcode == Op::Shl || opcode == Op::LShr || opcode == Op::AShr ||
                opcode == Op::Rotr || opcode == Op::Rotl;
            for (size_t slot = 0; slot < 2; ++slot) {
                if ((slot == 1 && clobbersSecondReload) || isCall || opcode == Op::RawMC || opcode == Op::Switch) {
                    resident[slot] = 0;
                    continue;
                }
                for (const MachineOperand& op : inst.operands())
                    if (op.isReg() && op.isDef() &&
                        (op.reg() == resident[slot] || op.reg() == reloadRegs[slot]))
                        resident[slot] = 0;
            }

            rebuilt.push_back(copy);

            for (unsigned reg : spilledDefs) {
                MachineInstr store(MachineInstr::Opcode::Store, spilledWidth(reg));
                if (vectorVirtual.count(reg)) {
                    store.addOperand(MachineOperand::reg(MachineRegisterInfo::PHYS_XMM15).setVector());
                } else if (xmmVirtual.count(reg)) {
                    store.addOperand(MachineOperand::reg(MachineRegisterInfo::PHYS_XMM15).setFloat());
                } else {
                    store.addOperand(MachineOperand::reg(scratch));
                }
                store.addOperand(MachineOperand::frameIndex(result_.spilled[reg]));
                rebuilt.push_back(store);
                result_.spillStores++;
            }
        }

        block.instrs() = std::move(rebuilt);
    }

    return true;
}

} // namespace backend

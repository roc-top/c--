#include "RegAllocGreedy.h"

#include "MachineFunction.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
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
    for (const auto& block : function.blocks()) {
        for (const auto& inst : block.instrs()) {
            for (const auto& op : inst.operands()) {
                if (op.isVirtualReg() && op.isFloat()) xmmVirtual.insert(op.reg());
            }
        }
    }
    using Slot = LiveSegment::Slot;
    // Each physical register has an ordered union of non-overlapping segments.
    std::unordered_map<unsigned, std::map<Slot, Slot>> physOccupied;

    auto isFree = [&](unsigned physical, const LiveInterval& interval) {
        auto found = physOccupied.find(physical);
        if (found == physOccupied.end()) return true;
        const auto& occupied = found->second;
        for (const LiveSegment& segment : interval.segments) {
            auto it = occupied.lower_bound(segment.end);
            if (it != occupied.begin() && std::prev(it)->second > segment.begin) return false;
        }
        return true;
    };

    auto occupy = [&](unsigned physical, const LiveInterval& interval) {
        auto& occupied = physOccupied[physical];
        for (const LiveSegment& segment : interval.segments) {
            Slot begin = segment.begin;
            Slot end = segment.end;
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
    std::unordered_map<unsigned, unsigned> hints;   // dst -> src
    for (const MachineBasicBlock& block : function.blocks())
        for (const MachineInstr& inst : block.instrs()) {
            if (inst.opcode() != MachineInstr::Opcode::Copy || inst.operands().size() != 2)
                continue;
            if (!inst.operands()[0].isVirtualReg() || !inst.operands()[1].isVirtualReg())
                continue;
            const unsigned dst = inst.operands()[0].reg();
            const unsigned src = inst.operands()[1].reg();
            if (dst != src) hints.emplace(dst, src);
        }

    // 按「源先于目的」重排分配顺序，让 hint 在目的分配时已经可用。
    std::vector<const Candidate*> allocationOrder;
    {
        std::unordered_set<unsigned> emitted, onStack;
        std::function<void(const Candidate*)> emit = [&](const Candidate* candidate) {
            const unsigned reg = candidate->interval->reg;
            if (emitted.count(reg) || onStack.count(reg)) return;
            onStack.insert(reg);
            auto hint = hints.find(reg);
            if (hint != hints.end()) {
                for (const Candidate& other : order)
                    if (other.interval->reg == hint->second) { emit(&other); break; }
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
            auto partner = result_.assigned.find(hint->second);
            if (partner != result_.assigned.end() &&
                satisfiesAbi(interval, partner->second) &&
                isFree(partner->second, interval))
                chosen = partner->second;
        }

        if (!chosen)
            for (unsigned physical : rc.registers()) {
                if (!satisfiesAbi(interval, physical)) continue;
                if (!isFree(physical, interval)) continue;
                chosen = physical;
                break;
            }
        if (chosen) {
            occupy(chosen, interval);
            result_.assigned[interval.reg] = chosen;
        } else {
            spill(interval.reg);
        }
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
            for (const LiveSegment& x : left->segments)
                for (const LiveSegment& y : right->segments)
                    if (x.begin < y.end && y.begin < x.end) return true;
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
            if (inserted.second)
                inserted.first->second = function.allocateStackSlot(8);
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
            } else {
                // 着色已完成：不能再走 needsSlot 延迟路径，否则会丢掉
                // assigned 又进不了 result_.spilled，留下未解析虚拟寄存器
                // （ChaCha20::xor 等多参数热函数曾因此卡在 verify-register-allocation）。
                result_.assigned.erase(reg);
                auto def = immediateDefs.find(reg);
                if (def != immediateDefs.end() && !cannotRematerialize.count(reg)) {
                    rematerialized.emplace(reg, *def->second);
                } else if (!result_.spilled.count(reg)) {
                    result_.spilled[reg] = function.allocateStackSlot(8);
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

    // 哪些虚拟寄存器有定义指令。必须在改写操作数**之前**统计：
    // 改写之后所有虚拟寄存器都变成物理寄存器，就再也分不出
    // 「指令定义的值」和「ABI 传入的参数」了。
    std::unordered_map<unsigned, bool> hasDef;
    for (const MachineBasicBlock& block : function.blocks())
        for (const MachineInstr& inst : block.instrs())
            for (const MachineOperand& op : inst.operands())
                if (op.isVirtualReg() && op.isDef()) hasDef[op.reg()] = true;

    // 第二步：把已分配的操作数直接换成物理寄存器。
    // 溢出的先只记录，稍后统一插访存。
    for (MachineBasicBlock& block : function.blocks()) {
        for (MachineInstr& inst : block.instrs()) {
            for (MachineOperand& op : inst.operands()) {
                if (!op.isVirtualReg()) continue;
                auto assigned = result_.assigned.find(op.reg());
                if (assigned != result_.assigned.end()) op.setReg(assigned->second);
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
            if (hasDef.count(args[i])) continue;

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
        std::unordered_map<unsigned, std::vector<LiveSegment>> physicalLive;
        for (const auto& entry : result_.assigned) {
            const LiveInterval* interval = liveIntervals_.get(entry.first);
            if (!interval) continue;
            auto& segments = physicalLive[entry.second];
            segments.insert(segments.end(), interval->segments.begin(), interval->segments.end());
        }
        auto physicallyFreeAt = [&](unsigned physical, LiveSegment::Slot position) {
            auto found = physicalLive.find(physical);
            if (found == physicalLive.end()) return true;
            for (const LiveSegment& segment : found->second)
                if (segment.begin <= position && position < segment.end) return false;
            return true;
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
            for (size_t i = 0; i < inst.operands().size(); ++i) {
                const MachineOperand& op = inst.operands()[i];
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
                            if (split.first == LiveSegment::instructionSlot(inst.id())) {
                                MachineInstr load(MachineInstr::Opcode::Load, 64);
                                load.addOperand(MachineOperand::reg(split.physical).setDef());
                                load.addOperand(MachineOperand::frameIndex(result_.spilled.at(op.reg())));
                                rebuilt.push_back(std::move(load));
                                ++result_.spillLoads;
                            }
                            loaded.emplace(op.reg(), split.physical);
                            continue;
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
                        for (const MachineOperand& other : inst.operands())
                            if (other.isPhysicalReg()) inUse.insert(other.reg());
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
                        MachineInstr load(MachineInstr::Opcode::Load, 64);
                        MachineOperand dest = MachineOperand::reg(reload);
                        dest.setDef();
                        if (floatValue) dest.setFloat();
                        load.addOperand(dest);
                        load.addOperand(MachineOperand::frameIndex(result_.spilled.at(op.reg())));
                        rebuilt.push_back(std::move(load));
                        loaded[op.reg()] = reload;
                        result_.spillLoads++;
                    }
                    if (!floatValue) loaded[op.reg()] = reload;
                }
            }

            MachineInstr copy = inst;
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
                MachineInstr store(MachineInstr::Opcode::Store, 64);
                if (xmmVirtual.count(reg)) {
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

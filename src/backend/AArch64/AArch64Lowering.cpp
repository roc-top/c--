#include "../CodeGen/LiveIntervals.h"
#include "../CodeGen/MachineFunction.h"
#include "AArch64TargetMachine.h"
#include <algorithm>
#include <array>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace backend {
namespace aarch64 {
namespace {
using Op = MachineInstr::Opcode;
using MO = MachineOperand;

// 两个独立参数库。位置在寄存器分配前固定，出参区仅记录字节偏移。
struct Arguments {
    unsigned gp = 0, fp = 0, bytes = 0;
    MO next(bool floating, unsigned bits, bool darwin, bool incoming) {
        unsigned& n = floating ? fp : gp;
        if (n < 8)
            return MO::reg((floating ? V : X) + n++);
        unsigned size = darwin ? std::max(1u, bits / 8) : 8;
        bytes = (bytes + size - 1) & -size;
        auto location = incoming ? MO::incomingStackArg(16 + bytes) : MO::outgoingArg(bytes);
        bytes += size;
        return location;
    }
};

MachineInstr move(Op code, MO dst, MO src, unsigned bits) {
    MachineInstr copy(code, bits);
    copy.addOperand(dst.setDef());
    copy.addOperand(src.setUse());
    return copy;
}

bool cancelEnterCall(const MachineInstr& inst) {
    if (inst.opcode() != Op::Call || inst.operands().size() < 2)
        return false;
    const auto& callee = inst.operands()[1];
    return callee.kind() == MO::Kind::FunctionAddress && callee.symbol() == "cm_cancel_enter";
}

// POSIX AArch64 的取消检查在指令选择里走 x28 快路径，正常执行不会真正 BL。
// 寄存器分配若仍把它当成普通调用，ping 这类函数会无谓保存 x19/x20。
bool cheapCancelEnter(const MachineFunction& fn) {
    return fn.fastContext() && fn.asyncEntry() && !fn.windowsArm64();
}
} // namespace

bool CallLowering::run(MachineFunction& fn, std::string& error) {
    Arguments input;
    std::vector<MachineInstr> prefix;
    for (size_t i = 0; i < fn.argumentRegisters().size(); ++i) {
        unsigned bits = fn.argumentWidth(i);
        bool fp = fn.argumentIsFloat(i);
        auto dst = MO::reg(fn.argumentRegisters()[i]).setFloat(fp).setValueWidth(bits);
        prefix.push_back(move(Op::CopyFromReg, dst, input.next(fp, bits, darwin_, true), bits));
    }
    for (auto& block : fn.blocks()) {
        std::vector<MachineInstr> lowered;
        if (&block == &fn.blocks().front())
            lowered.swap(prefix);
        for (auto& inst : block.instrs()) {
            auto& ops = inst.operands();
            if (inst.opcode() == Op::Call) {
                // 调用点异常检查：x28 指向 LanguageFastContext，首字段是
                // pendingSlot。两次装载即可完成，省掉一次 call/ret，也让
                // 寄存器分配不再看到该调用的 caller-saved clobber。
                if (fastContext_ && ops.size() == 2 &&
                    ops[0].isDef() && ops[0].isVirtualReg() &&
                    ops[1].kind() == MO::Kind::FunctionAddress &&
                    ops[1].symbol() == "cm_exc_pending_fast") {
                    const MO result = ops[0];
                    const unsigned temp = fn.allocateVirtualRegister();
                    MachineInstr first(Op::Load, 64);
                    first.addOperand(MO::reg(temp).setDef().setValueWidth(64));
                    first.addOperand(MO::reg(X + 28).setValueWidth(64));
                    MachineInstr second(Op::Load, 64);
                    second.addOperand(result);
                    second.addOperand(MO::reg(temp).setValueWidth(64));
                    lowered.push_back(std::move(first));
                    lowered.push_back(std::move(second));
                    continue;
                }
                if (ops.size() < 2) {
                    error = "AArch64 调用缺少目标";
                    return false;
                }
                auto callee = ops[1];
                Arguments output;
                if (callee.kind() == MO::Kind::FunctionAddress && callee.symbol() == "cm_function_enter") {
                    // 帧大小由帧布局决定，序言已经执行过 cm_stack_check。
                    callee = MO::functionAddress("cm_cancel_enter");
                } else {
                    for (size_t j = 2; j < ops.size(); ++j) {
                        unsigned bits = ops[j].valueWidth();
                        if (!bits || bits > 64) {
                            error = "AArch64 需要拆分的标量实参";
                            return false;
                        }
                        auto dst = output.next(ops[j].isFloat(), bits, darwin_, false);
                        lowered.push_back(move(Op::CopyToReg, dst, ops[j], bits));
                    }
                }
                MachineInstr call(Op::Call);
                call.addOperand(MO::noCallResult());
                call.addOperand(callee);
                lowered.push_back(std::move(call));
                if (ops[0].isReg())
                    lowered.push_back(
                        move(Op::Copy, ops[0], MO::reg(ops[0].isFloat() ? V : X), inst.width()));
            } else if (inst.opcode() == Op::Ret) {
                // 返回值在 cm_frame_pop 之后才写入 ABI 寄存器。
                const unsigned count = ops.size();
                for (unsigned j = 0; j < count; ++j)
                    inst.addOperand(MO::fixedReturn((ops[j].isFloat() ? V : X) + j));
                lowered.push_back(std::move(inst));
            } else
                lowered.push_back(std::move(inst));
        }
        block.instrs() = std::move(lowered);
    }
    // cm_function_enter 改成 cm_cancel_enter 之后，原来的帧大小常量不再被引用。
    bool changed = true;
    while (changed) {
        changed = false;
        std::unordered_map<unsigned, unsigned> uses;
        for (auto& block : fn.blocks()) {
            for (auto& inst : block.instrs()) {
                for (auto& op : inst.operands()) {
                    if (op.isVirtualReg() && !op.isDef())
                        ++uses[op.reg()];
                    if (op.isMemory() && MO::isVirtualRegister(op.memoryBase()))
                        ++uses[op.memoryBase()];
                }
            }
        }
        for (auto& block : fn.blocks()) {
            std::vector<MachineInstr> kept;
            for (auto& inst : block.instrs()) {
                const auto& ops = inst.operands();
                const bool deadCopy = inst.opcode() == Op::Copy && !ops.empty() &&
                    ops[0].isVirtualReg() && ops[0].isDef() && uses[ops[0].reg()] == 0;
                if (deadCopy) {
                    changed = true;
                    continue;
                }
                kept.push_back(std::move(inst));
            }
            block.instrs() = std::move(kept);
        }
    }
    return true;
}

// x0-x7 / v0-v7 留给 ABI，x8 保留给异步恢复落地区作为跳转临时寄存器，
// x9-x17 以及 v16-v17 用于重载和选指。
// 虚拟值存放在 x19-x27（使用 x28 快速上下文的目标保留 x28）；
// 该范围都保持活跃值，因此任意调用都不会破坏。
// 同一时刻不重叠的区间共享寄存器或溢出槽。
bool rematerializeCallConstants(MachineFunction& fn) {
    LiveIntervals live;
    live.run(fn);
    using Pos = LiveSegment::Slot;
    std::vector<Pos> callSlots;
    for (const auto& block : fn.blocks()) {
        for (const auto& inst : block.instrs()) {
            if (inst.opcode() == MachineInstr::Opcode::Call &&
                !(cheapCancelEnter(fn) && cancelEnterCall(inst)))
                callSlots.push_back(LiveSegment::instructionSlot(inst.id()));
        }
    }
    if (callSlots.empty())
        return false;
    std::sort(callSlots.begin(), callSlots.end());

    struct ImmDef {
        int64_t value = 0;
        unsigned width = 64;
        unsigned defs = 0;
        bool eligible = true;
    };
    std::unordered_map<unsigned, ImmDef> defs;
    for (const auto& block : fn.blocks()) {
        for (const auto& inst : block.instrs()) {
            for (const auto& op : inst.operands()) {
                if (!op.isVirtualReg() || !op.isDef() || op.isVector())
                    continue;
                ImmDef& info = defs[op.reg()];
                ++info.defs;
                const auto& ops = inst.operands();
                if (inst.opcode() == MachineInstr::Opcode::Copy && ops.size() >= 2 &&
                    ops[1].kind() == MachineOperand::Kind::Immediate) {
                    info.value = ops[1].imm();
                    info.width = inst.width() ? inst.width() : 64;
                } else {
                    info.eligible = false;
                }
            }
        }
    }

    std::unordered_set<unsigned> remat;
    for (const auto& kv : defs) {
        if (!kv.second.eligible || kv.second.defs != 1)
            continue;
        const LiveInterval* interval = live.get(kv.first);
        if (!interval)
            continue;
        bool crosses = false;
        for (const auto& segment : interval->segments) {
            auto slot = std::lower_bound(callSlots.begin(), callSlots.end(), segment.begin);
            if (slot != callSlots.end() && *slot < segment.end) {
                crosses = true;
                break;
            }
        }
        if (crosses)
            remat.insert(kv.first);
    }
    if (remat.empty())
        return false;

    for (auto& block : fn.blocks()) {
        std::vector<MachineInstr> out;
        for (auto& inst : block.instrs()) {
            bool drop = false;
            if (inst.opcode() == MachineInstr::Opcode::Copy && !inst.operands().empty() &&
                inst.operands()[0].isVirtualReg() && remat.count(inst.operands()[0].reg()))
                drop = true;
            if (drop)
                continue;
            for (size_t oi = 0; oi < inst.operands().size(); ++oi) {
                auto& op = inst.operands()[oi];
                if (!op.isVirtualReg() || op.isDef() || !remat.count(op.reg()))
                    continue;
                const ImmDef& info = defs[op.reg()];
                const auto opcode = inst.opcode();
                const bool aluRhs = oi == 2 && inst.operands().size() >= 3 &&
                    (opcode == MachineInstr::Opcode::Add || opcode == MachineInstr::Opcode::Sub ||
                     opcode == MachineInstr::Opcode::ICmp);
                if (aluRhs) {
                    // 加减和比较可以直接吃立即数，不必再物化到寄存器。
                    op = MachineOperand::imm(info.value);
                    continue;
                }
                const unsigned fresh = fn.allocateVirtualRegister();
                out.push_back(move(MachineInstr::Opcode::Copy,
                                   MachineOperand::reg(fresh),
                                   MachineOperand::imm(info.value), info.width));
                op.setReg(fresh);
            }
            out.push_back(std::move(inst));
        }
        block.instrs() = std::move(out);
    }
    return true;
}

bool RegisterAllocation::run(MachineFunction& fn, std::string& error) {
    rematerializeCallConstants(fn);
    LiveIntervals live;
    live.run(fn);
    using Pos = LiveSegment::Slot;
    struct Range {
        Pos first, last;
        unsigned reg;
    };
    std::unordered_set<unsigned> vectorVirtual;
    for (const auto& block : fn.blocks())
        for (const auto& inst : block.instrs())
            for (const auto& op : inst.operands())
                if (op.isVirtualReg() && op.isVector()) vectorVirtual.insert(op.reg());

    // 语言入口快路径从 x28 读取当前 LanguageFastContext；使用该机制的目标
    // （非 Windows/Android AArch64）必须把 x28 留给运行时，不参与虚拟值分配。
    const unsigned gprColors = fastContext_ ? 9u : 10u;
    // x1-x7 是 ABI 参数寄存器；只要不跨 Call、也不跨 ABI 物理写，就能给
    // 虚拟值使用。x0、x9-x11 被指令选择/溢出代码当作固定临时寄存器，
    // x12-x15 保留作溢出中转，x16/x17 是寻址与常量比较临时寄存器。
    const std::array<unsigned, 7> callerRegs = {1, 2, 3, 4, 5, 6, 7};
    const unsigned callerColors = static_cast<unsigned>(callerRegs.size());
    std::vector<Pos> callSlots;
    std::vector<std::vector<Pos>> callerDefs(callerColors);
    std::vector<std::vector<Pos>> callArgDefs(callerColors);
    for (const auto& block : fn.blocks()) {
        for (const auto& inst : block.instrs()) {
            const Pos slot = LiveSegment::instructionSlot(inst.id());
            if (inst.opcode() == Op::Call && !(cheapCancelEnter(fn) && cancelEnterCall(inst)))
                callSlots.push_back(slot);
            const auto& operands = inst.operands();
            const bool abiResultCopy = inst.opcode() == Op::Copy &&
                operands.size() >= 2 && operands[1].isPhysicalReg();
            if (inst.opcode() == Op::CopyFromReg || abiResultCopy) {
                // 只保护尚未读走的 ABI 寄存器。单值返回在 x0 时，x1-x7 可以立刻复用。
                if (operands.size() >= 2 && operands[1].isPhysicalReg() && !operands[1].isVector()) {
                    for (unsigned ci = 0; ci < callerColors; ++ci) {
                        if (operands[1].reg() == X + callerRegs[ci]) {
                            callerDefs[ci].push_back(slot);
                            break;
                        }
                    }
                }
            } else if (inst.opcode() == Op::Ret) {
                // 尾声只把返回值写入实际用到的 x0-x7。单值返回走 x0，
                // x1-x7 可以留给仍活到 Ret 的值，避免 ping 为此保存 x19。
                for (const auto& op : operands) {
                    if (!op.isFixedReturn() || op.isFloat() || op.isVector())
                        continue;
                    for (unsigned ci = 0; ci < callerColors; ++ci) {
                        if (op.reg() == X + callerRegs[ci]) {
                            callerDefs[ci].push_back(slot);
                            break;
                        }
                    }
                }
            }
            for (const auto& op : inst.operands()) {
                if (!op.isPhysicalReg() || !op.isDef() || op.isVector()) continue;
                for (unsigned ci = 0; ci < callerColors; ++ci) {
                    if (op.reg() == X + callerRegs[ci]) {
                        callerDefs[ci].push_back(slot);
                        callArgDefs[ci].push_back(slot);
                        break;
                    }
                }
            }
        }
    }
    // ABI 参数寄存器从 CopyToReg 一直活到 Call，入口参数则从函数入口活到
    // CopyFromReg。虚拟区间即使不覆盖那条物理写，也不能占用这段窗口里
    // 已经放好的 x1-x7；否则重物化常量会把尚未消费的实参盖掉。
    for (const auto& block : fn.blocks()) {
        std::vector<Pos> slots;
        std::vector<Op> opcodes;
        slots.reserve(block.instrs().size());
        opcodes.reserve(block.instrs().size());
        for (const auto& inst : block.instrs()) {
            slots.push_back(LiveSegment::instructionSlot(inst.id()));
            opcodes.push_back(inst.opcode());
        }
        size_t window = 0;
        size_t lastCopyFrom = 0;
        bool sawCopyFrom = false;
        for (size_t i = 0; i < opcodes.size(); ++i) {
            if (opcodes[i] == Op::CopyFromReg) {
                lastCopyFrom = i;
                sawCopyFrom = true;
            }
            if (opcodes[i] != Op::Call)
                continue;
            for (unsigned ci = 0; ci < callerColors; ++ci) {
                size_t first = i;
                for (size_t j = window; j < i; ++j) {
                    if (std::find(callArgDefs[ci].begin(), callArgDefs[ci].end(), slots[j]) !=
                        callArgDefs[ci].end()) {
                        first = j;
                        break;
                    }
                }
                if (first < i) {
                    for (size_t j = first; j < i; ++j)
                        callerDefs[ci].push_back(slots[j]);
                }
            }
            window = i + 1;
        }
        // 调用返回后、结果还没拷走之前，对应的 x1-x7 仍装着返回值。
        for (size_t i = 0; i < opcodes.size(); ++i) {
            if (opcodes[i] != Op::Call)
                continue;
            for (size_t j = i + 1; j < opcodes.size(); ++j) {
                const auto& inst = block.instrs()[j];
                if (inst.opcode() != Op::Copy || inst.operands().size() < 2 ||
                    !inst.operands()[1].isPhysicalReg() || inst.operands()[1].isVector())
                    break;
                for (unsigned ci = 0; ci < callerColors; ++ci) {
                    if (inst.operands()[1].reg() != X + callerRegs[ci])
                        continue;
                    for (size_t k = i + 1; k <= j; ++k)
                        callerDefs[ci].push_back(slots[k]);
                    break;
                }
            }
        }
        if (sawCopyFrom && &block == &fn.blocks().front()) {
            for (size_t i = 0; i <= lastCopyFrom; ++i) {
                const auto& inst = block.instrs()[i];
                if (inst.opcode() != Op::CopyFromReg || inst.operands().size() < 2)
                    continue;
                const auto& src = inst.operands()[1];
                if (!src.isPhysicalReg() || src.isVector())
                    continue;
                for (unsigned ci = 0; ci < callerColors; ++ci) {
                    if (src.reg() != X + callerRegs[ci])
                        continue;
                    for (size_t j = 0; j <= i; ++j)
                        callerDefs[ci].push_back(slots[j]);
                    break;
                }
            }
        }
    }
    for (auto& defs : callerDefs) {
        std::sort(defs.begin(), defs.end());
        defs.erase(std::unique(defs.begin(), defs.end()), defs.end());
    }
    std::sort(callSlots.begin(), callSlots.end());
    auto colorRanges = [&](bool vectors, std::unordered_map<unsigned, unsigned>& color,
                           unsigned& count) {
        std::vector<Range> ranges;
        for (auto& kv : live.intervals()) {
            if (vectorVirtual.count(kv.first) != vectors) continue;
            auto& segments = kv.second.segments;
            if (!segments.empty())
                ranges.push_back({segments.front().begin, segments.back().end, kv.first});
        }
        std::sort(ranges.begin(), ranges.end(), [](const Range& a, const Range& b) {
            return a.first == b.first ? a.reg < b.reg : a.first < b.first;
        });
        std::multimap<Pos, unsigned> active;
        std::set<unsigned> free;
        count = 0;
        for (const auto& r : ranges) {
            while (!active.empty() && active.begin()->first <= r.first) {
                free.insert(active.begin()->second);
                active.erase(active.begin());
            }
            unsigned c;
            if (free.empty())
                c = count++;
            else {
                c = *free.begin();
                free.erase(free.begin());
            }
            active.emplace(r.last, c);
            color.emplace(r.reg, c);
        }
    };

    std::unordered_map<unsigned, unsigned> color, vectorColor, spillOf;
    unsigned vectorCount = 0;
    colorRanges(true, vectorColor, vectorCount);

    std::array<bool, 10> gprUsed{};
    std::vector<const LiveInterval*> gprIntervals;
    for (auto& kv : live.intervals()) {
        if (vectorVirtual.count(kv.first) != 0 || kv.second.segments.empty()) continue;
        gprIntervals.push_back(&kv.second);
    }
    std::sort(gprIntervals.begin(), gprIntervals.end(),
              [](const LiveInterval* a, const LiveInterval* b) {
                  const auto aFirst = a->segments.front().begin;
                  const auto bFirst = b->segments.front().begin;
                  return aFirst == bFirst ? a->reg < b->reg : aFirst < bFirst;
              });
    auto overlaps = [](const std::vector<LiveSegment>& occupied,
                       const LiveInterval& interval) {
        for (const auto& segment : interval.segments) {
            auto it = std::lower_bound(
                occupied.begin(), occupied.end(), segment.begin,
                [](const LiveSegment& slot, Pos begin) { return slot.end <= begin; });
            if (it != occupied.end() && it->begin < segment.end) return true;
        }
        return false;
    };
    auto addSegments = [](std::vector<LiveSegment>& occupied,
                          const LiveInterval& interval) {
        std::vector<LiveSegment> merged;
        merged.reserve(occupied.size() + interval.segments.size());
        size_t i = 0, j = 0;
        auto append = [&](const LiveSegment& segment) {
            if (!merged.empty() && segment.begin <= merged.back().end)
                merged.back().end = std::max(merged.back().end, segment.end);
            else
                merged.push_back(segment);
        };
        while (i < occupied.size() || j < interval.segments.size()) {
            if (j == interval.segments.size() ||
                (i < occupied.size() &&
                 occupied[i].begin < interval.segments[j].begin))
                append(occupied[i++]);
            else
                append(interval.segments[j++]);
        }
        occupied.swap(merged);
    };
    auto hasSlotInSegments = [&](const LiveInterval& interval,
                                 const std::vector<Pos>& slots) {
        for (const auto& segment : interval.segments) {
            auto slot = std::lower_bound(slots.begin(), slots.end(), segment.begin);
            if (slot != slots.end() && *slot < segment.end) return true;
        }
        return false;
    };

    // 每个虚拟寄存器在所有存活段上占用同一个物理寄存器/溢出槽；分配时按
    // 真实存活段而不是 [first, last] 检查冲突，避免块布局空洞造成假冲突。
    std::vector<std::vector<LiveSegment>> gprOccupied(gprColors + callerColors);
    std::vector<std::vector<LiveSegment>> spillOccupied;
    for (const LiveInterval* ip : gprIntervals) {
        const LiveInterval& interval = *ip;
        const bool crosses = hasSlotInSegments(interval, callSlots);
        auto tryColor = [&](unsigned c) {
            if (overlaps(gprOccupied[c], interval)) return false;
            addSegments(gprOccupied[c], interval);
            color.emplace(interval.reg, c);
            if (c < gprColors) gprUsed[c] = true;
            return true;
        };
        bool assigned = false;
        if (!crosses) {
            // 不跨调用时优先使用 caller-saved，把 callee-saved 留给跨调用值。
            for (unsigned c = 0; c < callerColors && !assigned; ++c) {
                if (!hasSlotInSegments(interval, callerDefs[c]))
                    assigned = tryColor(gprColors + c);
            }
        }
        for (unsigned c = 0; c < gprColors && !assigned; ++c)
            assigned = tryColor(c);
        if (assigned) continue;
        size_t slot = 0;
        for (; slot < spillOccupied.size(); ++slot)
            if (!overlaps(spillOccupied[slot], interval)) break;
        if (slot == spillOccupied.size()) spillOccupied.emplace_back();
        addSegments(spillOccupied[slot], interval);
        spillOf.emplace(interval.reg, slot);
    }

    // 保存顺序：先 GPR 19..（值 <32），再向量 v8..（值 32+reg）。
    // 序言/尾声与 MCObject 的 CFI 生成共用这一编码和顺序；向量槽为
    // 16 字节，GPR 槽为 8 字节（见 MCFunction::ehFrameSavedRegs）。
    std::vector<uint8_t> saves;
    std::vector<unsigned> spills, vectorSpills;
    for (unsigned c = 0; c < gprColors; ++c)
        if (gprUsed[c]) saves.push_back(19 + c);
    for (size_t slot = 0; slot < spillOccupied.size(); ++slot)
        spills.push_back(fn.allocateStackSlot());
    for (unsigned c = 0; c < vectorCount; ++c) {
        if (c < 8)
            saves.push_back(static_cast<uint8_t>(32 + 8 + c));
        else
            vectorSpills.push_back(fn.allocateStackSlot(16, 16));
    }
    fn.setEhFrameSavedRegs(std::move(saves));
    for (auto& b : fn.blocks()) {
        std::vector<MachineInstr> out;
        for (auto& i : b.instrs()) {
            unsigned scratch = X + 12;
            unsigned vectorScratch = V + 16;
            std::vector<MachineInstr> stores;
            for (auto& op : i.operands()) {
                if (!op.isVirtualReg())
                    continue;
                const bool vector = vectorVirtual.count(op.reg()) != 0;
                if (vector) {
                    auto it = vectorColor.find(op.reg());
                    if (it == vectorColor.end()) {
                        error = "AArch64 缺少活跃区间";
                        return false;
                    }
                    unsigned c = it->second;
                    if (c < 8) {
                        op.setReg(V + 8 + c);
                        op.setVector();
                        continue;
                    }
                    // v16-v31 are caller-saved and not used by generated code;
                    // use eight of them so multi-operand vector ops can all spill.
                    if (vectorScratch >= V + 24) {
                        error = "AArch64 向量溢出中转寄存器不足";
                        return false;
                    }
                    op.setReg(vectorScratch++);
                    op.setVector();
                    auto mem = MO::frameIndex(vectorSpills.at(c - 8));
                    if (op.isDef()) {
                        MachineInstr store(Op::Store, 128);
                        store.addOperand(MO::reg(op.reg()).setVector());
                        store.addOperand(mem);
                        stores.push_back(std::move(store));
                    } else
                        out.push_back(move(Op::Load, MO::reg(op.reg()).setVector(), mem, 128));
                    continue;
                }
                auto assigned = color.find(op.reg());
                if (assigned != color.end()) {
                    unsigned c = assigned->second;
                    if (c < gprColors) {
                        op.setReg(X + 19 + c);
                    } else {
                        if (c >= gprColors + callerColors) {
                            error = "AArch64 寄存器颜色越界";
                            return false;
                        }
                        op.setReg(X + callerRegs[c - gprColors]);
                    }
                    continue;
                }
                auto spilled = spillOf.find(op.reg());
                if (spilled == spillOf.end()) {
                    error = "AArch64 缺少活跃区间";
                    return false;
                }
                if (scratch >= X + 16) {
                    error = "AArch64 溢出中转寄存器不足";
                    return false;
                }
                op.setReg(scratch++);
                auto mem = MO::frameIndex(spills.at(spilled->second));
                if (op.isDef()) {
                    MachineInstr store(Op::Store);
                    store.addOperand(MO::reg(op.reg()));
                    store.addOperand(mem);
                    stores.push_back(std::move(store));
                } else
                    out.push_back(move(Op::Load, MO::reg(op.reg()), mem, 64));
            }
            out.push_back(std::move(i));
            for (auto& s : stores)
                out.push_back(std::move(s));
        }
        b.instrs() = std::move(out);
    }
    return true;
}

bool FrameLowering::run(MachineFunction& fn, std::string& error) {
    uint64_t offset = 0;
    for (auto& b : fn.blocks())
        for (auto& i : b.instrs())
            for (auto& op : i.operands())
                if (op.isOutgoingArg())
                    offset = std::max(offset, uint64_t(op.imm()) + 8);
    // SP 起依次放置出参区、局部和溢出槽、帧句柄、被调用者保存区。
    std::vector<unsigned> refs, tags;
    for (unsigned s = 0; s < fn.stackSlots().size(); ++s) {
        uint64_t align = fn.stackSlotAlign(s);
        if (!align || align > 16) {
            error = "AArch64 帧对齐超出范围";
            return false;
        }
        offset = (offset + align - 1) & -align;
        if (offset + fn.stackSlotBytes(s) > INT32_MAX - 128u) {
            error = "AArch64 栈帧过大";
            return false;
        }
        fn.setStackSlotOffset(s, static_cast<int32_t>(offset));
        auto mark = [&](uint64_t mask, std::vector<unsigned>& list) {
            for (unsigned k = 0; mask; ++k, mask >>= 1)
                if (mask & 1)
                    list.push_back(offset / 8 + k);
        };
        mark(fn.stackSlotGcPtrWords(s), refs);
        mark(fn.stackSlotGcVarWords(s), tags);
        offset += fn.stackSlotBytes(s);
    }
    // 协作扫描查不到帧图就跳过整帧。指针 vreg、聚合值和 alloca 根都要进表。
    bool roots = !refs.empty() || !tags.empty() ||
                 !fn.gcPointerRegs().empty() || fn.hasGcAggregateValues();
    unsigned savedBytes = 0;
    for (auto saved : fn.ehFrameSavedRegs())
        savedBytes += saved >= 32 ? 16u : 8u;
    unsigned frame = 0;
    if (fn.windowsArm64()) {
        unsigned ng = 0, nf = 0;
        for (size_t i = 0; i < fn.argumentRegisters().size(); ++i) {
            auto& count = fn.argumentIsFloat(i) ? nf : ng;
            if (count < 8) ++count;
        }
        const unsigned argBytes = ((ng + nf) * 8u + 15u) & ~15u;
        // Windows ARM64 展开数据要求参数暂存区、被调用者保存区在最终帧内
        // 有固定位置，且最后一个栈修改是主体分配。这里把参数区并入顶部的
        // 保存区大小，并把主体 locals/出参区单独对齐，供选择器按阶段分配。
        const unsigned savedAligned = (savedBytes + 15u) & ~15u;
        const unsigned body = (offset + (roots ? 8u : 0u) + 15u) & ~15u;
        fn.setArgSaveBytes(argBytes);
        frame = savedAligned + argBytes + body;
    } else {
        fn.setArgSaveBytes(0);
        frame = (offset + savedBytes + (roots ? 8u : 0u) + 15) & ~15ull;
    }
    fn.setFrameSize(frame);
    if (roots) {
        auto bitmap = [&](const std::vector<unsigned>& words) {
            std::vector<uint8_t> bits((frame + 63) / 64);
            for (auto word : words)
                bits.at(word / 8) |= 1u << (word % 8);
            return bits;
        };
        std::vector<uint8_t> values = tags.empty() ? std::vector<uint8_t>{} : bitmap(tags);
        // 与 x86 相同：规则 3 尚未强制时按整帧保守扫描。headerOf 会丢掉
        // 非堆位型。帧句柄是 native 指针，标进去会把任务帧误当成堆根。
        std::vector<uint8_t> bits((frame + 63) / 64, 0);
        const uint32_t nbits = frame / 8;
        const uint64_t handleBegin = offset;
        const uint64_t handleEnd = offset + 8u;
        for (uint32_t i = 0; i < nbits; ++i) {
            const uint64_t wordBegin = static_cast<uint64_t>(i) * 8u;
            if (wordBegin < handleEnd && wordBegin + 8u > handleBegin) continue;
            const size_t bi = i >> 3;
            const uint8_t mask = static_cast<uint8_t>(1u << (i & 7));
            if (bi < values.size() && (values[bi] & mask)) continue;
            bits[bi] = static_cast<uint8_t>(bits[bi] | mask);
        }
        fn.setFrameGcBitmap("cm$fb$" + fn.name(), std::move(bits),
                            tags.empty() ? "" : "cm$fv$" + fn.name(),
                            std::move(values));
    }
    for (auto& b : fn.blocks())
        for (auto& i : b.instrs())
            for (auto& op : i.operands()) {
                if (op.isFrameIndex())
                    op = MO::memory(SP, fn.stackSlotOffset(op.frameIndex()));
                else if (op.isOutgoingArg())
                    op = MO::memory(SP, op.imm());
                else if (op.kind() == MO::Kind::IncomingStackArg)
                    op = MO::memory(FP, op.imm());
            }
    return true;
}
} // namespace aarch64
} // namespace backend

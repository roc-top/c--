#include "../CodeGen/LiveIntervals.h"
#include "../CodeGen/MachineFunction.h"
#include "AArch64TargetMachine.h"
#include <algorithm>
#include <array>
#include <map>
#include <set>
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
    return true;
}

// x0-x7 / v0-v7 留给 ABI，x8 保留给异步恢复落地区作为跳转临时寄存器，
// x9-x17 以及 v16-v17 用于重载和选指。
// 虚拟值存放在 x19-x27（Darwin 保留 x28 作为异步上下文寄存器）；
// 该范围都保持活跃值，因此任意调用都不会破坏。
// 同一时刻不重叠的区间共享寄存器或溢出槽。
bool RegisterAllocation::run(MachineFunction& fn, std::string& error) {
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

    // Darwin 下保留 x28 作为异步抢占落地区的当前任务上下文寄存器，
    // 由 AArch64 语言入口桥安装并在返回时恢复。
    const unsigned gprColors = darwin_ ? 9u : 10u;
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

    std::unordered_map<unsigned, unsigned> color, vectorColor;
    unsigned count = 0, vectorCount = 0;
    colorRanges(false, color, count);
    colorRanges(true, vectorColor, vectorCount);

    // 保存顺序：先 GPR 19..（值 <32），再向量 v8..（值 32+reg）。
    // 序言/尾声与 MCObject 的 CFI 生成共用这一编码和顺序；向量槽为
    // 16 字节，GPR 槽为 8 字节（见 MCFunction::ehFrameSavedRegs）。
    std::vector<uint8_t> saves;
    std::vector<unsigned> spills, vectorSpills;
    for (unsigned c = 0; c < count; ++c) {
        if (c < gprColors)
            saves.push_back(19 + c);
        else
            spills.push_back(fn.allocateStackSlot());
    }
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
                auto it = (vector ? vectorColor : color).find(op.reg());
                if (it == (vector ? vectorColor : color).end()) {
                    error = "AArch64 缺少活跃区间";
                    return false;
                }
                unsigned c = it->second;
                if (!vector && c < gprColors) {
                    op.setReg(X + 19 + c);
                    continue;
                }
                if (vector && c < 8) {
                    op.setReg(V + 8 + c);
                    op.setVector();
                    continue;
                }
                if (vector) {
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
                if (scratch >= X + 16) {
                    error = "AArch64 溢出中转寄存器不足";
                    return false;
                }
                op.setReg(scratch++);
                auto mem = MO::frameIndex(spills.at(c - gprColors));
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
    bool roots = !refs.empty() || !tags.empty();
    unsigned savedBytes = 0;
    for (auto saved : fn.ehFrameSavedRegs())
        savedBytes += saved >= 32 ? 16u : 8u;
    unsigned frame = (offset + savedBytes + (roots ? 8u : 0u) + 15) & ~15ull;
    fn.setFrameSize(frame);
    if (roots) {
        auto bitmap = [&](const std::vector<unsigned>& words) {
            std::vector<uint8_t> bits((frame + 63) / 64);
            for (auto word : words)
                bits.at(word / 8) |= 1u << (word % 8);
            return bits;
        };
        fn.setFrameGcBitmap("cm$fb$" + fn.name(), bitmap(refs), tags.empty() ? "" : "cm$fv$" + fn.name(),
                            tags.empty() ? std::vector<uint8_t>{} : bitmap(tags));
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

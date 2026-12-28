#include "X86InstrSelect.h"

#include <cstdint>
#include "../CodeGen/MachineRegisterInfo.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <unordered_set>
#include <unordered_map>

namespace backend {

namespace {

// MachineRegisterInfo 的物理寄存器编号 -> X86Reg。
// 寄存器分配保证这里不会越界；越界说明分配与前缀的编号约定不一致。
bool toX86(unsigned phys, X86Reg& out) {
    if (phys >= MachineRegisterInfo::PHYS_RAX &&
        phys <= MachineRegisterInfo::PHYS_R15) {
        out = static_cast<X86Reg>(phys - MachineRegisterInfo::PHYS_RAX);
        return true;
    }
    if (phys >= MachineRegisterInfo::PHYS_XMM0 &&
        phys <= MachineRegisterInfo::PHYS_XMM15) {
        out = static_cast<X86Reg>(static_cast<unsigned>(X86Reg::XMM0) +
                                  phys - MachineRegisterInfo::PHYS_XMM0);
        return true;
    }
    return false;
}

// MachineOperand 的寄存器宽度：按操作数编号推测。
// 目前统一按 32 位处理整型；64 位与浮点随后补。
bool isWide(const MachineInstr& inst) { return inst.width() == 64; }

// IR 的 IPred -> x86 条件码的低 4 位（setcc / jcc 共用这套编号）。
unsigned conditionCodeFor(unsigned predicate) {
    switch (predicate) {
        case 0: return 0x4;   // EQ
        case 1: return 0x5;   // NE
        case 2: return 0x7;   // UGT -> above
        case 3: return 0x3;   // UGE -> above or equal
        case 4: return 0x2;   // ULT -> below
        case 5: return 0x6;   // ULE -> below or equal
        case 6: return 0xF;   // SGT -> greater
        case 7: return 0xD;   // SGE -> greater or equal
        case 8: return 0xC;   // SLT -> less
        case 9: return 0xE;   // SLE -> less or equal
        default: return 0x4;
    }
}

unsigned floatConditionCodeFor(unsigned predicate) {
    switch (predicate) {
        case 1: return 0x4; // OEQ
        case 2: return 0x7; // OGT
        case 3: return 0x3; // OGE
        case 4: return 0x2; // OLT
        case 5: return 0x6; // OLE
        case 6: return 0x5; // ONE
        case 7: return 0xB; // ORD
        case 8: return 0xA; // UNO
        case 9: return 0x4; // UEQ
        case 10: return 0x7; // UGT
        case 11: return 0x3; // UGE
        case 12: return 0x2; // ULT
        case 13: return 0x6; // ULE
        case 14: return 0x5; // UNE
        case 15: return 0x4; // True
        default: return 0x5; // False
    }
}

void emitFloatCmpResult(std::vector<MCInst>& out, X86Reg result,
                        unsigned predicate) {
    auto setResult = [&](unsigned condition) {
        MCInst setcc;
        setcc.opcode = MCOpcode::SETCC;
        setcc.operands = {MCOperand::reg(x86As64(result)), MCOperand::imm(condition)};
        out.push_back(setcc);
        MCInst zext;
        zext.opcode = MCOpcode::MOVZX32rr;
        zext.operands = {MCOperand::reg(x86As32(result)), MCOperand::reg(x86As64(result))};
        out.push_back(zext);
    };

    if (predicate == 0) {
        MCInst mov;
        mov.opcode = MCOpcode::MOV32ri;
        mov.operands = {MCOperand::reg(x86As32(result)), MCOperand::imm(0)};
        out.push_back(mov);
        return;
    }
    if (predicate == 15) {
        MCInst mov;
        mov.opcode = MCOpcode::MOV32ri;
        mov.operands = {MCOperand::reg(x86As32(result)), MCOperand::imm(1)};
        out.push_back(mov);
        return;
    }

    unsigned base = floatConditionCodeFor(predicate);
    setResult(base);

    const bool ordered = predicate >= 1 && predicate <= 7;
    const bool unordered = predicate >= 8 && predicate <= 14;
    if (!ordered && !unordered) return;

    MCInst setExtra;
    setExtra.opcode = MCOpcode::SETCC;
    setExtra.operands = {MCOperand::reg(X86Reg::R11),
                         MCOperand::imm(ordered ? 0xB : 0xA)};
    out.push_back(setExtra);
    MCInst zextExtra;
    zextExtra.opcode = MCOpcode::MOVZX32rr;
    zextExtra.operands = {MCOperand::reg(X86Reg::R11D), MCOperand::reg(X86Reg::R11)};
    out.push_back(zextExtra);

    MCInst combine;
    combine.opcode = ordered ? MCOpcode::ANDrr : MCOpcode::ORrr;
    combine.operands = {MCOperand::reg(x86As32(result)),
                        MCOperand::reg(X86Reg::R11D)};
    out.push_back(combine);
}

MCOpcode jumpForCondition(unsigned code) {
    switch (code) {
        case 0x2: return MCOpcode::JCC_B;
        case 0x3: return MCOpcode::JCC_AE;
        case 0x4: return MCOpcode::JCC_E;
        case 0x5: return MCOpcode::JCC_NE;
        case 0x6: return MCOpcode::JCC_BE;
        case 0x7: return MCOpcode::JCC_A;
        case 0xC: return MCOpcode::JCC_L;
        case 0xD: return MCOpcode::JCC_GE;
        case 0xE: return MCOpcode::JCC_LE;
        case 0xA: return MCOpcode::JCC_P;
        case 0xB: return MCOpcode::JCC_NP;
        default: return MCOpcode::JCC_G;
    }
}

bool fail(std::string& error, const std::string& message) {
    error = message;
    return false;
}

// Each move carries the width of the argument it transports.
struct RegMove {
    X86Reg dst;
    X86Reg src;
    bool wide;
    bool xmm = false;
};

void emitRegMove(std::vector<MCInst>& out, X86Reg dst, X86Reg src, bool wide) {
    MCInst mov;
    mov.opcode = wide ? MCOpcode::MOV64rr : MCOpcode::MOV32rr;
    mov.operands = {MCOperand::reg(wide ? x86As64(dst) : x86As32(dst)),
                    MCOperand::reg(wide ? x86As64(src) : x86As32(src))};
    out.push_back(mov);
}

void emitXmmMove(std::vector<MCInst>& out, X86Reg dst, X86Reg src, unsigned width) {
    MCInst mov;
    mov.opcode = width == 128 ? MCOpcode::MOVDQArr :
        width == 32 ? MCOpcode::MOVSSrr : MCOpcode::MOVSDrr;
    mov.operands = {MCOperand::reg(dst), MCOperand::reg(src)};
    out.push_back(mov);
}

bool isVectorInst(const MachineInstr& inst) {
    if (inst.width() == 128) return true;
    for (const auto& op : inst.operands())
        if (op.isVector()) return true;
    return false;
}

// 一组**并行**的寄存器搬运：所有源都在搬之前读出来，所有目标都在之后写进去。
//
// 按顺序直接发射 mov 是错的：把实参搬进 ABI 寄存器时，某个源寄存器往往正好
// 是另一个实参的目标寄存器（f(a,b,c) 里 c 分配在 rdx，而 b 要搬进 rdx），
// 先搬 b 就会把 c 冲掉 —— 编译能过、程序算错，最难查的一类。
//
// 做法：反复发射「目标不再被别的搬运当源」的那些，剩下的必然成环；
// 成环时借一个空闲寄存器先把某个源救出来。返回 false 表示连中转寄存器都
// 找不到（此时宁可报错，也不能静默生成错的代码）。
bool emitParallelMoves(std::vector<MCInst>& out, std::vector<RegMove> moves) {
    moves.erase(std::remove_if(moves.begin(), moves.end(),
                               [](const RegMove& m) { return m.dst == m.src; }),
                moves.end());

    while (!moves.empty()) {
        bool emitted = false;
        for (size_t i = 0; i < moves.size() && !emitted; ++i) {
            bool blocked = false;
            for (size_t j = 0; j < moves.size(); ++j) {
                if (j != i && moves[j].src == moves[i].dst) { blocked = true; break; }
            }
            if (blocked) continue;
            if (moves[i].xmm)
                emitXmmMove(out, moves[i].dst, moves[i].src, moves[i].wide ? 64 : 32);
            else
                emitRegMove(out, moves[i].dst, moves[i].src, moves[i].wide);
            moves.erase(moves.begin() + static_cast<std::ptrdiff_t>(i));
            emitted = true;
        }
        if (emitted) continue;

        // Allocation reserves R11 for this expansion. Never guess that a
        // register is free just because it is absent from the move list.
        const bool xmmCycle = moves.front().xmm;
        const X86Reg scratch = xmmCycle ? X86Reg::XMM15 : X86Reg::R11;
        for (const RegMove& m : moves)
            if (m.src == scratch || m.dst == scratch) return false;

        const X86Reg saved = moves.front().src;
        if (xmmCycle)
            emitXmmMove(out, scratch, saved, moves.front().wide ? 64 : 32);
        else
            emitRegMove(out, scratch, saved, true);
        for (RegMove& m : moves)
            if (m.src == saved) m.src = scratch;
    }
    return true;
}

} // namespace

bool X86InstrSelect::select(const MachineFunction& function, MCFunction& out,
                            std::string& error) const {
    error.clear();
    out = MCFunction();
    out.name = function.name();
    out.ehFrameSavedRegs = function.ehFrameSavedRegs();
    out.prologueInstructions = function.prologueInstructions();
    out.frameGcBitsName = function.frameGcBitsName();
    out.frameGcBits = function.frameGcBits();
    out.frameGcValuesName = function.frameGcValuesName();
    out.frameGcValues = function.frameGcValues();
    out.framePreciseBitsName = function.framePreciseBitsName();
    out.framePreciseBits = function.framePreciseBits();
    out.framePreciseValuesName = function.framePreciseValuesName();
    out.framePreciseValues = function.framePreciseValues();
    out.frameSize = function.frameSize();

    std::unordered_set<std::string> blockLabels;
    for (const auto& block : function.blocks()) blockLabels.insert(block.name());
    size_t switchLabel = 0;
    size_t unsignedConversionLabel = 0;
    struct EntrySlowStub {
        std::string slowLabel;
        std::string afterLabel;
        std::string callee;
    };
    std::vector<EntrySlowStub> entrySlowStubs;

    // 把寄存器分配结果里的物理 GPR 转换成异步上下文保存顺序的 15 位掩码。
    // XMM 不承载 GC 引用，运行时仍按现有保守路径扫；RSP 是栈顶，不是根。
    std::unordered_map<unsigned, uint32_t> gcPointMasks;
    std::unordered_map<unsigned, std::vector<int32_t>> gcPointStackOffsets;
    gcPointMasks.reserve(function.gcRootPoints().size());
    static const int kGprToAsyncBit[16] = {
        0, 2, 3, 1, -1, 6, 4, 5, 7, 8, 9, 10, 11, 12, 13, 14,
    };
    for (const auto& point : function.gcRootPoints()) {
        uint32_t mask = 0;
        for (unsigned reg : point.registers) {
            if (reg < MachineRegisterInfo::PHYS_RAX ||
                reg > MachineRegisterInfo::PHYS_R15)
                continue;
            const int bit = kGprToAsyncBit[reg - MachineRegisterInfo::PHYS_RAX];
            if (bit >= 0) mask |= uint32_t{1} << bit;
        }
        // 只有活着的宽 vreg 落在 GPR、无法用单个寄存器覆盖两个机器字的
        // 根点才退回全 GPR；普通 var/string 字段已按逐 PC 存活区间记录。
        if (point.allGpr) mask = (uint32_t{1} << 15) - 1;
        gcPointMasks.emplace(point.gcPointId, mask);
        std::vector<int32_t> offsets;
        for (unsigned slot : point.stackSlots) {
            if (!function.hasStackSlotOffset(slot)) continue;
            const int32_t base = function.stackSlotOffset(slot);
            offsets.push_back(base);
            // 宽 vreg 的槽按两个机器字保守扫描；var/string 可能以宽 vreg
            // 溢出，不能只标槽的首字。
            const unsigned bytes = function.stackSlotBytes(slot);
            for (unsigned word = 1; word < (bytes + 7) / 8; ++word)
                offsets.push_back(base + static_cast<int32_t>(word * 8));
        }
        std::sort(offsets.begin(), offsets.end());
        offsets.erase(std::unique(offsets.begin(), offsets.end()), offsets.end());
        if (!offsets.empty())
            gcPointStackOffsets.emplace(point.gcPointId, std::move(offsets));
    }

    // 记录原始机器指令展开后的第一条 MC 指令位置。只有一个起点被登记：
    // 展开中间的 PC 没有根图，异步停靠会忽略它们。
    struct GcPointRecorder {
        const MachineInstr& inst;
        MCFunction& out;
        const std::unordered_map<unsigned, uint32_t>& masks;
        const std::unordered_map<unsigned, std::vector<int32_t>>& stackOffsets;
        size_t start;
        ~GcPointRecorder() {
            if (!inst.hasGcPoint() || out.instrs.size() <= start) return;
            auto found = masks.find(inst.gcPointId());
            if (found == masks.end()) return;
            MCFunction::GcPoint point{start, inst.gcPointId(), found->second};
            auto stack = stackOffsets.find(inst.gcPointId());
            if (stack != stackOffsets.end()) point.stackOffsets = stack->second;
            out.gcPoints.push_back(std::move(point));
        }
    };

    for (size_t blockIndex = 0; blockIndex < function.blocks().size(); ++blockIndex) {
        const MachineBasicBlock& block = function.blocks()[blockIndex];
        const auto* next = blockIndex + 1 < function.blocks().size()
            ? &function.blocks()[blockIndex + 1] : nullptr;
        // 每个基本块一个标签；指令下标（在 out.instrs 里的位置）同时记下来，
        // 供站内分支解析相对位移。
        const size_t blockStart = out.instrs.size();
        out.labels[block.name()] = blockStart;
        out.labelAtInstr[blockStart] = block.name();

        unsigned pendingCondition = 0;
        bool hasPendingCondition = false;
        const auto& blockInstrs = block.instrs();
        for (size_t instIndex = 0; instIndex < blockInstrs.size(); ++instIndex) {
            const MachineInstr& inst = blockInstrs[instIndex];
            // 帧布局插入的序言/尾声已经是目标指令，直接搬运。
            if (inst.opcode() == MachineInstr::Opcode::RawMC) {
                out.instrs.push_back(inst.mc());
                continue;
            }
            GcPointRecorder gcPoint{inst, out, gcPointMasks, gcPointStackOffsets,
                                    out.instrs.size()};

            const bool wide = isWide(inst);

            switch (inst.opcode()) {
                case MachineInstr::Opcode::Copy: {
                    if (inst.operands().size() == 2 &&
                        (inst.operands()[1].kind() == MachineOperand::Kind::GlobalAddress ||
                         inst.operands()[1].kind() == MachineOperand::Kind::FunctionAddress)) {
                        X86Reg dstReg;
                        if (!toX86(inst.operands()[0].reg(), dstReg)) break;
                        MCInst mi;
                        mi.opcode = MCOpcode::LEA64rm;
                        mi.operands = {MCOperand::reg(x86As64(dstReg)),
                                       MCOperand::ripSymbol(inst.operands()[1].symbol())};
                        out.instrs.push_back(mi);
                        continue;
                    }
                    // Copy 目前有两种来源：常量/全局的材质化，以及 phi 的占位。
                    // 操作数形态决定怎么落成指令：
                    //   (reg, imm)        -> mov r, imm
                    //   (reg, global)     -> 暂不支持（需要地址重定位）
                    //   (reg, reg)        -> mov r, r
                    if (inst.operands().size() != 2) break;
                    const MachineOperand& dst = inst.operands()[0];
                    const MachineOperand& src = inst.operands()[1];
                    if (!dst.isPhysicalReg()) break;

                    X86Reg dstReg;
                    if (!toX86(dst.reg(), dstReg)) break;

                    if (src.kind() == MachineOperand::Kind::Immediate) {
                        if (x86IsXMMRegister(dstReg)) {
                            if (inst.width() == 128) {
                                if (src.imm() != 0)
                                    return fail(error, "向量立即数目前只支持全零");
                                MCInst zero;
                                zero.opcode = MCOpcode::PXORrr;
                                zero.operands = {MCOperand::reg(dstReg), MCOperand::reg(dstReg)};
                                out.instrs.push_back(zero);
                                continue;
                            }
                            MCInst imm;
                            imm.opcode = wide ? MCOpcode::MOV64ri : MCOpcode::MOV32ri;
                            imm.operands = {MCOperand::reg(wide ? X86Reg::R11 : X86Reg::R11D),
                                            MCOperand::imm(src.imm())};
                            out.instrs.push_back(imm);
                            MCInst toXmm;
                            toXmm.opcode = wide ? MCOpcode::MOV64toXMMrr : MCOpcode::MOV32toXMMrr;
                            toXmm.operands = {MCOperand::reg(dstReg), MCOperand::reg(wide ? X86Reg::R11 : X86Reg::R11D)};
                            out.instrs.push_back(toXmm);
                        } else {
                            MCInst mi;
                            if (wide) {
                                mi.opcode = MCOpcode::MOV64ri32;
                                mi.operands = {MCOperand::reg(x86As64(dstReg)), MCOperand::imm(src.imm())};
                            } else {
                                mi.opcode = MCOpcode::MOV32ri;
                                mi.operands = {MCOperand::reg(x86As32(dstReg)),
                                               MCOperand::imm(static_cast<int32_t>(src.imm()))};
                            }
                            out.instrs.push_back(mi);
                        }
                        continue;
                    }
                    if (src.isPhysicalReg()) {
                        // 连续的固定返回寄存器回收是一组并行搬运。按顺序
                        // mov 时，前一条可能把后一条还要读的 rax/rdx 覆盖掉。
                        size_t groupEnd = instIndex;
                        const unsigned srcPhys = src.reg();
                        const bool abiReturnSrc =
                            srcPhys == MachineRegisterInfo::PHYS_RAX ||
                            srcPhys == MachineRegisterInfo::PHYS_RDX;
                        while (abiReturnSrc && groupEnd + 1 < blockInstrs.size()) {
                            const MachineInstr& next = blockInstrs[groupEnd + 1];
                            if (next.opcode() != MachineInstr::Opcode::Copy ||
                                next.operands().size() != 2 ||
                                !next.operands()[0].isPhysicalReg() ||
                                !next.operands()[1].isPhysicalReg())
                                break;
                            const unsigned nextSrc = next.operands()[1].reg();
                            if (nextSrc != MachineRegisterInfo::PHYS_RAX &&
                                nextSrc != MachineRegisterInfo::PHYS_RDX)
                                break;
                            ++groupEnd;
                        }
                        if (groupEnd > instIndex) {
                            std::vector<RegMove> moves;
                            for (size_t k = instIndex; k <= groupEnd; ++k) {
                                const MachineInstr& copy = blockInstrs[k];
                                X86Reg copyDst, copySrc;
                                if (!toX86(copy.operands()[0].reg(), copyDst) ||
                                    !toX86(copy.operands()[1].reg(), copySrc))
                                    return fail(error, "指令选择: 聚合返回回收寄存器越界");
                                RegMove move;
                                move.dst = copyDst;
                                move.src = copySrc;
                                move.wide = copy.width() == 64 || copy.width() == 128;
                                move.xmm = x86IsXMMRegister(copyDst) || x86IsXMMRegister(copySrc);
                                moves.push_back(move);
                            }
                            if (!emitParallelMoves(out.instrs, std::move(moves)))
                                return fail(error, "指令选择: 聚合返回回收无法并行搬运");
                            for (size_t k = instIndex + 1; k <= groupEnd; ++k) {
                                GcPointRecorder extra{blockInstrs[k], out, gcPointMasks,
                                                      gcPointStackOffsets, out.instrs.size()};
                            }
                            instIndex = groupEnd;
                            continue;
                        }
                        X86Reg srcReg;
                        if (!toX86(src.reg(), srcReg)) break;
                        MCInst mi;
                        if (x86IsXMMRegister(dstReg) && x86IsXMMRegister(srcReg)) {
                            mi.opcode = inst.width() == 128 ? MCOpcode::MOVDQArr :
                                inst.width() == 32 ? MCOpcode::MOVSSrr : MCOpcode::MOVSDrr;
                            mi.operands = {MCOperand::reg(dstReg), MCOperand::reg(srcReg)};
                        } else if (x86IsXMMRegister(dstReg)) {
                            mi.opcode = inst.width() == 32 ? MCOpcode::MOV32toXMMrr : MCOpcode::MOV64toXMMrr;
                            mi.operands = {MCOperand::reg(dstReg),
                                           MCOperand::reg(inst.width() == 32 ? x86As32(srcReg) : x86As64(srcReg))};
                        } else if (x86IsXMMRegister(srcReg)) {
                            mi.opcode = inst.width() == 32 ? MCOpcode::MOV32fromXMMrr : MCOpcode::MOV64fromXMMrr;
                            mi.operands = {MCOperand::reg(inst.width() == 32 ? x86As32(dstReg) : x86As64(dstReg)),
                                           MCOperand::reg(srcReg)};
                        } else {
                            mi.opcode = wide ? MCOpcode::MOV64rr : MCOpcode::MOV32rr;
                            mi.operands = {MCOperand::reg(wide ? x86As64(dstReg) : x86As32(dstReg)),
                                           MCOperand::reg(wide ? x86As64(srcReg) : x86As32(srcReg))};
                        }
                        out.instrs.push_back(mi);
                        continue;
                    }
                    break;   // 其它源形态（全局地址等）尚未支持
                }

                // 位宽相同的整数/指针类转换在机器级都是空操作：
                // 值本身不变，改变的只是 IR 里的类型与地址空间标注。
                // 地址空间差异只在 GC 扫描（区分堆引用与栈地址）时起作用（见 document/impl/ir.md），
                // 不影响寄存器里的位模式。
                case MachineInstr::Opcode::BitCast:
                case MachineInstr::Opcode::AddrSpaceCast:
                case MachineInstr::Opcode::PtrToInt:
                case MachineInstr::Opcode::IntToPtr: {
                    if (inst.operands().size() != 2) break;
                    if (!inst.operands()[0].isPhysicalReg() || !inst.operands()[1].isPhysicalReg()) break;
                    X86Reg dstReg, srcReg;
                    if (!toX86(inst.operands()[0].reg(), dstReg)) break;
                    if (!toX86(inst.operands()[1].reg(), srcReg)) break;
                    if (x86IsXMMRegister(dstReg) && !x86IsXMMRegister(srcReg)) {
                        MCInst move;
                        move.opcode = wide ? MCOpcode::MOV64toXMMrr : MCOpcode::MOV32toXMMrr;
                        move.operands = {MCOperand::reg(dstReg), MCOperand::reg(wide ? x86As64(srcReg) : x86As32(srcReg))};
                        out.instrs.push_back(move);
                    } else if (!x86IsXMMRegister(dstReg) && x86IsXMMRegister(srcReg)) {
                        MCInst move;
                        move.opcode = wide ? MCOpcode::MOV64fromXMMrr : MCOpcode::MOV32fromXMMrr;
                        move.operands = {MCOperand::reg(wide ? x86As64(dstReg) : x86As32(dstReg)), MCOperand::reg(srcReg)};
                        out.instrs.push_back(move);
                    } else if (x86IsXMMRegister(dstReg)) {
                        emitXmmMove(out.instrs, dstReg, srcReg, inst.width());
                    } else emitRegMove(out.instrs, dstReg, srcReg, wide);
                    continue;
                }

                case MachineInstr::Opcode::FAdd:
                case MachineInstr::Opcode::FSub:
                case MachineInstr::Opcode::FMul:
                case MachineInstr::Opcode::FDiv:
                case MachineInstr::Opcode::FNeg: {
                    if (inst.operands().size() != (inst.opcode() == MachineInstr::Opcode::FNeg ? 2 : 3)) break;
                    X86Reg dst, lhs;
                    if (!toX86(inst.operands()[0].reg(), dst)) break;
                    if (!x86IsXMMRegister(dst)) break;
                    if (inst.opcode() == MachineInstr::Opcode::FNeg) {
                        X86Reg src;
                        if (!toX86(inst.operands()[1].reg(), src) || !x86IsXMMRegister(src)) break;
                        if (dst != src) emitXmmMove(out.instrs, dst, src, inst.width());
                        X86Reg scratch = dst == X86Reg::XMM14 ? X86Reg::XMM15 : X86Reg::XMM14;
                        MCInst neg;
                        neg.opcode = inst.width() == 32 ? MCOpcode::FNEG32 : MCOpcode::FNEG64;
                        neg.operands = {MCOperand::reg(dst), MCOperand::reg(scratch)};
                        out.instrs.push_back(neg);
                        continue;
                    }
                    if (!toX86(inst.operands()[1].reg(), lhs)) break;
                    X86Reg rhs;
                    if (!toX86(inst.operands()[2].reg(), rhs)) break;
                    if (!x86IsXMMRegister(lhs) || !x86IsXMMRegister(rhs)) break;
                    const bool commutative = inst.opcode() == MachineInstr::Opcode::FAdd ||
                                             inst.opcode() == MachineInstr::Opcode::FMul;
                    // dst 与右操作数同寄存器时，先把左操作数搬进 dst 会盖掉右操作数。
                    if (dst == rhs && dst != lhs) {
                        if (commutative) {
                            std::swap(lhs, rhs);
                        } else {
                            if (!function.hasTwoAddressScratch())
                                return fail(error, "指令选择: 缺少二地址暂存槽");
                            MCInst save;
                            save.opcode = inst.width() == 32 ? MCOpcode::MOVSSmr : MCOpcode::MOVSDmr;
                            save.operands = {MCOperand::memory(X86Reg::RBP, function.twoAddressScratchOffset()),
                                             MCOperand::reg(dst)};
                            out.instrs.push_back(save);
                            emitXmmMove(out.instrs, dst, lhs, inst.width());
                            MCInst memOp;
                            if (inst.opcode() == MachineInstr::Opcode::FSub)
                                memOp.opcode = inst.width() == 32 ? MCOpcode::SUBSSrm : MCOpcode::SUBSDrm;
                            else
                                memOp.opcode = inst.width() == 32 ? MCOpcode::DIVSSrm : MCOpcode::DIVSDrm;
                            memOp.operands = {MCOperand::reg(dst),
                                              MCOperand::memory(X86Reg::RBP, function.twoAddressScratchOffset())};
                            out.instrs.push_back(memOp);
                            continue;
                        }
                    }
                    if (dst != lhs) emitXmmMove(out.instrs, dst, lhs, inst.width());
                    MCInst op;
                    switch (inst.opcode()) {
                        case MachineInstr::Opcode::FAdd:
                            op.opcode = inst.width() == 32 ? MCOpcode::ADDSSrr : MCOpcode::ADDSDrr; break;
                        case MachineInstr::Opcode::FSub:
                            op.opcode = inst.width() == 32 ? MCOpcode::SUBSSrr : MCOpcode::SUBSDrr; break;
                        case MachineInstr::Opcode::FMul:
                            op.opcode = inst.width() == 32 ? MCOpcode::MULSSrr : MCOpcode::MULSDrr; break;
                        default:
                            op.opcode = inst.width() == 32 ? MCOpcode::DIVSSrr : MCOpcode::DIVSDrr; break;
                    }
                    op.operands = {MCOperand::reg(dst), MCOperand::reg(rhs)};
                    out.instrs.push_back(op);
                    continue;
                }

                case MachineInstr::Opcode::Add:
                case MachineInstr::Opcode::Sub:
                case MachineInstr::Opcode::Mul: {
                    if (inst.operands().size() != 3) break;
                    if (isVectorInst(inst)) {
                        if (inst.opcode() == MachineInstr::Opcode::Mul)
                            return fail(error, "向量乘法尚未选择");
                        X86Reg dstReg, aReg, bReg;
                        if (!toX86(inst.operands()[0].reg(), dstReg) ||
                            !toX86(inst.operands()[1].reg(), aReg) ||
                            !inst.operands()[2].isPhysicalReg() ||
                            !toX86(inst.operands()[2].reg(), bReg))
                            return fail(error, "向量算术需要三个 XMM 寄存器");
                        if (dstReg == bReg && dstReg != aReg) {
                            if (inst.opcode() == MachineInstr::Opcode::Sub)
                                return fail(error, "向量减法的目的寄存器与右操作数冲突");
                            std::swap(aReg, bReg);
                        }
                        if (dstReg != aReg) emitXmmMove(out.instrs, dstReg, aReg, 128);
                        MCInst op;
                        op.opcode = inst.opcode() == MachineInstr::Opcode::Add
                            ? MCOpcode::PADDDrr : MCOpcode::PSUBDrr;
                        op.operands = {MCOperand::reg(dstReg), MCOperand::reg(bReg)};
                        out.instrs.push_back(op);
                        continue;
                    }
                    X86Reg dstReg, aReg, bReg;
                    if (!toX86(inst.operands()[0].reg(), dstReg)) break;
                    if (!toX86(inst.operands()[1].reg(), aReg)) break;
                    const MachineOperand& rhs = inst.operands()[2];
                    bool swappedRhs = false;

                    // dst 与右操作数同寄存器时，先 mov dst, a 会盖掉右操作数。
                    if (rhs.isPhysicalReg()) {
                        X86Reg rhsReg;
                        if (!toX86(rhs.reg(), rhsReg)) break;
                        if (dstReg == rhsReg && dstReg != aReg) {
                            if (inst.opcode() != MachineInstr::Opcode::Sub) {
                                // 加法/乘法可交换：dst 已是右操作数，改用原来的左操作数。
                                bReg = aReg;
                                aReg = rhsReg;
                                swappedRhs = true;
                            } else {
                                if (!function.hasTwoAddressScratch())
                                    return fail(error, "指令选择: 缺少二地址暂存槽");
                                MCInst save;
                                save.opcode = wide ? MCOpcode::MOV64mr : MCOpcode::MOV32mr;
                                save.operands = {MCOperand::memory(X86Reg::RBP, function.twoAddressScratchOffset()),
                                                 MCOperand::reg(wide ? x86As64(dstReg) : x86As32(dstReg))};
                                out.instrs.push_back(save);
                                emitRegMove(out.instrs, dstReg, aReg, wide);
                                MCInst subMem;
                                subMem.opcode = wide ? MCOpcode::SUB64rm : MCOpcode::SUB32rm;
                                subMem.operands = {MCOperand::reg(wide ? x86As64(dstReg) : x86As32(dstReg)),
                                                   MCOperand::memory(X86Reg::RBP, function.twoAddressScratchOffset())};
                                out.instrs.push_back(subMem);
                                continue;
                            }
                        }
                    }

                    // 先 mov dst, a（三地址码 -> 二地址码）。
                    MCInst mov;
                    mov.opcode = wide ? MCOpcode::MOV64rr : MCOpcode::MOV32rr;
                    mov.operands = {MCOperand::reg(wide ? x86As64(dstReg) : x86As32(dstReg)),
                                    MCOperand::reg(wide ? x86As64(aReg) : x86As32(aReg))};
                    // dst 与 a 相同（寄存器分配经常这样）时省略这条 mov。
                    if (dstReg != aReg) out.instrs.push_back(mov);

                    MCInst op;
                    if (rhs.kind() == MachineOperand::Kind::Immediate) {
                        if (inst.opcode() == MachineInstr::Opcode::Mul) break;  // imul 立即数形式未支持
                        op.opcode = inst.opcode() == MachineInstr::Opcode::Add
                            ? (wide ? MCOpcode::ADD64rr : MCOpcode::ADD32ri)
                            : (wide ? MCOpcode::SUB64ri : MCOpcode::SUB32ri);
                        if (inst.opcode() == MachineInstr::Opcode::Add && !wide)
                            op.opcode = MCOpcode::ADD32ri;
                        op.operands = {MCOperand::reg(wide ? x86As64(dstReg) : x86As32(dstReg)),
                                       MCOperand::imm(rhs.imm())};
                    } else if (rhs.isPhysicalReg()) {
                        if (!swappedRhs && !toX86(rhs.reg(), bReg)) break;
                        if (inst.opcode() == MachineInstr::Opcode::Mul) {
                            op.opcode = wide ? MCOpcode::IMUL64rr : MCOpcode::IMUL32rr;
                            op.operands = {MCOperand::reg(wide ? x86As64(dstReg) : x86As32(dstReg)),
                                           MCOperand::reg(wide ? x86As64(bReg) : x86As32(bReg))};
                        } else {
                            op.opcode = inst.opcode() == MachineInstr::Opcode::Add
                                ? (wide ? MCOpcode::ADD64rr : MCOpcode::ADD32rr)
                                : (wide ? MCOpcode::SUB64rr : MCOpcode::SUB32rr);
                            op.operands = {MCOperand::reg(wide ? x86As64(dstReg) : x86As32(dstReg)),
                                           MCOperand::reg(wide ? x86As64(bReg) : x86As32(bReg))};
                        }
                    } else {
                        break;
                    }
                    out.instrs.push_back(op);
                    continue;
                }

                case MachineInstr::Opcode::And:
                case MachineInstr::Opcode::Or:
                case MachineInstr::Opcode::Xor: {
                    if (isVectorInst(inst)) {
                        X86Reg dst, lhs, rhs;
                        if (inst.operands().size() != 3 ||
                            !toX86(inst.operands()[0].reg(), dst) ||
                            !toX86(inst.operands()[1].reg(), lhs) ||
                            !toX86(inst.operands()[2].reg(), rhs))
                            return fail(error, "向量位运算需要三个 XMM 寄存器");
                        if (dst == rhs) std::swap(lhs, rhs);
                        if (dst != lhs) emitXmmMove(out.instrs, dst, lhs, 128);
                        MCInst bitwise;
                        bitwise.opcode = inst.opcode() == MachineInstr::Opcode::And ? MCOpcode::PANDrr :
                            inst.opcode() == MachineInstr::Opcode::Or ? MCOpcode::PORrr : MCOpcode::PXORrr;
                        bitwise.operands = {MCOperand::reg(dst), MCOperand::reg(rhs)};
                        out.instrs.push_back(std::move(bitwise));
                        continue;
                    }
                    X86Reg dst, lhs, rhs;
                    if (inst.operands().size() != 3 ||
                        !toX86(inst.operands()[0].reg(), dst) ||
                        !toX86(inst.operands()[1].reg(), lhs) ||
                        !toX86(inst.operands()[2].reg(), rhs)) break;
                    if (dst == rhs) std::swap(lhs, rhs);
                    if (dst != lhs) emitRegMove(out.instrs, dst, lhs, wide);
                    MCInst bitwise;
                    bitwise.opcode = inst.opcode() == MachineInstr::Opcode::And ? MCOpcode::ANDrr :
                        inst.opcode() == MachineInstr::Opcode::Or ? MCOpcode::ORrr : MCOpcode::XORrr;
                    bitwise.operands = {MCOperand::reg(wide ? x86As64(dst) : x86As32(dst)),
                                        MCOperand::reg(wide ? x86As64(rhs) : x86As32(rhs))};
                    out.instrs.push_back(std::move(bitwise));
                    continue;
                }

                case MachineInstr::Opcode::Rotr:
                case MachineInstr::Opcode::Rotl: {
                    // rot* dst, src, amt → mov dst, src; ror/rol dst, amt
                    if (inst.operands().size() != 3 ||
                        !inst.operands()[0].isPhysicalReg() ||
                        !inst.operands()[1].isPhysicalReg()) break;
                    const bool left = inst.opcode() == MachineInstr::Opcode::Rotl;
                    X86Reg dst, src;
                    if (!toX86(inst.operands()[0].reg(), dst) ||
                        !toX86(inst.operands()[1].reg(), src)) break;
                    if (dst != src) emitRegMove(out.instrs, dst, src, wide);
                    const auto& amt = inst.operands()[2];
                    MCInst rot;
                    if (amt.kind() == MachineOperand::Kind::Immediate) {
                        const int64_t count = amt.imm();
                        if (count < 0 || count >= (wide ? 64 : 32)) break;
                        rot.opcode = left ? MCOpcode::ROLri : MCOpcode::RORri;
                        rot.operands = {MCOperand::reg(wide ? x86As64(dst) : x86As32(dst)),
                                        MCOperand::imm(count)};
                        out.instrs.push_back(std::move(rot));
                        continue;
                    }
                    X86Reg countReg;
                    if (!amt.isPhysicalReg() || !toX86(amt.reg(), countReg)) break;
                    const bool moveCount = countReg != X86Reg::RCX && countReg != X86Reg::ECX;
                    const bool saveCount = moveCount && dst != X86Reg::RCX;
                    if (saveCount) {
                        MCInst push;
                        push.opcode = MCOpcode::PUSH64r;
                        push.operands = {MCOperand::reg(X86Reg::RCX)};
                        out.instrs.push_back(push);
                    }
                    if (moveCount) emitRegMove(out.instrs, X86Reg::RCX, countReg, false);
                    rot.opcode = left ? MCOpcode::ROLcl : MCOpcode::RORcl;
                    rot.operands = {MCOperand::reg(wide ? x86As64(dst) : x86As32(dst))};
                    out.instrs.push_back(std::move(rot));
                    if (saveCount) {
                        MCInst pop;
                        pop.opcode = MCOpcode::POP64r;
                        pop.operands = {MCOperand::reg(X86Reg::RCX)};
                        out.instrs.push_back(pop);
                    }
                    continue;
                }

                case MachineInstr::Opcode::Select: {
                    if (inst.operands().size() == 4 &&
                        inst.operands()[0].isPhysicalReg() &&
                        inst.operands()[2].isPhysicalReg() &&
                        inst.operands()[3].isPhysicalReg()) {
                        X86Reg dst, yes, no;
                        if (toX86(inst.operands()[0].reg(), dst) &&
                            x86IsXMMRegister(dst) &&
                            toX86(inst.operands()[2].reg(), yes) &&
                            toX86(inst.operands()[3].reg(), no) &&
                            x86IsXMMRegister(yes) && x86IsXMMRegister(no)) {
                            X86Reg condition;
                            if (!toX86(inst.operands()[1].reg(), condition)) break;
                            const unsigned width = inst.width();
                            if (dst != no) emitXmmMove(out.instrs, dst, no, width);
                            MCInst compare;
                            compare.opcode = MCOpcode::CMP32ri;
                            compare.operands = {MCOperand::reg(x86As32(condition)), MCOperand::imm(0)};
                            out.instrs.push_back(compare);
                            std::string end;
                            do { end = "float.select." + std::to_string(switchLabel++); }
                            while (!blockLabels.insert(end).second);
                            MCInst jne;
                            jne.opcode = MCOpcode::JCC_E;
                            jne.operands = {MCOperand::symbol(end)};
                            out.instrs.push_back(jne);
                            if (dst != yes) emitXmmMove(out.instrs, dst, yes, width);
                            out.labels[end] = out.instrs.size();
                            out.labelAtInstr[out.instrs.size()] = end;
                            continue;
                        }
                    }
                    X86Reg dst, condition, yes, no;
                    if (inst.operands().size() != 4 ||
                        !toX86(inst.operands()[0].reg(), dst) ||
                        !toX86(inst.operands()[1].reg(), condition) ||
                        !toX86(inst.operands()[2].reg(), yes) ||
                        !toX86(inst.operands()[3].reg(), no)) break;
                    MCInst compare;
                    compare.opcode = MCOpcode::CMP32ri;
                    compare.operands = {MCOperand::reg(x86As32(condition)), MCOperand::imm(0)};
                    out.instrs.push_back(std::move(compare));
                    const bool preserveTrue = dst == yes;
                    if (!preserveTrue && dst != no) emitRegMove(out.instrs, dst, no, wide);
                    const X86Reg source = preserveTrue ? no : yes;
                    MCInst move;
                    move.opcode = preserveTrue ? MCOpcode::CMOVE : MCOpcode::CMOVNE;
                    move.operands = {MCOperand::reg(wide ? x86As64(dst) : x86As32(dst)),
                                     MCOperand::reg(wide ? x86As64(source) : x86As32(source))};
                    out.instrs.push_back(std::move(move));
                    continue;
                }

                case MachineInstr::Opcode::UDiv: case MachineInstr::Opcode::SDiv:
                case MachineInstr::Opcode::URem: case MachineInstr::Opcode::SRem:
                case MachineInstr::Opcode::Shl: case MachineInstr::Opcode::LShr:
                case MachineInstr::Opcode::AShr: {
                    using Op = MachineInstr::Opcode;
                    if (inst.operands().size() != 3 ||
                        (inst.width() != 32 && inst.width() != 64)) break;
                    X86Reg dst, lhs, rhs = X86Reg::RAX;
                    if (!inst.operands()[0].isPhysicalReg() ||
                        !inst.operands()[1].isPhysicalReg() ||
                        !toX86(inst.operands()[0].reg(), dst) ||
                        !toX86(inst.operands()[1].reg(), lhs)) break;
                    const bool shiftImm = (inst.opcode() == MachineInstr::Opcode::Shl ||
                                           inst.opcode() == MachineInstr::Opcode::LShr ||
                                           inst.opcode() == MachineInstr::Opcode::AShr) &&
                                          inst.operands()[2].kind() == MachineOperand::Kind::Immediate;
                    if (!shiftImm &&
                        (!inst.operands()[2].isPhysicalReg() ||
                         !toX86(inst.operands()[2].reg(), rhs))) break;

                    auto emit = [&](MCOpcode opcode, std::vector<MCOperand> operands) {
                        MCInst machine;
                        machine.opcode = opcode;
                        machine.operands = std::move(operands);
                        out.instrs.push_back(std::move(machine));
                    };
                    auto push = [&](X86Reg reg) {
                        emit(MCOpcode::PUSH64r, {MCOperand::reg(reg)});
                    };
                    auto pop = [&](X86Reg reg) {
                        emit(MCOpcode::POP64r, {MCOperand::reg(reg)});
                    };
                    const Op opcode = inst.opcode();
                    const bool shift = opcode == Op::Shl || opcode == Op::LShr || opcode == Op::AShr;
                    // Preserve fixed registers unless this instruction defines that register.
                    if (shift) {
                        const MachineOperand& countOp = inst.operands()[2];
                        if (countOp.kind() == MachineOperand::Kind::Immediate) {
                            const int64_t bits = wide ? 64 : 32;
                            int64_t count = countOp.imm();
                            if (count < 0) break;
                            count &= bits - 1;
                            if (dst != lhs) emitRegMove(out.instrs, dst, lhs, wide);
                            emit(opcode == Op::Shl ? MCOpcode::SHLri :
                                 opcode == Op::LShr ? MCOpcode::SHRri : MCOpcode::SARri,
                                 {MCOperand::reg(wide ? x86As64(dst) : x86As32(dst)),
                                  MCOperand::imm(count)});
                            continue;
                        }
                        const bool moveCount = rhs != X86Reg::RCX;
                        const bool saveCount = moveCount && dst != X86Reg::RCX;
                        const bool overlap = rhs == X86Reg::R11 && lhs != X86Reg::R11;
                        if (saveCount) push(X86Reg::RCX);
                        if (overlap) push(rhs);
                        if (lhs != X86Reg::R11) emitRegMove(out.instrs, X86Reg::R11, lhs, wide);
                        if (overlap) pop(X86Reg::RCX);
                        else if (moveCount) emitRegMove(out.instrs, X86Reg::RCX, rhs, false);
                        emit(opcode == Op::Shl ? MCOpcode::SHLcl :
                             opcode == Op::LShr ? MCOpcode::SHRcl : MCOpcode::SARcl,
                             {MCOperand::reg(wide ? X86Reg::R11 : X86Reg::R11D)});
                        if (saveCount) pop(X86Reg::RCX);
                    } else {
                        const bool saveAccumulator = dst != X86Reg::RAX;
                        const bool saveHigh = dst != X86Reg::RDX;
                        const bool fixedDivisor = rhs == X86Reg::RAX || rhs == X86Reg::RDX;
                        const bool stackDivisor = fixedDivisor && lhs == X86Reg::R11;
                        if (saveAccumulator) push(X86Reg::RAX);
                        if (saveHigh) push(X86Reg::RDX);
                        if (stackDivisor) push(rhs);
                        else if (fixedDivisor) emitRegMove(out.instrs, X86Reg::R11, rhs, wide);
                        if (lhs != X86Reg::RAX) emitRegMove(out.instrs, X86Reg::RAX, lhs, wide);
                        const bool sign = opcode == Op::SDiv || opcode == Op::SRem;
                        if (sign)
                            emit(wide ? MCOpcode::CQO : MCOpcode::CDQ, {});
                        else
                            emit(MCOpcode::MOV32ri, {MCOperand::reg(X86Reg::EDX), MCOperand::imm(0)});
                        std::vector<MCOperand> divisor;
                        if (!stackDivisor) {
                            const auto reg = fixedDivisor ? X86Reg::R11 : rhs;
                            divisor.push_back(MCOperand::reg(wide ? x86As64(reg) : x86As32(reg)));
                        }
                        emit(sign ? (wide ? MCOpcode::IDIV64 : MCOpcode::IDIV32) :
                                    (wide ? MCOpcode::DIV64 : MCOpcode::DIV32), std::move(divisor));
                        if (stackDivisor) pop(X86Reg::R11);
                        emitRegMove(out.instrs, X86Reg::R11,
                                    opcode == Op::SRem || opcode == Op::URem ? X86Reg::RDX : X86Reg::RAX,
                                    wide);
                        if (saveHigh) pop(X86Reg::RDX);
                        if (saveAccumulator) pop(X86Reg::RAX);
                    }
                    emitRegMove(out.instrs, dst, X86Reg::R11, wide);
                    continue;
                }

                case MachineInstr::Opcode::Trunc:
                case MachineInstr::Opcode::SExt:
                case MachineInstr::Opcode::ZExt: {
                    if (inst.operands().size() != 2) break;
                    const auto& source = inst.operands()[1];
                    X86Reg dst, src;
                    if (!source.isPhysicalReg() || !inst.operands()[0].isPhysicalReg() ||
                        !toX86(source.reg(), src) || !toX86(inst.operands()[0].reg(), dst)) break;
                    const unsigned from = source.valueWidth();
                    const unsigned to = inst.width();
                    const bool trunc = inst.opcode() == MachineInstr::Opcode::Trunc;
                    if (!from || !to || from > 64 || to > 64 ||
                        (trunc ? from <= to : from >= to)) break;

                    const unsigned width = to > 32 ? 64 : 32;
                    const unsigned bits = trunc ? to : from;
                    const bool sign = inst.opcode() == MachineInstr::Opcode::SExt;
                    const bool copyWide = width == 64 && (sign || bits > 32);
                    if (dst != src || !copyWide)
                        emitRegMove(out.instrs, dst, src, copyWide);
                    if (bits < width && !(width == 64 && bits == 32 && !sign)) {
                        const auto reg = MCOperand::reg(width == 64 ? x86As64(dst) : x86As32(dst));
                        const auto count = MCOperand::imm(width - bits);
                        MCInst shift;
                        shift.opcode = MCOpcode::SHLri;
                        shift.operands = {reg, count};
                        out.instrs.push_back(shift);
                        shift.opcode = sign ? MCOpcode::SARri : MCOpcode::SHRri;
                        out.instrs.push_back(shift);
                    }
                    continue;
                }

                case MachineInstr::Opcode::FPTrunc:
                case MachineInstr::Opcode::FPExt:
                case MachineInstr::Opcode::FPToSI:
                case MachineInstr::Opcode::FPToUI:
                case MachineInstr::Opcode::SIToFP:
                case MachineInstr::Opcode::UIToFP: {
                    if (inst.operands().size() != 2) break;
                    X86Reg dst, src;
                    if (!toX86(inst.operands()[0].reg(), dst) ||
                        !toX86(inst.operands()[1].reg(), src)) break;
                    const unsigned fromWidth = inst.operands()[1].valueWidth();
                    const unsigned toWidth = inst.width();
                    MCInst cvt;
                    switch (inst.opcode()) {
                        case MachineInstr::Opcode::FPTrunc:
                            if (!x86IsXMMRegister(dst) || !x86IsXMMRegister(src)) break;
                            cvt.opcode = MCOpcode::CVTSD2SSrr;
                            cvt.operands = {MCOperand::reg(dst), MCOperand::reg(src)};
                            break;
                        case MachineInstr::Opcode::FPExt:
                            if (!x86IsXMMRegister(dst) || !x86IsXMMRegister(src)) break;
                            cvt.opcode = MCOpcode::CVTSS2SDrr;
                            cvt.operands = {MCOperand::reg(dst), MCOperand::reg(src)};
                            break;
                        case MachineInstr::Opcode::FPToUI: {
                            if (!x86IsXMMRegister(src)) break;
                            // 8/16 位目标：语言层已保证 0 <= v < 2^bits <= 2^16 < 2^31，
                            // 单条 32 位截断转换的低位就是目标值，不需要分段。
                            if (toWidth <= 16) {
                                cvt.opcode = fromWidth == 32 ? MCOpcode::CVTTSS2SI32rr
                                                             : MCOpcode::CVTTSD2SI32rr;
                                cvt.operands = {MCOperand::reg(x86As32(dst)),
                                                MCOperand::reg(src)};
                                break;
                            }
                            const bool wideTo = toWidth == 64;
                            X86Reg threshold = X86Reg::XMM14;
                            X86Reg remainder = X86Reg::XMM15;
                            if (src == threshold) threshold = X86Reg::XMM15;
                            if (src == remainder)
                                remainder = threshold == X86Reg::XMM14 ? X86Reg::XMM15
                                                                       : X86Reg::XMM14;

                            const std::string prefix =
                                function.name() + "$uconv" + std::to_string(++unsignedConversionLabel);
                            const std::string high = prefix + "h";
                            const std::string end = prefix + "e";
                            blockLabels.insert(high);
                            blockLabels.insert(end);

                            // 分段阈值：32 位目标取 2^31，64 位目标取 2^63。
                            const uint64_t thresholdBits = wideTo
                                ? (fromWidth == 32 ? 0x5F000000ull : 0x43E0000000000000ull)
                                : (fromWidth == 32 ? 0x4F000000ull : 0x41E0000000000000ull);

                            MCInst loadThreshold;
                            loadThreshold.opcode = thresholdBits <= UINT32_MAX ? MCOpcode::MOV32ri : MCOpcode::MOV64ri;
                            loadThreshold.operands = {
                                MCOperand::reg(thresholdBits <= UINT32_MAX ? X86Reg::R10D : X86Reg::R10),
                                MCOperand::imm(static_cast<int64_t>(thresholdBits))};
                            out.instrs.push_back(loadThreshold);
                            MCInst thresholdToXmm;
                            thresholdToXmm.opcode = thresholdBits <= UINT32_MAX ? MCOpcode::MOV32toXMMrr : MCOpcode::MOV64toXMMrr;
                            thresholdToXmm.operands = {MCOperand::reg(threshold),
                                                       MCOperand::reg(thresholdBits <= UINT32_MAX ? X86Reg::R10D : X86Reg::R10)};
                            out.instrs.push_back(thresholdToXmm);

                            MCInst compare;
                            compare.opcode = fromWidth == 32 ? MCOpcode::UCOMISSrr : MCOpcode::UCOMISDrr;
                            compare.operands = {MCOperand::reg(src), MCOperand::reg(threshold)};
                            out.instrs.push_back(compare);
                            MCInst branchHigh;
                            branchHigh.opcode = MCOpcode::JCC_AE;
                            branchHigh.operands = {MCOperand::symbol(high)};
                            out.instrs.push_back(branchHigh);

                            MCInst low;
                            low.opcode = wideTo
                                ? (fromWidth == 32 ? MCOpcode::CVTTSS2SI64rr : MCOpcode::CVTTSD2SI64rr)
                                : (fromWidth == 32 ? MCOpcode::CVTTSS2SI32rr : MCOpcode::CVTTSD2SI32rr);
                            low.operands = {MCOperand::reg(wideTo ? x86As64(dst) : x86As32(dst)),
                                            MCOperand::reg(src)};
                            out.instrs.push_back(low);
                            MCInst jumpEnd;
                            jumpEnd.opcode = MCOpcode::JMP;
                            jumpEnd.operands = {MCOperand::symbol(end)};
                            out.instrs.push_back(jumpEnd);

                            out.labels[high] = out.instrs.size();
                            out.labelAtInstr[out.instrs.size()] = high;
                            emitXmmMove(out.instrs, remainder, src, fromWidth);
                            MCInst subtract;
                            subtract.opcode = fromWidth == 32 ? MCOpcode::SUBSSrr : MCOpcode::SUBSDrr;
                            subtract.operands = {MCOperand::reg(remainder), MCOperand::reg(threshold)};
                            out.instrs.push_back(subtract);
                            MCInst highConvert;
                            highConvert.opcode = wideTo
                                ? (fromWidth == 32 ? MCOpcode::CVTTSS2SI64rr : MCOpcode::CVTTSD2SI64rr)
                                : (fromWidth == 32 ? MCOpcode::CVTTSS2SI32rr : MCOpcode::CVTTSD2SI32rr);
                            highConvert.operands = {MCOperand::reg(wideTo ? X86Reg::R11 : X86Reg::R11D),
                                                    MCOperand::reg(remainder)};
                            out.instrs.push_back(highConvert);
                            MCInst signBit;
                            signBit.opcode = wideTo ? MCOpcode::MOV64ri : MCOpcode::MOV32ri;
                            signBit.operands = {
                                MCOperand::reg(wideTo ? X86Reg::R10 : X86Reg::R10D),
                                MCOperand::imm(wideTo ? static_cast<int64_t>(0x8000000000000000ULL)
                                                      : 0x80000000LL)};
                            out.instrs.push_back(signBit);
                            MCInst combine;
                            combine.opcode = MCOpcode::ORrr;
                            combine.operands = {MCOperand::reg(wideTo ? X86Reg::R11 : X86Reg::R11D),
                                                MCOperand::reg(wideTo ? X86Reg::R10 : X86Reg::R10D)};
                            out.instrs.push_back(combine);
                            MCInst moveHigh;
                            moveHigh.opcode = wideTo ? MCOpcode::MOV64rr : MCOpcode::MOV32rr;
                            moveHigh.operands = {MCOperand::reg(wideTo ? x86As64(dst) : x86As32(dst)),
                                                 MCOperand::reg(wideTo ? X86Reg::R11 : X86Reg::R11D)};
                            out.instrs.push_back(moveHigh);

                            out.labels[end] = out.instrs.size();
                            out.labelAtInstr[out.instrs.size()] = end;
                            continue;
                        }
                        case MachineInstr::Opcode::FPToSI:
                            if (!x86IsXMMRegister(src)) break;
                            if (toWidth == 64)
                                cvt.opcode = fromWidth == 32 ? MCOpcode::CVTTSS2SI64rr : MCOpcode::CVTTSD2SI64rr;
                            else
                                cvt.opcode = fromWidth == 32 ? MCOpcode::CVTTSS2SI32rr : MCOpcode::CVTTSD2SI32rr;
                            cvt.operands = {MCOperand::reg(toWidth == 64 ? x86As64(dst) : x86As32(dst)),
                                            MCOperand::reg(src)};
                            break;
                        case MachineInstr::Opcode::UIToFP: {
                            if (!x86IsXMMRegister(dst)) break;
                            const bool toFloat = toWidth == 32;
                            // <=16 位：uint16 上界 2^16-1 远小于 2^31，零扩展后按
                            // 32 位有符号转换即得精确结果。
                            if (fromWidth <= 16) {
                                cvt.opcode = toFloat ? MCOpcode::CVTSI32toSSrr
                                                     : MCOpcode::CVTSI32toSDrr;
                                cvt.operands = {MCOperand::reg(dst),
                                                MCOperand::reg(x86As32(src))};
                                break;
                            }
                            // 32 位：uint32 超过 int32 上界，但一定放得进 int64；
                            // double 可精确表示，float 只是一次正确舍入。
                            if (fromWidth == 32) {
                                MCInst extend;
                                extend.opcode = MCOpcode::MOV32rr;
                                extend.operands = {MCOperand::reg(X86Reg::R11D),
                                                   MCOperand::reg(x86As32(src))};
                                out.instrs.push_back(extend);
                                cvt.opcode = toFloat ? MCOpcode::CVTSI64toSSrr
                                                     : MCOpcode::CVTSI64toSDrr;
                                cvt.operands = {MCOperand::reg(dst),
                                                MCOperand::reg(X86Reg::R11)};
                                break;
                            }
                            // 64 位：最高位为 0 时直接转换；否则用
                            // (v>>1)|(v&1) 保留粘滞位后转换，再把结果加倍。
                            const std::string prefix =
                                function.name() + "$uitofp" + std::to_string(++unsignedConversionLabel);
                            const std::string high = prefix + "h";
                            const std::string end = prefix + "e";
                            blockLabels.insert(high);
                            blockLabels.insert(end);

                            MCInst moveValue;
                            moveValue.opcode = MCOpcode::MOV64rr;
                            moveValue.operands = {MCOperand::reg(X86Reg::R11),
                                                  MCOperand::reg(x86As64(src))};
                            out.instrs.push_back(moveValue);
                            MCInst testHigh;
                            testHigh.opcode = MCOpcode::CMP64ri;
                            testHigh.operands = {MCOperand::reg(X86Reg::R11),
                                                 MCOperand::imm(0)};
                            out.instrs.push_back(testHigh);
                            MCInst branchHigh;
                            branchHigh.opcode = MCOpcode::JCC_L;
                            branchHigh.operands = {MCOperand::symbol(high)};
                            out.instrs.push_back(branchHigh);

                            MCInst lowConvert;
                            lowConvert.opcode = toFloat ? MCOpcode::CVTSI64toSSrr
                                                        : MCOpcode::CVTSI64toSDrr;
                            lowConvert.operands = {MCOperand::reg(dst),
                                                   MCOperand::reg(X86Reg::R11)};
                            out.instrs.push_back(lowConvert);
                            MCInst jumpEnd;
                            jumpEnd.opcode = MCOpcode::JMP;
                            jumpEnd.operands = {MCOperand::symbol(end)};
                            out.instrs.push_back(jumpEnd);

                            out.labels[high] = out.instrs.size();
                            out.labelAtInstr[out.instrs.size()] = high;
                            MCInst keepBit;
                            keepBit.opcode = MCOpcode::MOV64rr;
                            keepBit.operands = {MCOperand::reg(X86Reg::R10),
                                                MCOperand::reg(X86Reg::R11)};
                            out.instrs.push_back(keepBit);
                            MCInst bitToTop;
                            bitToTop.opcode = MCOpcode::SHLri;
                            bitToTop.operands = {MCOperand::reg(X86Reg::R10), MCOperand::imm(63)};
                            out.instrs.push_back(bitToTop);
                            MCInst bitToLow;
                            bitToLow.opcode = MCOpcode::SHRri;
                            bitToLow.operands = {MCOperand::reg(X86Reg::R10), MCOperand::imm(63)};
                            out.instrs.push_back(bitToLow);
                            MCInst shiftHigh;
                            shiftHigh.opcode = MCOpcode::SHRri;
                            shiftHigh.operands = {MCOperand::reg(X86Reg::R11), MCOperand::imm(1)};
                            out.instrs.push_back(shiftHigh);
                            MCInst sticky;
                            sticky.opcode = MCOpcode::ORrr;
                            sticky.operands = {MCOperand::reg(X86Reg::R11),
                                               MCOperand::reg(X86Reg::R10)};
                            out.instrs.push_back(sticky);
                            MCInst highConvert;
                            highConvert.opcode = toFloat ? MCOpcode::CVTSI64toSSrr
                                                         : MCOpcode::CVTSI64toSDrr;
                            highConvert.operands = {MCOperand::reg(dst),
                                                    MCOperand::reg(X86Reg::R11)};
                            out.instrs.push_back(highConvert);
                            MCInst doubleIt;
                            doubleIt.opcode = toFloat ? MCOpcode::ADDSSrr : MCOpcode::ADDSDrr;
                            doubleIt.operands = {MCOperand::reg(dst), MCOperand::reg(dst)};
                            out.instrs.push_back(doubleIt);

                            out.labels[end] = out.instrs.size();
                            out.labelAtInstr[out.instrs.size()] = end;
                            continue;
                        }
                        case MachineInstr::Opcode::SIToFP:
                            if (!x86IsXMMRegister(dst)) break;
                            cvt.opcode = toWidth == 32
                                ? (fromWidth == 64 ? MCOpcode::CVTSI64toSSrr : MCOpcode::CVTSI32toSSrr)
                                : (fromWidth == 64 ? MCOpcode::CVTSI64toSDrr : MCOpcode::CVTSI32toSDrr);
                            cvt.operands = {MCOperand::reg(dst),
                                            MCOperand::reg(fromWidth == 64 ? x86As64(src) : x86As32(src))};
                            break;
                        default:
                            break;
                    }
                    out.instrs.push_back(cvt);
                    continue;
                }

                case MachineInstr::Opcode::FCmp: {
                    if (inst.operands().size() != 3) break;
                    X86Reg result, lhs, rhs;
                    if (!toX86(inst.operands()[0].reg(), result) ||
                        !toX86(inst.operands()[1].reg(), lhs) ||
                        !toX86(inst.operands()[2].reg(), rhs)) break;
                    if (!x86IsXMMRegister(lhs) || !x86IsXMMRegister(rhs)) break;
                    unsigned width = inst.operands()[1].valueWidth() == 32 ? 32 : 64;
                    const unsigned rhsWidth = inst.operands()[2].valueWidth();
                    X86Reg cmpLhs = lhs;
                    X86Reg cmpRhs = rhs;
                    if (width == 32 && rhsWidth == 64) {
                        cmpRhs = X86Reg::XMM14;
                        MCInst cvt;
                        cvt.opcode = MCOpcode::CVTSD2SSrr;
                        cvt.operands = {MCOperand::reg(cmpRhs), MCOperand::reg(rhs)};
                        out.instrs.push_back(cvt);
                    } else if (width == 64 && rhsWidth == 32) {
                        cmpRhs = X86Reg::XMM14;
                        MCInst cvt;
                        cvt.opcode = MCOpcode::CVTSS2SDrr;
                        cvt.operands = {MCOperand::reg(cmpRhs), MCOperand::reg(rhs)};
                        out.instrs.push_back(cvt);
                    }
                    MCInst cmp;
                    cmp.opcode = width == 32 ? MCOpcode::UCOMISSrr : MCOpcode::UCOMISDrr;
                    cmp.operands = {MCOperand::reg(cmpLhs), MCOperand::reg(cmpRhs)};
                    out.instrs.push_back(cmp);

                    // 浮点比较统一落成 i32 结果，再由普通 CondJump 按 0/非0 分支。
                    // 不把 UCOMIS* 的组合标志压成单条 JCC，避免 NaN 语义失真。
                    emitFloatCmpResult(out.instrs, result, inst.predicate());
                    continue;
                }

                case MachineInstr::Opcode::ICmp: {
                    // 操作数：[结果, 左, 右]。落成 cmp 左, 右 并记下谓词。
                    if (inst.operands().size() != 3) break;
                    const MachineOperand& result = inst.operands()[0];
                    const MachineOperand& lhs = inst.operands()[1];
                    const MachineOperand& rhs = inst.operands()[2];
                    if (!result.isPhysicalReg() || !lhs.isPhysicalReg()) break;

                    X86Reg lhsReg;
                    if (!toX86(lhs.reg(), lhsReg)) break;

                    X86Reg resultReg;
                    if (!toX86(result.reg(), resultReg)) break;

                    MCInst cmp;
                    if (rhs.kind() == MachineOperand::Kind::Immediate) {
                        cmp.opcode = wide ? MCOpcode::CMP64rr : MCOpcode::CMP32ri;
                        if (!wide) {
                            cmp.opcode = MCOpcode::CMP32ri;
                            cmp.operands = {MCOperand::reg(x86As32(lhsReg)),
                                            MCOperand::imm(rhs.imm())};
                        } else {
                            break;   // 64 位立即数比较未支持
                        }
                    } else if (rhs.isPhysicalReg()) {
                        X86Reg rhsReg;
                        if (!toX86(rhs.reg(), rhsReg)) break;
                        cmp.opcode = wide ? MCOpcode::CMP64rr : MCOpcode::CMP32rr;
                        cmp.operands = {MCOperand::reg(wide ? x86As64(lhsReg) : x86As32(lhsReg)),
                                        MCOperand::reg(wide ? x86As64(rhsReg) : x86As32(rhsReg))};
                    } else {
                        break;
                    }
                    out.instrs.push_back(cmp);

                    if (inst.branchOnlyCompare()) {
                        const auto* cursor = &inst + 1;
                        const auto* end = block.instrs().data() + block.instrs().size();
                        const MachineInstr* branch = nullptr;
                        bool resultClobbered = false;
                        auto touchesCompareReg = [&](const MachineInstr& candidate) {
                            for (const auto& operand : candidate.operands()) {
                                if (!operand.isPhysicalReg()) continue;
                                for (const auto& cmpOp : inst.operands()) {
                                    if (cmpOp.isPhysicalReg() &&
                                        cmpOp.reg() == operand.reg())
                                        return true;
                                }
                            }
                            return false;
                        };
                        for (; cursor != end; ++cursor) {
                            const auto op = cursor->opcode();
                            const bool flagSafe = op == MachineInstr::Opcode::Copy ||
                                                  op == MachineInstr::Opcode::Load ||
                                                  op == MachineInstr::Opcode::Store ||
                                                  op == MachineInstr::Opcode::LEA;
                            if (flagSafe) {
                                // Moving the compare past this instruction is
                                // only valid if it neither reads nor writes a
                                // compare operand; otherwise the fused branch
                                // would use a stale source or clobbered result.
                                if (touchesCompareReg(*cursor)) {
                                    resultClobbered = true;
                                    break;
                                }
                                continue;
                            }
                            if (op == MachineInstr::Opcode::CondJump &&
                                !cursor->operands().empty() &&
                                cursor->operands()[0].reg() == result.reg())
                                branch = cursor;
                            break;
                        }
                        if (branch && !resultClobbered) {
                            pendingCondition = conditionCodeFor(inst.predicate());
                            hasPendingCondition = true;
                            continue;
                        }
                    }

                    // 比较结果也要落进寄存器：ICmp 的结果是一个 0/1 的 i1，
                    // 后面可能被存进变量、当实参、参与算术。只设标志位的话
                    // 那些用法会读到上一次留在寄存器里的垃圾（静默算错）。
                    MCInst setcc;
                    setcc.opcode = MCOpcode::SETCC;
                    setcc.operands = {
                        MCOperand::reg(x86As64(resultReg)),
                        MCOperand::imm(conditionCodeFor(inst.predicate()))};
                    out.instrs.push_back(setcc);

                    MCInst zext;
                    zext.opcode = MCOpcode::MOVZX32rr;
                    zext.operands = {MCOperand::reg(x86As32(resultReg)),
                                     MCOperand::reg(x86As64(resultReg))};
                    out.instrs.push_back(zext);

                    continue;
                }

                case MachineInstr::Opcode::LEA: {
                    const auto& operands = inst.operands();
                    X86Reg dst, base;
                    if ((operands.size() != 3 && operands.size() != 4) ||
                        !toX86(operands[0].reg(), dst) || !toX86(operands[1].reg(), base)) break;
                    MCInst address;
                    const bool wideLea = inst.width() != 32;
                    if (operands.size() == 3) {
                        address.opcode = wideLea ? MCOpcode::LEA64rm : MCOpcode::LEA32rm;
                        address.operands = {MCOperand::reg(dst),
                            MCOperand::memory(base, static_cast<int32_t>(operands[2].imm()))};
                    } else {
                        X86Reg index;
                        if (!toX86(operands[2].reg(), index)) break;
                        address.opcode = wideLea ? MCOpcode::LEA64scaled : MCOpcode::LEA32scaled;
                        address.operands = {MCOperand::reg(dst), MCOperand::reg(base),
                                            MCOperand::reg(index), MCOperand::imm(operands[3].imm())};
                    }
                    out.instrs.push_back(std::move(address));
                    continue;
                }

                case MachineInstr::Opcode::Alloca: {
                    // alloca 的结果是「这个局部变量在栈上的地址」。
                    // 帧布局已经把它改写成 [rbp+offset]，这里用 lea 取地址。
                    if (inst.operands().size() != 2) break;
                    X86Reg dstReg;
                    if (!toX86(inst.operands()[0].reg(), dstReg)) break;
                    const MachineOperand& addr = inst.operands()[1];
                    if (!addr.isMemory()) break;
                    X86Reg base;
                    if (!toX86(addr.memoryBase(), base)) break;

                    MCInst mi;
                    mi.opcode = MCOpcode::LEA64rm;
                    mi.operands = {MCOperand::reg(x86As64(dstReg)),
                                   MCOperand::memory(base,
                                       static_cast<int32_t>(addr.memoryDisp()))};
                    out.instrs.push_back(mi);
                    continue;
                }

                case MachineInstr::Opcode::Load: {
                    const unsigned width = inst.width();
                    if (width != 1 && width != 8 && width != 16 && width != 32 && width != 64 &&
                        width != 128)
                        return fail(error, "原生访存不支持位宽 " + std::to_string(width));
                    if (inst.operands().size() != 2) break;
                    X86Reg dstReg;
                    if (!toX86(inst.operands()[0].reg(), dstReg)) break;
                    const MachineOperand& addr = inst.operands()[1];
                    X86Reg base;
                    int32_t disp = 0;
                    if (addr.isMemory()) {
                        if (!toX86(addr.memoryBase(), base)) break;
                        disp = static_cast<int32_t>(addr.memoryDisp());
                    } else if (addr.isPhysicalReg()) {
                        // 地址在寄存器里（alloca 的结果）。用 [reg] 间接寻址。
                        if (!toX86(addr.reg(), base)) break;
                    } else {
                        break;
                    }

                    MCInst mi;
                    if (x86IsXMMRegister(dstReg)) {
                        // 浮点访存直接用 SSE 指令：一条代替「通用寄存器中转 +
                        // movq/movd」。同时也修掉「按 8 字节读 float 槽」的
                        // 隐式耦合：movss 只读 4 字节，高 32 位被清零。
                        if (inst.width() == 128) {
                            mi.opcode = inst.align() >= 16 ? MCOpcode::MOVDQArm : MCOpcode::MOVDQUrm;
                            mi.operands = {MCOperand::reg(dstReg), MCOperand::memory(base, disp)};
                            out.instrs.push_back(mi);
                            continue;
                        }
                        if (inst.width() != 32 && inst.width() != 64)
                            return fail(error, "浮点访存只支持 32/64 位");
                        mi.opcode = inst.width() == 32 ? MCOpcode::MOVSSrm : MCOpcode::MOVSDrm;
                        mi.operands = {MCOperand::reg(dstReg), MCOperand::memory(base, disp)};
                        out.instrs.push_back(mi);
                        continue;
                    } else {
                        mi.opcode = wide ? MCOpcode::MOV64rm :
                            inst.width() <= 8 ? MCOpcode::MOVZX8rm :
                            inst.width() <= 16 ? MCOpcode::MOVZX16rm : MCOpcode::MOV32rm;
                        mi.operands = {MCOperand::reg(wide ? x86As64(dstReg) : x86As32(dstReg)),
                                       MCOperand::memory(base, disp)};
                    }
                    out.instrs.push_back(mi);
                    continue;
                }

                case MachineInstr::Opcode::Store: {
                    const unsigned width = inst.width();
                    if (width != 1 && width != 8 && width != 16 && width != 32 && width != 64 &&
                        width != 128)
                        return fail(error, "原生访存不支持位宽 " + std::to_string(width));
                    // Store 没有结果值，操作数是 [值, 地址]。
                    if (inst.operands().size() != 2) break;
                    const MachineOperand& src = inst.operands()[0];
                    const MachineOperand& addr = inst.operands()[1];
                    if (!src.isPhysicalReg()) break;
                    X86Reg srcReg, base;
                    if (!toX86(src.reg(), srcReg)) break;
                    int32_t disp = 0;
                    if (addr.isMemory()) {
                        if (!toX86(addr.memoryBase(), base)) break;
                        disp = static_cast<int32_t>(addr.memoryDisp());
                    } else if (addr.isPhysicalReg()) {
                        if (!toX86(addr.reg(), base)) break;
                    } else {
                        break;
                    }

                    MCInst mi;
                    if (x86IsXMMRegister(srcReg)) {
                        // 与 Load 对称：直接用 SSE 存储，避免经通用寄存器中转。
                        // float 只写 4 字节，不会把高 32 位的旧内容写进槽里。
                        if (inst.width() == 128) {
                            mi.opcode = inst.align() >= 16 ? MCOpcode::MOVDQAmr : MCOpcode::MOVDQUmr;
                            mi.operands = {MCOperand::memory(base, disp), MCOperand::reg(srcReg)};
                            out.instrs.push_back(mi);
                            continue;
                        }
                        if (inst.width() != 32 && inst.width() != 64)
                            return fail(error, "浮点访存只支持 32/64 位");
                        mi.opcode = inst.width() == 32 ? MCOpcode::MOVSSmr : MCOpcode::MOVSDmr;
                        mi.operands = {MCOperand::memory(base, disp), MCOperand::reg(srcReg)};
                    } else {
                        mi.opcode = wide ? MCOpcode::MOV64mr :
                            inst.width() <= 8 ? MCOpcode::MOV8mr :
                            inst.width() <= 16 ? MCOpcode::MOV16mr : MCOpcode::MOV32mr;
                        mi.operands = {MCOperand::memory(base, disp),
                                       MCOperand::reg(wide ? x86As64(srcReg) : x86As32(srcReg))};
                    }
                    out.instrs.push_back(mi);
                    continue;
                }

                case MachineInstr::Opcode::Ret: {
                    // 返回值位置由调用降级固定（标量 rax/xmm0；小聚合 rax+rdx）。
                    // 顺序很重要：
                    //   1. 把返回值搬进该寄存器；
                    //   2. 恢复被调用者保存寄存器 + lea rsp,[rbp] + pop rbp（帧布局给出的尾声）；
                    //   3. ret。
                    // 如果先恢复再搬返回值，rbx 之类的寄存器已经被恢复成
                    // 调用者的值，返回的就是垃圾。
                    std::vector<unsigned> returnRegs;
                    for (const MachineOperand& op : inst.operands())
                        if (op.isFixedReturn()) returnRegs.push_back(op.reg());
                    if (returnRegs.empty())
                        returnRegs.push_back(MachineRegisterInfo::PHYS_RAX);

                    std::vector<const MachineOperand*> values;
                    for (const MachineOperand& op : inst.operands()) {
                        if (op.isFixedReturn() || op.isImplicit()) continue;
                        if (op.kind() == MachineOperand::Kind::BlockAddress) continue;
                        values.push_back(&op);
                    }
                    if (values.size() > returnRegs.size())
                        return fail(error, "指令选择: 返回值与固定返回寄存器数量不一致");
                    // 小聚合返回是一组并行拷贝：字段 0 在 rax、字段 1 在 rdx。
                    // 长度常常已经被分到 rax。若先把指针写进 rax，再从 rax 搬长度，
                    // 读到的是指针，string 的长度就变成一个地址，拼接时按超大长度溢出。
                    struct RetCopy {
                        X86Reg src;
                        X86Reg dst;
                        bool xmm = false;
                        bool wide = true;
                        unsigned width = 64;
                    };
                    std::vector<RetCopy> copies;
                    for (size_t vi = 0; vi < values.size(); ++vi) {
                        const MachineOperand* value = values[vi];
                        if (!value->isPhysicalReg()) continue;
                        X86Reg src, dst;
                        if (!toX86(value->reg(), src) || !toX86(returnRegs[vi], dst) ||
                            src == dst)
                            continue;
                        const unsigned fieldWidth = value->valueWidth() ? value->valueWidth()
                                                                        : inst.width();
                        RetCopy copy;
                        copy.src = src;
                        copy.dst = dst;
                        copy.xmm = x86IsXMMRegister(src) || x86IsXMMRegister(dst);
                        copy.wide = fieldWidth == 64;
                        copy.width = fieldWidth;
                        copies.push_back(copy);
                    }
                    auto sameGpr = [](X86Reg a, X86Reg b) {
                        return !x86IsXMMRegister(a) && !x86IsXMMRegister(b) &&
                               x86As64(a) == x86As64(b);
                    };
                    auto emitCopy = [&](const RetCopy& copy) {
                        MCInst mov;
                        if (copy.xmm) {
                            mov.opcode = copy.width == 32 ? MCOpcode::MOVSSrr : MCOpcode::MOVSDrr;
                            mov.operands = {MCOperand::reg(copy.dst), MCOperand::reg(copy.src)};
                        } else {
                            mov.opcode = copy.wide ? MCOpcode::MOV64rr : MCOpcode::MOV32rr;
                            mov.operands = {
                                MCOperand::reg(copy.wide ? x86As64(copy.dst) : x86As32(copy.dst)),
                                MCOperand::reg(copy.wide ? x86As64(copy.src) : x86As32(copy.src))};
                        }
                        out.instrs.push_back(mov);
                    };
                    std::vector<char> emitted(copies.size(), 0);
                    for (int spin = 0; spin < 4 && !copies.empty(); ++spin) {
                        bool all = true;
                        bool moved = false;
                        for (size_t i = 0; i < copies.size(); ++i) {
                            if (emitted[i]) continue;
                            all = false;
                            bool clobber = false;
                            if (!copies[i].xmm) {
                                for (size_t j = 0; j < copies.size(); ++j) {
                                    if (i == j || emitted[j] || copies[j].xmm) continue;
                                    if (sameGpr(copies[i].dst, copies[j].src)) clobber = true;
                                }
                            }
                            if (clobber) continue;
                            emitCopy(copies[i]);
                            emitted[i] = 1;
                            moved = true;
                        }
                        if (all) break;
                        if (moved) continue;
                        // 环：rax→rdx、rdx→rax。先把其中一个源寄到空闲寄存器。
                        for (size_t i = 0; i < copies.size(); ++i) {
                            if (emitted[i] || copies[i].xmm) continue;
                            X86Reg scratch = X86Reg::R11;
                            for (const RetCopy& other : copies) {
                                if (sameGpr(other.src, scratch)) scratch = X86Reg::R10;
                            }
                            emitRegMove(out.instrs, scratch, copies[i].src, copies[i].wide);
                            copies[i].src = scratch;
                            break;
                        }
                    }
                    for (const MCInst& mc : function.epilogue()) out.instrs.push_back(mc);
                    MCInst ret;
                    ret.opcode = MCOpcode::RET;
                    out.instrs.push_back(ret);
                    continue;
                }

                case MachineInstr::Opcode::Call: {
                    // 形态一：操作数直接是符号。
                    if (inst.operands().size() == 1 &&
                        inst.operands()[0].kind() == MachineOperand::Kind::GlobalAddress) {
                        MCInst mi;
                        mi.opcode = MCOpcode::CALL;
                        mi.operands = {MCOperand::symbol(inst.operands()[0].symbol())};
                        out.instrs.push_back(mi);
                        continue;
                    }
                    // 形态二：直接调用（被调用者是函数地址）或经寄存器的间接调用。
                    // 操作数布局：[返回值目的寄存器, 被调用者, 实参..., 标记...]。
                    //
                    // 实参/返回值/破坏信息由调用降级在寄存器分配之前写好，
                    // 这里只按标记发射搬运，不再判断调用约定。
                    if (inst.operands().size() < 2)
                        return fail(error, "指令选择: 调用缺少目标");
                    const auto& callee = inst.operands()[1];
                    const bool indirect = callee.isPhysicalReg();
                    if (indirect) {
                        X86Reg reg;
                        if (!toX86(callee.reg(), reg))
                            return fail(error, "指令选择: 调用目标寄存器编号越界");
                        // R10 is reserved for reloads. R11 remains available for move cycles.
                        if (reg != X86Reg::R10) emitRegMove(out.instrs, X86Reg::R10, reg, true);
                    } else if (callee.kind() != MachineOperand::Kind::FunctionAddress) {
                        return fail(error, "指令选择: 调用目标必须是函数符号或物理寄存器");
                    }

                    // 实参位置：FixedArg 记录「第几个实参 -> 哪个物理寄存器」。
                    // 没有 FixedArg 的实参是栈上传参，调用降级已经生成了
                    // Store，帧布局把它落成 [rbp+offset]，这里不再搬运。
                    std::unordered_map<unsigned, const MachineOperand*> argTarget;
                    unsigned returnReg = MachineRegisterInfo::PHYS_RAX;
                    for (const MachineOperand& op : inst.operands()) {
                        if (op.isFixedArg()) argTarget[op.fixedArgIndex()] = &op;
                        else if (op.isFixedReturn()) returnReg = op.reg();
                    }

                    std::vector<RegMove> argMoves;
                    std::vector<MCInst> argLoads;
                    unsigned ordinal = 0;
                    for (size_t i = 2; i < inst.operands().size(); ++i) {
                        const MachineOperand& arg = inst.operands()[i];
                        if (arg.isFixedArg() || arg.isFixedReturn() ||
                            arg.isImplicit())
                            continue;
                        const auto target = argTarget.find(ordinal);
                        X86Reg dst;
                        if (target == argTarget.end() || !toX86(target->second->reg(), dst)) {
                            error = "指令选择: 缺少寄存器实参位置";
                            return false;
                        }
                        const unsigned argWidth = target->second->valueWidth();
                        const bool argWide = argWidth == 64;
                        const bool argFloat = target->second->isFloat();
                        if (arg.isMemory()) {
                            X86Reg base;
                            if (!toX86(arg.memoryBase(), base) || base != X86Reg::RBP) {
                                error = "指令选择: 溢出实参必须来自帧槽";
                                return false;
                            }
                            MCInst load;
                            if (argFloat) {
                                load.opcode = argWide ? MCOpcode::MOV64rm : MCOpcode::MOV32rm;
                                load.operands = {MCOperand::reg(argWide ? X86Reg::R11 : X86Reg::R11D),
                                                 MCOperand::memory(base, static_cast<int32_t>(arg.memoryDisp()))};
                                argLoads.push_back(std::move(load));
                                MCInst toXmm;
                                toXmm.opcode = argWide ? MCOpcode::MOV64toXMMrr : MCOpcode::MOV32toXMMrr;
                                toXmm.operands = {MCOperand::reg(dst),
                                                  MCOperand::reg(argWide ? X86Reg::R11 : X86Reg::R11D)};
                                argLoads.push_back(std::move(toXmm));
                                ++ordinal;
                                continue;
                            } else {
                                // 窄整数实参按声明位宽装载并零扩展。溢出槽按
                                // 值的声明位宽保存（例如 bool 只写 1 字节），
                                // 直接按 32 位读会带上栈槽里未初始化的高位。
                                if (argWide)
                                    load.opcode = MCOpcode::MOV64rm;
                                else if (argWidth == 1 || argWidth == 8)
                                    load.opcode = MCOpcode::MOVZX8rm;
                                else if (argWidth == 16)
                                    load.opcode = MCOpcode::MOVZX16rm;
                                else
                                    load.opcode = MCOpcode::MOV32rm;
                                load.operands = {
                                    MCOperand::reg(argWide ? x86As64(dst) : x86As32(dst)),
                                    MCOperand::memory(base, static_cast<int32_t>(arg.memoryDisp()))};
                            }
                            argLoads.push_back(std::move(load));
                        } else {
                            X86Reg src;
                            if (!arg.isPhysicalReg() || !toX86(arg.reg(), src)) {
                                error = "指令选择: 实参必须位于物理寄存器或帧槽";
                                return false;
                            }
                            if (dst != src)
                                argMoves.push_back({dst, src, argWide, argFloat || x86IsXMMRegister(src)});
                        }
                        ++ordinal;
                    }

                    // 实参搬移必须按「并行复制」处理：源寄存器可能正是
                    // 另一个实参的目标寄存器，顺序发射会互相覆盖。
                    if (!emitParallelMoves(out.instrs, argMoves)) {
                        error = "指令选择: 实参搬移需要中转寄存器，但候选寄存器都被占用";
                        return false;
                    }

                    // Register inputs must be read before memory inputs overwrite
                    // their ABI destinations.
                    out.instrs.insert(out.instrs.end(), argLoads.begin(), argLoads.end());

                    bool inlineEntry = false;
                    bool inlineCancel = false;
                    if (function.asyncEntry() && !indirect &&
                        callee.kind() == MachineOperand::Kind::FunctionAddress &&
                        returnReg == MachineRegisterInfo::PHYS_RAX) {
                        if (callee.symbol() == "cm_function_enter") {
                            auto arg = argTarget.find(0);
                            X86Reg argReg;
                            if (argTarget.size() == 1 && arg != argTarget.end() &&
                                toX86(arg->second->reg(), argReg) &&
                                argReg == X86Reg::RDI) {
                                inlineEntry = true;
                            }
                        } else if (callee.symbol() == "cm_cancel_enter" &&
                                   argTarget.empty()) {
                            inlineEntry = true;
                            inlineCancel = true;
                        }
                    }

                    if (inlineEntry) {
                        auto newEntryLabel = [&](const char* prefix) {
                            std::string label;
                            do {
                                label = std::string(prefix) + std::to_string(switchLabel++);
                            } while (!blockLabels.insert(label).second);
                            return label;
                        };
                        const std::string slowLabel = newEntryLabel("entry.slow.");
                        const std::string afterLabel = newEntryLabel("entry.after.");

                        // R15 为空时保留运行时慢路径，避免在上下文缺失时解引用。
                        MCInst r15Check;
                        r15Check.opcode = MCOpcode::CMP64ri;
                        r15Check.operands = {MCOperand::reg(X86Reg::R15),
                                             MCOperand::imm(0)};
                        out.instrs.push_back(r15Check);
                        MCInst nullJump;
                        nullJump.opcode = MCOpcode::JCC_E;
                        nullJump.operands = {MCOperand::symbol(slowLabel)};
                        out.instrs.push_back(nullJump);

                        MCInst loadLimit;
                        loadLimit.opcode = MCOpcode::MOV64rm;
                        loadLimit.operands = {MCOperand::reg(X86Reg::R11),
                                              MCOperand::memory(X86Reg::R15, 48)};
                        out.instrs.push_back(loadLimit);

                        if (inlineCancel) {
                            // 取消哨兵：entryLimit == UINTPTR_MAX 时进入慢路径。
                            MCInst sentinel;
                            sentinel.opcode = MCOpcode::CMP64ri;
                            sentinel.operands = {MCOperand::reg(X86Reg::R11),
                                                 MCOperand::imm(-1)};
                            out.instrs.push_back(sentinel);
                            MCInst sentinelJump;
                            sentinelJump.opcode = MCOpcode::JCC_E;
                            sentinelJump.operands = {MCOperand::symbol(slowLabel)};
                            out.instrs.push_back(sentinelJump);
                        } else {
                            // 与 cm_function_enter 快路径相同：room = rsp - limit；
                            // room < frameBytes（RDI）或发生借位时走慢路径。
                            MCInst room;
                            room.opcode = MCOpcode::MOV64rr;
                            room.operands = {MCOperand::reg(X86Reg::RSI),
                                             MCOperand::reg(X86Reg::RSP)};
                            out.instrs.push_back(room);
                            MCInst subtract;
                            subtract.opcode = MCOpcode::SUB64rr;
                            subtract.operands = {MCOperand::reg(X86Reg::RSI),
                                                 MCOperand::reg(X86Reg::R11)};
                            out.instrs.push_back(subtract);
                            MCInst borrowJump;
                            borrowJump.opcode = MCOpcode::JCC_B;
                            borrowJump.operands = {MCOperand::symbol(slowLabel)};
                            out.instrs.push_back(borrowJump);
                            MCInst roomCheck;
                            roomCheck.opcode = MCOpcode::CMP64rr;
                            roomCheck.operands = {MCOperand::reg(X86Reg::RSI),
                                                  MCOperand::reg(X86Reg::RDI)};
                            out.instrs.push_back(roomCheck);
                            MCInst roomJump;
                            roomJump.opcode = MCOpcode::JCC_B;
                            roomJump.operands = {MCOperand::symbol(slowLabel)};
                            out.instrs.push_back(roomJump);
                        }

                        MCInst fastResult;
                        fastResult.opcode = MCOpcode::MOV32ri;
                        fastResult.operands = {MCOperand::reg(X86Reg::EAX),
                                               MCOperand::imm(0)};
                        out.instrs.push_back(fastResult);
                        out.labels[afterLabel] = out.instrs.size();
                        out.labelAtInstr[out.instrs.size()] = afterLabel;
                        entrySlowStubs.push_back({slowLabel, afterLabel, callee.symbol()});
                    } else {
                        MCInst call;
                        call.opcode = MCOpcode::CALL;
                        call.operands = {indirect ? MCOperand::reg(X86Reg::R10) :
                                                                 MCOperand::symbol(callee.symbol())};
                        out.instrs.push_back(call);
                    }

                    // 返回值位置由调用降级固定（x86-64 System V 为 rax）。
                    // 寄存器分配给结果挑的物理寄存器不一定就是它，必须搬过去。
                    X86Reg destReg, retReg;
                    if (inst.operands()[0].isDef() && inst.operands()[0].isPhysicalReg() &&
                        toX86(inst.operands()[0].reg(), destReg) &&
                        toX86(returnReg, retReg) && destReg != retReg) {
                        MCInst mov;
                        if (x86IsXMMRegister(destReg) || x86IsXMMRegister(retReg)) {
                            mov.opcode = inst.width() == 32 ? MCOpcode::MOVSSrr : MCOpcode::MOVSDrr;
                            mov.operands = {MCOperand::reg(destReg), MCOperand::reg(retReg)};
                        } else {
                            mov.opcode = wide ? MCOpcode::MOV64rr : MCOpcode::MOV32rr;
                            mov.operands = {
                                MCOperand::reg(wide ? x86As64(destReg) : x86As32(destReg)),
                                MCOperand::reg(wide ? x86As64(retReg) : x86As32(retReg))};
                        }
                        out.instrs.push_back(mov);
                    }
                    continue;
                }

                case MachineInstr::Opcode::Trap: {
                    // unreachable：执行到这里就是 UB。落成 ud2，让错误立刻
                    // 以非法指令暴露，而不是继续执行后面的数据。
                    MCInst ud2;
                    ud2.opcode = MCOpcode::UD2;
                    out.instrs.push_back(ud2);
                    continue;
                }

                case MachineInstr::Opcode::Switch: {
                    const auto& operands = inst.operands();
                    if (operands.size() < 2 || operands.size() % 2 ||
                        !operands[0].isPhysicalReg() || operands.back().kind() != MachineOperand::Kind::BlockAddress) break;
                    X86Reg condition;
                    if (!toX86(operands[0].reg(), condition)) break;
                    const size_t cases = (operands.size() - 2) / 2;
                    struct Case {
                        uint64_t key;
                        std::string target;
                    };
                    std::vector<Case> entries;
                    entries.reserve(cases);
                    for (size_t i = 0; i < cases; ++i) {
                        const auto& value = operands[i + 1];
                        const auto& target = operands[cases + i + 1];
                        if (target.kind() != MachineOperand::Kind::BlockAddress ||
                            value.kind() != MachineOperand::Kind::Immediate)
                            return fail(error, "switch: case 操作数无效");
                        const uint64_t key = wide ? static_cast<uint64_t>(value.imm()) :
                                                    static_cast<uint32_t>(value.imm());
                        entries.push_back({key, target.symbol()});
                    }
                    auto jump = [&](MCOpcode opcode, const std::string& target) {
                        MCInst branch;
                        branch.opcode = opcode;
                        branch.operands = {MCOperand::symbol(target)};
                        out.instrs.push_back(std::move(branch));
                    };
                    auto compare = [&](const Case& entry) {
                        const int64_t value = wide ? static_cast<int64_t>(entry.key) :
                                                     static_cast<int32_t>(entry.key);
                        MCInst instruction;
                        if (wide && (value < INT32_MIN || value > INT32_MAX)) {
                            const auto temp = condition == X86Reg::R11 ? X86Reg::R10 : X86Reg::R11;
                            MCInst constant;
                            constant.opcode = MCOpcode::MOV64ri;
                            constant.operands = {MCOperand::reg(temp), MCOperand::imm(value)};
                            out.instrs.push_back(std::move(constant));
                            instruction.opcode = MCOpcode::CMP64rr;
                            instruction.operands = {MCOperand::reg(condition), MCOperand::reg(temp)};
                        } else {
                            instruction.opcode = wide ? MCOpcode::CMP64ri : MCOpcode::CMP32ri;
                            instruction.operands = {MCOperand::reg(wide ? x86As64(condition) : x86As32(condition)),
                                                    MCOperand::imm(value)};
                        }
                        out.instrs.push_back(std::move(instruction));
                    };
                    const auto& fallback = operands.back().symbol();
                    if (entries.size() <= 8) {
                        for (const auto& entry : entries) {
                            compare(entry);
                            jump(MCOpcode::JCC_E, entry.target);
                        }
                        if (!next || next->name() != fallback) jump(MCOpcode::JMP, fallback);
                    } else {
                        std::sort(entries.begin(), entries.end(),
                                  [](const Case& a, const Case& b) { return a.key < b.key; });
                        std::function<void(size_t, size_t)> emitTree = [&](size_t first, size_t end) {
                            if (end - first <= 3) {
                                for (size_t i = first; i < end; ++i) {
                                    compare(entries[i]);
                                    jump(MCOpcode::JCC_E, entries[i].target);
                                }
                                jump(MCOpcode::JMP, fallback);
                                return;
                            }
                            const size_t pivot = first + (end - first) / 2;
                            compare(entries[pivot]);
                            jump(MCOpcode::JCC_E, entries[pivot].target);
                            std::string lower;
                            do { lower = "switch.lower." + std::to_string(switchLabel++); }
                            while (!blockLabels.insert(lower).second);
                            jump(MCOpcode::JCC_B, lower);
                            emitTree(pivot + 1, end);
                            out.labels[lower] = out.instrs.size();
                            emitTree(first, pivot);
                        };
                        emitTree(0, entries.size());
                    }
                    continue;
                }

                case MachineInstr::Opcode::CondJump: {
                    // 操作数是 [条件寄存器, 真分支标签, 假分支标签]。
                    if (inst.operands().size() != 3) break;
                    const MachineOperand& cond = inst.operands()[0];
                    const MachineOperand& trueTarget = inst.operands()[1];
                    const MachineOperand& falseTarget = inst.operands()[2];
                    if (!cond.isPhysicalReg()) break;
                    if (trueTarget.kind() != MachineOperand::Kind::BlockAddress) break;
                    if (falseTarget.kind() != MachineOperand::Kind::BlockAddress) break;

                    unsigned condition = pendingCondition;
                    if (!hasPendingCondition) {
                        X86Reg condReg;
                        if (!toX86(cond.reg(), condReg)) break;
                        MCInst cmp;
                        cmp.opcode = MCOpcode::CMP32ri;
                        cmp.operands = {MCOperand::reg(x86As32(condReg)), MCOperand::imm(0)};
                        out.instrs.push_back(cmp);
                        condition = 0x5; // Boolean is true when it is nonzero.
                    }
                    hasPendingCondition = false;

                    const bool falseFallsThrough = next && next->name() == falseTarget.symbol();
                    MCInst jcc;
                    jcc.opcode = jumpForCondition(falseFallsThrough ? condition : (condition ^ 1));
                    jcc.operands = {MCOperand::symbol(falseFallsThrough
                        ? trueTarget.symbol() : falseTarget.symbol())};
                    out.instrs.push_back(jcc);
                    if (falseFallsThrough || (next && next->name() == trueTarget.symbol()))
                        continue;

                    MCInst jmp;
                    jmp.opcode = MCOpcode::JMP;
                    jmp.operands = {MCOperand::symbol(trueTarget.symbol())};
                    out.instrs.push_back(jmp);
                    continue;
                }

                case MachineInstr::Opcode::Jump: {
                    if (inst.operands().empty()) break;
                    if (inst.operands()[0].kind() != MachineOperand::Kind::BlockAddress) break;
                    if (next && next->name() == inst.operands()[0].symbol()) continue;
                    MCInst mi;
                    mi.opcode = MCOpcode::JMP;
                    mi.operands = {MCOperand::symbol(inst.operands()[0].symbol())};
                    out.instrs.push_back(mi);
                    continue;
                }

                case MachineInstr::Opcode::InsertElement: {
                    if (inst.operands().size() != 4)
                        return fail(error, "insertelement 需要向量、元素和下标");
                    X86Reg dst, vec, scalar;
                    if (!toX86(inst.operands()[0].reg(), dst) ||
                        !toX86(inst.operands()[1].reg(), vec) ||
                        !inst.operands()[2].isPhysicalReg() ||
                        !toX86(inst.operands()[2].reg(), scalar))
                        return fail(error, "insertelement 操作数无效");
                    if (inst.operands()[3].kind() != MachineOperand::Kind::Immediate)
                        return fail(error, "insertelement 目前只支持常量下标");
                    const int64_t lane = inst.operands()[3].imm();
                    if (lane < 0 || lane > 3)
                        return fail(error, "insertelement 下标超出 <4 x i32>");
                    if (dst != vec) emitXmmMove(out.instrs, dst, vec, 128);
                    if (lane == 0) {
                        MCInst toXmm;
                        toXmm.opcode = MCOpcode::MOV32toXMMrr;
                        toXmm.operands = {MCOperand::reg(dst), MCOperand::reg(x86As32(scalar))};
                        out.instrs.push_back(toXmm);
                        continue;
                    }
                    if (!function.hasTwoAddressScratch())
                        return fail(error, "insertelement 缺少向量暂存槽");
                    MCInst spill;
                    spill.opcode = MCOpcode::MOVDQUmr;
                    spill.operands = {MCOperand::memory(X86Reg::RBP, function.twoAddressScratchOffset()),
                                      MCOperand::reg(dst)};
                    out.instrs.push_back(spill);
                    MCInst storeLane;
                    storeLane.opcode = MCOpcode::MOV32mr;
                    storeLane.operands = {MCOperand::memory(X86Reg::RBP,
                                                            function.twoAddressScratchOffset() +
                                                                static_cast<int32_t>(lane * 4)),
                                          MCOperand::reg(x86As32(scalar))};
                    out.instrs.push_back(storeLane);
                    MCInst reload;
                    reload.opcode = MCOpcode::MOVDQUrm;
                    reload.operands = {MCOperand::reg(dst),
                                       MCOperand::memory(X86Reg::RBP, function.twoAddressScratchOffset())};
                    out.instrs.push_back(reload);
                    continue;
                }

                case MachineInstr::Opcode::ExtractElement: {
                    if (inst.operands().size() != 3)
                        return fail(error, "extractelement 需要向量和下标");
                    X86Reg dst, vec;
                    if (!toX86(inst.operands()[0].reg(), dst) ||
                        !toX86(inst.operands()[1].reg(), vec))
                        return fail(error, "extractelement 操作数无效");
                    if (inst.operands()[2].kind() != MachineOperand::Kind::Immediate)
                        return fail(error, "extractelement 目前只支持常量下标");
                    const int64_t lane = inst.operands()[2].imm();
                    if (lane < 0 || lane > 3)
                        return fail(error, "extractelement 下标超出 <4 x i32>");
                    if (lane == 0) {
                        MCInst fromXmm;
                        fromXmm.opcode = MCOpcode::MOV32fromXMMrr;
                        fromXmm.operands = {MCOperand::reg(x86As32(dst)), MCOperand::reg(vec)};
                        out.instrs.push_back(fromXmm);
                        continue;
                    }
                    // XMM15 留给溢出重载和指令展开，可以把目标通道洗到 0 号再 movd。
                    if (vec != X86Reg::XMM15) {
                        MCInst shuffle;
                        shuffle.opcode = MCOpcode::PSHUFDri;
                        shuffle.operands = {MCOperand::reg(X86Reg::XMM15), MCOperand::reg(vec),
                                            MCOperand::imm(lane)};
                        out.instrs.push_back(shuffle);
                        MCInst fromXmm;
                        fromXmm.opcode = MCOpcode::MOV32fromXMMrr;
                        fromXmm.operands = {MCOperand::reg(x86As32(dst)), MCOperand::reg(X86Reg::XMM15)};
                        out.instrs.push_back(fromXmm);
                        continue;
                    }
                    if (!function.hasTwoAddressScratch())
                        return fail(error, "extractelement 缺少向量暂存槽");
                    MCInst spill;
                    spill.opcode = MCOpcode::MOVDQUmr;
                    spill.operands = {MCOperand::memory(X86Reg::RBP, function.twoAddressScratchOffset()),
                                      MCOperand::reg(vec)};
                    out.instrs.push_back(spill);
                    MCInst loadLane;
                    loadLane.opcode = MCOpcode::MOV32rm;
                    loadLane.operands = {MCOperand::reg(x86As32(dst)),
                                         MCOperand::memory(X86Reg::RBP,
                                                           function.twoAddressScratchOffset() +
                                                               static_cast<int32_t>(lane * 4))};
                    out.instrs.push_back(loadLane);
                    continue;
                }

                case MachineInstr::Opcode::ShuffleVector: {
                    if (inst.operands().size() != 3)
                        return fail(error, "shufflevector 需要两个向量");
                    X86Reg dst, src;
                    if (!toX86(inst.operands()[0].reg(), dst) ||
                        !toX86(inst.operands()[1].reg(), src))
                        return fail(error, "shufflevector 操作数无效");
                    MCInst shuffle;
                    shuffle.opcode = MCOpcode::PSHUFDri;
                    shuffle.operands = {MCOperand::reg(dst), MCOperand::reg(src),
                                        MCOperand::imm(0)};
                    out.instrs.push_back(shuffle);
                    continue;
                }

                default:
                    break;
            }

            error = "指令选择: 尚未实现的机器指令（opcode=" +
                    std::to_string(static_cast<unsigned>(inst.opcode())) + "）";
            return false;
        }
    }
    // 入口慢路径放到函数尾，热路径不再为跳过内联慢调用而多执行一条 jmp。
    for (const EntrySlowStub& stub : entrySlowStubs) {
        out.labels[stub.slowLabel] = out.instrs.size();
        out.labelAtInstr[out.instrs.size()] = stub.slowLabel;
        MCInst slowCall;
        slowCall.opcode = MCOpcode::CALL;
        slowCall.operands = {MCOperand::symbol(stub.callee)};
        out.instrs.push_back(slowCall);
        MCInst jumpBack;
        jumpBack.opcode = MCOpcode::JMP;
        jumpBack.operands = {MCOperand::symbol(stub.afterLabel)};
        out.instrs.push_back(jumpBack);
    }
    return true;
}

} // namespace backend

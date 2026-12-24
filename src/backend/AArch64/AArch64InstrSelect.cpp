#include "../../ir/Instruction.h"
#include "../CodeGen/MachineFunction.h"
#include "AArch64MCCodeEmitter.h"
#include "AArch64TargetMachine.h"

namespace backend {
namespace aarch64 {
namespace {
using MO = MachineOperand;
using Op = MachineInstr::Opcode;

unsigned reg(const MO& o) {
    if (!o.isPhysicalReg() || o.reg() < X || o.reg() >= V)
        throw std::runtime_error("需要已分配的通用寄存器");
    return o.reg() - X;
}
bool vectorReg(const MO& o) {
    return o.isPhysicalReg() && o.reg() >= V;
}

class Selector final : private MCCodeEmitter {
    const MachineFunction& fn;
    unsigned convSeq_ = 0;
    void mem(bool load, unsigned width, unsigned r, const MO& addr) {
        if (addr.isMemory())
            access(load, width, r, addr.memoryBase() - X, addr.memoryDisp());
        else
            access(load, width, r, reg(addr), 0);
    }
    unsigned vreg(const MO& o) {
        if (!o.isPhysicalReg() || o.reg() < V)
            throw std::runtime_error("需要已分配的向量寄存器");
        return o.reg() - V;
    }
    void vectorAccess(bool load, unsigned r, unsigned base, int64_t off) {
        if (off < 0 || (off & 15) || (off >> 4) >= 4096) {
            address(16, base, off);
            base = 16;
            off = 0;
        }
        op((load ? 0x3dc00000u : 0x3d800000u) | (uint32_t(off >> 4) << 10), r, base);
    }
    void vectorMem(bool load, unsigned r, const MO& addr) {
        if (addr.isMemory())
            vectorAccess(load, r, addr.memoryBase() - X, addr.memoryDisp());
        else
            vectorAccess(load, r, reg(addr), 0);
    }
    void vectorCopy(unsigned dst, unsigned src) {
        if (dst != src)
            op(0x4ea01c00, dst, src, src); // orr vd.16b, vn.16b, vn.16b
    }
    void toFloat(unsigned v, unsigned x, unsigned bits) { op(bits == 64 ? 0x9e670000 : 0x1e270000, v, x); }
    void fromFloat(unsigned x, unsigned v, unsigned bits) {
        op(bits == 64 ? 0x9e660000 : 0x1e260000, x, v);
    }
    void transfer(const MO& dst, const MO& src, unsigned width) {
        if (dst.isMemory()) {
            mem(false, width, reg(src), dst);
            return;
        }
        if (vectorReg(dst)) {
            toFloat(dst.reg() - V, reg(src), width);
            return;
        }
        unsigned d = reg(dst);
        if (src.isMemory())
            mem(true, width, d, src);
        else if (vectorReg(src))
            fromFloat(d, src.reg() - V, width);
        else if (src.isReg())
            copy(d, reg(src));
        else if (src.kind() == MO::Kind::Immediate)
            constant(d, src.imm());
        else if (src.kind() == MO::Kind::GlobalAddress || src.kind() == MO::Kind::FunctionAddress)
            symbol(d, src.symbol());
        else
            throw std::runtime_error("不支持的复制源");
        extend(d, d, width);
    }

    void prologue() {
        put(0xa9bf7bfd); // stp x29,x30,[sp,#-16]!
        put(0x910003fd); // mov x29,sp
        // 仅保存已分配形参的寄存器。栈检查可能迁移 FP 链，栈上形参随后从新 FP 读。
        unsigned ng = 0, nf = 0;
        for (size_t i = 0; i < fn.argumentRegisters().size(); ++i) {
            auto& n = fn.argumentIsFloat(i) ? nf : ng;
            if (n < 8)
                ++n;
        }
        unsigned bytes = ((ng + nf) * 8 + 15) & ~15u;
        if (bytes)
            op(0xd1000000u | (bytes << 10), 31, 31);
        for (unsigned i = 0; i < ng; ++i)
            access(false, 64, i, 31, 8 * i);
        for (unsigned i = 0; i < nf; ++i)
            op(0xfd000000u | ((ng + i) << 10), i, 31);
        constant(0, fn.frameSize());
        call("cm_stack_check");
        for (unsigned i = 0; i < nf; ++i)
            op(0xfd400000u | ((ng + i) << 10), i, 31);
        for (unsigned i = 0; i < ng; ++i)
            access(true, 64, i, 31, 8 * i);
        if (fn.frameSize()) {
            constant(9, fn.frameSize());
            op(0xcb206000, 31, 29, 9); // sub sp,x29,x9,uxtx
            // 每次清 16 字节。大数组不会使序言长度随帧大小增长。
            address(10, 31, 0);
            put(0xa8817d5f); // stp xzr,xzr,[x10],#16
            op(0xeb000000, 31, 10, 29);
            put(0x54ffffc1); // b.ne .-8
        } else if (bytes)
            put(0x910003bf);
        int pos = fn.frameSize();
        for (auto saved : fn.ehFrameSavedRegs()) {
            if (saved >= 32) {
                pos -= 16;
                vectorAccess(false, saved - 32, 31, pos);
            } else {
                pos -= 8;
                access(false, 64, saved, 31, pos);
            }
        }
        (void)pos;
    }

    void publish() {
        if (!fn.hasFrameGcBitmap())
            return;
        mc.frameGcBitsName = fn.frameGcBitsName();
        mc.frameGcBits = fn.frameGcBits();
        mc.frameGcValuesName = fn.frameGcValuesName();
        mc.frameGcValues = fn.frameGcValues();
        mc.frameSize = fn.frameSize();
        // 位图留在只读段。回收时按返回地址查表，入口不再调用 cm_frame_push。
    }

    void epilogue(const std::vector<MO>& ops) {
        const size_t n = ops.size() / 2;
        for (size_t i = 0; i < n; ++i)
            transfer(MO::reg(ops[n + i].reg()), ops[i], ops[i].valueWidth());
        int pos = fn.frameSize();
        for (auto saved : fn.ehFrameSavedRegs()) {
            if (saved >= 32) {
                pos -= 16;
                vectorAccess(true, saved - 32, 31, pos);
            } else {
                pos -= 8;
                access(true, 64, saved, 31, pos);
            }
        }
        put(0x910003bf); // mov sp,x29
        put(0xa8c17bfd); // ldp x29,x30,[sp],#16
        put(0xd65f03c0);
    }

    void cset(unsigned dst, unsigned cond) { put(0x1a9f07e0u | ((cond ^ 1) << 12) | dst); }
    std::string convLabel() { return "$fcv" + std::to_string(convSeq_++); }
    // 浮点值已在 D16，按 x86 CVTT 的可观察语义转有符号整数：
    // 正溢出或 NaN 得到 indefinite（最小有符号数），负溢出靠饱和自然一致。
    void signedFloatToInt(unsigned d, unsigned width, unsigned bits) {
        const uint32_t precision = bits == 64 ? 1u << 22 : 0;
        const bool wide = width == 64;
        const uint64_t limit = bits == 64
            ? (wide ? 0x43e0000000000000ull : 0x41e0000000000000ull)
            : (wide ? 0x5f000000ull : 0x4f000000ull);
        const std::string fix = convLabel(), done = convLabel();
        constant(17, limit);
        toFloat(17, 17, bits);
        op(0x1e202000 | precision, 0, 16, 17);
        jumpIf(10, fix); // 有序且不小于上界：正溢出
        op(0x1e202000 | precision, 0, 16, 16);
        jumpIf(6, fix); // NaN
        op((wide ? 0x9e380000u : 0x1e380000u) | precision, 9, 16);
        jump(done);
        label(fix);
        constant(9, wide ? 0x8000000000000000ull : 0x80000000ull);
        label(done);
        copy(d, 9);
        if (!wide)
            extend(d, d, width);
    }
    // x86 的 FPToUI 高位分段对 ≥2^(width-1) 的值只留下符号位
    // （.expect 按该行为生成），AArch64 必须复刻而不是给出饱和值。
    void unsignedFloatToInt(unsigned d, unsigned width, unsigned bits) {
        if (width <= 16) {
            // 语言层已保证 0 <= v < 2^width，32 位截断的低位即目标值。
            signedFloatToInt(d, width, bits);
            return;
        }
        const uint32_t precision = bits == 64 ? 1u << 22 : 0;
        const bool wide = width == 64;
        const uint64_t limit = bits == 64
            ? (wide ? 0x43e0000000000000ull : 0x41e0000000000000ull)
            : (wide ? 0x5f000000ull : 0x4f000000ull);
        const std::string high = convLabel(), done = convLabel();
        constant(17, limit);
        toFloat(17, 17, bits);
        op(0x1e202000 | precision, 0, 16, 17);
        jumpIf(10, high);
        signedFloatToInt(d, width, bits);
        jump(done);
        label(high);
        constant(9, wide ? 0x8000000000000000ull : 0x80000000ull);
        copy(d, 9);
        if (!wide)
            extend(d, d, width);
        label(done);
    }
    void floatOp(const MachineInstr& i, unsigned d, unsigned n, unsigned m) {
        using cminus::ir::FPred;
        const unsigned bits = i.operands()[1].valueWidth();
        const unsigned rhsBits = i.opcode() == Op::FCmp ? i.operands()[2].valueWidth() : bits;
        auto width = i.width();
        const uint32_t precision = bits == 64 ? 1u << 22 : 0;
        const uint32_t result = width == 64 ? 1u << 22 : 0;
        toFloat(16, n, bits);
        toFloat(17, m, rhsBits);
        switch (i.opcode()) {
        case Op::FAdd:
            op(0x1e202800 | precision, 16, 16, 17);
            break;
        case Op::FSub:
            op(0x1e203800 | precision, 16, 16, 17);
            break;
        case Op::FMul:
            op(0x1e200800 | precision, 16, 16, 17);
            break;
        case Op::FDiv:
            op(0x1e201800 | precision, 16, 16, 17);
            break;
        case Op::FNeg:
            op(0x1e214000 | precision, 16, 16);
            break;
        case Op::FPTrunc:
            op(0x1e624000, 16, 16);
            break;
        case Op::FPExt:
            op(0x1e22c000, 16, 16);
            break;
        case Op::SIToFP:
            extend(9, n, bits, true);
            op(0x9e220000 | result, 16, 9);
            break;
        case Op::UIToFP:
            op(0x9e230000 | result, 16, n);
            break;
        case Op::FPToSI:
            signedFloatToInt(d, width, bits);
            return;
        case Op::FPToUI:
            unsignedFloatToInt(d, width, bits);
            return;
        case Op::FCmp: {
            uint32_t cmpPrecision = precision;
            if (rhsBits != bits) {
                // FCMP 两端精度必须一致；把窄的那端做数值扩展（fcvt d,s）。
                const unsigned narrow = rhsBits == 32 ? 17 : 16;
                op(0x1e22c000, narrow, narrow);
                cmpPrecision = 1u << 22;
            }
            op(0x1e202000 | cmpPrecision, 0, 16, 17);
            // FCMP 遇 NaN 时 NZCV=0011；有序不等与无序相等需组合两个条件。
            auto pred = static_cast<FPred>(i.predicate());
            if (pred == FPred::True || pred == FPred::False)
                constant(d, pred == FPred::True);
            else if (pred == FPred::ONE || pred == FPred::UEQ) {
                bool ordered = pred == FPred::ONE;
                cset(9, ordered ? 1 : 0);
                cset(10, ordered ? 7 : 6);
                op(ordered ? 0x8a000000 : 0xaa000000, d, 9, 10);
            } else {
                constexpr unsigned conditions[] = {0, 0, 12, 10, 4, 9, 0, 7, 6, 0, 8, 2, 11, 13, 1, 0};
                cset(d, conditions[i.predicate()]);
            }
            return;
        }
        default:
            throw std::runtime_error("未支持的机器指令");
        }
        fromFloat(d, 16, width);
    }

    // ICmp 只被紧随其后的 CondJump 使用：合并成 SUBS + B.cond，
    // 省掉 cset 与 cbz。条件码表与 ICmp 的 cset 路径一致。
    void fusedBranch(const MachineInstr& cmpInstr, const MachineInstr& branch) {
        const auto& o = cmpInstr.operands();
        const unsigned width = cmpInstr.width();
        unsigned n = reg(o.at(1)), m = n;
        if (o.size() > 2) {
            if (o[2].isReg())
                m = reg(o[2]);
            else {
                constant(17, o[2].imm());
                m = 17;
            }
        }
        if (cmpInstr.predicate() >= 6) {
            extend(9, n, width, true);
            extend(10, m, width, true);
            n = 9;
            m = 10;
        }
        op(0xeb000000, 31, n, m);
        constexpr unsigned cond[] = {0, 1, 8, 2, 3, 9, 12, 10, 11, 13};
        jumpIf(cond[cmpInstr.predicate()], branch.operands().at(1).symbol());
        jump(branch.operands().at(2).symbol());
    }

    void emit(const MachineInstr& i) {
        const auto& o = i.operands();
        unsigned width = i.width();
        switch (i.opcode()) {
        case Op::Copy:
        case Op::CopyFromReg:
        case Op::CopyToReg:
            if (o.at(0).isVector() || o.at(1).isVector()) {
                if (o.at(1).kind() == MO::Kind::Immediate) {
                    if (o.at(1).imm() != 0)
                        throw std::runtime_error("向量立即数目前只支持全零");
                    op(0x4f000400, vreg(o.at(0)), 0, 0); // movi vd.4s, #0
                    return;
                }
                vectorCopy(vreg(o.at(0)), vreg(o.at(1)));
                return;
            }
            transfer(o.at(0), o.at(1), width);
            return;
        case Op::Load:
        case Op::Store:
            if (o.at(0).isVector()) {
                vectorMem(i.opcode() == Op::Load, vreg(o.at(0)), o.at(1));
                return;
            }
            mem(i.opcode() == Op::Load, width, reg(o.at(0)), o.at(1));
            return;
        case Op::InsertElement: {
            const unsigned dst = vreg(o.at(0));
            const unsigned src = vreg(o.at(1));
            vectorCopy(dst, src);
            if (o.at(3).kind() != MO::Kind::Immediate || o.at(3).imm() < 0 || o.at(3).imm() > 3)
                throw std::runtime_error("insertelement 目前只支持常量下标 0..3");
            const unsigned lane = static_cast<unsigned>(o.at(3).imm());
            // INS vd.s[lane], wn
            put(0x4e041c00u | (lane << 19) | (reg(o.at(2)) << 5) | dst);
            return;
        }
        case Op::ExtractElement: {
            if (o.at(2).kind() != MO::Kind::Immediate || o.at(2).imm() < 0 || o.at(2).imm() > 3)
                throw std::runtime_error("extractelement 目前只支持常量下标 0..3");
            const unsigned lane = static_cast<unsigned>(o.at(2).imm());
            // UMOV wd, vn.s[lane]
            put(0x0e043c00u | (lane << 19) | (vreg(o.at(1)) << 5) | reg(o.at(0)));
            return;
        }
        case Op::ShuffleVector:
            // 当前只生成 splat：dup vd.4s, vn.s[0]
            put(0x4e040400u | (vreg(o.at(1)) << 5) | vreg(o.at(0)));
            return;
        case Op::Alloca:
            address(reg(o.at(0)), o.at(1).memoryBase() - X, o.at(1).memoryDisp());
            return;
        case Op::LEA:
            if (o.size() == 4) {
                // 数组下标缩放寻址：dest = base + index << log2(scale)。
                // ADD (移位寄存器)；丢掉 index 会永远访问元素 0。
                const unsigned scale = static_cast<unsigned>(o.at(3).imm());
                const unsigned shift = scale == 8 ? 3u : scale == 4 ? 2u : scale == 2 ? 1u : 0u;
                op(0x8b000000u | (shift << 10), reg(o.at(0)), reg(o.at(1)), reg(o.at(2)));
            } else
                address(reg(o.at(0)), reg(o.at(1)), o.at(2).imm());
            return;
        case Op::Trap:
            put(0xd4200000);
            return;
        case Op::Ret:
            epilogue(o);
            return;
        case Op::Call:
            if (o.at(1).isReg())
                op(0xd63f0000, 0, reg(o[1]));
            else
                call(o.at(1).symbol());
            return;
        case Op::Jump:
            jump(o.at(0).symbol());
            return;
        case Op::CondJump:
            // 反向短跳跨过 B，远目标统一使用 imm26。
            put(0xb4000040u | reg(o.at(0))); // cbz xN,.+8
            jump(o.at(1).symbol());
            jump(o.at(2).symbol());
            return;
        case Op::Switch: {
            size_t count = (o.size() - 2) / 2;
            for (size_t j = 0; j < count; ++j) {
                constant(17, o[j + 1].imm());
                op(width > 32 ? 0xeb000000 : 0x6b000000, 31, reg(o[0]), 17);
                put(0x54000041); // b.ne .+8
                jump(o[j + count + 1].symbol());
            }
            jump(o.back().symbol());
            return;
        }
        default:
            break;
        }
        if (o.at(0).isVector()) {
            const unsigned d = vreg(o.at(0)), n = vreg(o.at(1)), m = vreg(o.at(2));
            switch (i.opcode()) {
            case Op::Add: op(0x4ea08400, d, n, m); return; // add vd.4s, vn.4s, vm.4s
            case Op::Sub: op(0x6ea08400, d, n, m); return;
            case Op::And: op(0x4e201c00, d, n, m); return;
            case Op::Or:  op(0x4ea01c00, d, n, m); return;
            case Op::Xor: op(0x6e201c00, d, n, m); return;
            default:
                throw std::runtime_error("尚未实现的向量机器指令");
            }
        }
        unsigned d = reg(o.at(0)), n = reg(o.at(1)), m = 0;
        if (o.size() > 2) {
            if (o[2].isReg())
                m = reg(o[2]);
            else {
                constant(17, o[2].imm());
                m = 17;
            }
        }
        auto signedInputs = [&] {
            extend(9, n, width, true);
            extend(10, m, width, true);
            n = 9;
            m = 10;
        };
        switch (i.opcode()) {
        case Op::Add:
            op(0x8b000000, d, n, m);
            break;
        case Op::Sub:
            op(0xcb000000, d, n, m);
            break;
        case Op::Mul:
            op(0x9b007c00, d, n, m);
            break;
        case Op::And:
            op(0x8a000000, d, n, m);
            break;
        case Op::Or:
            op(0xaa000000, d, n, m);
            break;
        case Op::Xor:
            op(0xca000000, d, n, m);
            break;
        case Op::Shl:
        case Op::LShr:
        case Op::AShr: {
            if (o[2].kind() == MO::Kind::Immediate) {
                const unsigned bits = width > 32 ? 64u : 32u;
                unsigned amount = static_cast<unsigned>(o[2].imm()) & (bits - 1u);
                const bool wideShift = bits == 64;
                if (i.opcode() == Op::Shl) {
                    const unsigned immr = (bits - amount) & (bits - 1u);
                    const unsigned imms = bits - 1u - amount;
                    put((wideShift ? 0xd3400000u : 0x53000000u) |
                        (immr << 16) | (imms << 10) | (n << 5) | d);
                } else if (i.opcode() == Op::LShr) {
                    put((wideShift ? 0xd3400000u : 0x53000000u) |
                        (amount << 16) | ((bits - 1u) << 10) | (n << 5) | d);
                } else {
                    put((wideShift ? 0x93400000u : 0x13000000u) |
                        (amount << 16) | ((bits - 1u) << 10) | (n << 5) | d);
                }
                break;
            }
            if (i.opcode() == Op::Shl) op(0x9ac02000, d, n, m);
            else if (i.opcode() == Op::LShr) op(0x9ac02400, d, n, m);
            else {
                extend(9, n, width, true);
                op(0x9ac02800, d, 9, m);
            }
            break;
        }
        case Op::Rotl:
        case Op::Rotr:
            if (o[2].kind() == MO::Kind::Immediate) {
                const unsigned bits = width > 32 ? 64u : 32u;
                unsigned amount = static_cast<unsigned>(o[2].imm()) & (bits - 1u);
                if (i.opcode() == Op::Rotl) amount = (bits - amount) & (bits - 1u);
                const bool wideRot = bits == 64;
                put((wideRot ? 0x93c00000u : 0x13800000u) |
                    (n << 16) | (amount << 10) | (n << 5) | d);
                break;
            }
            if (i.opcode() == Op::Rotl) {
                op(0xcb000000, 9, 31, m);
                m = 9;
            }
            op(width == 32 ? 0x1ac02c00 : 0x9ac02c00, d, n, m);
            break;
        case Op::SDiv:
        case Op::UDiv:
        case Op::SRem:
        case Op::URem: {
            bool sign = i.opcode() == Op::SDiv || i.opcode() == Op::SRem;
            if (sign)
                signedInputs();
            op(sign ? 0x9ac00c00 : 0x9ac00800, 11, n, m);
            if (i.opcode() == Op::SRem || i.opcode() == Op::URem)
                op(0x9b008000u | (n << 10), d, 11, m);
            else
                copy(d, 11);
            break;
        }
        case Op::ICmp: {
            constexpr unsigned cond[] = {0, 1, 8, 2, 3, 9, 12, 10, 11, 13};
            if (i.predicate() >= 6)
                signedInputs();
            op(0xeb000000, 31, n, m);
            cset(d, cond[i.predicate()]);
            return;
        }
        case Op::Select: {
            unsigned alt;
            if (o.at(3).isReg())
                alt = reg(o.at(3));
            else if (o.at(3).kind() == MO::Kind::Immediate) {
                constant(16, o.at(3).imm());
                alt = 16;
            } else
                throw std::runtime_error("不支持的 Select 备选值");
            op(0xf1000000, 31, n);
            op(0x9a801000, d, m, alt);
            break;
        }
        case Op::SExt:
            extend(d, n, o[1].valueWidth(), true);
            break;
        case Op::ZExt:
            extend(d, n, o[1].valueWidth());
            break;
        case Op::Trunc:
        case Op::IntToPtr:
        case Op::PtrToInt:
        case Op::BitCast:
        case Op::AddrSpaceCast:
            copy(d, n);
            break;
        default:
            floatOp(i, d, n, m);
            return;
        }
        extend(d, d, width);
    }

  public:
    Selector(const MachineFunction& f, MCFunction& out) : MCCodeEmitter(out), fn(f) {}
    void run() {
        mc.name = fn.name();
        // 帧布局记录的 callee-saved 集合（GPR 19..、向量 32+reg）必须交给
        // 对象层生成 FDE；否则 CFI 只描述 x29/x30，展开会读不到调用者的
        // x19..x28/v8..v15。
        mc.ehFrameSavedRegs = fn.ehFrameSavedRegs();
        prologue();
        bool published = false;
        for (const auto& b : fn.blocks()) {
            label(b.name());
            const auto& instrs = b.instrs();
            for (size_t k = 0; k < instrs.size(); ++k) {
                const MachineInstr& i = instrs[k];
                // 先把所有入参（含溢出）移出易失寄存器，才能调用帧发布入口。
                if (!published && i.opcode() != Op::CopyFromReg && i.opcode() != Op::Store) {
                    publish();
                    published = true;
                }
                if (i.opcode() == Op::ICmp && i.branchOnlyCompare() && i.operands().size() >= 3 &&
                    i.operands()[0].isPhysicalReg()) {
                    auto touchesCompareReg = [&](const MachineInstr& instr) {
                        for (const auto& op : instr.operands()) {
                            if (!op.isPhysicalReg()) continue;
                            for (const auto& cmpOp : i.operands()) {
                                if (cmpOp.isPhysicalReg() && cmpOp.reg() == op.reg())
                                    return true;
                            }
                        }
                        return false;
                    };
                    size_t branchAt = k + 1;
                    bool resultClobbered = false;
                    while (branchAt < instrs.size()) {
                        const auto op = instrs[branchAt].opcode();
                        const bool flagSafe = op == Op::Copy || op == Op::Load ||
                                              op == Op::Store || op == Op::LEA;
                        if (!flagSafe) break;
                        // Delaying the compare past these instructions is only
                        // safe if they do not read or write any register used by
                        // the compare. Otherwise the fused branch observes a
                        // different source value (or a clobbered result).
                        if (touchesCompareReg(instrs[branchAt])) {
                            resultClobbered = true;
                            break;
                        }
                        ++branchAt;
                    }
                    if (!resultClobbered && branchAt < instrs.size()) {
                        const MachineInstr& next = instrs[branchAt];
                        if (next.opcode() == Op::CondJump && next.operands().size() >= 3 &&
                            next.operands()[0].isPhysicalReg() &&
                            i.operands()[0].reg() == next.operands()[0].reg()) {
                            for (size_t copyAt = k + 1; copyAt < branchAt; ++copyAt) emit(instrs[copyAt]);
                            fusedBranch(i, next);
                            k = branchAt;
                            continue;
                        }
                    }
                }
                emit(i);
            }
        }
        finish();
    }
};
} // namespace

bool select(const MachineFunction& fn, MCFunction& out, std::string& error) {
    try {
        Selector(fn, out).run();
        return true;
    } catch (const std::exception& e) {
        error = std::string("AArch64: ") + e.what();
        return false;
    }
}
} // namespace aarch64
} // namespace backend

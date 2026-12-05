#include "CodeGen.h"

#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

#include "Asm.h"
#include "../Data.h"
#include "../../runtime/AsyncPreempt.h"

namespace backend {
namespace arm64 {

namespace {

using ir::Op;
using ir::VT;
using ir::Reg;
using ir::NoReg;

// 寄存器分工：x0-x7 参数/返回，x9-x15 临时，x16 是地址计算专用，x29 fp，x30 lr。
// x18 在 macOS / Windows 上是平台保留寄存器，x19-x28 被调用者保存，代码生成都不使用。
const int T0 = 9, T1 = 10, T2 = 11;
const int ADDR = 16;
const int kArgRegs = 8;

class FnGen {
public:
    FnGen(Asm& a, const ir::Function& fn, std::vector<FrameBits>& bitsOut, std::vector<AsyncSite>& sites)
        : a_(a), fn_(fn), bitsOut_(bitsOut), asyncSites_(sites) {}

    void run(std::vector<obj::Symbol>& symbols) {
        layout();
        a_.alignTo(16);
        obj::Symbol sym;
        sym.name = fn_.name;
        sym.defined = true;
        sym.section = obj::Sec::Text;
        sym.value = static_cast<uint32_t>(a_.size());
        symbols.push_back(sym);

        for (size_t i = 0; i < fn_.blocks.size(); ++i) labels_.push_back(a_.newLabel());
        prologue();
        for (size_t i = 0; i < fn_.blocks.size(); ++i) {
            a_.bind(labels_[i]);
            for (const ir::Inst& in : fn_.blocks[i].insts) {
                const auto begin = static_cast<uint32_t>(a_.size());
                const int resume = a_.newLabel();
                a_.bind(resume);
                gen(in, static_cast<int>(i) + 1);
                const auto end = static_cast<uint32_t>(a_.size());
                if (in.asyncSafe && restartable(in.op) && begin != end)
                    regions_.push_back({begin, end, resume, in.asyncUnwind});
            }
        }
        for (const auto& region : regions_) {
            asyncSites_.push_back({region.begin, region.end, static_cast<uint32_t>(a_.size())});
            a_.movImm(0, region.unwind >= 0 ? 1 : 0);
            a_.blSym("cm_async_preempt");
            if (region.unwind >= 0) {
                const int noException = a_.newLabel();
                a_.cbz(0, noException);
                a_.b(labels_[static_cast<size_t>(region.unwind)]);
                a_.bind(noException);
            }
            a_.b(region.resume);
        }
        a_.resolveLabels();
    }

private:
    Asm& a_;
    const ir::Function& fn_;
    std::vector<FrameBits>& bitsOut_;

    std::vector<AsyncSite>& asyncSites_;
    struct Region { uint32_t begin, end; int resume, unwind; };
    std::vector<Region> regions_;
    static bool restartable(Op op) {
        switch (op) {
            case Op::Const: case Op::FConst: case Op::Mov:
            case Op::Add: case Op::Sub: case Op::Mul:
            case Op::SDiv: case Op::UDiv: case Op::SRem: case Op::URem:
            case Op::And: case Op::Or: case Op::Xor:
            case Op::Shl: case Op::AShr: case Op::LShr:
            case Op::Neg: case Op::Not: case Op::FNeg: case Op::Cmp: case Op::Ext:
            case Op::FAdd: case Op::FSub: case Op::FMul: case Op::FDiv: case Op::FCmp:
            case Op::CvtSI2F: case Op::CvtUI2F: case Op::CvtF2SI: case Op::CvtF2F:
            case Op::SymAddr: case Op::Load:
            case Op::Br: case Op::Jmp:
                return true;
            default:
                return false;
        }
    }

    std::vector<int> labels_;
    std::vector<int32_t> slotTop_;
    int32_t pollTop_ = 0, pollAddressTop_ = 0;
    int32_t handleTop_ = 0;
    int32_t frame_ = 0;
    int32_t bias_ = 0;       // 调用期间为栈参数多减的 sp 字节数
    bool hasRefs_ = false;

    // 虚拟寄存器 r 在 sp 之上的偏移：与 x86-64 的 rbp-8*(r+1) 对应(sp = fp - frame)。
    int64_t vrOff(Reg r) const { return frame_ - 8 * (static_cast<int64_t>(r) + 1) + bias_; }
    void ld(int x, Reg r) { a_.load(MemKind::X64, x, SP, vrOff(r), ADDR); }
    void st(Reg r, int x) { a_.store(MemKind::X64, x, SP, vrOff(r), ADDR); }
    void ldF(bool dbl, int v, Reg r) { a_.loadF(dbl, v, SP, vrOff(r), ADDR); }

    // 结果在 v0：double 直接存 8 字节；float 先搬到通用寄存器，保证槽高 32 位为 0。
    void stF(Reg r, VT t) {
        if (t == VT::F64) {
            a_.storeF(true, 0, SP, vrOff(r), ADDR);
        } else {
            a_.fmovToGpr(false, T0, 0);
            st(r, T0);
        }
    }

    void adjustSp(int64_t bytes, bool down) {
        if (bytes == 0) return;
        if (bytes < 4096) {
            if (down) a_.subImm(SP, SP, static_cast<uint32_t>(bytes));
            else a_.addImm(SP, SP, static_cast<uint32_t>(bytes));
        } else {
            a_.movImm(ADDR, bytes);
            if (down) a_.subExt(SP, SP, ADDR);
            else a_.addExt(SP, SP, ADDR);
        }
    }

    // 含义：rd = sp + off
    void spAddr(int rd, int64_t off) {
        if (off < 4096) {
            a_.addImm(rd, SP, static_cast<uint32_t>(off));
        } else {
            a_.movImm(ADDR, off);
            a_.addExt(rd, SP, ADDR);
        }
    }

    void layout() {
        int32_t running = 8 * static_cast<int32_t>(fn_.regTypes.size());
        for (const ir::StackSlot& s : fn_.slots) {
            running += static_cast<int32_t>(s.size);
            slotTop_.push_back(running);
        }
        running += 8;
        handleTop_ = running;
        bool hasPoll = false;
        for (const auto& block : fn_.blocks)
            for (const auto& in : block.insts) hasPoll = hasPoll || in.op == Op::Poll;
        if (hasPoll) { running += 8; pollTop_ = running; running += 8; pollAddressTop_ = running; }
        frame_ = (running + 15) & ~15;
        for (VT t : fn_.regTypes) if (t == VT::Ref || t == VT::VarMeta) hasRefs_ = true;
    }

    void prologue() {
        a_.stpPre(FP, LR, SP, -16);
        a_.addImm(FP, SP, 0);

        // 栈检查：参数寄存器先存起来，检查之后恢复。
        a_.subImm(SP, SP, 64);
        for (int i = 0; i < kArgRegs; i += 2) a_.stpOff(i, i + 1, SP, 8 * i);
        a_.movImm(0, frame_ + CM_ASYNC_LANDING_RESERVE);
        a_.blSym("cm_function_enter");
        a_.movRR(8, 0);
        for (int i = 0; i < kArgRegs; i += 2) a_.ldpOff(i, i + 1, SP, 8 * i);
        a_.addImm(SP, SP, 64);
        const int body = a_.newLabel();
        a_.cbz(8, body);
        a_.movImm(0, 0);
        a_.movImm(1, 0);
        a_.ldpPost(FP, LR, SP, 16);
        a_.ret();
        a_.bind(body);

        adjustSp(frame_, true);

        // 整帧清零：引用槽因此一开始就是空引用。
        a_.addImm(T0, SP, 0);
        for (int32_t off = 0; off < frame_; off += 16) a_.stpPost(XZR, XZR, T0, 16);

        // 形参入槽。栈上传来的参数位于 [fp + 16 + 8*k]。
        for (int j = 0; j < fn_.paramCount; ++j) {
            if (j < kArgRegs) {
                st(j, j);
            } else {
                a_.load(MemKind::X64, T0, FP, 16 + 8 * (j - kArgRegs), ADDR);
                st(j, T0);
            }
        }

        if (hasRefs_) {
            int nwords = frame_ / 8;
            bool tagged = false;
            FrameBits values;
            values.symbol = "cm$fv$" + fn_.name;
            values.bytes.assign(static_cast<size_t>((nwords+7)/8),0);
            FrameBits bits;
            bits.symbol = "cm$fb$" + fn_.name;
            bits.bytes.assign(static_cast<size_t>((nwords + 7) / 8), 0);
            for (size_t i = 0; i < fn_.regTypes.size(); ++i) {
                int idx = nwords - static_cast<int>(i) - 1;
                if (fn_.regTypes[i] == VT::VarMeta) {
                    tagged = true;
                    values.bytes[static_cast<size_t>(idx/8)] |= static_cast<uint8_t>(1u << (idx%8));
                }
                if (fn_.regTypes[i] != VT::Ref) continue;
                bits.bytes[static_cast<size_t>(idx / 8)] |= static_cast<uint8_t>(1u << (idx % 8));
            }
            a_.addImm(0, SP, 0);
            a_.movImm(1, nwords);
            a_.adrpAddSym(2, bits.symbol);
            if (tagged) a_.adrpAddSym(3,values.symbol);
            a_.blSym(tagged ? "cm_frame_push_values" : "cm_frame_push");
            a_.store(MemKind::X64, 0, SP, frame_ - handleTop_, ADDR);
            bitsOut_.push_back(bits);
            if (tagged) bitsOut_.push_back(values);
        }
        if (pollTop_) {
            a_.blSym("cm_poll_address");
            a_.store(MemKind::X64, 0, SP, frame_ - pollAddressTop_, ADDR);
        }
    }

    void epilogue(Reg a, Reg b) {
        if (hasRefs_) {
            a_.load(MemKind::X64, 0, SP, frame_ - handleTop_, ADDR);
            a_.blSym("cm_frame_pop");
        }
        if (a != NoReg) ld(0, a);
        if (b != NoReg) ld(1, b);
        a_.addImm(SP, FP, 0);
        a_.ldpPost(FP, LR, SP, 16);
        a_.ret();
    }

    static int condOf(ir::Cond c) {
        switch (c) {
            case ir::Cond::Eq: return EQ;
            case ir::Cond::Ne: return NE;
            case ir::Cond::SLt: return LT;
            case ir::Cond::SLe: return LE;
            case ir::Cond::SGt: return GT;
            case ir::Cond::SGe: return GE;
            case ir::Cond::ULt: return LO;
            case ir::Cond::ULe: return LS;
            case ir::Cond::UGt: return HI;
            case ir::Cond::UGe: return HS;
        }
        return EQ;
    }

    void divide(const ir::Inst& in) {
        // IR：中间表示，即编译器在源码与机器指令之间使用的指令形式。
        // 硬件除零得 0，INT64_MIN / -1 回绕，都与 IR 语义一致；余数需要单独处理除零。
        ld(T0, in.a);
        ld(T1, in.b);
        switch (in.op) {
            case Op::SDiv: a_.sdivRR(T0, T0, T1); st(in.dst, T0); break;
            case Op::UDiv: a_.udivRR(T0, T0, T1); st(in.dst, T0); break;
            default: {
                bool isSigned = in.op == Op::SRem;
                if (isSigned) a_.sdivRR(T2, T0, T1); else a_.udivRR(T2, T0, T1);
                a_.msubRRR(T2, T2, T1, T0);    // 用“被除数减去商乘以除数”计算余数，即 a - (a/b)*b。
                a_.cmpImm(T1, 0);
                a_.csel(T2, XZR, T2, EQ);      // 除数为 0 时余数为 0
                st(in.dst, T2);
                break;
            }
        }
    }

    void genCall(const ir::Inst& in) {
        bool rt = in.callKind == ir::CallKind::Runtime;
        struct RegArg { int reg; Reg v; bool flt; VT t; };
        std::vector<RegArg> regArgs;
        std::vector<Reg> stackArgs;
        int ic = 0, fc = 0;
        for (Reg v : in.args) {
            VT t = fn_.regTypes[v];
            bool flt = rt && (t == VT::F32 || t == VT::F64);
            int idx = flt ? fc++ : ic++;
            if (idx < kArgRegs) regArgs.push_back({idx, v, flt, t});
            else stackArgs.push_back(v);
        }
        int nstack = static_cast<int>(stackArgs.size());
        int32_t total = (8 * nstack + 15) & ~15;
        adjustSp(total, true);
        bias_ += total;
        for (int k = 0; k < nstack; ++k) {
            ld(T0, stackArgs[static_cast<size_t>(k)]);
            a_.store(MemKind::X64, T0, SP, 8 * k, ADDR);
        }
        for (const RegArg& r : regArgs) {
            if (r.flt) ldF(r.t == VT::F64, r.reg, r.v);
            else ld(r.reg, r.v);
        }
        if (in.callee != NoReg) {
            ld(ADDR, in.callee);
            a_.blr(ADDR);
        } else {
            a_.blSym(in.sym);
        }
        bias_ -= total;
        adjustSp(total, false);

        if (in.dst != NoReg) {
            VT dt = fn_.regTypes[in.dst];
            if (rt && (dt == VT::F64 || dt == VT::F32)) stF(in.dst, dt);
            else st(in.dst, 0);
        }
        if (in.dst2 != NoReg) st(in.dst2, 1);
    }

    static MemKind loadKind(uint8_t size, bool isSigned) {
        switch (size) {
            case 1: return isSigned ? MemKind::SB8 : MemKind::B8;
            case 2: return isSigned ? MemKind::SH16 : MemKind::H16;
            case 4: return isSigned ? MemKind::SW32 : MemKind::W32;
            default: return MemKind::X64;
        }
    }
    static MemKind storeKind(uint8_t size) {
        switch (size) {
            case 1: return MemKind::B8;
            case 2: return MemKind::H16;
            case 4: return MemKind::W32;
            default: return MemKind::X64;
        }
    }

    void gen(const ir::Inst& in, int nextBlock) {
        switch (in.op) {
            case Op::Const:
            case Op::FConst:
                if (in.imm == 0) {
                    st(in.dst, XZR);
                } else {
                    a_.movImm(T0, in.imm);
                    st(in.dst, T0);
                }
                break;
            case Op::SymAddr:
                a_.adrpAddSym(T0, in.sym);
                st(in.dst, T0);
                break;
            case Op::Mov: ld(T0, in.a); st(in.dst, T0); break;
            case Op::Add: ld(T0, in.a); ld(T1, in.b); a_.addRR(T0, T0, T1); st(in.dst, T0); break;
            case Op::Sub: ld(T0, in.a); ld(T1, in.b); a_.subRR(T0, T0, T1); st(in.dst, T0); break;
            case Op::Mul: ld(T0, in.a); ld(T1, in.b); a_.mulRR(T0, T0, T1); st(in.dst, T0); break;
            case Op::And: ld(T0, in.a); ld(T1, in.b); a_.andRR(T0, T0, T1); st(in.dst, T0); break;
            case Op::Or:  ld(T0, in.a); ld(T1, in.b); a_.orrRR(T0, T0, T1); st(in.dst, T0); break;
            case Op::Xor: ld(T0, in.a); ld(T1, in.b); a_.eorRR(T0, T0, T1); st(in.dst, T0); break;
            case Op::SDiv: case Op::UDiv: case Op::SRem: case Op::URem:
                divide(in);
                break;
            case Op::Shl:  ld(T0, in.a); ld(T1, in.b); a_.lslvRR(T0, T0, T1); st(in.dst, T0); break;
            case Op::AShr: ld(T0, in.a); ld(T1, in.b); a_.asrvRR(T0, T0, T1); st(in.dst, T0); break;
            case Op::LShr: ld(T0, in.a); ld(T1, in.b); a_.lsrvRR(T0, T0, T1); st(in.dst, T0); break;
            case Op::Neg: ld(T0, in.a); a_.negR(T0, T0); st(in.dst, T0); break;
            case Op::Not: ld(T0, in.a); a_.mvnR(T0, T0); st(in.dst, T0); break;

            case Op::FAdd: case Op::FSub: case Op::FMul: case Op::FDiv: {
                bool d = in.type == VT::F64;
                ldF(d, 0, in.a);
                ldF(d, 1, in.b);
                if (in.op == Op::FAdd) a_.fadd(d, 0, 0, 1);
                else if (in.op == Op::FSub) a_.fsub(d, 0, 0, 1);
                else if (in.op == Op::FMul) a_.fmul(d, 0, 0, 1);
                else a_.fdiv(d, 0, 0, 1);
                stF(in.dst, in.type);
                break;
            }
            case Op::FNeg:
                ldF(in.type == VT::F64, 0, in.a);
                a_.fneg(in.type == VT::F64, 0, 0);
                stF(in.dst, in.type);
                break;

            case Op::Cmp:
                ld(T0, in.a);
                ld(T1, in.b);
                a_.cmpRR(T0, T1);
                a_.cset(T0, condOf(in.cc));
                st(in.dst, T0);
                break;
            case Op::FCmp: {
                bool d = in.type == VT::F64;
                ldF(d, 0, in.a);
                ldF(d, 1, in.b);
                a_.fcmp(d, 0, 1);
                // 无序(NaN)时 N=0 Z=0 C=1 V=1：除 != 外都为假。
                int cc = EQ;
                switch (in.cc) {
                    case ir::Cond::Eq: cc = EQ; break;
                    case ir::Cond::Ne: cc = NE; break;
                    case ir::Cond::SLt: cc = MI; break;
                    case ir::Cond::SLe: cc = LS; break;
                    case ir::Cond::SGt: cc = GT; break;
                    default: cc = GE; break;
                }
                a_.cset(T0, cc);
                st(in.dst, T0);
                break;
            }

            case Op::Ext: {
                MemKind k = MemKind::X64;
                switch (in.ext) {
                    case ir::ExtKind::S8:  k = MemKind::SB8; break;
                    case ir::ExtKind::S16: k = MemKind::SH16; break;
                    case ir::ExtKind::S32: k = MemKind::SW32; break;
                    case ir::ExtKind::Z8:  k = MemKind::B8; break;
                    case ir::ExtKind::Z16: k = MemKind::H16; break;
                    case ir::ExtKind::Z32: k = MemKind::W32; break;
                }
                a_.load(k, T0, SP, vrOff(in.a), ADDR);   // 槽是小端，低位在低地址
                st(in.dst, T0);
                break;
            }

            case Op::CvtSI2F:
                ld(T0, in.a);
                a_.scvtf(in.type == VT::F64, 0, T0);
                stF(in.dst, in.type);
                break;
            case Op::CvtUI2F:
                ld(T0, in.a);
                a_.ucvtf(in.type == VT::F64, 0, T0);
                stF(in.dst, in.type);
                break;
            case Op::CvtF2SI:
                ldF(in.srcType == VT::F64, 0, in.a);
                a_.fcvtzs(in.srcType == VT::F64, T0, 0);
                st(in.dst, T0);
                break;
            case Op::CvtF2F:
                ldF(in.srcType == VT::F64, 0, in.a);
                a_.fcvtF2F(in.srcType == VT::F64, 0, 0);
                stF(in.dst, in.type);
                break;

            case Op::Load:
                ld(T0, in.a);
                a_.load(loadKind(in.size, in.isSigned), T0, T0, in.imm, ADDR);
                st(in.dst, T0);
                break;
            case Op::Store:
                ld(T0, in.a);
                ld(T1, in.b);
                a_.store(storeKind(in.size), T1, T0, in.imm, ADDR);
                break;
            case Op::LoadRef:
                ld(0, in.a);
                addOffset(0, in.imm);
                a_.blSym("cm_load_ref");
                st(in.dst, 0);
                break;
            case Op::StoreRef:
                ld(0, in.a);
                addOffset(0, in.imm);
                ld(1, in.b);
                a_.blSym("cm_store_ref");
                break;
            case Op::SlotAddr:
                spAddr(T0, frame_ - slotTop_[static_cast<size_t>(in.imm)] + bias_);
                st(in.dst, T0);
                break;
            case Op::Poll:
                a_.load(MemKind::X64, T1, SP, frame_ - pollAddressTop_ + bias_, ADDR);
                a_.loadAcquire(T0, T1);
                a_.load(MemKind::X64, T1, SP, frame_ - pollTop_ + bias_, ADDR);
                a_.store(MemKind::X64, T0, SP, frame_ - pollTop_ + bias_, ADDR);
                a_.cmpRR(T0, T1);
                a_.cset(T0, NE);
                st(in.dst, T0);
                break;
            case Op::Call:
                genCall(in);
                break;
            case Op::VarMove:
                ld(T0,in.a); ld(T1,in.b); st(in.dst,T0); st(in.dst2,T1); break;
            case Op::Ret:
                epilogue(in.a, in.b);
                break;
            case Op::Jmp:
                if (in.target0 != nextBlock) a_.b(labels_[static_cast<size_t>(in.target0)]);
                break;
            case Op::Br:
                ld(T0, in.a);
                a_.cbnz(T0, labels_[static_cast<size_t>(in.target0)]);
                if (in.target1 != nextBlock) a_.b(labels_[static_cast<size_t>(in.target1)]);
                break;
            case Op::Trap:
                a_.brk();
                break;
        }
    }

    void addOffset(int reg, int64_t off) {
        if (off == 0) return;
        if (off > 0 && off < 4096) {
            a_.addImm(reg, reg, static_cast<uint32_t>(off));
        } else if (off < 0 && off > -4096) {
            a_.subImm(reg, reg, static_cast<uint32_t>(-off));
        } else {
            a_.movImm(ADDR, off);
            a_.addRR(reg, reg, ADDR);
        }
    }
};

} // 结束匿名命名空间

obj::Object generate(const ir::Module& module, const obj::Target& target) {
    (void)target;   // AAPCS64 在 macOS / Linux / Windows 上的整数与浮点寄存器分配一致
    obj::Object out;
    Asm a;
    std::vector<FrameBits> frameBits;
    std::vector<AsyncSite> asyncSites;

    for (const ir::Function& fn : module.functions) {
        FnGen(a, fn, frameBits, asyncSites).run(out.symbols);
    }
    out.text.bytes = a.code;
    out.text.align = 16;
    for (const Asm::SymReloc& r : a.relocs) {
        obj::Reloc rel;
        rel.section = obj::Sec::Text;
        rel.offset = r.offset;
        rel.symbol = r.symbol;
        rel.kind = r.kind;
        rel.addend = r.addend;
        out.relocs.push_back(rel);
    }
    placeData(out, module, frameBits);
    placeAsyncSites(out, asyncSites);
    return out;
}

} // 结束 arm64 命名空间
} // 结束 backend 命名空间

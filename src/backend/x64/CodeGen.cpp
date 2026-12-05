#include "CodeGen.h"

#include <cstdint>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

#include "Asm.h"
#include "../Data.h"
#include "../../runtime/AsyncPreempt.h"

namespace backend {
namespace x64 {

namespace {

using ir::Op;
using ir::VT;
using ir::Reg;
using ir::NoReg;

// 调用约定：语言函数与运行时函数使用同一组整数寄存器（见 frame-layout.md）。
struct Abi {
    std::vector<int> args;      // 整数参数寄存器
    bool positional = false;    // Win64：整数与浮点参数按位置共用序号
    int shadow = 0;             // 调用者必须预留的影子空间字节数
    int xmmArgs = 8;
};

Abi abiFor(const obj::Target& target) {
    Abi abi;
    if (target.os == obj::Os::Windows) {
        abi.args = {RCX, RDX, R8, R9};
        abi.positional = true;
        abi.shadow = 32;
        abi.xmmArgs = 4;
    } else {
        abi.args = {RDI, RSI, RDX, RCX, R8, R9};
    }
    return abi;
}


class FnGen {
public:
    FnGen(Asm& a, const ir::Function& fn, const Abi& abi, std::vector<FrameBits>& bitsOut,
          std::vector<AsyncSite>* asyncSites)
        : a_(a), fn_(fn), abi_(abi), bitsOut_(bitsOut), asyncSites_(asyncSites) {}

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
                if (asyncSites_ && in.asyncSafe && restartable(in.op)) {
                    const auto begin = static_cast<uint32_t>(a_.size());
                    const int resume = a_.newLabel();
                    a_.bind(resume);
                    gen(in, static_cast<int>(i) + 1);
                    const auto end = static_cast<uint32_t>(a_.size());
                    if (begin != end) asyncRegions_.push_back({begin, end, resume, in.asyncUnwind});
                } else {
                    gen(in, static_cast<int>(i) + 1);
                }
            }
        }
        for (const auto& region : asyncRegions_) {
            asyncSites_->push_back({region.begin, region.end, static_cast<uint32_t>(a_.size())});
            a_.movRI(abi_.args[0], region.unwind >= 0 ? 1 : 0);
            callC("cm_async_preempt");
            if (region.unwind >= 0) {
                a_.testRR(RAX, RAX);
                a_.jcc(CC_NE, labels_[static_cast<size_t>(region.unwind)]);
            }
            a_.jmp(region.resume);
        }
        a_.resolveLabels();
    }

private:
    Asm& a_;
    const ir::Function& fn_;
    const Abi& abi_;
    std::vector<FrameBits>& bitsOut_;
    std::vector<AsyncSite>* asyncSites_;
    struct RestartRegion {
        uint32_t begin, end;
        int resume;
        int unwind;
    };
    std::vector<RestartRegion> asyncRegions_;

    // 这类指令只读私有的虚拟寄存器槽位，结果要么是跳转，要么只做一次最终的槽位写入。
    // 所以信号无论落在这一段里的哪条机器指令边界上，重新执行都是安全的：
    // 要么那次最终写入还没真正发生，重跑一遍没有副作用；
    // 要么 PC 早就离开了这段区间，压根不会再跑这块代码。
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
    bool hasRefs_ = false;

    Mem vr(Reg r) const { return mem(RBP, -8 * (r + 1)); }
    void ld(int gpr, Reg r) { a_.movRM(gpr, vr(r)); }
    void st(Reg r, int gpr) { a_.movMR(vr(r), gpr); }

    // 帧大小、栈槽位置。每个虚拟寄存器一个八字节槽。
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

    void callC(const std::string& sym) {
        if (abi_.shadow) a_.subRI32(RSP, abi_.shadow);
        a_.callSym(sym);
        if (abi_.shadow) a_.addRI32(RSP, abi_.shadow);
    }

    void prologue() {
        a_.push(RBP);
        a_.movRR(RBP, RSP);

        // 栈检查：先保存参数寄存器，检查之后恢复。
        for (int r : abi_.args) a_.push(r);
        a_.movRI(abi_.args[0], frame_ + CM_ASYNC_LANDING_RESERVE);
        callC("cm_function_enter");
        for (size_t i = abi_.args.size(); i-- > 0;) a_.pop(abi_.args[i]);
        const int body = a_.newLabel();
        a_.testRR(RAX, RAX);
        a_.jcc(CC_E, body);
        a_.xorRR32(RAX, RAX);
        a_.xorRR32(RDX, RDX);
        a_.pop(RBP);
        a_.ret();
        a_.bind(body);

        a_.subRI32(RSP, frame_);

        // 整帧清零，引用槽因此一开始就是空引用。
        a_.xorps(0, 0);
        for (int32_t off = 0; off < frame_; off += 16) {
            a_.movupsStore(mem(RBP, -frame_ + off), 0);
        }

        // 形参入槽。栈上传来的参数位于 [rbp + 16 + 影子空间 + 8*k]。
        int regCount = static_cast<int>(abi_.args.size());
        for (int j = 0; j < fn_.paramCount; ++j) {
            if (j < regCount) {
                st(j, abi_.args[j]);
            } else {
                a_.movRM(RAX, mem(RBP, 16 + abi_.shadow + 8 * (j - regCount)));
                st(j, RAX);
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
            a_.movRR(abi_.args[0], RSP);
            a_.movRI(abi_.args[1], nwords);
            a_.leaRip(abi_.args[2], bits.symbol);
            if (tagged) a_.leaRip(abi_.args[3],values.symbol);
            callC(tagged ? "cm_frame_push_values" : "cm_frame_push");
            a_.movMR(mem(RBP, -handleTop_), RAX);
            bitsOut_.push_back(bits);
            if (tagged) bitsOut_.push_back(values);
        }
        if (pollTop_) {
            callC("cm_poll_address");
            a_.movMR(mem(RBP, -pollAddressTop_), RAX);
        }
    }

    void epilogue(Reg a, Reg b) {
        if (hasRefs_) {
            a_.movRM(abi_.args[0], mem(RBP, -handleTop_));
            callC("cm_frame_pop");
        }
        if (a != NoReg) ld(RAX, a);
        if (b != NoReg) ld(RDX, b);
        a_.leave();
        a_.ret();
    }

    static int ccOf(ir::Cond c) {
        switch (c) {
            case ir::Cond::Eq: return CC_E;
            case ir::Cond::Ne: return CC_NE;
            case ir::Cond::SLt: return CC_L;
            case ir::Cond::SLe: return CC_LE;
            case ir::Cond::SGt: return CC_G;
            case ir::Cond::SGe: return CC_GE;
            case ir::Cond::ULt: return CC_B;
            case ir::Cond::ULe: return CC_BE;
            case ir::Cond::UGt: return CC_A;
            case ir::Cond::UGe: return CC_AE;
        }
        return CC_E;
    }

    static uint8_t sseP(VT t) { return t == VT::F32 ? 0xF3 : 0xF2; }

    // 把 xmm0 的结果写回槽；float 保证槽的高 32 位为 0。
    void storeF(Reg dst, VT t) {
        if (t == VT::F64) {
            a_.sseStore(0xF2, vr(dst), 0);
        } else {
            a_.movdRX(RAX, 0);
            st(dst, RAX);
        }
    }

    void divide(const ir::Inst& in) {
        bool isSigned = in.op == Op::SDiv || in.op == Op::SRem;
        bool isRem = in.op == Op::SRem || in.op == Op::URem;
        int lzero = a_.newLabel(), ldone = a_.newLabel(), lnorm = a_.newLabel();
        ld(RAX, in.a);
        ld(RCX, in.b);
        a_.testRR(RCX, RCX);
        a_.jcc(CC_E, lzero);
        if (isSigned) {
            a_.cmpRI8(RCX, -1);
            a_.jcc(CC_NE, lnorm);
            // 除数为 -1：商取负，余数为 0，避免 INT64_MIN / -1 的硬件异常。
            if (isRem) a_.xorRR32(RAX, RAX);
            else a_.negR(RAX);
            a_.jmp(ldone);
            a_.bind(lnorm);
            a_.cqo();
            a_.idivR(RCX);
        } else {
            a_.xorRR32(RDX, RDX);
            a_.divR(RCX);
        }
        if (isRem) a_.movRR(RAX, RDX);
        a_.jmp(ldone);
        a_.bind(lzero);
        a_.xorRR32(RAX, RAX);
        a_.bind(ldone);
        st(in.dst, RAX);
    }

    void genCall(const ir::Inst& in) {
        bool rt = in.callKind == ir::CallKind::Runtime;
        // 原生桥需要的栈空间在调用点现场检查，而不是每个协程一进入就先预留一大块。
        // 就算检查过程中发生栈增长，参数值也还老老实实待在被 GC 认得的帧槽位里，不会丢。
        if (rt && in.sym != "cm_stack_check") {
            a_.movRI(abi_.args[0], 4096);
            callC("cm_stack_check");
        }
        int nregs = static_cast<int>(abi_.args.size());

        struct RegArg { int reg; Reg v; bool flt; VT t; };
        std::vector<RegArg> regArgs;
        std::vector<Reg> stackArgs;
        int ic = 0, fc = 0;
        for (size_t k = 0; k < in.args.size(); ++k) {
            Reg v = in.args[k];
            VT t = fn_.regTypes[v];
            bool flt = rt && (t == VT::F32 || t == VT::F64);
            int idx;
            if (abi_.positional) idx = static_cast<int>(k);
            else idx = flt ? fc++ : ic++;
            if (flt) {
                if (idx < abi_.xmmArgs) regArgs.push_back({idx, v, true, t});
                else stackArgs.push_back(v);
            } else {
                if (idx < nregs) regArgs.push_back({abi_.args[idx], v, false, t});
                else stackArgs.push_back(v);
            }
        }
        int nstack = static_cast<int>(stackArgs.size());
        int pad = (nstack & 1) ? 8 : 0;
        if (pad) a_.subRI32(RSP, pad);
        for (int k = nstack - 1; k >= 0; --k) a_.pushM(vr(stackArgs[static_cast<size_t>(k)]));
        if (abi_.shadow) a_.subRI32(RSP, abi_.shadow);
        for (const RegArg& r : regArgs) {
            if (r.flt) a_.sseLoad(sseP(r.t), r.reg, vr(r.v));
            else ld(r.reg, r.v);
        }
        if (in.callee != NoReg) {
            ld(RAX, in.callee);
            a_.callR(RAX);
        } else {
            a_.callSym(in.sym);
        }
        int cleanup = pad + 8 * nstack + abi_.shadow;
        if (cleanup) a_.addRI32(RSP, cleanup);

        if (in.dst != NoReg) {
            VT dt = fn_.regTypes[in.dst];
            if (rt && dt == VT::F64) a_.sseStore(0xF2, vr(in.dst), 0);
            else if (rt && dt == VT::F32) storeF(in.dst, VT::F32);
            else st(in.dst, RAX);
        }
        if (in.dst2 != NoReg) st(in.dst2, RDX);
    }

    void gen(const ir::Inst& in, int nextBlock) {
        switch (in.op) {
            case Op::Const:
            case Op::FConst:
                if (in.imm >= INT32_MIN && in.imm <= INT32_MAX) {
                    a_.movMI(vr(in.dst), static_cast<int32_t>(in.imm));
                } else {
                    a_.movRI(RAX, in.imm);
                    st(in.dst, RAX);
                }
                break;
            case Op::SymAddr:
                a_.leaRip(RAX, in.sym);
                st(in.dst, RAX);
                break;
            case Op::Mov:
                ld(RAX, in.a);
                st(in.dst, RAX);
                break;
            case Op::Add: ld(RAX, in.a); a_.addRM(RAX, vr(in.b)); st(in.dst, RAX); break;
            case Op::Sub: ld(RAX, in.a); a_.subRM(RAX, vr(in.b)); st(in.dst, RAX); break;
            case Op::Mul: ld(RAX, in.a); a_.imulRM(RAX, vr(in.b)); st(in.dst, RAX); break;
            case Op::And: ld(RAX, in.a); a_.andRM(RAX, vr(in.b)); st(in.dst, RAX); break;
            case Op::Or:  ld(RAX, in.a); a_.orRM(RAX, vr(in.b)); st(in.dst, RAX); break;
            case Op::Xor: ld(RAX, in.a); a_.xorRM(RAX, vr(in.b)); st(in.dst, RAX); break;
            case Op::SDiv: case Op::UDiv: case Op::SRem: case Op::URem:
                divide(in);
                break;
            case Op::Shl: ld(RCX, in.b); ld(RAX, in.a); a_.shlCl(RAX); st(in.dst, RAX); break;
            case Op::AShr: ld(RCX, in.b); ld(RAX, in.a); a_.sarCl(RAX); st(in.dst, RAX); break;
            case Op::LShr: ld(RCX, in.b); ld(RAX, in.a); a_.shrCl(RAX); st(in.dst, RAX); break;
            case Op::Neg: ld(RAX, in.a); a_.negR(RAX); st(in.dst, RAX); break;
            case Op::Not: ld(RAX, in.a); a_.notR(RAX); st(in.dst, RAX); break;

            case Op::FAdd: case Op::FSub: case Op::FMul: case Op::FDiv: {
                uint8_t opc = in.op == Op::FAdd ? 0x58 : in.op == Op::FMul ? 0x59 : in.op == Op::FSub ? 0x5C : 0x5E;
                a_.sseLoad(sseP(in.type), 0, vr(in.a));
                a_.sseArith(sseP(in.type), opc, 0, vr(in.b));
                storeF(in.dst, in.type);
                break;
            }
            case Op::FNeg:
                ld(RAX, in.a);
                if (in.type == VT::F64) a_.btcRI(RAX, 63);
                else a_.xorRI32(RAX, INT32_MIN);
                st(in.dst, RAX);
                break;

            case Op::Cmp:
                ld(RAX, in.a);
                a_.cmpRM(RAX, vr(in.b));
                a_.setcc(ccOf(in.cc), RAX);
                a_.movzxR8(RAX, RAX);
                st(in.dst, RAX);
                break;
            case Op::FCmp: {
                bool dbl = in.type == VT::F64;
                uint8_t p = sseP(in.type);
                // 非有序(NaN)时除 != 外都为假。
                switch (in.cc) {
                    case ir::Cond::SGt: case ir::Cond::SGe:
                        a_.sseLoad(p, 0, vr(in.a));
                        a_.ucomis(dbl, 0, vr(in.b));
                        a_.setcc(in.cc == ir::Cond::SGt ? CC_A : CC_AE, RAX);
                        break;
                    case ir::Cond::SLt: case ir::Cond::SLe:
                        a_.sseLoad(p, 0, vr(in.b));
                        a_.ucomis(dbl, 0, vr(in.a));
                        a_.setcc(in.cc == ir::Cond::SLt ? CC_A : CC_AE, RAX);
                        break;
                    case ir::Cond::Eq:
                        a_.sseLoad(p, 0, vr(in.a));
                        a_.ucomis(dbl, 0, vr(in.b));
                        a_.setcc(CC_E, RAX);
                        a_.setcc(CC_NP, RCX);
                        a_.andRR(RAX, RCX);
                        break;
                    default:   // Ne：不等于
                        a_.sseLoad(p, 0, vr(in.a));
                        a_.ucomis(dbl, 0, vr(in.b));
                        a_.setcc(CC_NE, RAX);
                        a_.setcc(CC_P, RCX);
                        a_.orRR(RAX, RCX);
                        break;
                }
                a_.movzxR8(RAX, RAX);
                st(in.dst, RAX);
                break;
            }

            case Op::Ext:
                switch (in.ext) {
                    case ir::ExtKind::S8:  a_.loadS8(RAX, vr(in.a)); break;
                    case ir::ExtKind::S16: a_.loadS16(RAX, vr(in.a)); break;
                    case ir::ExtKind::S32: a_.loadS32(RAX, vr(in.a)); break;
                    case ir::ExtKind::Z8:  a_.loadZ8(RAX, vr(in.a)); break;
                    case ir::ExtKind::Z16: a_.loadZ16(RAX, vr(in.a)); break;
                    case ir::ExtKind::Z32: a_.loadZ32(RAX, vr(in.a)); break;
                }
                st(in.dst, RAX);
                break;

            case Op::CvtSI2F:
                a_.cvtsi2fRM(sseP(in.type), 0, vr(in.a));
                storeF(in.dst, in.type);
                break;
            case Op::CvtUI2F: {
                int big = a_.newLabel(), done = a_.newLabel();
                ld(RAX, in.a);
                a_.testRR(RAX, RAX);
                a_.jcc(CC_S, big);
                a_.cvtsi2fRR(sseP(in.type), 0, RAX);
                a_.jmp(done);
                a_.bind(big);
                a_.movRR(RCX, RAX);
                a_.shrRI(RCX, 1);
                a_.andRI32(RAX, 1);
                a_.orRR(RCX, RAX);
                a_.cvtsi2fRR(sseP(in.type), 0, RCX);
                a_.sseArithRR(sseP(in.type), 0x58, 0, 0);
                a_.bind(done);
                storeF(in.dst, in.type);
                break;
            }
            case Op::CvtF2SI:
                a_.cvttf2siRM(sseP(in.srcType), RAX, vr(in.a));
                st(in.dst, RAX);
                break;
            case Op::CvtF2F:
                a_.cvtF2F(sseP(in.srcType), 0, vr(in.a));
                storeF(in.dst, in.type);
                break;

            case Op::Load: {
                ld(RAX, in.a);
                Mem m = mem(RAX, static_cast<int32_t>(in.imm));
                switch (in.size) {
                    case 1: if (in.isSigned) a_.loadS8(RAX, m); else a_.loadZ8(RAX, m); break;
                    case 2: if (in.isSigned) a_.loadS16(RAX, m); else a_.loadZ16(RAX, m); break;
                    case 4: if (in.isSigned) a_.loadS32(RAX, m); else a_.loadZ32(RAX, m); break;
                    default: a_.movRM(RAX, m); break;
                }
                st(in.dst, RAX);
                break;
            }
            case Op::Store: {
                ld(RAX, in.a);
                ld(RCX, in.b);
                Mem m = mem(RAX, static_cast<int32_t>(in.imm));
                switch (in.size) {
                    case 1: a_.store8(m, RCX); break;
                    case 2: a_.store16(m, RCX); break;
                    case 4: a_.store32(m, RCX); break;
                    default: a_.movMR(m, RCX); break;
                }
                break;
            }
            case Op::LoadRef:
                ld(abi_.args[0], in.a);
                if (in.imm) a_.addRI32(abi_.args[0], static_cast<int32_t>(in.imm));
                callC("cm_load_ref");
                st(in.dst, RAX);
                break;
            case Op::StoreRef:
                ld(abi_.args[0], in.a);
                if (in.imm) a_.addRI32(abi_.args[0], static_cast<int32_t>(in.imm));
                ld(abi_.args[1], in.b);
                callC("cm_store_ref");
                break;
            case Op::SlotAddr:
                a_.leaRM(RAX, mem(RBP, -slotTop_[static_cast<size_t>(in.imm)]));
                st(in.dst, RAX);
                break;
            case Op::Poll:
                a_.movRM(RCX, mem(RBP, -pollAddressTop_));
                a_.movRM(RAX, mem(RCX, 0)); // aligned acquire load under x64 TSO
                a_.cmpRM(RAX, mem(RBP, -pollTop_));
                a_.movMR(mem(RBP, -pollTop_), RAX); // MOV preserves flags
                a_.setcc(CC_NE, RAX);
                a_.movzxR8(RAX, RAX);
                st(in.dst, RAX);
                break;
            case Op::Call:
                genCall(in);
                break;
            case Op::VarMove:
                ld(RAX,in.a); ld(RDX,in.b);
                st(in.dst,RAX); st(in.dst2,RDX);
                break;
            case Op::Ret:
                epilogue(in.a, in.b);
                break;
            case Op::Jmp:
                if (in.target0 != nextBlock) a_.jmp(labels_[static_cast<size_t>(in.target0)]);
                break;
            case Op::Br:
                ld(RAX, in.a);
                a_.testRR(RAX, RAX);
                a_.jcc(CC_NE, labels_[static_cast<size_t>(in.target0)]);
                if (in.target1 != nextBlock) a_.jmp(labels_[static_cast<size_t>(in.target1)]);
                break;
            case Op::Trap:
                a_.ud2();
                break;
        }
    }
};

} // 结束匿名命名空间

// 异步抢占认证表与跳板。平台上下文适配覆盖 macOS、Linux 与 Windows（均为 x64）。
static bool asyncPreemptTarget(const obj::Target& target) {
    return target.os == obj::Os::MacOS || target.os == obj::Os::Linux || target.os == obj::Os::Windows;
}

obj::Object generate(const ir::Module& module, const obj::Target& target) {
    obj::Object out;
    Abi abi = abiFor(target);
    Asm a;
    std::vector<FrameBits> frameBits;
    std::vector<AsyncSite> asyncSites;

    for (const ir::Function& fn : module.functions) {
        FnGen(a, fn, abi, frameBits, asyncPreemptTarget(target) ? &asyncSites : nullptr).run(out.symbols);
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
    if (asyncPreemptTarget(target)) {
        placeAsyncSites(out, asyncSites);
    }
    return out;
}

} // 结束 x64 命名空间
} // 结束 backend 命名空间

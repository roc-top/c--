#include "IR.h"

#include <sstream>

namespace backend {
namespace ir {

const char* vtName(VT t) {
    switch (t) {
        case VT::Int: return "i64";
        case VT::F32: return "f32";
        case VT::F64: return "f64";
        case VT::Ref: return "ref";
        case VT::VarMeta: return "varmeta";
    }
    return "?";
}

const char* condName(Cond c) {
    switch (c) {
        case Cond::Eq: return "eq";
        case Cond::Ne: return "ne";
        case Cond::SLt: return "slt";
        case Cond::SLe: return "sle";
        case Cond::SGt: return "sgt";
        case Cond::SGe: return "sge";
        case Cond::ULt: return "ult";
        case Cond::ULe: return "ule";
        case Cond::UGt: return "ugt";
        case Cond::UGe: return "uge";
    }
    return "?";
}

const char* extName(ExtKind e) {
    switch (e) {
        case ExtKind::S8: return "s8";
        case ExtKind::S16: return "s16";
        case ExtKind::S32: return "s32";
        case ExtKind::Z8: return "z8";
        case ExtKind::Z16: return "z16";
        case ExtKind::Z32: return "z32";
    }
    return "?";
}

static const char* opName(Op op) {
    switch (op) {
        case Op::Const: return "const";
        case Op::FConst: return "fconst";
        case Op::SymAddr: return "symaddr";
        case Op::Mov: return "mov";
        case Op::Add: return "add";
        case Op::Sub: return "sub";
        case Op::Mul: return "mul";
        case Op::SDiv: return "sdiv";
        case Op::UDiv: return "udiv";
        case Op::SRem: return "srem";
        case Op::URem: return "urem";
        case Op::And: return "and";
        case Op::Or: return "or";
        case Op::Xor: return "xor";
        case Op::Shl: return "shl";
        case Op::AShr: return "ashr";
        case Op::LShr: return "lshr";
        case Op::Neg: return "neg";
        case Op::Not: return "not";
        case Op::FAdd: return "fadd";
        case Op::FSub: return "fsub";
        case Op::FMul: return "fmul";
        case Op::FDiv: return "fdiv";
        case Op::FNeg: return "fneg";
        case Op::Cmp: return "cmp";
        case Op::FCmp: return "fcmp";
        case Op::Ext: return "ext";
        case Op::CvtSI2F: return "cvt.si2f";
        case Op::CvtUI2F: return "cvt.ui2f";
        case Op::CvtF2SI: return "cvt.f2si";
        case Op::CvtF2F: return "cvt.f2f";
        case Op::Load: return "load";
        case Op::Store: return "store";
        case Op::LoadRef: return "loadref";
        case Op::StoreRef: return "storeref";
        case Op::SlotAddr: return "slotaddr";
        case Op::Poll: return "poll";
        case Op::Call: return "call";
        case Op::VarMove: return "varmov";
        case Op::Ret: return "ret";
        case Op::Jmp: return "jmp";
        case Op::Br: return "br";
        case Op::Trap: return "trap";
    }
    return "?";
}

static std::string reg(Reg r) {
    return r == NoReg ? std::string("_") : "%" + std::to_string(r);
}

static std::string printInst(const Inst& in) {
    std::ostringstream os;
    if (in.dst != NoReg) {
        os << reg(in.dst);
        if (in.dst2 != NoReg) os << ", " << reg(in.dst2);
        os << " = ";
    }
    os << opName(in.op);
    switch (in.op) {
        case Op::Const: os << " " << in.imm; break;
        case Op::FConst: os << "." << vtName(in.type) << " 0x" << std::hex << in.imm << std::dec; break;
        case Op::SymAddr: os << " @" << in.sym; break;
        case Op::Cmp: case Op::FCmp: os << "." << condName(in.cc) << " " << reg(in.a) << ", " << reg(in.b); break;
        case Op::Ext: os << "." << extName(in.ext) << " " << reg(in.a); break;
        case Op::CvtSI2F: case Op::CvtUI2F: os << "." << vtName(in.type) << " " << reg(in.a); break;
        case Op::CvtF2SI: os << "." << vtName(in.srcType) << " " << reg(in.a); break;
        case Op::CvtF2F: os << "." << vtName(in.srcType) << "->" << vtName(in.type) << " " << reg(in.a); break;
        case Op::Load:
            os << "." << int(in.size) << (in.isSigned ? "s" : "u") << " [" << reg(in.a) << " + " << in.imm << "]";
            break;
        case Op::Store:
            os << "." << int(in.size) << " [" << reg(in.a) << " + " << in.imm << "], " << reg(in.b);
            break;
        case Op::LoadRef: os << " [" << reg(in.a) << " + " << in.imm << "]"; break;
        case Op::StoreRef: os << " [" << reg(in.a) << " + " << in.imm << "], " << reg(in.b); break;
        case Op::SlotAddr: os << " slot" << in.imm; break;
        case Op::Call:
            os << (in.callKind == CallKind::Runtime ? ".rt " : " ");
            if (in.callee != NoReg) os << "*" << reg(in.callee); else os << "@" << in.sym;
            os << "(";
            for (size_t i = 0; i < in.args.size(); ++i) {
                if (i) os << ", ";
                os << reg(in.args[i]);
            }
            os << ")";
            break;
        case Op::Ret:
            if (in.a != NoReg) os << " " << reg(in.a);
            if (in.b != NoReg) os << ", " << reg(in.b);
            break;
        case Op::Jmp: os << " bb" << in.target0; break;
        case Op::Br: os << " " << reg(in.a) << ", bb" << in.target0 << ", bb" << in.target1; break;
        case Op::Trap: break;
        case Op::Mov: case Op::Neg: case Op::Not: case Op::FNeg:
            os << " " << reg(in.a);
            break;
        default:
            os << " " << reg(in.a) << ", " << reg(in.b);
            break;
    }
    if (in.asyncUnwind >= 0) os << " async-unwind=bb" << in.asyncUnwind;
    return os.str();
}

std::string print(const Function& fn) {
    std::ostringstream os;
    os << "func " << fn.name << "(";
    for (int i = 0; i < fn.paramCount; ++i) {
        if (i) os << ", ";
        os << "%" << i << ": " << vtName(fn.regTypes[i]);
    }
    os << ")";
    if (!fn.returns.empty()) {
        os << " -> ";
        for (size_t i = 0; i < fn.returns.size(); ++i) {
            if (i) os << ", ";
            os << vtName(fn.returns[i]);
        }
    }
    os << " {\n";
    for (size_t s = 0; s < fn.slots.size(); ++s)
        os << "  slot" << s << ": " << fn.slots[s].size << " bytes\n";
    for (const Block& b : fn.blocks) {
        os << "bb" << b.id << ":\n";
        for (const Inst& in : b.insts) os << "  " << printInst(in) << "\n";
    }
    os << "}\n";
    return os.str();
}

std::string print(const Module& m) {
    std::ostringstream os;
    for (const DataItem& d : m.data) {
        os << (d.writable ? "data " : "const ") << d.name << " [" << d.bytes.size() << " bytes";
        if (!d.relocs.empty()) os << ", " << d.relocs.size() << " relocs";
        os << "]\n";
    }
    for (const Function& f : m.functions) os << print(f);
    return os.str();
}

std::string verify(const Module& m) {
    for (const Function& fn : m.functions) {
        const int regs = static_cast<int>(fn.regTypes.size());
        const int blocks = static_cast<int>(fn.blocks.size());
        auto badReg = [&](Reg r) { return r != NoReg && (r < 0 || r >= regs); };
        if (blocks == 0) return fn.name + ": 没有基本块";
        for (const Block& b : fn.blocks) {
            if (b.insts.empty()) return fn.name + ": bb" + std::to_string(b.id) + " 为空";
            for (size_t i = 0; i < b.insts.size(); ++i) {
                const Inst& in = b.insts[i];
                const bool term = in.op == Op::Ret || in.op == Op::Jmp || in.op == Op::Br || in.op == Op::Trap;
                const bool last = i + 1 == b.insts.size();
                if (term != last)
                    return fn.name + ": bb" + std::to_string(b.id) + (term ? " 终结指令不在块尾" : " 缺少终结指令");
                if (in.asyncUnwind < -1 || in.asyncUnwind >= blocks) return fn.name + ": 异步展开目标无效";
                if (badReg(in.dst) || badReg(in.dst2) || badReg(in.a) || badReg(in.b) || badReg(in.callee))
                    return fn.name + ": bb" + std::to_string(b.id) + " 寄存器编号越界";
                for (Reg r : in.args) if (badReg(r)) return fn.name + ": 调用实参寄存器越界";
                if (in.op == Op::Jmp && (in.target0 < 0 || in.target0 >= blocks)) return fn.name + ": 跳转目标无效";
                if (in.op == Op::Br && (in.target0 < 0 || in.target0 >= blocks || in.target1 < 0 || in.target1 >= blocks))
                    return fn.name + ": 分支目标无效";
                if (in.op == Op::SlotAddr && (in.imm < 0 || in.imm >= static_cast<int64_t>(fn.slots.size())))
                    return fn.name + ": 栈槽编号无效";
            }
        }
    }
    return "";
}

} // 结束 ir 命名空间
} // 结束 backend 命名空间

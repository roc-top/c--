// Instruction.cpp：操作码表、属性查询与指令打印。
#include "Instruction.h"

#include "Module.h"

#include <cstring>   // 打印跳转目标需要 BasicBlock 的完整定义

namespace cminus {
namespace ir {

namespace {

// 指令文本拼接。
// 直接往 std::string 追加时每次都要做容量检查，大模块里这条路会执行
// 上千万次（实测占打印时间一半以上）。这里先在栈缓冲上累积，满了再
// 整块搬到大字符串：一条指令通常只需 1~3 次大 append。
class Buf : public Sink {
public:
    explicit Buf(std::string& out) : out_(out), direct_(out.size() < out.capacity()) {}
    ~Buf() override { flush(); }

    Buf(const Buf&) = delete;
    Buf& operator=(const Buf&) = delete;

    // 字面量按静态长度追加，省掉 strlen。
    template <size_t N>
    Buf& operator<<(const char (&v)[N]) { put(v, N - 1); return *this; }
    Buf& operator<<(const char* v) { if (v) put(v, std::strlen(v)); return *this; }
    Buf& operator<<(const std::string& v) { put(v.data(), v.size()); return *this; }
    Buf& operator<<(char v) { put(v); return *this; }
    // 整型必须逐个显式重载。少了任何一个，重载解析会在 char / unsigned /
    // long long 之间产生歧义，直接编译失败（不是静默截断）。
    // 特别地：LP64 平台上 int64_t 就是 long，与 long long 是两个不同类型，
    // 只写 long long 的版本会让 Linux 构建失败，所以 long / unsigned long 也要有。
    Buf& operator<<(unsigned v) { putUInt(v); return *this; }
    Buf& operator<<(unsigned long v) { putUInt(v); return *this; }
    Buf& operator<<(long v) {
        if (v < 0) { put('-'); putUInt(static_cast<unsigned long>(-(v + 1)) + 1ul); }
        else putUInt(static_cast<unsigned long>(v));
        return *this;
    }
    Buf& operator<<(int v) {
        if (v < 0) { put('-'); putUInt(static_cast<unsigned>(-(v + 1)) + 1u); }
        else putUInt(static_cast<unsigned>(v));
        return *this;
    }
    Buf& operator<<(unsigned long long v) { putUInt(v); return *this; }
    Buf& operator<<(long long v) {
        if (v < 0) { put('-'); putUInt(static_cast<unsigned long long>(-(v + 1)) + 1ull); }
        else putUInt(static_cast<unsigned long long>(v));
        return *this;
    }

    // 操作数直写栈缓冲，整条指令只需一次大 append 落到目标字符串。
    Buf& operator<<(const Value* v) {
        if (v) v->appendTo(*this);
        return *this;
    }

    // Sink 接口。目标字符串已预留足够容量时直接写它：
    // 少一次「栈缓冲 → 字符串」的整条拷贝，大模块上是几百 MB 的搬运。
    void put(const char* p, size_t n) override {
        if (direct_) { out_.append(p, n); return; }
        if (n_ + n > kSize) {
            flush();
            if (n > kSize) { out_.append(p, n); return; }
        }
        std::memcpy(buf_ + n_, p, n);
        n_ += n;
    }
    using Sink::put;   // 复用 Sink::put(char)，避免与虚函数重载打架

private:
    static const size_t kSize = 512;

    template <class T>
    void putUInt(T v) {
        char tmp[24];
        const char* p = renderUInt(static_cast<unsigned long long>(v), tmp + sizeof(tmp));
        put(p, static_cast<size_t>(tmp + sizeof(tmp) - p));
    }
    void flush() {
        if (n_ == 0) return;
        out_.append(buf_, n_);
        n_ = 0;
    }

    char buf_[kSize];
    size_t n_ = 0;
    std::string& out_;
    bool direct_;
};

} // 结束匿名命名空间

const char* ipredName(IPred p) {
    switch (p) {
        case IPred::EQ:  return "eq";
        case IPred::NE:  return "ne";
        case IPred::UGT: return "ugt";
        case IPred::UGE: return "uge";
        case IPred::ULT: return "ult";
        case IPred::ULE: return "ule";
        case IPred::SGT: return "sgt";
        case IPred::SGE: return "sge";
        case IPred::SLT: return "slt";
        case IPred::SLE: return "sle";
    }
    return "eq";
}

const char* fpredName(FPred p) {
    switch (p) {
        case FPred::False: return "false";
        case FPred::OEQ:   return "oeq";
        case FPred::OGT:   return "ogt";
        case FPred::OGE:   return "oge";
        case FPred::OLT:   return "olt";
        case FPred::OLE:   return "ole";
        case FPred::ONE:   return "one";
        case FPred::ORD:   return "ord";
        case FPred::UNO:   return "uno";
        case FPred::UEQ:   return "ueq";
        case FPred::UGT:   return "ugt";
        case FPred::UGE:   return "uge";
        case FPred::ULT:   return "ult";
        case FPred::ULE:   return "ule";
        case FPred::UNE:   return "une";
        case FPred::True:  return "true";
    }
    return "oeq";
}

const char* opcodeName(Opcode op) {
    switch (op) {
        case Opcode::Ret:          return "ret";
        case Opcode::Br:           return "br";
        // 打印时 condbr 与 br 都以 "br" 开头，但诊断里必须区分得开，
        // 否则「基本块终结指令数量不对」这类消息读不出是哪种跳转。
        case Opcode::CondBr:       return "condbr";
        case Opcode::Switch:       return "switch";
        case Opcode::Unreachable:  return "unreachable";
        case Opcode::Add:          return "add";
        case Opcode::Sub:          return "sub";
        case Opcode::Mul:          return "mul";
        case Opcode::UDiv:         return "udiv";
        case Opcode::SDiv:         return "sdiv";
        case Opcode::URem:         return "urem";
        case Opcode::SRem:         return "srem";
        case Opcode::Shl:          return "shl";
        case Opcode::LShr:         return "lshr";
        case Opcode::AShr:         return "ashr";
        case Opcode::And:          return "and";
        case Opcode::Or:           return "or";
        case Opcode::Xor:          return "xor";
        case Opcode::FAdd:         return "fadd";
        case Opcode::FSub:         return "fsub";
        case Opcode::FMul:         return "fmul";
        case Opcode::FDiv:         return "fdiv";
        case Opcode::FNeg:         return "fneg";
        case Opcode::ICmp:         return "icmp";
        case Opcode::FCmp:         return "fcmp";
        case Opcode::Alloca:       return "alloca";
        case Opcode::Load:         return "load";
        case Opcode::Store:        return "store";
        case Opcode::GetElementPtr:return "getelementptr";
        case Opcode::Trunc:        return "trunc";
        case Opcode::ZExt:         return "zext";
        case Opcode::SExt:         return "sext";
        case Opcode::FPTrunc:      return "fptrunc";
        case Opcode::FPExt:        return "fpext";
        case Opcode::FPToSI:       return "fptosi";
        case Opcode::SIToFP:       return "sitofp";
        case Opcode::FPToUI:       return "fptoui";
        case Opcode::UIToFP:       return "uitofp";
        case Opcode::PtrToInt:     return "ptrtoint";
        case Opcode::IntToPtr:     return "inttoptr";
        case Opcode::BitCast:      return "bitcast";
        case Opcode::AddrSpaceCast:return "addrspacecast";
        case Opcode::Phi:          return "phi";
        case Opcode::Select:       return "select";
        case Opcode::Call:         return "call";
        case Opcode::Freeze:       return "freeze";
        case Opcode::ExtractValue: return "extractvalue";
        case Opcode::InsertValue:  return "insertvalue";
        case Opcode::InsertElement: return "insertelement";
        case Opcode::ExtractElement: return "extractelement";
        case Opcode::ShuffleVector: return "shufflevector";
    }
    return "<invalid>";
}

bool hasResultValue(const Instruction& inst) {
    if (!inst.type() || inst.type()->isVoid()) return false;
    switch (inst.opcode()) {
        case Opcode::Store:
        case Opcode::Ret:
        case Opcode::Br:
        case Opcode::CondBr:
        case Opcode::Switch:
        case Opcode::Unreachable:
            return false;
        default:
            return true;
    }
}

bool isTerminator(Opcode op) {
    switch (op) {
        case Opcode::Ret:
        case Opcode::Br:
        case Opcode::CondBr:
        case Opcode::Switch:
        case Opcode::Unreachable:
            return true;
        default:
            return false;
    }
}

bool isBinaryOp(Opcode op) {
    switch (op) {
        case Opcode::Add: case Opcode::Sub: case Opcode::Mul:
        case Opcode::UDiv: case Opcode::SDiv: case Opcode::URem: case Opcode::SRem:
        case Opcode::Shl: case Opcode::LShr: case Opcode::AShr:
        case Opcode::And: case Opcode::Or: case Opcode::Xor:
        case Opcode::FAdd: case Opcode::FSub: case Opcode::FMul: case Opcode::FDiv:
            return true;
        default:
            return false;
    }
}

bool isCast(Opcode op) {
    return op == Opcode::Trunc || op == Opcode::ZExt || op == Opcode::SExt ||
           op == Opcode::FPTrunc || op == Opcode::FPExt ||
           op == Opcode::FPToSI || op == Opcode::SIToFP ||
           op == Opcode::FPToUI || op == Opcode::UIToFP ||
           op == Opcode::PtrToInt || op == Opcode::IntToPtr || op == Opcode::BitCast ||
           op == Opcode::AddrSpaceCast;
}

bool isCommutative(Opcode op) {
    switch (op) {
        case Opcode::Add: case Opcode::Mul:
        case Opcode::And: case Opcode::Or: case Opcode::Xor:
        case Opcode::FAdd: case Opcode::FMul:
            return true;
        default:
            return false;
    }
}

bool isAssociative(Opcode op) {
    switch (op) {
        case Opcode::Add: case Opcode::Mul:
        case Opcode::And: case Opcode::Or: case Opcode::Xor:
        case Opcode::FAdd: case Opcode::FMul:
            return true;
        default:
            return false;
    }
}

bool hasSideEffects(Opcode op) {
    return op == Opcode::Call || op == Opcode::Store || op == Opcode::Unreachable;
}

bool mayReadMemory(Opcode op) {
    return op == Opcode::Load || op == Opcode::Call;
}

bool mayWriteMemory(Opcode op) {
    return op == Opcode::Store || op == Opcode::Call;
}

bool isSafeToSpeculativelyExecute(Opcode op) {
    // 只保留纯计算。除零在 C-- 里已按 LLVM 语义视为 poison（不是陷阱），
    // 所以除法/取模也算可投机执行；load/store/call 一律不行。
    switch (op) {
        case Opcode::Store: case Opcode::Call: case Opcode::Alloca:
        case Opcode::Load:  case Opcode::Ret:  case Opcode::Br:
        case Opcode::CondBr: case Opcode::Switch: case Opcode::Unreachable:
        case Opcode::Phi:
            return false;
        default:
            return true;
    }
}

bool isOverflowingBinOp(Opcode op) {
    switch (op) {
        case Opcode::Add: case Opcode::Sub: case Opcode::Mul: case Opcode::Shl:
            return true;
        default:
            return false;
    }
}

bool isVariadic(Opcode op) {
    switch (op) {
        case Opcode::Phi: case Opcode::Call: case Opcode::Switch:
        case Opcode::GetElementPtr: case Opcode::Ret:
            return true;
        default:
            return false;
    }
}

unsigned fixedOperandCount(Opcode op) {
    switch (op) {
        // 无操作数操作数
        case Opcode::Unreachable: case Opcode::Br: case Opcode::Alloca:
            return 0;
        // 一元
        case Opcode::FNeg:
        case Opcode::Trunc: case Opcode::ZExt: case Opcode::SExt:
        case Opcode::FPTrunc: case Opcode::FPExt:
        case Opcode::FPToSI: case Opcode::SIToFP:
        case Opcode::FPToUI: case Opcode::UIToFP:
        case Opcode::PtrToInt: case Opcode::IntToPtr: case Opcode::BitCast:
        case Opcode::AddrSpaceCast:
        case Opcode::Freeze: case Opcode::Load:
        case Opcode::CondBr:      // 条件；目标记在 successors()
            return 1;
        case Opcode::ExtractElement:
            return 2;
        // 二元
        case Opcode::Add: case Opcode::Sub: case Opcode::Mul:
        case Opcode::UDiv: case Opcode::SDiv: case Opcode::URem: case Opcode::SRem:
        case Opcode::Shl: case Opcode::LShr: case Opcode::AShr:
        case Opcode::And: case Opcode::Or: case Opcode::Xor:
        case Opcode::FAdd: case Opcode::FSub: case Opcode::FMul: case Opcode::FDiv:
        case Opcode::ICmp: case Opcode::FCmp:
        case Opcode::Store:       // 值 + 地址
            return 2;
        case Opcode::Select:      // 条件 + 两个候选
        case Opcode::InsertElement:
        case Opcode::ShuffleVector:
            return 3;
        default:
            return 0;             // 变长指令由调用方给个数
    }
}

Instruction* Instruction::clone() const {
    auto* copy = new Instruction(op_, type_, numOperands());
    copy->srcElem_ = srcElem_;
    copy->flags_ = flags_;
    copy->imm_ = imm_;
    copy->align_ = align_;
    copy->ipred_ = ipred_;
    copy->fpred_ = fpred_;
    copy->dbgFile_ = dbgFile_;
    copy->dbgLine_ = dbgLine_;
    copy->dbgCol_ = dbgCol_;
    // 不继承结果名：新指令在打印时由 assignTemps 分配一个未占用的编号，
    // 继承会与原件重名。
    for (unsigned i = 0; i < numOperands(); ++i) copy->setOperand(i, operand(i));
    return copy;
}

// 每一条「引用某个 SSA 值」的操作数都会走这里。指令作为操作数是最常见的
// 情况，所以这里要尽量少做：
//   - 直接写进 Sink，不借道临时 std::string（那是几十万次分配）；
//   - "%tN" 先在栈上拼好再一次 put，而不是两次虚调用。
void Instruction::appendTo(Sink& s) const {
    if (nameId_ == 0) {
        // 不属于任何基本块的指令：没有名字可用。正常流程不会走到这里
        // （入块时就编好了号），留着是为了让手写 IR 的调试输出不至于静默空白。
        s.put("%<unnamed>", 10);
        return;
    }
    // 先把数字渲染进栈缓冲的尾部，再把它和 "%t" 前缀拼成一段一次写出。
    // 两次 put 换成一次，在多态汇上各是一次虚调用，每条操作数省一次。
    char num[16];
    const char* digits = renderUInt(nameId_, num + sizeof(num));
    const size_t len = static_cast<size_t>(num + sizeof(num) - digits);

    char out[2 + 16];
    out[0] = '%';
    out[1] = 't';
    std::memcpy(out + 2, digits, len);
    s.put(out, 2 + len);
}

void Instruction::appendInstructionText(std::string& out) const {
    Buf os(out);

    switch (op_) {
        case Opcode::Ret:
            os << "ret ";
            if (numOperands() == 0) os << "void";
            else os << operand(0)->type()->toString() << " " << operand(0);
            return;

        case Opcode::Br:
            os << "br label %" << (successors().empty() ? "<null>" : successors()[0]->formattedLabel());
            return;

        case Opcode::CondBr:
            os << "br " << operand(0)->type()->toString() << " " << operand(0)
               << ", label %" << successors()[0]->formattedLabel()
               << ", label %" << successors()[1]->formattedLabel();
            return;

        case Opcode::Switch: {
            os << "switch " << operand(0)->type()->toString() << " " << operand(0)
               << ", label %" << successors().back()->formattedLabel() << " [\n";
            for (size_t i = 0; i < caseValues().size(); ++i) {
                os << "    " << operand(0)->type()->toString() << " " << caseValues()[i]
                   << ", label %" << successors()[i]->formattedLabel() << "\n";
            }
            os << "  ]";
            return;
        }

        case Opcode::Unreachable:
            os << "unreachable";
            return;

        case Opcode::Phi: {
            os << "phi " << type_->toString() << " ";
            for (unsigned i = 0; i < numOperands(); ++i) {
                if (i) os << ", ";
                os << "[ " << operand(i) << ", %" << incomingBlocks()[i]->formattedLabel() << " ]";
            }
            return;
        }

        case Opcode::Call: {
            // 操作数 0 是被调用者。
            os << "call " << type_->toString() << " " << operand(0) << "(";
            for (unsigned i = 1; i < numOperands(); ++i) {
                if (i > 1) os << ", ";
                os << operand(i)->type()->toString() << " " << operand(i);
            }
            // 调用点声明 nounwind：C-- 的异常通过运行时 pending 值表达，
            // 不经过 LLVM unwinding。属性组 #0 由模块统一输出。
            os << ") #0";
            return;
        }

        case Opcode::ICmp:
            os << "icmp " << ipredName(ipred()) << " " << operand(0)->type()->toString()
               << " " << operand(0) << ", " << operand(1);
            return;

        case Opcode::FCmp:
            os << "fcmp " << fpredName(fpred()) << " " << operand(0)->type()->toString()
               << " " << operand(0) << ", " << operand(1);
            return;

        case Opcode::Alloca: {
            os << "alloca " << (srcElem_ ? srcElem_->toString() : std::string("<no-type>"));
            if (imm() != 1) os << ", i64 " << imm();
            if (align()) os << ", align " << align();
            // 结果指针的地址空间由 alloca 决定。LLVM 语法里 addrspace 在 align 之后。
            if (type_ && type()->isPtr() && type()->addrSpace() != 0)
                os << ", addrspace(" << type()->addrSpace() << ")";
            return;
        }

        case Opcode::Load:
            os << "load " << type_->toString() << ", " << operand(0)->type()->toString()
               << " " << operand(0);
            if (align()) os << ", align " << align();
            return;

        case Opcode::Store:
            os << "store " << operand(0)->type()->toString() << " " << operand(0)
               << ", " << operand(1)->type()->toString() << " " << operand(1);
            if (align()) os << ", align " << align();
            return;

        case Opcode::GetElementPtr: {
            os << "getelementptr ";
            if (flags().inbounds) os << "inbounds ";
            // opaque pointer 下源元素类型不在指针里，必须显式记录。
            os << (srcElem_ ? srcElem_->toString() : std::string("<no-type>")) << ", ";
            os << operand(0)->type()->toString() << " " << operand(0);
            for (unsigned i = 1; i < numOperands(); ++i) {
                os << ", " << operand(i)->type()->toString() << " " << operand(i);
            }
            return;
        }

        case Opcode::ExtractValue:
            os << "extractvalue " << operand(0)->type()->toString() << " " << operand(0)
               << ", " << imm();
            return;

        case Opcode::InsertValue:
            os << "insertvalue " << operand(0)->type()->toString() << " " << operand(0)
               << ", " << operand(1)->type()->toString() << " " << operand(1)
               << ", " << imm();
            return;

        case Opcode::ExtractElement:
            os << "extractelement " << operand(0)->type()->toString() << " " << operand(0)
               << ", " << operand(1)->type()->toString() << " " << operand(1);
            return;

        case Opcode::InsertElement:
            os << "insertelement " << operand(0)->type()->toString() << " " << operand(0)
               << ", " << operand(1)->type()->toString() << " " << operand(1)
               << ", " << operand(2)->type()->toString() << " " << operand(2);
            return;

        case Opcode::ShuffleVector:
            os << "shufflevector " << operand(0)->type()->toString() << " " << operand(0)
               << ", " << operand(1)->type()->toString() << " " << operand(1)
               << ", " << operand(2)->type()->toString() << " " << operand(2);
            return;

        case Opcode::Select:
            os << "select " << operand(0)->type()->toString() << " " << operand(0)
               << ", " << operand(1)->type()->toString() << " " << operand(1)
               << ", " << operand(2)->type()->toString() << " " << operand(2);
            return;

        default:
            break;
    }

    // 算术、位运算、浮点、转换：结果类型 + 可选标记 + 操作数。
    if (isCast(op_)) {
        os << opcodeName(op_) << " " << operand(0)->type()->toString() << " "
           << operand(0) << " to " << type_->toString();
        return;
    }

    os << opcodeName(op_);
    if (isOverflowingBinOp(op_)) {
        if (flags().nsw) os << " nsw";
        if (flags().nuw) os << " nuw";
    }
    if ((op_ == Opcode::UDiv || op_ == Opcode::SDiv ||
         op_ == Opcode::LShr || op_ == Opcode::AShr) && flags().exact) {
        os << " exact";
    }
    os << " " << type_->toString() << " " << operand(0);
    for (unsigned i = 1; i < numOperands(); ++i) os << ", " << operand(i);
    return;
}

std::string Instruction::printAsInstruction() const {
    std::string out;
    appendInstructionText(out);
    return out;
}

} // 结束命名空间 ir
} // 结束命名空间 cminus

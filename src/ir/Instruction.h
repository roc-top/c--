// Instruction.h：指令、操作码与静态属性查询。
//
// 采用「扁平 opcode + 定长操作数区」而不为每条指令建一个子类：
// C-- 的指令集不大，一张 opcode 表 + 属性查询函数足够，省掉几十个子类带来的
// classof/clone/重载维护成本。操作数仍然是 Use 链上的节点，所以 RAUW 等
// 基于使用链的算法与 LLVM 完全一致。
#ifndef cminus_ir_Instruction_h
#define cminus_ir_Instruction_h

#include "Value.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace cminus {
namespace ir {

class BasicBlock;

enum class Opcode : uint8_t {
    // --- 终结指令 ---
    Ret,
    Br,          // 无条件跳转
    CondBr,      // 条件跳转
    Switch,
    Unreachable,

    // --- 整数二元运算 ---
    Add, Sub, Mul,
    UDiv, SDiv, URem, SRem,
    Shl, LShr, AShr, And, Or, Xor,

    // --- 浮点二元运算 ---
    FAdd, FSub, FMul, FDiv,

    // --- 一元运算 ---
    FNeg,

    // --- 比较 ---
    ICmp, FCmp,

    // --- 内存 ---
    Alloca, Load, Store, GetElementPtr,

    // --- 类型转换 ---
    Trunc, ZExt, SExt,
    FPTrunc, FPExt,
    FPToSI, SIToFP, FPToUI, UIToFP,
    PtrToInt, IntToPtr, BitCast, AddrSpaceCast,

    // --- 其他 ---
    Phi, Select, Call, Freeze,
    ExtractValue, InsertValue,
    InsertElement, ExtractElement, ShuffleVector,
};

// 整数比较谓词。名字与 LLVM 一致。
enum class IPred : uint8_t { EQ, NE, UGT, UGE, ULT, ULE, SGT, SGE, SLT, SLE };

// 浮点比较谓词。C-- 只需要有序/无序各自的一组。
enum class FPred : uint8_t {
    False, OEQ, OGT, OGE, OLT, OLE, ONE, ORD,
    UNO, UEQ, UGT, UGE, ULT, ULE, UNE, True,
};

const char* ipredName(IPred p);
const char* fpredName(FPred p);
const char* opcodeName(Opcode op);

// 溢出/精确性标记。有符号溢出在 C-- 里是未定义行为，所以有符号算术带 nsw；
// 无符号是按位宽取模的定义行为，不能带 nuw。
struct InstFlags {
    bool nsw = false;      // no signed wrap
    bool nuw = false;      // no unsigned wrap
    bool exact = false;    // 除法/右移结果精确
    bool inbounds = false; // GEP 不越出所指数组的边界
};

class Instruction : public User {
public:
    // 操作数个数由调用方给出：GEP/Phi/Call/Switch 是变长的。
    Instruction(Opcode op, Type* resultType, unsigned numOperands)
        : User(resultType, numOperands), op_(op) { initImm(op); }

    // 操作数区由外部提供（Arena 把指令与 Use 数组一起整块分配）。
    Instruction(Opcode op, Type* resultType, unsigned numOperands, Use* externalOperands)
        : User(resultType, numOperands, externalOperands), op_(op) { initImm(op); }

    // 复制一条指令（结果类型、操作数、附加字段）。控制流数据
    // （后继/case/phi 入边）由调用方按需补充，避免误接到别的函数。
    Instruction* clone() const;

    Opcode opcode() const { return op_; }
    bool isInstruction() const override { return true; }

    // 指令进入基本块时记下所属块。优化遍据此 O(1) 找到 home，避免每查一次
    // 就扫完整函数。detach 后回到 nullptr；clone 不继承所属块。
    BasicBlock* parent() const { return parent_; }
    void setParent(BasicBlock* bb) { parent_ = bb; }

    // --- 附加字段 ---
    InstFlags& flags() { return flags_; }
    const InstFlags& flags() const { return flags_; }

    // Alloca 的元素个数、ExtractValue/InsertValue 的成员下标、Switch 的默认目标编号。
    //
    // **同一个字段三种语义**，所以默认值必须按 opcode 区分：
    //   - Alloca 的元素个数默认 **1**（LLVM 语义：`alloca T` 分配一个 T）；
    //   - ExtractValue/InsertValue 的下标、Switch 的 default 编号默认 0。
    // 统一按 0 初始化会让手写的 `new Instruction(Opcode::Alloca, ...)` 忘设
    // imm 时产出 `alloca i32, i64 0` —— 零字节分配，随后的 store 就是越界写。
    int64_t imm() const { return imm_; }
    void setImm(int64_t v) { imm_ = v; }

    // Alloca 分配的元素类型 / GEP 的源元素类型。
    // opaque pointer 不携带 pointee，所以两者必须显式记录，打印时要用。
    Type* sourceElementType() const { return srcElem_; }
    void setSourceElementType(Type* t) { srcElem_ = t; }

    // Load/Store/Alloca 的对齐（字节）。0 表示还没设置。
    // 字段是 16 位；超范围的值钳到 0xFFFF（不是 2 的幂），让 verifier 报出来，
    // 而不是静默截断成一个看起来合法的错误对齐。
    unsigned align() const { return align_; }
    void setAlign(unsigned a) { align_ = a > 0xFFFFu ? 0xFFFFu : static_cast<uint16_t>(a); }

    IPred ipred() const { return static_cast<IPred>(ipred_); }
    void setIpred(IPred p) { ipred_ = static_cast<uint8_t>(p); }
    FPred fpred() const { return static_cast<FPred>(fpred_); }
    void setFpred(FPred p) { fpred_ = static_cast<uint8_t>(p); }

    // 被调用者（Call 的第 0 个操作数兼作被调用者，见 operandCount）。
    // 这里只额外记录「调用是否可能抛」等属性。

    // --- 控制流 ---
    // 后继、switch case、phi 入边只有少数指令用得到，放在函数级 side table 里，
    // 指令只存下标。这样一条算术指令不必为三个空的 vector 各付 24 字节。
    struct SideInfo {
        std::vector<BasicBlock*> succs;
        std::vector<int64_t> cases;
        std::vector<BasicBlock*> incoming;
    };

    // side table 的所有者是 Function。独立构造的指令拥有自己的 SideInfo，
    // 不再使用进程级静态表，避免跨模块泄漏和并发状态污染。
    //
    // **生命周期约束**：指令不得比它绑定的函数活得久。Generator 里安全，
    // 因为成员声明顺序是 ctx_ → mod_ → arena_，析构时 arena_ 先于 mod_。
    //
    // 已经登记过槽位（sideIndex_ >= 0）或已自持 SideInfo 时拒绝换表：
    // 否则旧表里的数据留在原地，新表里的下标对不上，successors() 会读到
    // 别的指令的后继。
    //
    // 把指令搬进**另一个函数**属于必须重建 side 的场景：detach() 只摘块，
    // 不解除 side 绑定。调用方需要自己处理（目前 Generator 不搬移指令）。
    void attachSide(std::vector<SideInfo>* table) {
        if (sideTable_ == table) return;
        if (sideIndex_ >= 0 || ownedSide_) return;
        sideTable_ = table;
    }
    // 是否已绑定到某张 side 表（用于搬移前的检查）。
    bool hasSideBinding() const { return sideIndex_ >= 0 || ownedSide_ != nullptr; }
    // 已绑定的表；未绑定返回 nullptr。
    const std::vector<SideInfo>* sideTable() const { return sideTable_; }

    const std::vector<BasicBlock*>& successors() const { return side().succs; }
    void addSuccessor(BasicBlock* b) { mutableSide().succs.push_back(b); }
    void clearSuccessors() { mutableSide().succs.clear(); }

    // Switch 的 case 常量，与后继一一对应（最后一个后继是 default）。
    const std::vector<int64_t>& caseValues() const { return side().cases; }
    void addCase(int64_t v) { mutableSide().cases.push_back(v); }

    // Phi 的入边来自哪个前驱块，与操作数一一对应。
    const std::vector<BasicBlock*>& incomingBlocks() const { return side().incoming; }
    void addIncoming(BasicBlock* b) { mutableSide().incoming.push_back(b); }
    void setIncomingBlock(unsigned i, BasicBlock* b) {
        if (i < mutableSide().incoming.size()) mutableSide().incoming[i] = b;
    }
    void replaceSuccessor(BasicBlock* from, BasicBlock* to) {
        for (BasicBlock*& succ : mutableSide().succs)
            if (succ == from) succ = to;
    }

    // 源码位置：文件编号（0 表示未知）+ 行 + 列。
    // 行列用 32 位：生成代码里超过 65535 行的文件是常态，压成 16 位会静默回绕，
    // 产出错误的 !dbg 行号。
    // DWARF/LLVM 的 DILocation 列号上限。LLVM 的解析器对超过这个值的
    // column 直接报 "value for 'column' too large, limit is 65535"。
    // 压缩成一行的大文件很容易超过（12 万条语句的单行文件列号到 6 万以上），
    // 所以在这里钳制 —— 这是写入 IR 的唯一入口。
    static constexpr unsigned kMaxDebugColumn = 65535;

    void setDebugLoc(unsigned file, int line, int col) {
        dbgFile_ = file;
        dbgLine_ = static_cast<unsigned>(line < 0 ? 0 : line);
        unsigned c = static_cast<unsigned>(col < 0 ? 0 : col);
        dbgCol_ = c > kMaxDebugColumn ? kMaxDebugColumn : c;
    }
    unsigned debugFile() const { return dbgFile_; }
    unsigned debugLine() const { return dbgLine_; }
    unsigned debugCol() const { return dbgCol_; }
    bool hasDebugLoc() const { return dbgFile_ != 0; }

    // 打印成 LLVM IR 的指令文本（含结果赋值，不含缩进）。
    std::string printAsInstruction() const;
    // 追加到已有缓冲，供打印器复用同一个 string，避免每条指令一次分配。
    void appendInstructionText(std::string& out) const;

    // 作为操作数被引用时的名字：%tN。
    using Value::appendTo;   // 否则会隐藏基类的字符串重载
    void appendTo(Sink& s) const override;

    // 结果值的名字编号。0 表示还没编号；打印时才拼成 %tN。
    // 用整数而不是 std::string：一条指令省 24 字节，大模块上很可观。
    unsigned nameId() const { return nameId_; }
    void setNameId(unsigned id) { nameId_ = id; }
    bool hasName() const { return nameId_ != 0; }


private:
    // ---- 数据成员 ----
    // 顺序按大小排，避免对齐空洞：大模块上每条指令省下的每一字节
    // 都要乘以千万级。
    Opcode op_;
    InstFlags flags_;
    Type* srcElem_ = nullptr;
    int64_t imm_ = 0;
    uint16_t align_ = 0;
    uint8_t ipred_ = static_cast<uint8_t>(IPred::EQ);
    uint8_t fpred_ = static_cast<uint8_t>(FPred::OEQ);
    unsigned dbgFile_ = 0;
    unsigned dbgLine_ = 0;
    unsigned dbgCol_ = 0;
    unsigned nameId_ = 0;
    BasicBlock* parent_ = nullptr;
    // 后继/分支/phi 入边存放在所属 Function 的 sideTable 里，指令只存下标。
    // 独立构造（没有所属函数）的指令自持一份 SideInfo。三个 side* 因此是
    // mutable：只读查询也会惰性登记槽位。
    // 按 opcode 决定 imm_ 的初值，见 imm() 的说明。
    void initImm(Opcode op) { imm_ = (op == Opcode::Alloca) ? 1 : 0; }

    mutable int sideIndex_ = -1;
    mutable std::unique_ptr<SideInfo> ownedSide_;
    std::vector<SideInfo>* sideTable_ = nullptr;

    // ---- 数据成员的辅助 ----
    SideInfo& mutableSide() const {
        if (sideTable_) {
            if (sideIndex_ < 0) {
                sideIndex_ = static_cast<int>(sideTable_->size());
                sideTable_->emplace_back();
            }
            return (*sideTable_)[static_cast<size_t>(sideIndex_)];
        }
        if (!ownedSide_) ownedSide_.reset(new SideInfo());
        return *ownedSide_;
    }
    // 只读访问不登记 side 槽位：没有后继/分支数据时返回共享的空表，
    // 这样 rebuildCFG 遍历所有指令也不会把 sideTable 撑大。
    const SideInfo& side() const {
        if (sideTable_) {
            if (sideIndex_ >= 0) return (*sideTable_)[static_cast<size_t>(sideIndex_)];
            return sharedEmptySide();
        }
        return ownedSide_ ? *ownedSide_ : sharedEmptySide();
    }
    static const SideInfo& sharedEmptySide() {
        static const SideInfo empty;
        return empty;
    }
};

// 这条指令是否产生一个可命名的结果值（store/ret/br 等没有）。
// 指令入块时据此分配 %tN，打印阶段因此不需要再改 IR。
// --- 静态属性查询：优化器与校验器共用，不要写进类里 ---

bool isTerminator(Opcode op);
bool isBinaryOp(Opcode op);        // 二元的算术/位运算/浮点
bool isCast(Opcode op);
bool isCommutative(Opcode op);
bool isAssociative(Opcode op);
// 会改变程序可见状态（调用、写内存）。
bool hasSideEffects(Opcode op);
bool mayReadMemory(Opcode op);
bool mayWriteMemory(Opcode op);
// 可以安全地投机执行：没有副作用，且不会因为类型/值而 trap。
bool isSafeToSpeculativelyExecute(Opcode op);
// 支持 nsw/nuw 标记的指令。
bool isOverflowingBinOp(Opcode op);
// 操作数个数是否由指令种类固定。变长指令需要调用方显式给个数。
bool isVariadic(Opcode op);
// 定长指令的操作数个数（变长指令返回 0）。
unsigned fixedOperandCount(Opcode op);
// 指令是否有结果值（决定是否需要 %tN 名字，以及打印时是否写 "= "）。
bool hasResultValue(const Instruction& inst);

} // 结束命名空间 ir
} // 结束命名空间 cminus

#endif // 结束条件编译：cminus_ir_Instruction_h。

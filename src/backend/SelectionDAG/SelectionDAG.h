#ifndef cminus_backend_SelectionDAG_h
#define cminus_backend_SelectionDAG_h

#include <cstdint>
#include <string>
#include <vector>

namespace cminus { namespace ir { class Module; class Function; } }

namespace backend {
namespace sd {

enum class NodeKind : uint16_t {
    Entry, Return, Branch, CondBranch, Switch,
    Constant, ConstantAggregate, Argument, Global, FrameIndex,
    Copy, Load, Store,
    Add, Sub, Mul, UDiv, SDiv, URem, SRem,
    And, Or, Xor, Shl, LShr, AShr, Rotr, Rotl,
    FAdd, FSub, FMul, FDiv, FNeg,
    ICmp, FCmp,
    Trunc, ZExt, SExt, FPTrunc, FPExt,
    FPToSI, FPToUI, SIToFP, UIToFP,
    PtrToInt, IntToPtr, BitCast, AddrSpaceCast,
    Select, Alloca, LEA, Call, ExtractValue, InsertValue,
    InsertElement, ExtractElement, ShuffleVector,
    Phi, Trap
};

// 一个选择节点。所有节点都在函数级 DAG 里，按 blocks() 的划分归属基本块。
//
// 操作数是「节点编号」而不是值：常量本身也是一种节点（NodeKind::Constant），
// 这样 `add %x, 5` 就是 {Add, operands=[%x, Const(5)]}，不会被常量顶替操作码。
struct SDNode {
    NodeKind kind;
    unsigned width;
    unsigned valueWidth; // Width of the defined value, separate from encoding width.
    std::string name;                 // Argument / Global 的符号名
    bool voidCall = false;
    bool isFunction = false;          // Global 节点：符号是函数还是数据全局变量
    bool isFloat = false;             // 定义值或此节点自身表示浮点标量
    bool isVector = false;            // 128 位整数向量，走 XMM / NEON
    bool isVar = false;               // C-- var：ABI 上是两个机器字
    bool isGcPointer = false;          // 结果是指向托管堆（地址空间 1）的指针
    int64_t imm;                      // Constant 的值、Alloca 的元素个数
    unsigned stackBytes = 0;
    unsigned stackAlign = 0;
    unsigned memAlign = 0;
    // alloca：槽内第 i 个机器字是否为 GC 根（指针 / var meta）。溢出槽保持 0。
    uint64_t gcPtrWords = 0;
    uint64_t gcVarWords = 0;
    unsigned predicate = 0;           // ICmp/FCmp 的谓词（IR 的 IPred/FPred）
    std::vector<unsigned> operands;   // 操作数节点编号
    std::vector<int64_t> caseValues;
    std::vector<uint64_t> indexScales;
    uint64_t addressOffset = 0;
    std::vector<unsigned> incomingBlocks; // Phi: predecessor for each operand
    std::vector<unsigned> successors; // 终结指令：后继块在 blocks() 中的下标

    SDNode(NodeKind k, unsigned w = 64) : kind(k), width(w), valueWidth(w), imm(0) {}
};

// 基本块：按源码顺序列出属于它的节点编号。
struct SDBlock {
    std::string label;
    std::vector<unsigned> nodes;
};

// 一个函数的选择 DAG。保留基本块划分与 CFG —— 后续的 liveness、phi 消除
// 都依赖它；把整个函数拍平成一条链会让这些信息永久丢失。
class SelectionDAG {
public:
    const std::string& name() const { return name_; }
    void setName(const std::string& name) { name_ = name; }
    // 函数中出现 var/string/按值聚合：这些值的寄存器/溢出位置不能只靠
    // AS1 指针 vreg 元数据推出，运行时需对该函数的 GPR 做保守扫描。
    bool hasGcAggregateValues() const { return hasGcAggregateValues_; }
    void setHasGcAggregateValues(bool value = true) { hasGcAggregateValues_ = value; }

    SDNode& node(unsigned id) { return nodes_[id]; }
    const std::vector<SDNode>& nodes() const { return nodes_; }
    unsigned add(const SDNode& node);

    SDBlock& addBlock(const std::string& label);
    const std::vector<SDBlock>& blocks() const { return blocks_; }
    SDBlock& block(unsigned index) { return blocks_[index]; }

private:
    std::string name_;
    bool hasGcAggregateValues_ = false;
    std::vector<SDNode> nodes_;
    std::vector<SDBlock> blocks_;
};

class SelectionDAGBuilder {
public:
    void setIntegerReturns(unsigned first, unsigned second) {
        returns_[0] = first;
        returns_[1] = second;
    }
    void setDeepOptimize(bool enabled) { deepOptimize_ = enabled; }

    bool build(cminus::ir::Function& function, SelectionDAG& dag, std::string& error);
    bool build(cminus::ir::Module& module, std::vector<SelectionDAG>& dags,
               std::string& error);

private:
    unsigned returns_[2] = {};
    bool deepOptimize_ = false;
    // 旋转 /（后续）bswap、andn、位域等 LLVM 同类惯用法。默认档与深度档都做。
    void combineBitIdioms(SelectionDAG& dag) const;
    void combineRotates(SelectionDAG& dag) const;
};

} // namespace sd
} // namespace backend

#endif

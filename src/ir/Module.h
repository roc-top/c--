// Module.h：基本块、函数、全局变量与模块，以及 .ll 文本输出。
//
// 输出目标是被 LLVM 工具链接受的合法 IR：
//   clang -x ir -c / llvm-as / opt -passes=verify 都能直接吃。
// 为了绕开 LLVM 的「未命名值编号」算法（它同时消耗基本块与指令的槽位，
// 规则繁琐且容易出错），这里统一给每个有结果的值和每个块分配显式名字：
// 函数内 %a0.. 形参、%t1.. 临时值、bb1.. 基本块。产物更易读，也更稳定。
#ifndef cminus_ir_Module_h
#define cminus_ir_Module_h

#include "Instruction.h"

#include <algorithm>
#include <iterator>
#include <memory>
#include <ostream>
#include <string>
#include <unordered_map>
#include <vector>

namespace cminus {
namespace ir {

class Function;
class Module;

// 块标签/符号名的 LLVM 写法：合法裸名字原样返回，其余加引号并转义。
// 定义在 Module.cpp。
std::string formatLocalName(const std::string& name);

// 基本块列表的只读视图：底层是拥有型 vector，遍历时解引用。
// 用它取代「拥有列表 + 裸指针顺序表」两份容器，省掉每函数一次分配。
//
// 它**不是**标准容器：只是个 range-for 友好的视图，没有 push_back/erase，
// 也不提供 reverse_iterator。需要标准算法时请用下标遍历（operator[] 齐全）。
// 迭代器补齐了 iterator_traits 所需的类型，因此 std::find / std::count 之类
// 的只读算法可以直接用；但不要把它当可变容器传出去。
class BlockList {
public:
    using Storage = std::vector<std::unique_ptr<BasicBlock>>;

    explicit BlockList(const Storage& blocks) : blocks_(&blocks) {}

    class iterator {
    public:
        // 满足 forward_iterator 的最低要求：标准算法需要这几个 typedef。
        using iterator_category = std::forward_iterator_tag;
        using value_type = BasicBlock*;
        using difference_type = std::ptrdiff_t;
        using pointer = BasicBlock*;
        using reference = BasicBlock*;

        explicit iterator(Storage::const_iterator it) : it_(it) {}
        BasicBlock* operator*() const { return it_->get(); }
        BasicBlock* operator->() const { return it_->get(); }
        iterator& operator++() { ++it_; return *this; }
        iterator operator++(int) { iterator t = *this; ++it_; return t; }
        bool operator!=(const iterator& o) const { return it_ != o.it_; }
        bool operator==(const iterator& o) const { return it_ == o.it_; }

    private:
        Storage::const_iterator it_;
    };

    iterator begin() const { return iterator(blocks_->begin()); }
    iterator end() const { return iterator(blocks_->end()); }
    size_t size() const { return blocks_->size(); }
    bool empty() const { return blocks_->empty(); }
    BasicBlock* front() const { return blocks_->front().get(); }
    BasicBlock* back() const { return blocks_->back().get(); }
    BasicBlock* operator[](size_t i) const { return (*blocks_)[i].get(); }

private:
    const Storage* blocks_;
};

// 基本块。指令由块持有。
class BasicBlock {
public:
    BasicBlock(const std::string& label, Function* parent)
        : label_(label), formattedLabel_(formatLocalName(label)), parent_(parent) {}

    const std::string& label() const { return label_; }
    // 标签的 LLVM 写法。构造时算一次并缓存：打印阶段每条 br/phi 都要用，
    // 每引用一次重新 formatLocalName 会为每条边分配一个临时字符串。
    const std::string& formattedLabel() const { return formattedLabel_; }
    Function* parent() const { return parent_; }

    // 普通构造采用「块拥有」语义，避免 hand-built Instruction 泄漏。
    // Generator 的 ArenaInstruction 使用 *Arena 变体，所有权留在 Arena。
    // 拥有列表惰性分配：Generator 只用 Arena 路径时这里始终不占内存。
    //
    // 指令进入块时就地分配 %tN：这样「块里的指令一定有名」成为一条不变量，
    // 打印阶段纯只读，不需要再回头改写 IR（以前由打印器调 assignTemps 补）。
    void append(Instruction* inst) {
        adopt(inst);
        pushBack(inst);
    }
    void appendArena(Instruction* inst) {
        pushBack(inst);
    }

    // 从块中摘除但不销毁：所有权回到调用方。返回 false 表示不在本块。
    bool detach(Instruction* inst);

    // 把指令搬到 dest（保留 Arena/块拥有语义）。供内联拆块使用。
    void transferTo(BasicBlock* dest, Instruction* inst);
    // 把指令搬到 dest 的终结指令之前，同样保留所有权语义。
    void moveBeforeTerminator(BasicBlock* dest, Instruction* inst);

    // 摘除并销毁。append() 加入的指令走 erase()（块拥有，unique_ptr 释放）。
    // Arena 指令走 eraseArena()：只摘除，内存归 Arena 的整块分配器，
    // 由它统一析构。用错会让同一指针被释放两次，因此两个入口分开。
    void erase(Instruction* inst);
    void eraseArena(Instruction* inst);

    // 插到 before 之前。before 必须属于本块；常用于内联时在 call 前展开函数体。
    void insertBefore(Instruction* before, Instruction* inst) {
        adopt(inst);
        insertRawBefore(before, inst);
    }
    void insertBeforeArena(Instruction* before, Instruction* inst) {
        insertRawBefore(before, inst);
    }

    // 在终结指令之前插入。
    void insertBeforeTerminator(Instruction* inst) {
        adopt(inst);
        insertRawBeforeTerminator(inst);
    }
    void insertBeforeTerminatorArena(Instruction* inst) { insertRawBeforeTerminator(inst); }
    // 插到块的第一个非 alloca 位置。LLVM 惯例是所有 alloca 集中在入口块最前面，
    // 这样 mem2reg / SROA 能一次扫完，读 IR 时也不会散落各处。
    // allocaPrefix_ 记录前导 alloca 数量，插入是 O(1)。
    void insertBeforeFirstNonAlloca(Instruction* inst) {
        adopt(inst);
        insertRawBeforeFirstNonAlloca(inst);
    }
    void insertBeforeFirstNonAllocaArena(Instruction* inst) {
        insertRawBeforeFirstNonAlloca(inst);
    }
    // 批量把整个函数的 alloca 放到块首。Generator 收集完函数体的 alloca 后
    // 一次性调用：逐个 insert 每次都要搬移后面全部指令，局部变量多时是 O(n²)。
    void insertAllocasAtFront(const std::vector<Instruction*>& allocas) {
        if (allocas.empty()) return;
        for (Instruction* inst : allocas) {
            nameIfNeeded(inst);
            if (inst) inst->setParent(this);
        }
        insts_.insert(insts_.begin(), allocas.begin(), allocas.end());
        allocaPrefix_ += allocas.size();
    }

    const std::vector<Instruction*>& instructions() const { return insts_; }
    bool empty() const { return insts_.empty(); }

    const std::vector<BasicBlock*>& predecessors() const { return preds_; }
    void addPredecessor(BasicBlock* b) { preds_.push_back(b); }
    void clearPredecessors() { preds_.clear(); }
    // 收集完所有边后调用：排序去重，供 dominator 与 phi 校验使用。
    void finishPredecessors() {
        std::sort(preds_.begin(), preds_.end());
        preds_.erase(std::unique(preds_.begin(), preds_.end()), preds_.end());
    }

private:
    using OwnedList = std::vector<std::unique_ptr<Instruction>>;

    void adopt(Instruction* inst) {
        if (!ownedInsts_) ownedInsts_.reset(new OwnedList());
        ownedInsts_->emplace_back(inst);
    }

    void pushBack(Instruction* inst) {
        nameIfNeeded(inst);
        if (inst) inst->setParent(this);
        insts_.push_back(inst);
        // 只有追加在全 alloca 前缀末尾时，前缀才变长。
        if (inst->opcode() == Opcode::Alloca && allocaPrefix_ + 1 == insts_.size())
            ++allocaPrefix_;
    }

    // 有结果值但还没编号的指令，从所属函数取一个新编号。
    // detach 后再插入不会重新编号（hasName() 已成立），clone 出来的副本
    // 刻意不继承名字，所以会在这里拿到一个全新的、不冲突的编号。
    // 定义在 Module.cpp：这里 Function 还是不完全类型。
    void nameIfNeeded(Instruction* inst);

    void insertRawBefore(Instruction* before, Instruction* inst) {
        nameIfNeeded(inst);
        auto it = std::find(insts_.begin(), insts_.end(), before);
        if (it == insts_.end()) {
            pushBack(inst);
            return;
        }
        if (inst) inst->setParent(this);
        const size_t pos = static_cast<size_t>(it - insts_.begin());
        insts_.insert(it, inst);
        if (inst->opcode() == Opcode::Alloca && pos <= allocaPrefix_) ++allocaPrefix_;
    }

    void insertRawBeforeTerminator(Instruction* inst) {
        nameIfNeeded(inst);
        if (insts_.empty()) {
            pushBack(inst);
            return;
        }
        if (inst) inst->setParent(this);
        auto it = insts_.end();
        if (isTerminator(insts_.back()->opcode())) --it;
        const size_t pos = static_cast<size_t>(it - insts_.begin());
        insts_.insert(it, inst);
        // 插进前导 alloca 区域且本身是 alloca 时，前缀要跟着变长。
        if (inst->opcode() == Opcode::Alloca && pos <= allocaPrefix_) ++allocaPrefix_;
    }

    void insertRawBeforeFirstNonAlloca(Instruction* inst) {
        nameIfNeeded(inst);
        if (inst) inst->setParent(this);
        insts_.insert(insts_.begin() + static_cast<std::ptrdiff_t>(allocaPrefix_), inst);
        if (inst->opcode() == Opcode::Alloca) ++allocaPrefix_;
    }

    std::string label_;
    std::string formattedLabel_;
    Function* parent_;
    std::vector<Instruction*> insts_;
    std::unique_ptr<OwnedList> ownedInsts_;
    std::vector<BasicBlock*> preds_;
    size_t allocaPrefix_ = 0;
};

// 全局变量或函数。函数是合法的操作数（取地址）。
class GlobalValue : public Constant {
public:
    const std::string& name() const { return name_; }
    Module* parent() const { return parent_; }
    void setParent(Module* m) { parent_ = m; }
    using Value::appendTo;   // 否则会隐藏基类的字符串重载
    bool isGlobalValue() const override { return true; }
    void appendTo(Sink& s) const override;


protected:
    GlobalValue(Type* t, const std::string& name) : Constant(t), name_(name) {}
    std::string name_;
    Module* parent_ = nullptr;
};

class GlobalVariable : public GlobalValue {
public:
    GlobalVariable(Type* ptrType, Type* valueType, const std::string& name, bool isConstant)
        : GlobalValue(ptrType, name), valueType_(valueType), readOnly_(isConstant) {}

    Type* valueType() const { return valueType_; }
    // 「只读全局」与 Value::isConstant() 是两件事：后者表示「不是指令」。
    // 曾经覆写 isConstant() 表达只读，结果 verifier 里
    // `if (v->isConstant()) continue;` 会把可写全局变量当成常量跳过。
    bool isReadOnlyGlobal() const { return readOnly_; }
    unsigned align() const { return align_; }
    void setAlign(unsigned a) { align_ = a; }

    // 初始值：常量，或 nullptr 表示不初始化。
    Constant* initializer() const { return init_; }
    void setInitializer(Constant* c) { init_ = c; }


private:
    Type* valueType_;
    bool readOnly_;
    Constant* init_ = nullptr;
    unsigned align_ = 0;
};

class Function : public GlobalValue {
public:
    // ptrType 是函数作为操作数时的类型（opaque ptr）；
    // signature 是函数签名（返回值 + 形参），打印 define 与校验 call 时要用。
    Function(Type* ptrType, Type* signature, const std::string& name, bool isDeclaration)
        : GlobalValue(ptrType, name), signature_(signature), isDeclaration_(isDeclaration) {}

    // 函数签名。放在对象里而不是模块旁表：每次 call 的打印与校验都要用，
    // 走哈希表查会占掉 funcs 场景近 10% 的时间。
    Type* signature() const { return signature_; }

    bool isFunction() const override { return true; }

    bool isDeclaration() const { return isDeclaration_; }
    void setDeclaration(bool d) { isDeclaration_ = d; }

    BasicBlock* addBlock(const std::string& label);
    // 删除不可达块。调用前必须先拆掉仍指向该块的 φ 入边，并丢掉块内指令的引用。
    bool removeBlock(BasicBlock* bb);
    // 按创建顺序返回基本块。块的地址在函数生命周期内稳定。
    BlockList blocks() const { return BlockList(blocks_); }

    Argument* addArgument(Type* t);
    // 形参个数与访问。打印 define 时要用每个 Argument 自己的名字。
    unsigned argumentCount() const { return static_cast<unsigned>(args_.size()); }
    Argument* argument(unsigned i) const { return args_[i].get(); }

    BasicBlock* entry() const { return blocks_.empty() ? nullptr : blocks_.front().get(); }

    std::vector<Instruction::SideInfo>& sideTable() { return sideTable_; }
    const std::vector<Instruction::SideInfo>& sideTable() const { return sideTable_; }

    // 调试信息：定义所在文件编号（0 表示未知）与起始行。
    // 打印时据此生成 DISubprogram，并作为该函数内所有 !dbg 的 scope。
    void setDebugLoc(unsigned file, int line) {
        dbgFile_ = file;
        dbgLine_ = static_cast<unsigned>(line < 0 ? 0 : line);
    }
    unsigned debugFile() const { return dbgFile_; }
    unsigned debugLine() const { return dbgLine_; }

    // 分配到本函数的显式名字序号。
    unsigned nextTempName() { return ++tempCounter_; }
    // 已分配的最大序号。verifier 用它判断一个结果名是否可能属于本函数。
    unsigned tempNameCount() const { return tempCounter_; }

private:
    Type* signature_ = nullptr;
    bool isDeclaration_;
    std::vector<std::unique_ptr<BasicBlock>> blocks_;
    std::vector<std::unique_ptr<Argument>> args_;
    std::vector<Instruction::SideInfo> sideTable_;
    unsigned dbgFile_ = 0;
    unsigned dbgLine_ = 0;
    unsigned tempCounter_ = 0;
};

class Module {
public:
    Module(Context& ctx, DataLayout layout, const std::string& sourceFile);

    Context& context() { return ctx_; }
    const DataLayout& layout() const { return layout_; }
    const std::string& sourceFile() const { return sourceFile_; }

    // fnType 是函数类型（返回值 + 形参）。Function 本身作为操作数时是 ptr。
    Function* addFunction(Type* fnType, const std::string& name, bool isDeclaration = false);
    GlobalVariable* addGlobal(Type* valueType, const std::string& name, bool isConstant);

    const std::vector<std::unique_ptr<Function>>& functions() const { return functions_; }
    const std::vector<std::unique_ptr<GlobalVariable>>& globals() const { return globals_; }

    // 函数签名（返回值 + 形参）。Function 自身的 type 是 ptr。
    // 直接读 Function 里存的签名，常数时间。
    static Type* fnTypeOf(const Function* f) { return f ? f->signature() : nullptr; }

    // 目标三元组，跨目标编译时由 Driver 覆盖。
    void setTriple(const std::string& t) { triple_ = t; }
    const std::string& triple() const { return triple_; }

    // 打印前是否自动校验。默认开启；调用方已经校验过时可以关掉，
    // 避免对大模块做两遍 SSA 检查。按模块设置而不是全局开关，
    // 库用户可以为不同模块选择不同策略。
    void setVerifyOnPrint(bool on) { verifyOnPrint_ = on; }
    bool verifyOnPrint() const { return verifyOnPrint_; }

    // --- 调试信息 ---
    // 打开后，printModule 会输出 !llvm.dbg.cu / 每个函数一个 DISubprogram /
    // 每条带位置指令一个 DILocation。指令的 debugFile() 是这里的下标 + 1，
    // 0 留给「未知」。
    void setDebugEnabled(bool on) { debugEnabled_ = on; }
    bool debugEnabled() const { return debugEnabled_; }
    // 文件路径唯一化，返回非 0 编号（可直接给 Instruction::setDebugLoc）。
    unsigned debugFileId(const std::string& path);
    const std::vector<std::string>& debugFiles() const { return debugFiles_; }
    const std::string& debugProducer() const { return producer_; }
    void setDebugProducer(const std::string& p) { producer_ = p; }

private:
    Context& ctx_;
    DataLayout layout_;
    std::string sourceFile_;
    std::string triple_;
    std::vector<std::unique_ptr<Function>> functions_;
    std::vector<std::unique_ptr<GlobalVariable>> globals_;
    bool debugEnabled_ = false;
    bool verifyOnPrint_ = true;
    std::string producer_ = "c--";
    std::vector<std::string> debugFiles_;
    std::unordered_map<std::string, unsigned> debugFileIds_;
};

// LLVM 文本里的字符串转义（引号、反斜杠、控制字符）。
// 源文件名与调试元数据里的路径/名字都走这一份，避免两处规则各自演化。
std::string escapeString(const std::string& s);

// 把整个模块打印成 .ll 文本。
std::string printModule(Module& m);
// 流式打印，避免大模块同时保留完整字符串与 IR 文本。
void printModule(Module& m, std::ostream& os);

// 内部轻量校验：补全并检查前驱、终结指令、后继和可变操作数形状。
// LLVM verifier 仍负责完整的 SSA/支配/类型语义校验。
void rebuildCFG(Function& fn);
void rebuildCFG(Module& m);
bool verifyModule(Module& m, std::string& error);




} // 结束命名空间 ir
} // 结束命名空间 cminus

#endif // 结束条件编译：cminus_ir_Module_h。

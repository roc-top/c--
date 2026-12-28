// Value.h：SSA 值、使用链（Use/User）与常量。
//
// 采用 LLVM 的侵入式使用链：每个 Value 持有「谁在用我」的双向链表头。
// 双向是必须的 —— replaceAllUsesWith 要能在 O(1) 内把自己从旧值的链表里摘掉，
// 否则 RAUW 会退化成全函数扫描，所有基于它的优化都会变慢。
//
// 与 LLVM 的差别只在实现细节：User 的操作数区是构造时定长分配、之后不再改变，
// 因此 Use 的地址稳定，链表指针不会失效。
#ifndef cminus_ir_Value_h
#define cminus_ir_Value_h

#include "Type.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace cminus {
namespace ir {

class Value;
class User;
class Instruction;
class BasicBlock;
class Function;
class Module;

// 一条「使用」边：某个 User 的第几个操作数是某个 Value。
// prev/next 构成该 Value 的使用者双向链表。
class Use {
public:
    Use() = default;
    // 析构时把自己从被引用值的使用链里摘掉；定义在 Value.cpp，
    // 因为这里 Value 还没定义完整。value_ 已被置空说明定义先于本使用边销毁。
    ~Use();
    Use(const Use&) = delete;
    Use& operator=(const Use&) = delete;

    Value* value() const { return value_; }
    User* user() const { return user_; }
    // 下一条使用边。优化器沿使用链找调用点、死值和常量实参时走这里。
    Use* next() const { return next_; }

private:
    friend class Value;
    friend class User;
    Value* value_ = nullptr;
    User* user_ = nullptr;
    Use* prev_ = nullptr;
    Use* next_ = nullptr;
};

// 把一个无符号整数渲染成十进制，返回指向缓冲区里起始位置的指针。
// end 指向缓冲区末尾的下一个字节，函数从后往前填。
//
// 打印路径上这个转换会执行上千万次，所以只有这一份实现：Sink、std::string、
// 栈缓冲、形参名、%tN 编号全部走它（以前有五份写法各异的副本）。
// 必须内联：放到 .cpp 里会让每次转换多一次跨 TU 函数调用，
// 50 MiB 语句型源文件的打印阶段实测慢 6 s。
inline const char* renderUInt(unsigned long long v, char* end) {
    char* p = end;
    do {
        *--p = static_cast<char>('0' + v % 10);
        v /= 10;
    } while (v);
    return p;
}

// 输出汇：只要求「追加一段字节」。
// 用它而不是 std::string& 是为了让打印器能把多个小片段拼进自己的固定缓冲，
// 避免每个操作数先写进临时字符串再拷一遍。
class Sink {
public:
    virtual ~Sink() = default;
    virtual void put(const char* p, size_t n) = 0;
    void put(char c) { put(&c, 1); }
};

// 把 Sink 适配到 std::string。有了它，值类型只需要实现 Sink 版输出，
// 不用再为字符串目标手写一份（那份以前每次都要多写一遍格式）。
class StringSink : public Sink {
public:
    explicit StringSink(std::string& out) : out_(out) {}
    void put(const char* p, size_t n) override { out_.append(p, n); }

private:
    std::string& out_;
};

// 所有 SSA 值的基类。
class Value {
public:
    Type* type() const { return type_; }

    // 使用链遍历。空链表示这个值没人用，可以直接删除。
    Use* useBegin() const { return firstUse_; }
    bool useEmpty() const { return firstUse_ == nullptr; }
    unsigned numUses() const;

    // 把「所有使用我的地方」替换成 other。这是优化器的核心原语。
    void replaceAllUsesWith(Value* other);

    // 析构时把所有「使用者」的操作数槽位清空并解除使用链，
    // 这样删除一个仍被引用的定义不会留下悬垂指针。
    virtual ~Value();

    // 唯一的输出原语：把本值的 IR 写法追加给任意汇。
    //
    // 每个子类只实现这一个函数。print() 与 appendTo(std::string&) 都由它
    // 派生，所以同一个值不可能在几条路径上打印出不同结果 —— 以前每个类型
    // 要维护三份等价实现，已经出现过一次不一致（浮点常量退回了 snprintf）。
    virtual void appendTo(Sink& s) const = 0;

    // 打印成 LLVM IR 的操作数写法（常量、%名字、@全局名）。
    std::string print() const {
        std::string out;
        appendTo(out);
        return out;
    }
    // 追加到字符串。打印指令正文走的是 Sink 版，这里只服务于报错消息与
    // 全局变量/形参这类低频输出，因此多一层间接不值得为它再写一份实现。
    void appendTo(std::string& out) const {
        StringSink sink(out);
        appendTo(sink);
    }

    // 值分类。用虚函数而不是 dynamic_cast：大模块里每条指令的每个操作数
    // 都会走这里，RTTI 的开销是可观的一部分。
    //
    // isConstant() 的含义是「常量类的值」（不是指令、不是形参），
    // **不是**「这个全局变量是只读的」—— 后者是 GlobalVariable::isReadOnlyGlobal()。
    // 两者曾经混用一个函数名，导致 verifier 把可写全局变量当常量跳过。
    virtual bool isConstant() const { return false; }
    virtual bool isGlobalValue() const { return false; }
    virtual bool isInstruction() const { return false; }
    virtual bool isArgument() const { return false; }
    // 函数作为操作数（取地址 / 间接调用目标）时需要拿到签名，
    // 用它替代 dynamic_cast<Function*>。
    virtual bool isFunction() const { return false; }

protected:
    explicit Value(Type* t) : type_(t) {}

    Type* type_;
    Use* firstUse_ = nullptr;

private:
    friend class User;
    friend class Use;
    // 由 User 在设置操作数时调用。
    void addUse(Use* u);
    void removeUse(Use* u);
};

// 有操作数的值。操作数个数在构造时确定，之后只允许替换、不允许增删。
class User : public Value {
public:
    unsigned numOperands() const { return rawCount(); }
    // 越界访问是调试期最常见的错误来源（优化器改写操作数时尤其容易写错）。
    // 读取在越界时返回 nullptr 而不是未定义行为；写入直接断言。
    Value* operand(unsigned i) const {
        if (i < rawCount()) return operands_[i].value();
#ifndef NDEBUG
        // debug 构建直接停下：越界读几乎总是逻辑错误，静默取空会让问题跑到更远处。
        std::fprintf(stderr, "c-- IR: operand 越界 i=%u n=%u\n", i, rawCount());
        std::abort();
#endif
        return nullptr;
    }
    void setOperand(unsigned i, Value* v);

    // 便利：把所有操作数里的 from 换成 to（RAUW 的反向：改本指令）。
    void substituteOperand(Value* from, Value* to);
    // RAUW 内部用：找到持有 from 的操作数并替换。
    void replaceUse(Value* from, Value* to);

    // 不属于任何块的独立指令（例如即将加入块的）可以手动清空操作数。
    // 优化器删除指令前调用，确保不会留下悬垂的定义引用。
    void dropAllReferences();

    ~User() override;

protected:
    // 自持操作数区：手写 IR 的常规路径。
    User(Type* t, unsigned numOperands) : Value(t), operandCount_(numOperands | kOwnedOperands) {
        if (numOperands) operands_ = new Use[numOperands];
        for (unsigned i = 0; i < numOperands; ++i) operands_[i].user_ = this;
    }

    // 外部提供操作数区（Arena 与指令一起整块分配）：本对象不拥有，
    // 析构时负责调用每个 Use 的析构函数解链。
    User(Type* t, unsigned numOperands, Use* externalOperands)
        : Value(t), operandCount_(numOperands), operands_(externalOperands) {
        for (unsigned i = 0; i < numOperands; ++i) operands_[i].user_ = this;
    }

private:
    // 操作数区的所有权标记放在计数的高位。
    // 原来用一个 std::unique_ptr<Use[]> 表示「这块是我 new 的」，
    // 每条指令白占 8 字节；大模块上千万条指令就是上百 MB。
    static constexpr unsigned kOwnedOperands = 1u << 31;
    unsigned rawCount() const { return operandCount_ & ~kOwnedOperands; }
    bool ownsOperands() const { return (operandCount_ & kOwnedOperands) != 0; }

    unsigned operandCount_ = 0;
    Use* operands_ = nullptr;
};

// 函数的形参。也是一等值，可以当操作数使用。
class Argument : public Value {
public:
    Argument(Type* t, Function* parent, unsigned index)
        : Value(t), parent_(parent), index_(index) {}

    bool isArgument() const override { return true; }
    Function* parent() const { return parent_; }
    unsigned index() const { return index_; }
    // 形参默认有名字：%0、%1……
    // 子类声明 appendTo(Sink&) 会隐藏基类的字符串重载，显式引回来。
    using Value::appendTo;
    void appendTo(Sink& s) const override;
    void setName(const std::string& n) { name_ = n; }
    const std::string& name() const { return name_; }

private:
    Function* parent_;
    unsigned index_;
    std::string name_;
};

// ---------------------------------------------------------------------------
// 常量
// ---------------------------------------------------------------------------

// 常量基类。常量没有使用链（没人「定义」它们），但仍可被操作数引用。
class Constant : public Value {
public:
    bool isConstant() const override { return true; }

protected:
    explicit Constant(Type* t) : Value(t) {}
};

class ConstantInt : public Constant {
public:
    // v 按 bits 位宽截断保存；无符号解释，打印时按类型位宽决定符号。
    ConstantInt(Type* t, uint64_t v) : Constant(t), value_(v) {}
    uint64_t value() const { return value_; }
    // 内联：每条常量打印都要调，大模块里是几百万次跨 TU 调用。
    int64_t signedValue() const {
        const unsigned bits = type() && type()->isInt() ? type()->bits() : 64;
        if (bits >= 64) return static_cast<int64_t>(value_);
        const uint64_t signBit = 1ull << (bits - 1);
        if (value_ & signBit) return static_cast<int64_t>(value_ | ~((1ull << bits) - 1));
        return static_cast<int64_t>(value_);
    }
    using Value::appendTo;   // 否则会隐藏基类的字符串重载
    void appendTo(Sink& s) const override;

private:
    uint64_t value_;
};

class ConstantFP : public Constant {
public:
    // 按位模式保存，避免打印时丢失精度。
    ConstantFP(Type* t, uint64_t bits) : Constant(t), bits_(bits) {}
    uint64_t bits() const { return bits_; }
    using Value::appendTo;   // 否则会隐藏基类的字符串重载
    void appendTo(Sink& s) const override;

private:
    // 三份输出共用的格式化：写满 18 字节（"0x" + 16 位十六进制）。
    void formatHex(char* buf) const;
    uint64_t bits_;
};

class ConstantPointerNull : public Constant {
public:
    explicit ConstantPointerNull(Type* t) : Constant(t) {}
    using Value::appendTo;   // 否则会隐藏基类的字符串重载
    void appendTo(Sink& s) const override { s.put("null", 4); }
};

// undef：每次读可以不同。poison：传播，触发它的运算结果也是 poison。
class UndefValue : public Constant {
public:
    explicit UndefValue(Type* t) : Constant(t) {}
    using Value::appendTo;   // 否则会隐藏基类的字符串重载
    void appendTo(Sink& s) const override { s.put("undef", 5); }
};

class PoisonValue : public Constant {
public:
    explicit PoisonValue(Type* t) : Constant(t) {}
    using Value::appendTo;   // 否则会隐藏基类的字符串重载
    void appendTo(Sink& s) const override { s.put("poison", 6); }
};

// 返回值是零值常量：整型 0、浮点 +0.0、指针 null、聚合全零。
class ConstantAggregateZero : public Constant {
public:
    explicit ConstantAggregateZero(Type* t) : Constant(t) {}
    using Value::appendTo;   // 否则会隐藏基类的字符串重载
    void appendTo(Sink& s) const override { s.put("zeroinitializer", 15); }
};

// 一个定长聚合常量（数组或结构体）。
class ConstantAggregate : public Constant {
public:
    ConstantAggregate(Type* t, std::vector<Constant*> elems)
        : Constant(t), elems_(std::move(elems)) {}
    const std::vector<Constant*>& elements() const { return elems_; }
    using Value::appendTo;   // 否则会隐藏基类的字符串重载
    void appendTo(Sink& s) const override;

private:
    std::vector<Constant*> elems_;
};

} // 结束命名空间 ir
} // 结束命名空间 cminus

#endif // 结束条件编译：cminus_ir_Value_h。

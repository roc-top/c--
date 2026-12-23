// Type.h：C-- 的 LLVM 兼容类型系统。
//
// 只覆盖 LLVM IR 里用得到的子集：void / i1..i128 / float / double / opaque ptr /
// 数组 / 结构体 / 函数类型，外加语言特有的 var（= { i64, i64 }）。
//
// 与 LLVM 一致：opaque pointer（15+ 语义，类型里不记 pointee）；
// 结构体可以是具名的（打印 %name）或字面量的（打印 {..}）。
// 与 LLVM 不同的只有 TypeKind::Var —— 它等价于 { i64, i64 }，打印时按结构体输出，
// 因此产物仍是合法 LLVM IR。
#ifndef cminus_ir_Type_h
#define cminus_ir_Type_h

#include <cstdint>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace cminus {
namespace ir {

class ConstantInt;
class ConstantFP;
class ConstantPointerNull;
class UndefValue;
class PoisonValue;
class ConstantAggregate;
class ConstantAggregateZero;

enum class TypeKind : uint8_t {
    Void,     // void
    Int,      // i1, i8, i16, i32, i64, i128
    Float,    // float(32), double(64)
    Ptr,      // ptr addrspace(N)，opaque
    Array,    // [N x T]
    Struct,   // {..} 或 %name
    Function, // T (T, ...)
    Var,      // C-- 的 var，等价于 { i64, i64 }
    Vector,   // <N x T>，当前只生成 <4 x i32>
};

class Type {
public:
    TypeKind kind() const { return kind_; }

    bool isVoid() const { return kind_ == TypeKind::Void; }
    bool isInt() const { return kind_ == TypeKind::Int; }
    bool isFloat() const { return kind_ == TypeKind::Float; }
    bool isPtr() const { return kind_ == TypeKind::Ptr; }
    bool isArray() const { return kind_ == TypeKind::Array; }
    bool isStruct() const { return kind_ == TypeKind::Struct; }
    bool isFunction() const { return kind_ == TypeKind::Function; }
    bool isVar() const { return kind_ == TypeKind::Var; }
    bool isVector() const { return kind_ == TypeKind::Vector; }
    // 整数向量的元素按整数校验；标量整数仍走 isInt()。
    bool isIntOrIntVector() const {
        return isInt() || (isVector() && elem_ && elem_->isInt());
    }

    // 整数与浮点合称标量，用于校验算术指令的操作数。
    bool isScalar() const { return isInt() || isFloat(); }

    // 一等类型：可以直接作为 phi / select / call / ret 的值。
    // 数组与结构体在 LLVM 里也是一等的，所以只排除 void 和函数类型。
    bool isFirstClass() const { return !isVoid() && !isFunction(); }

    unsigned bits() const { return bits_; }             // Int / Float 的位宽
    unsigned addrSpace() const { return addrSpace_; }   // Ptr 的地址空间
    Type* element() const { return elem_; }             // Array / Vector 的元素类型
    uint64_t count() const { return count_; }           // Array / Vector 的长度
    const std::vector<Type*>& fields() const { return fields_; }   // Struct 字段
    Type* returnType() const { return ret_; }           // Function 返回类型
    const std::vector<Type*>& params() const { return params_; }   // Function 形参

    bool isPacked() const { return packed_; }
    bool isOpaqueStruct() const { return opaque_; }
    // 具名结构体打印成 %name；空名字表示字面量结构体。
    const std::string& structName() const { return name_; }

    // 唯一化用的键。Context 保证同键只有一个对象，所以类型比较可以比指针。
    const std::string& key() const { return key_; }

    // 打印文本缓存：类型对象生命周期与 Context 一致，同一类型只拼接一次。
    const std::string& toString() const;
    // 结构体本体（花括号形式，不含 "%name = type " 前缀）。具名结构体的定义要用它。
    // 与 toString() 一样返回缓存引用，打印时不再每次重新拼接。
    const std::string& structBody() const;

private:
    friend class Context;
    std::string buildText() const;

    TypeKind kind_ = TypeKind::Void;
    unsigned bits_ = 0;
    unsigned addrSpace_ = 0;
    Type* elem_ = nullptr;
    uint64_t count_ = 0;
    std::vector<Type*> fields_;
    std::vector<Type*> params_;
    Type* ret_ = nullptr;
    bool packed_ = false;
    bool opaque_ = false;
    std::string name_;
    std::string key_;
    mutable std::string textCache_;
    mutable std::string bodyCache_;
};

// 类型唯一化容器。所有 Type 由它持有，生命周期与 Module 一致。
class Context {
public:
    Context();
    ~Context();
    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;

    Type* voidTy();
    Type* intTy(unsigned bits);                 // 1 / 8 / 16 / 32 / 64 / 128
    Type* floatTy(unsigned bits);               // 32(float) / 64(double)
    Type* ptrTy(unsigned addrSpace = 0);        // opaque pointer
    Type* arrayTy(Type* elem, uint64_t count);
    // 固定长度向量。当前后端只选择 <4 x i32>。
    Type* vectorTy(Type* elem, unsigned count);
    Type* structTy(const std::vector<Type*>& fields, bool packed = false);
    // 具名结构体。先声明、后 setBody，可以表达递归类型（类里的自引用字段）。
    Type* namedStructTy(const std::string& name);
    void setStructBody(Type* ty, const std::vector<Type*>& fields, bool packed = false);
    // C-- 的 var：{ i64, i64 }，整体作为一个值使用。
    Type* varTy();
    Type* fnTy(Type* ret, const std::vector<Type*>& params);

    // 常量唯一化。与 LLVM 一致：常量也归 Context 管，避免全局状态，
    // 这样一次编译结束、Context 析构时全部回收。
    ConstantInt* getInt(Type* t, uint64_t v);
    ConstantFP* getFpBits(Type* t, uint64_t bits);
    ConstantPointerNull* getNull(Type* t);
    UndefValue* getUndef(Type* t);
    PoisonValue* getPoison(Type* t);
    ConstantAggregateZero* getZero(Type* t);
    ConstantAggregate* getAggregate(Type* t, const std::vector<class Constant*>& elems);

    // 所有声明过的具名结构体，按声明顺序。打印 %name = type 用。
    const std::vector<Type*>& namedTypes() const { return named_; }

private:
    struct ConstKey {
        const Type* type;
        uint64_t value;
        bool operator<(const ConstKey& o) const {
            if (type != o.type) return type < o.type;
            return value < o.value;
        }
        bool operator==(const ConstKey& o) const {
            return type == o.type && value == o.value;
        }
    };
    struct ConstKeyHash {
        size_t operator()(const ConstKey& k) const {
            const size_t h1 = std::hash<const void*>()(k.type);
            const size_t h2 = std::hash<uint64_t>()(k.value);
            return h1 ^ (h2 + 0x9e3779b97f4a7c15ull + (h1 << 6) + (h1 >> 2));
        }
    };
    Type* intern(TypeKind kind, const std::string& key);

    // 函数类型缓存。类型已经唯一化，指针相同即类型相同。
    // 真实程序里函数签名的种类通常个位数，用一个短向量线性查找最快：
    // 命中时完全不构造字符串、不分配内存。
    struct FnEntry {
        Type* ret;
        std::vector<Type*> params;
        Type* fnType;
    };
    std::vector<FnEntry> fnEntries_;
    std::vector<std::unique_ptr<Type>> owned_;
    std::unordered_map<std::string, Type*> table_;
    Type* void_ = nullptr;
    // 生成器热路径会反复取 iN / ptr(N) / float，用数组直接命中，避免每次拼 key 查表。
    Type* intCache_[129] = {};
    Type* ptrCache_[8] = {};
    Type* floatCache_[2] = {};
    std::unordered_map<ConstKey, ConstantInt*, ConstKeyHash> ints_;
    std::unordered_map<ConstKey, ConstantFP*, ConstKeyHash> fps_;
    std::unordered_map<const Type*, ConstantPointerNull*> nulls_;
    std::unordered_map<const Type*, UndefValue*> undefs_;
    std::unordered_map<const Type*, PoisonValue*> poisons_;
    std::unordered_map<const Type*, ConstantAggregateZero*> zeros_;
    // 所有常量的所有权。唯一化的常量额外在下面几张 map 里有索引，
    // 聚合常量没有索引（构造点少，去重不划算），但同样必须由 Context 释放。
    std::vector<std::unique_ptr<class Constant>> ownedConsts_;
    std::vector<Type*> named_;
};

// 目标数据布局。C-- 只支持 64 位小端宿主，所以按架构给固定常量，
// 不实现通用的 datalayout 字符串解析。
class DataLayout {
public:
    static DataLayout x86_64();
    static DataLayout aarch64();

    const std::string& string() const { return text_; }
    const std::string& triple() const { return triple_; }

    // 类型占用的位宽与 ABI 对齐（字节）。
    uint64_t sizeInBits(const Type* t) const;
    uint64_t allocSizeBytes(const Type* t) const;
    uint64_t fieldOffsetBytes(const Type* structure, size_t field) const;
    unsigned abiAlign(const Type* t) const;
    unsigned pointerBits(unsigned addrSpace) const;

private:
    std::string text_;
    std::string triple_;
};

} // 结束命名空间 ir
} // 结束命名空间 cminus

#endif // 结束条件编译：cminus_ir_Type_h。

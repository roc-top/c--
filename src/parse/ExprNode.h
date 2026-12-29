#ifndef parse__ExprNode_h
#define parse__ExprNode_h

#include <cstdint>
#include <cstddef>
#include <vector>
#include <string>
#include <map>
#include "../lexer/TokEnum.h"
#include "../lexer/Token.h"
#include "../lexer/Lexer.h"
#include "Type.h"
#include "Table.h"

class Lexer;
class Token;
class Parser;
class Pool;
class BlockExprNode;
class ObjectDeclaration;
class FunctionDeclaration;
class VarDeclarator;
class ExprNode;

// 每个语法节点的种类。查种类是一次整数比较，不再沿继承关系问「你是不是这种节点」。
enum class NodeKind : unsigned char {
    ImportExpr, LiteralExpr, VariableExpr, TypeTestExpr, BinaryExpr, UnaryExpr, CallExpr,
    ArrayAccessExpr, ArrayAppendExpr, ArraySliceExpr, MemberAccessExpr, PostfixExpr,
    TernaryExpr, ArrayLiteralExpr, ObjectLiteralExpr, NewExpr, TypeCastExpr, VarDeclarator,
    BlockStatement, EmptyStatement, FunctionDeclaration, ReturnStatement, ObjectDeclaration,
    IfStatement, SwitchStatement, WhileStatement, DoWhileStatement, ForStatement, RangeForStatement,
    JumpStatement, ThrowStatement, DeferStatement, TryStatement, GoStatement, AwaitExpr,
    AwaitGroupStatement, AtomicStatement, LambdaExpr,
};

// 一组表达式指针。个数是多少就有多少格，不另外持有内存。
struct ExprSpan {
    ExprNode** p = nullptr;
    uint32_t n = 0;
    ExprSpan() = default;
    ExprSpan(ExprNode** ptr, uint32_t count) : p(ptr), n(count) {}
    // 不要从 std::vector 隐式构造：指针不持有生命周期，传临时 vector 会悬垂。
    uint32_t size() const { return n; }
    bool empty() const { return n == 0; }
    ExprNode* operator[](uint32_t i) const { return p[i]; }
    ExprNode** begin() const { return p; }
    // p 为空时不能做指针加法（nullptr + n 是未定义行为），空范围直接返回 nullptr。
    ExprNode** end() const { return p ? p + n : nullptr; }
};

// 语句头。8 字节里放种类、标记、源文件编号和字节偏移。
// 运算符和关键字的拼写长度由种类决定；标识符的长度记在具体节点上。
// 表达式再加一个类型指针，变成 16 字节。语句不带类型，所以 break 就是这 8 字节。
class Node {
public:
    const NodeKind tag;
    // 第 0 位：表达式的类型已经算过。
    // 变量再用第 1–3 位记绑定，第 4 位记布尔字面量的值。
    // 成员访问用第 1–3 位记成员种类。
    mutable uint8_t flags = 0;
    uint8_t file = 0;
    uint8_t tok = 0;
    uint32_t at = 0;

    explicit Node(NodeKind k) : tag(k) {}
    // 把记号收成文件编号和偏移。文本仍在源码缓冲区里，节点不再留指针。
    void take(const Token* t);
    Loc loc() const;
    Text spell() const { return loc().spell(); }
    TokEnum tokenType() const { return unpackTok(tok); }

    Type inferType(Parser* p, BlockExprNode* b) const;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const;
};
static_assert(sizeof(Node) == 8, "语句头是 8 字节");

// 语义求值的递归上限。解析阶段的 NestingScope 只覆盖递归下降的入口，
// 但右结合/后缀链在解析时用循环拼装：AST 可以深几万层而解析不递归，
// 随后的类型推导按树递归就会打穿原生栈。类型推导统一走
// ExprNode::keepType，守卫就安在那里。
// 定义放在这里而不是 Sem.h：keepType 是头文件内联的，而 Sem.h 反过来
// 依赖本文件，不能形成循环包含。
namespace sem {
// 语义期 AST 递归上限。与 Parser 里解析期的 kMaxNestingDepth 是两道独立的
// 闸（见 Parser.cpp 的说明）：这道防 AST 递归，那道防递归下降。
constexpr int kMaxEvalDepth = 2000;

// 进入求值 +1，离开 -1；超限抛诊断（定义在 SemCheck.cpp）。
struct EvalScope {
    Parser* p;
    explicit EvalScope(Parser* parser);
    ~EvalScope();
    EvalScope(const EvalScope&) = delete;
    EvalScope& operator=(const EvalScope&) = delete;
};
} // 结束命名空间 sem

// 表达式在语句头后面加一个类型指针。
class ExprNode : public Node {
public:
    mutable const Type* semPtr = nullptr;
    explicit ExprNode(NodeKind k) : Node(k) {}

    const Type& semType() const {
        static const Type empty;
        return semPtr ? *semPtr : empty;
    }
    void remember(const Type& t) const {
        semPtr = internType(t);
        flags = static_cast<uint8_t>(flags | 1);
    }
    // 第一次算出类型并记下。同一节点再查直接用上次的结果。
    //
    // 递归深度守卫放在这里，而不是某一个具体节点上：会打穿原生栈的不止
    // 二元运算。成员访问链 a.b.c...、下标链 a[i][j]...、调用链 f()()...
    // 都是解析阶段用 while 循环拼出来的，AST 可以深几万层，而类型推导是
    // 按树递归的 —— 任何一条链都能让编译器栈溢出。
    Type keepType(Parser* p, BlockExprNode* b) const {
        if (flags & 1) return semType();
        sem::EvalScope evalScope(p);
        remember(inferType(p, b));
        return semType();
    }
};
static_assert(sizeof(ExprNode) == 16, "表达式头是 16 字节");

template<class T>
T* as(Node* n) {
    return n && n->tag == T::Tag ? static_cast<T*>(n) : nullptr;
}
template<class T>
const T* as(const Node* n) {
    return n && n->tag == T::Tag ? static_cast<const T*>(n) : nullptr;
}

// 块里的语句指针。一两句时直接排在内存池里；长块改用可释放的数组，结束时再收成正好的长度。
// cap 的最高位标记 data 是 new[] 分配的堆数组，其余位是容量。
constexpr uint32_t kStmtHeap = 0x80000000u;
constexpr uint32_t kStmtCapMask = 0x7fffffffu;

struct StmtList {
    Node** data = nullptr;
    uint32_t n = 0;
    uint32_t cap = 0;

    StmtList() = default;
    StmtList(const StmtList&) = delete;
    StmtList& operator=(const StmtList&) = delete;
    ~StmtList();

    bool empty() const { return n == 0; }
    uint32_t size() const { return n; }
    Node* operator[](uint32_t i) const { return data[i]; }
    Node** begin() const { return data; }
    Node** end() const { return data + n; }

    void push(Node* s, Pool& pool);
    void seal(Pool& pool);
};

// 节点里的名字/类型长度是 uint16。词法器保证标识符不超过 kMaxIdentLength，
// 所以这里的截断分支只为防御外部构造的记号，正常源码走不到。
inline uint16_t capLen(uint32_t n) {
    return n > kMaxIdentLength ? static_cast<uint16_t>(kMaxIdentLength) : static_cast<uint16_t>(n);
}

// 导入语句。路径和别名很少，仍用原来的容器。
class ImportExpr : public Node {
public:
    static constexpr NodeKind Tag = NodeKind::ImportExpr;
    bool inProject = true;
    bool importAll = true;
    std::vector<Token*> path;
    std::string asName;
    std::map<std::string, std::string> symbolTable;

    explicit ImportExpr(bool inProject) : Node(Tag), inProject(inProject) {}
    Type inferType(Parser* p, BlockExprNode* b) const;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const;
};

// 字面量。数字指向源码；转义后的字符串指向词法器的稳定缓冲区，所以仍留这枚指针。
class LiteralExpr : public ExprNode {
public:
    static constexpr NodeKind Tag = NodeKind::LiteralExpr;
    const char* text = "";
    uint32_t length = 0;
    explicit LiteralExpr(Token* t)
            : ExprNode(Tag), text(t && t->text ? t->text : ""), length(t ? t->length : 0) {
        if (t) tok = packTok(t->tokenType);
    }
    Type inferType(Parser* p, BlockExprNode* b) const;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const;
};
static_assert(sizeof(LiteralExpr) == 32, "字面量节点是 32 字节");

// 变量。头里是名字在源码中的位置，后面只有声明指针。
class VariableExpr : public ExprNode {
public:
    static constexpr NodeKind Tag = NodeKind::VariableExpr;
    enum class Binding : uint8_t { Unresolved, Local, Param, Global, Field, This, BoolLiteral };
    uint16_t span = 0;
    mutable uint16_t paramIndex = 0xFFFF;
    mutable VarDeclarator* decl = nullptr;
    mutable FunctionDeclaration* paramFn = nullptr;

    explicit VariableExpr(Token* t) : ExprNode(Tag) {
        take(t);
        span = t ? capLen(t->length) : 0;
    }
    Binding binding() const { return static_cast<Binding>((flags >> 1) & 7); }
    void setBinding(Binding b) const {
        flags = static_cast<uint8_t>((flags & ~static_cast<uint8_t>(7 << 1)) |
                                     (static_cast<uint8_t>(b) << 1));
    }
    bool boolValue() const { return (flags & 16) != 0; }
    void setBoolValue(bool v) const {
        flags = static_cast<uint8_t>(v ? (flags | 16) : (flags & ~static_cast<uint8_t>(16)));
    }
    Type inferType(Parser* p, BlockExprNode* b) const;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const;
};
static_assert(sizeof(VariableExpr) == 40, "变量节点是 40 字节");

class TypeTestExpr : public ExprNode {
public:
    static constexpr NodeKind Tag = NodeKind::TypeTestExpr;
    ExprNode* value = nullptr;
    uint16_t typeLen = 0;
    TypeTestExpr(ExprNode* v, Token* t) : ExprNode(Tag), value(v) {
        take(t);
        typeLen = t ? capLen(t->length) : 0;
    }
    Loc target() const { return loc(); }
    Type inferType(Parser*, BlockExprNode*) const;
    bool semanticAnalysis(Parser*, BlockExprNode*) const;
};
static_assert(sizeof(TypeTestExpr) == 32, "类型测试节点是 32 字节");

class BinaryExpr : public ExprNode {
public:
    static constexpr NodeKind Tag = NodeKind::BinaryExpr;
    ExprNode* left = nullptr;
    ExprNode* right = nullptr;
    BinaryExpr(Token* op, ExprNode* l, ExprNode* r);
    TokEnum opKind() const { return tokenType(); }
    Text opSpell() const { return spell(); }
    Loc opLoc() const { return loc(); }
    Type inferType(Parser* p, BlockExprNode* b) const;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const;
};
static_assert(sizeof(BinaryExpr) == 32, "二元运算节点是 32 字节");

class UnaryExpr : public ExprNode {
public:
    static constexpr NodeKind Tag = NodeKind::UnaryExpr;
    ExprNode* operand = nullptr;
    UnaryExpr(Token* op, ExprNode* expr) : ExprNode(Tag), operand(expr) { take(op); }
    TokEnum opKind() const { return tokenType(); }
    Text opSpell() const { return spell(); }
    Loc opLoc() const { return loc(); }
    Type inferType(Parser* p, BlockExprNode* b) const;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const;
};
static_assert(sizeof(UnaryExpr) == 24, "一元运算节点是 24 字节");

// 命名实参的名字。位置实参的 len 为 0。slot 在语义分析后写成对应的显式形参下标。
struct CallArgName {
    uint32_t at = 0;
    uint16_t len = 0;
    uint8_t file = 0;
    uint8_t tok = 0;
    mutable uint16_t slot = 0;
    uint16_t pad = 0;
    bool named() const { return len != 0; }
    Loc loc() const { return locFrom(file, tok, at, len); }
    Text spell() const { return loc().spell(); }
};
static_assert(sizeof(CallArgName) == 12, "命名实参名字是 12 字节");

inline std::size_t callArgsExtraBytes(uint32_t argc, bool named) {
    return static_cast<std::size_t>(argc) * sizeof(ExprNode*)
         + (named ? static_cast<std::size_t>(argc) * sizeof(CallArgName) : 0);
}

// 调用。实参指针紧挨在节点后面，个数是多少就留多少格。
// 有命名实参时，名字数组接在实参指针后面。
class CallExpr : public ExprNode {
public:
    static constexpr NodeKind Tag = NodeKind::CallExpr;
    enum class Target : uint8_t { Unresolved, Function, Method, Ufcs, Dup, DynKeys, DynRemove, StringByteAt, Indirect };
    mutable FunctionDeclaration* function = nullptr;
    ExprNode* callee = nullptr;
    uint32_t argc = 0;
    mutable Target target = Target::Unresolved;

    CallExpr(ExprNode* callee, Token* paren, ExprNode* const* args, uint32_t n,
             const CallArgName* names = nullptr);
    ExprSpan arguments() const {
        return {reinterpret_cast<ExprNode**>(const_cast<CallExpr*>(this) + 1), argc};
    }
    bool hasNamedArgs() const { return (flags & 2) != 0; }
    CallArgName* argNames() const {
        if (!hasNamedArgs()) return nullptr;
        return reinterpret_cast<CallArgName*>(arguments().end());
    }
    uint16_t argSlot(uint32_t i) const {
        return hasNamedArgs() ? argNames()[i].slot : static_cast<uint16_t>(i);
    }
    ExprNode* argumentForSlot(uint32_t slot) const;
    Loc parenToken() const { return loc(); }
    Type inferType(Parser* p, BlockExprNode* b) const;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const;
};
static_assert(sizeof(CallExpr) == 40, "调用节点固定部分是 40 字节");
static_assert(sizeof(CallExpr) % sizeof(void*) == 0, "调用实参要从对齐的位置排起");

class ArrayAccessExpr : public ExprNode {
public:
    static constexpr NodeKind Tag = NodeKind::ArrayAccessExpr;
    ExprNode* array = nullptr;
    ExprNode* index = nullptr;
    ArrayAccessExpr(ExprNode* arr, ExprNode* idx, Token* open = nullptr)
            : ExprNode(Tag), array(arr), index(idx) { take(open); }
    Loc bracket() const { return loc(); }
    Type inferType(Parser* p, BlockExprNode* b) const;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const;
};
static_assert(sizeof(ArrayAccessExpr) == 32, "下标节点是 32 字节");

class ArrayAppendExpr : public ExprNode {
public:
    static constexpr NodeKind Tag = NodeKind::ArrayAppendExpr;
    ExprNode* array = nullptr;
    ArrayAppendExpr(ExprNode* arr, Token* open) : ExprNode(Tag), array(arr) { take(open); }
    bool assignTarget() const { return (flags & 32) != 0; }
    void setAssignTarget() const { flags = static_cast<uint8_t>(flags | 32); }
    Loc bracket() const { return loc(); }
    Type inferType(Parser* p, BlockExprNode* b) const;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const;
};
static_assert(sizeof(ArrayAppendExpr) == 24, "追加节点是 24 字节");

class ArraySliceExpr : public ExprNode {
public:
    static constexpr NodeKind Tag = NodeKind::ArraySliceExpr;
    ExprNode* array = nullptr;
    ExprNode* lo = nullptr;
    ExprNode* hi = nullptr;
    ArraySliceExpr(ExprNode* arr, ExprNode* l, ExprNode* h, Token* open)
            : ExprNode(Tag), array(arr), lo(l), hi(h) { take(open); }
    Loc bracket() const { return loc(); }
    Type inferType(Parser* p, BlockExprNode* b) const;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const;
};
static_assert(sizeof(ArraySliceExpr) == 40, "切片节点是 40 字节");

// 成员访问。运算符在头里，成员名用后面的 8 字节。种类塞进标记位。
class MemberAccessExpr : public ExprNode {
public:
    static constexpr NodeKind Tag = NodeKind::MemberAccessExpr;
    enum class Kind : uint8_t { Unresolved, Field, StaticField, ArrayLength, ArrayCapacity,
                                StringLength, StringByteLength, DynField };
    ExprNode* object = nullptr;
    mutable VarDeclarator* field = nullptr;
    mutable ObjectDeclaration* owner = nullptr;
    uint32_t nameAt = 0;
    uint16_t nameLen = 0;
    uint8_t nameFile = 0;
    uint8_t nameTok = 0;

    MemberAccessExpr(ExprNode* obj, Token* op, Token* member);
    Kind kind() const { return static_cast<Kind>((flags >> 1) & 7); }
    void setKind(Kind k) const {
        flags = static_cast<uint8_t>((flags & ~static_cast<uint8_t>(7 << 1)) |
                                     (static_cast<uint8_t>(k) << 1));
    }
    TokEnum opKind() const { return tokenType(); }
    Text opSpell() const { return spell(); }
    Loc opLoc() const { return loc(); }
    Loc memberName() const { return locFrom(nameFile, nameTok, nameAt, nameLen); }
    Type inferType(Parser* p, BlockExprNode* b) const;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const;
};
static_assert(sizeof(MemberAccessExpr) == 48, "成员访问节点是 48 字节");

class PostfixExpr : public ExprNode {
public:
    static constexpr NodeKind Tag = NodeKind::PostfixExpr;
    ExprNode* left = nullptr;
    PostfixExpr(ExprNode* expr, Token* op) : ExprNode(Tag), left(expr) { take(op); }
    TokEnum opKind() const { return tokenType(); }
    Text opSpell() const { return spell(); }
    Loc opLoc() const { return loc(); }
    Type inferType(Parser* p, BlockExprNode* b) const;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const;
};
static_assert(sizeof(PostfixExpr) == 24, "后缀运算节点是 24 字节");

class TernaryExpr : public ExprNode {
public:
    static constexpr NodeKind Tag = NodeKind::TernaryExpr;
    ExprNode* condition = nullptr;
    ExprNode* thenExpr = nullptr;
    ExprNode* elseExpr = nullptr;
    TernaryExpr(ExprNode* cond, ExprNode* tExpr, ExprNode* eExpr)
            : ExprNode(Tag), condition(cond), thenExpr(tExpr), elseExpr(eExpr) {}
    Type inferType(Parser* p, BlockExprNode* b) const;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const;
};
static_assert(sizeof(TernaryExpr) == 40, "三元表达式是 40 字节");

class ArrayLiteralExpr : public ExprNode {
public:
    static constexpr NodeKind Tag = NodeKind::ArrayLiteralExpr;
    uint32_t n = 0;
    ArrayLiteralExpr(ExprNode* const* elems, uint32_t count);
    ExprSpan elements() const {
        return {reinterpret_cast<ExprNode**>(const_cast<ArrayLiteralExpr*>(this) + 1), n};
    }
    Type inferType(Parser* p, BlockExprNode* b) const;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const;
};
static_assert(sizeof(ArrayLiteralExpr) == 24, "数组字面量固定部分是 24 字节");
static_assert(sizeof(ArrayLiteralExpr) % sizeof(void*) == 0, "数组元素要从对齐的位置排起");

// 动态对象字面量字段：键位置 + 值表达式。排在 ObjectLiteralExpr 后面。
struct ObjectLitField {
    uint32_t keyAt = 0;
    uint16_t keyLen = 0;
    uint8_t keyFile = 0;
    uint8_t keyTok = 0;
    ExprNode* value = nullptr;
    Loc keyLoc() const { return locFrom(keyFile, keyTok, keyAt, keyLen); }
};
static_assert(sizeof(ObjectLitField) == 16, "对象字面量字段是 16 字节");

// {name: "x", age: 20}。类型为 var，内容为动态对象引用。
class ObjectLiteralExpr : public ExprNode {
public:
    static constexpr NodeKind Tag = NodeKind::ObjectLiteralExpr;
    uint32_t n = 0;
    ObjectLiteralExpr(const ObjectLitField* fields, uint32_t count);
    ObjectLitField* fields() const {
        return reinterpret_cast<ObjectLitField*>(const_cast<ObjectLiteralExpr*>(this) + 1);
    }
    Type inferType(Parser* p, BlockExprNode* b) const;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const;
};
static_assert(sizeof(ObjectLiteralExpr) == 24, "对象字面量固定部分是 24 字节");
static_assert(sizeof(ObjectLiteralExpr) % sizeof(void*) == 0, "对象字段要从对齐的位置排起");

class NewExpr : public ExprNode {
public:
    static constexpr NodeKind Tag = NodeKind::NewExpr;
    mutable ObjectDeclaration* cls = nullptr;
    mutable FunctionDeclaration* ctor = nullptr;
    uint16_t nameLen = 0;
    uint16_t padN = 0;
    uint32_t argc = 0;

    NewExpr(Token* name, ExprNode* const* args, uint32_t n, const CallArgName* names = nullptr);
    Loc constructorName() const { return loc(); }
    ExprSpan arguments() const {
        return {reinterpret_cast<ExprNode**>(const_cast<NewExpr*>(this) + 1), argc};
    }
    bool hasNamedArgs() const { return (flags & 2) != 0; }
    CallArgName* argNames() const {
        if (!hasNamedArgs()) return nullptr;
        return reinterpret_cast<CallArgName*>(arguments().end());
    }
    uint16_t argSlot(uint32_t i) const {
        return hasNamedArgs() ? argNames()[i].slot : static_cast<uint16_t>(i);
    }
    ExprNode* argumentForSlot(uint32_t slot) const;
    Type inferType(Parser* p, BlockExprNode* b) const;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const;
};
static_assert(sizeof(NewExpr) == 40, "new 表达式固定部分是 40 字节");
static_assert(sizeof(NewExpr) % sizeof(void*) == 0, "new 的实参要从对齐的位置排起");

class TypeCastExpr : public ExprNode {
public:
    static constexpr NodeKind Tag = NodeKind::TypeCastExpr;
    ExprNode* expr = nullptr;
    uint16_t typeLen = 0;
    TypeCastExpr(Token* type, ExprNode* e) : ExprNode(Tag), expr(e) {
        take(type);
        typeLen = type ? capLen(type->length) : 0;
    }
    Loc typeToken() const { return loc(); }
    Type inferType(Parser* p, BlockExprNode* b) const;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const;
};
static_assert(sizeof(TypeCastExpr) == 32, "类型转换节点是 32 字节");

enum class Access { Public, Protected, Private };

// 变量声明。名字在头里，类型用紧跟着的 8 字节。没有维度时不另分配。
class VarDeclarator : public ExprNode {
public:
    static constexpr NodeKind Tag = NodeKind::VarDeclarator;
    enum class Storage { Unresolved, Local, Global, Field, StaticField };
    uint16_t nameLen = 0;
    uint16_t typeLen = 0;
    uint32_t typeAt = 0;
    uint8_t typeFile = 0;
    uint8_t typeTok = 0;
    uint8_t isPublic = 0;
    uint8_t isStatic = 0;
    uint8_t isConst = 0;
    uint8_t captured = 0;
    uint16_t dimCount = 0;
    Access access = Access::Private;
    mutable Storage storage = Storage::Unresolved;
    mutable ObjectDeclaration* owner = nullptr;
    ExprNode** dimPtr = nullptr;
    ExprNode* initExpr = nullptr;
    const std::string* moduleName = nullptr;

    VarDeclarator(Token* type, Token* name, ExprNode** dims, uint16_t nDims, ExprNode* init);
    Loc name() const { return loc(); }
    Loc type() const { return locFrom(typeFile, typeTok, typeAt, typeLen); }
    ExprSpan dims() const { return {dimPtr, dimCount}; }
    const std::string& module() const {
        static const std::string empty;
        return moduleName ? *moduleName : empty;
    }
    void setModule(const std::string& s) { moduleName = s.empty() ? nullptr : internName(s); }
    Type inferType(Parser* p, BlockExprNode* b) const;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const;
};
static_assert(sizeof(VarDeclarator) == 72 || sizeof(VarDeclarator) == 80, "变量声明大小");

// 块。父块和变量表留着，语句指针按条数排，不再用会扩成两倍的数组。
class BlockExprNode : public Node {
public:
    explicit BlockExprNode(NodeKind k) : Node(k) {}
    BlockExprNode* parent = nullptr;
    Table<VarDeclarator> varTable;
    StmtList body;

    int pushVariable(Loc name, VarDeclarator* v, Lexer* l, Pool& pool);
    void seal(Pool& pool) { body.seal(pool); }
};
static_assert(sizeof(BlockExprNode) == 40, "块头是 40 字节");

class BlockStatement : public BlockExprNode {
public:
    static constexpr NodeKind Tag = NodeKind::BlockStatement;
    explicit BlockStatement(BlockExprNode* p) : BlockExprNode(Tag) { parent = p; }
    Type inferType(Parser* p, BlockExprNode* b) const;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const;
};
static_assert(sizeof(BlockStatement) == 40, "块语句是 40 字节");

class EmptyStatement : public Node {
public:
    static constexpr NodeKind Tag = NodeKind::EmptyStatement;
    EmptyStatement() : Node(Tag) {}
    Type inferType(Parser*, BlockExprNode*) const { return Type::none(); }
    bool semanticAnalysis(Parser*, BlockExprNode*) const { return true; }
};
static_assert(sizeof(EmptyStatement) == 8, "空语句是 8 字节");

// 一个形参。名字是驻留后的指针，类型是源码里的位置，没有参数时函数上不留这块。
struct Param {
    const std::string* name = nullptr;
    uint32_t at = 0;
    uint16_t len = 0;
    uint16_t dims = 0;
    uint8_t file = 0;
    uint8_t tok = 0;
    uint8_t captured = 0;
    uint8_t untyped = 0;
    Loc typeLoc() const { return locFrom(file, tok, at, len); }
    Text typeSpell() const { return typeLoc().spell(); }
};

// lambda 捕获的外层局部、形参或 this。
struct Capture {
    enum Kind : uint8_t { Local, Param, This };
    Kind kind = Local;
    VarDeclarator* decl = nullptr;
    FunctionDeclaration* fn = nullptr;
    int paramIndex = -1;
    Type type;
};

class FunctionDeclaration : public BlockExprNode {
public:
    static constexpr NodeKind Tag = NodeKind::FunctionDeclaration;
    uint16_t nameLen = 0;
    uint16_t retLen = 0;
    uint32_t retAt = 0;
    uint8_t retFile = 0;
    uint8_t retTok = 0;
    uint8_t baseFile = 0;
    uint8_t baseTok = 0;
    uint32_t baseAt = 0;
    uint16_t baseLen = 0;
    uint16_t returnDims = 0;
    uint16_t nparams = 0;
    uint16_t nbase = 0;
    uint16_t paramCap = 0;   // params 数组的容量，成倍增长，避免逐个追加的平方拷贝
    uint8_t isStatic = 0;
    uint8_t isExtern = 0;
    uint8_t isBuiltin = 0;
    uint8_t cancellable = 0;
    uint8_t isPublic = 0;
    uint8_t isConstructor = 0;
    uint8_t isLambda = 0;
    uint8_t capturesThis = 0;
    uint16_t ncaptures = 0;
    Access access = Access::Private;
    mutable ObjectDeclaration* owner = nullptr;
    Capture* captures = nullptr;
    mutable const Type* inferredResult = nullptr;
    const char* intrinsic = nullptr;
    const std::string* moduleName = nullptr;
    Param* params = nullptr;
    ExprNode** baseArgs = nullptr;
    mutable FunctionDeclaration* baseCtor = nullptr;

    FunctionDeclaration(BlockExprNode* p, Token* retType, Token* id, bool stat = false);
    Loc name() const { return loc(); }
    Loc resultLoc() const { return locFrom(retFile, retTok, retAt, retLen); }
    Loc baseInitType() const { return locFrom(baseFile, baseTok, baseAt, baseLen); }
    bool hasBaseInit() const { return baseTok != 0 || baseFile != 0; }
    ExprSpan baseInitArgs() const { return {baseArgs, nbase}; }
    bool hasNamedBaseArgs() const { return (flags & 2) != 0; }
    CallArgName* baseArgNames() const {
        if (!hasNamedBaseArgs() || !baseArgs) return nullptr;
        return reinterpret_cast<CallArgName*>(baseArgs + nbase);
    }
    uint16_t baseArgSlot(uint32_t i) const {
        return hasNamedBaseArgs() ? baseArgNames()[i].slot : static_cast<uint16_t>(i);
    }
    ExprNode* baseArgumentForSlot(uint32_t slot) const;
    void setBase(Token* type);
    void setBaseArgs(Pool& pool, const std::vector<ExprNode*>& args,
                     const CallArgName* names = nullptr);
    void addParam(Pool& pool, const std::string& paramName, const Token* type, int dims);
    const std::string& module() const {
        static const std::string empty;
        return moduleName ? *moduleName : empty;
    }
    void setModule(const std::string& s) { moduleName = s.empty() ? nullptr : internName(s); }
    Type paramType(size_t index) const;
    Type resultType() const;
    Type inferType(Parser* p, BlockExprNode* b) const;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const;
};
static_assert(sizeof(FunctionDeclaration) >= 128, "函数声明大小");

class ReturnStatement : public Node {
public:
    static constexpr NodeKind Tag = NodeKind::ReturnStatement;
    ExprNode* value = nullptr;
    explicit ReturnStatement(Token* kw, ExprNode* val = nullptr) : Node(Tag), value(val) { take(kw); }
    Type inferType(Parser* p, BlockExprNode* b) const;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const;
};
static_assert(sizeof(ReturnStatement) == 16, "return 是 16 字节");

class ObjectDeclaration : public BlockExprNode {
public:
    static constexpr NodeKind Tag = NodeKind::ObjectDeclaration;
    uint16_t nameLen = 0;
    uint16_t extLen = 0;
    uint32_t extAt = 0;
    uint8_t extFile = 0;
    uint8_t extTok = 0;
    uint8_t isPublic = 0;
    uint8_t isStd = 0;
    uint8_t isBuiltinClass = 0;
    const std::string* moduleName = nullptr;
    std::vector<FunctionDeclaration*> ctors;
    mutable FunctionDeclaration* implicitBaseCtor = nullptr;
    // 语义分析解析出的基类声明。跨模块时按类名在入口解析器的类名表里可能
    // 找不到同名类，代码生成直接用这个指针，不再按名字猜。
    mutable ObjectDeclaration* baseClass = nullptr;

    ObjectDeclaration(Token* id, Token* extends);
    Loc name() const { return loc(); }
    Loc extends() const { return locFrom(extFile, extTok, extAt, extLen); }
    const std::string& module() const {
        static const std::string empty;
        return moduleName ? *moduleName : empty;
    }
    void setModule(const std::string& s) { moduleName = s.empty() ? nullptr : internName(s); }
    Type inferType(Parser* p, BlockExprNode* b) const;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const;
};

class IfStatement : public Node {
public:
    static constexpr NodeKind Tag = NodeKind::IfStatement;
    ExprNode* condition = nullptr;
    BlockStatement* thenBranch = nullptr;
    BlockStatement* elseBranch = nullptr;
    IfStatement(Token* kw, ExprNode* cond, BlockStatement* then, BlockStatement* els = nullptr)
            : Node(Tag), condition(cond), thenBranch(then), elseBranch(els) { take(kw); }
    Type inferType(Parser* p, BlockExprNode* b) const;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const;
};
static_assert(sizeof(IfStatement) == 32, "if 是 32 字节");

struct SwitchMatch {
    Token* token = nullptr;
    ExprNode* low = nullptr;
    ExprNode* high = nullptr;
    std::string unicode;
    mutable std::vector<std::pair<uint64_t, uint64_t>> ranges;
    mutable std::string stringValue;
};
struct SwitchCase {
    Token* token = nullptr;
    bool isDefault = false;
    std::vector<SwitchMatch> matches;
    BlockStatement* body = nullptr;
};
class SwitchStatement : public Node {
public:
    static constexpr NodeKind Tag = NodeKind::SwitchStatement;
    ExprNode* value = nullptr;
    std::vector<SwitchCase> cases;
    mutable bool exhaustive = false;
    SwitchStatement(Token* t, ExprNode* v) : Node(Tag), value(v) { take(t); }
    Type inferType(Parser*, BlockExprNode*) const;
    bool semanticAnalysis(Parser*, BlockExprNode*) const;
};

class WhileStatement : public Node {
public:
    static constexpr NodeKind Tag = NodeKind::WhileStatement;
    ExprNode* condition = nullptr;
    BlockStatement* body = nullptr;
    WhileStatement(Token* kw, ExprNode* cond, BlockStatement* b)
            : Node(Tag), condition(cond), body(b) { take(kw); }
    Type inferType(Parser* p, BlockExprNode* b) const;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const;
};
static_assert(sizeof(WhileStatement) == 24, "while 是 24 字节");

class DoWhileStatement : public Node {
public:
    static constexpr NodeKind Tag = NodeKind::DoWhileStatement;
    ExprNode* condition = nullptr;
    BlockStatement* body = nullptr;
    DoWhileStatement(Token* kw, BlockStatement* b, ExprNode* cond)
            : Node(Tag), condition(cond), body(b) { take(kw); }
    Type inferType(Parser* p, BlockExprNode* b) const;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const;
};
static_assert(sizeof(DoWhileStatement) == 24, "do while 是 24 字节");

// 三段式、条件式、无条件 for。初始化和更新排在节点后面。范围 for 是另一个节点。
class ForStatement : public Node {
public:
    static constexpr NodeKind Tag = NodeKind::ForStatement;
    BlockStatement* scope = nullptr;
    ExprNode* condition = nullptr;
    BlockStatement* body = nullptr;
    uint16_t ninit = 0;
    uint16_t nupdate = 0;
    ForStatement(BlockStatement* s, ExprNode* cond, uint16_t ni, uint16_t nu,
                 ExprNode* const* init, ExprNode* const* update);
    ExprSpan inits() const {
        return {reinterpret_cast<ExprNode**>(const_cast<ForStatement*>(this) + 1), ninit};
    }
    ExprSpan updates() const {
        return {reinterpret_cast<ExprNode**>(const_cast<ForStatement*>(this) + 1) + ninit, nupdate};
    }
    Type inferType(Parser* p, BlockExprNode* b) const;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const;
};
static_assert(sizeof(ForStatement) == 40, "for 固定部分是 40 字节");
static_assert(sizeof(ForStatement) % sizeof(void*) == 0, "for 的子句要从对齐的位置排起");

class RangeForStatement : public Node {
public:
    static constexpr NodeKind Tag = NodeKind::RangeForStatement;
    BlockStatement* scope = nullptr;
    BlockStatement* body = nullptr;
    ExprNode* rangeExpr = nullptr;
    // 非空时表示整数闭区间 for (int i : lo..hi)，rangeExpr 为 lo。
    ExprNode* rangeHi = nullptr;
    VarDeclarator* rangeVar = nullptr;
    uint32_t typeAt = 0;
    uint32_t nameAt = 0;
    uint16_t typeLen = 0;
    uint16_t nameLen = 0;
    uint8_t typeFile = 0;
    uint8_t typeTok = 0;
    uint8_t nameFile = 0;
    uint8_t nameTok = 0;
    RangeForStatement(Token* kw, BlockStatement* s, Token* type, Token* var, ExprNode* expr, VarDeclarator* decl);
    Loc rangeType() const { return locFrom(typeFile, typeTok, typeAt, typeLen); }
    Loc rangeName() const { return locFrom(nameFile, nameTok, nameAt, nameLen); }
    Type inferType(Parser* p, BlockExprNode* b) const;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const;
};

class JumpStatement : public Node {
public:
    static constexpr NodeKind Tag = NodeKind::JumpStatement;
    explicit JumpStatement(Token* t) : Node(Tag) { take(t); }
    bool isBreak() const { return tokenType() == TokEnum::BREAK; }
    Type inferType(Parser* p, BlockExprNode* b) const;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const;
};
static_assert(sizeof(JumpStatement) == 8, "break 和 continue 是 8 字节");

class ThrowStatement : public Node {
public:
    static constexpr NodeKind Tag = NodeKind::ThrowStatement;
    ExprNode* value = nullptr;
    ThrowStatement(Token* t, ExprNode* v) : Node(Tag), value(v) { take(t); }
    Type inferType(Parser* p, BlockExprNode* b) const;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const;
};
static_assert(sizeof(ThrowStatement) == 16, "throw 是 16 字节");

class DeferStatement : public Node {
public:
    static constexpr NodeKind Tag = NodeKind::DeferStatement;
    BlockStatement* body = nullptr;
    DeferStatement(Token* t, BlockStatement* b) : Node(Tag), body(b) { take(t); }
    Type inferType(Parser* p, BlockExprNode* b) const;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const;
};
static_assert(sizeof(DeferStatement) == 16, "defer 是 16 字节");

struct CatchClause {
    Token* type = nullptr;
    Token* name = nullptr;
    BlockStatement* scope = nullptr;
    BlockStatement* body = nullptr;
    VarDeclarator* var = nullptr;
};

class TryStatement : public Node {
public:
    static constexpr NodeKind Tag = NodeKind::TryStatement;
    BlockStatement* body = nullptr;
    std::vector<CatchClause> catches;
    explicit TryStatement(Token* t) : Node(Tag) { take(t); }
    Type inferType(Parser* p, BlockExprNode* b) const;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const;
};

class GoStatement : public Node {
public:
    static constexpr NodeKind Tag = NodeKind::GoStatement;
    ExprNode* call = nullptr;
    GoStatement(Token* t, ExprNode* c) : Node(Tag), call(c) { take(t); }
    Type inferType(Parser* p, BlockExprNode* b) const;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const;
};
static_assert(sizeof(GoStatement) == 16, "go 是 16 字节");

// await 是表达式，结果类型要留下来。
class AwaitExpr : public ExprNode {
public:
    static constexpr NodeKind Tag = NodeKind::AwaitExpr;
    ExprNode* call = nullptr;
    AwaitExpr(Token* t, ExprNode* c) : ExprNode(Tag), call(c) { take(t); }
    Type inferType(Parser* p, BlockExprNode* b) const;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const;
};
static_assert(sizeof(AwaitExpr) == 24, "await 表达式是 24 字节");

struct AwaitEntry {
    Token* targetToken = nullptr;
    VariableExpr* target = nullptr;
    Token* goToken = nullptr;
    ExprNode* call = nullptr;
};

class AwaitGroupStatement : public Node {
public:
    static constexpr NodeKind Tag = NodeKind::AwaitGroupStatement;
    ExprNode* canceller = nullptr;
    std::vector<AwaitEntry> entries;
    explicit AwaitGroupStatement(Token* t) : Node(Tag) { take(t); }
    Type inferType(Parser* p, BlockExprNode* b) const;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const;
};

class AtomicStatement : public Node {
public:
    static constexpr NodeKind Tag = NodeKind::AtomicStatement;
    std::vector<ExprNode*> targets;
    BlockStatement* body = nullptr;
    explicit AtomicStatement(Token* t) : Node(Tag) { take(t); }
    Type inferType(Parser* p, BlockExprNode* b) const;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const;
};

// (params) => expr 或 (params) => { ... }。fn 是合成的嵌套函数。
class LambdaExpr : public ExprNode {
public:
    static constexpr NodeKind Tag = NodeKind::LambdaExpr;
    FunctionDeclaration* fn = nullptr;
    mutable const Type* expected = nullptr;
    explicit LambdaExpr(Token* at, FunctionDeclaration* f) : ExprNode(Tag), fn(f) { take(at); }
    Type inferType(Parser* p, BlockExprNode* b) const;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const;
};
static_assert(sizeof(LambdaExpr) == 32, "lambda 表达式是 32 字节");

#endif

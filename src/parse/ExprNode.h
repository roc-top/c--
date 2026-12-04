#ifndef parse__ExprNode_h
#define parse__ExprNode_h

#include <vector>
#include <string>
#include <map>
#include "../lexer/TokEnum.h"
#include "Type.h"

const int JsonIdent = 4;

class Lexer;
class Token;
class Parser;
class BlockExprNode;

// 基础表达式。
class ExprNode {
public:
    virtual ~ExprNode() = default;
    // 助手函数，将当前类格式化为字符串。
    virtual std::string toString() const = 0;
    // 递归输出 JSON 字符串，带缩进
    virtual std::string toJsonString(int indent = 0) const = 0;
    // 语义分析器，

    // 语义分析时的助手函数
    virtual Type inferType(Parser* p, BlockExprNode* b) const = 0;
    virtual bool semanticAnalysis(Parser* p, BlockExprNode* b) const = 0;

    // 语义标注：由 Helper::annotate() 在语义分析通过后写入，供后端直接读取。
    // 表达式节点在 semType 保存其静态类型；语句节点保持 typed == false。
    mutable Type semType;
    mutable bool typed = false;
};

// 导入语句
class ImportExpr : public ExprNode {
public:
    bool inProject = true;    // 引入的是项目内文件
    bool importAll = true;    // 引入全部符号表
    std::vector<Token*> path; // 路径
    std::string asName;       // 别名
    std::map<std::string, std::string> symbolTable; // 引入符号表，asName => name;

    ImportExpr(bool inProject)
            : inProject(inProject){}

    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    Type inferType(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~ImportExpr();
};

// 字面量表达式（整数、浮点数、字符串等）
class LiteralExpr : public ExprNode {
public:
    Token* token;
    explicit LiteralExpr(Token* token) : token(token) {}
    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    Type inferType(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~LiteralExpr();
};

// 变量表达式（标识符）
class VariableExpr : public ExprNode {
public:
    // 名称解析结果。
    //   Field: 方法内直接写字段名（隐式 this），decl 是字段声明
    enum class Binding { Unresolved, Local, Param, Global, Field, This, BoolLiteral };
    mutable Binding binding = Binding::Unresolved;
    mutable VarDeclarator* decl = 0;     // Local / Global 的声明
    mutable int paramIndex = -1;         // Param 在 paramOrder 中的位置
    mutable bool boolValue = false;      // 对应 BoolLiteral 绑定
    Token* token;
    explicit VariableExpr(Token* token) : token(token) {}
    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    Type inferType(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~VariableExpr();
};

class TypeTestExpr : public ExprNode {
public:
    ExprNode* value;
    Token* target;
    TypeTestExpr(ExprNode* v, Token* t) : value(v), target(t) {}
    ~TypeTestExpr() { delete value; }
    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;
    Type inferType(Parser*, BlockExprNode*) const override;
    bool semanticAnalysis(Parser*, BlockExprNode*) const override;
};

// 二元运算表达式（如 a + b）
class BinaryExpr : public ExprNode {
public:
    Token* opToken;
    ExprNode* left;
    ExprNode* right;
    BinaryExpr(Token* op, ExprNode* l, ExprNode* r);
    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    Type inferType(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~BinaryExpr();
};

// 一元运算表达式（如 -x, !flag）
class UnaryExpr : public ExprNode {
public:
    Token* opToken;
    ExprNode* operand;
    UnaryExpr(Token* op, ExprNode* expr)
            : opToken(op), operand(expr) {}
    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    Type inferType(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~UnaryExpr();
};

// 函数调用表达式（如 foo(1, 2)）
class CallExpr : public ExprNode {
public:
    // 调用解析结果。
    //   Function: 自由函数 f(a)
    //   Method:   对象方法 o.m(a)，接收者是 callee 的 object
    //   Ufcs:     o.f(a) 解析为自由函数 f(o, a)
    //   Dup:      数组或字符串的 dup()
    enum class Target { Unresolved, Function, Method, Ufcs, Dup };
    mutable Target target = Target::Unresolved;
    mutable FunctionDeclaration* function = 0;
    ExprNode* callee;
    Token* parenToken;
    std::vector<ExprNode*> arguments;
    CallExpr(ExprNode* callee, Token* paren, std::vector<ExprNode*> args)
            : callee(callee), parenToken(paren), arguments(std::move(args)) {}
    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    Type inferType(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~CallExpr();
};

// 数组下标访问表达式（如 arr[5]）
class ArrayAccessExpr : public ExprNode {
public:
    ExprNode* array;
    ExprNode* index;
    Token* bracket;   // '['，用于定位越界等运行时错误
    ArrayAccessExpr(ExprNode* arr, ExprNode* idx, Token* open = nullptr)
            : array(arr), index(idx), bracket(open) {}
    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    Type inferType(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~ArrayAccessExpr();
};

// 数组追加位置 a[]：只能作为 `a[] = value` 的左侧。
class ArrayAppendExpr : public ExprNode {
public:
    ExprNode* array;
    Token* bracket;   // '['，用于定位报错
    bool assignTarget = false;   // 由 `a[] = v` 的赋值节点置位；其他位置使用 a[] 都是错误
    ArrayAppendExpr(ExprNode* arr, Token* open) : array(arr), bracket(open) {}
    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    Type inferType(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~ArrayAppendExpr();
};

// 数组切片 a[lo:hi]，lo/hi 均可省略。作右值得到新数组；作 `=` 左侧时替换一段元素。
class ArraySliceExpr : public ExprNode {
public:
    ExprNode* array;
    ExprNode* lo;     // 可空：从 0 开始
    ExprNode* hi;     // 可空：到 length 结束
    Token* bracket;
    ArraySliceExpr(ExprNode* arr, ExprNode* l, ExprNode* h, Token* open)
            : array(arr), lo(l), hi(h), bracket(open) {}
    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    Type inferType(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~ArraySliceExpr();
};

// 成员访问表达式（如 obj.member 或 ptr->member）
class MemberAccessExpr : public ExprNode {
public:
    enum class Kind { Unresolved, Field, StaticField, ArrayLength, ArrayCapacity,
                      StringLength, StringByteLength };
    mutable Kind kind = Kind::Unresolved;
    mutable VarDeclarator* field = 0;          // 对应 Field / StaticField（实例字段或静态字段）
    mutable ObjectDeclaration* owner = 0;      // 声明该字段的类
    ExprNode* object;
    Token* opToken;  // . 或 ->
    Token* memberName;
    MemberAccessExpr(ExprNode* obj, Token* op, Token* member)
            : object(obj), opToken(op), memberName(member) {}
    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    Type inferType(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~MemberAccessExpr();
};

// 后缀自增/自减表达式（如 a++、b--）
class PostfixExpr : public ExprNode {
public:
    ExprNode* left;
    Token* opToken; // ++ 或 --
    PostfixExpr(ExprNode* expr, Token* op) : left(expr), opToken(op) {}
    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    Type inferType(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~PostfixExpr();
};

// 三目条件表达式（如 a ? b : c）
class TernaryExpr : public ExprNode {
public:
    ExprNode* condition;
    ExprNode* thenExpr;
    ExprNode* elseExpr;
    TernaryExpr(ExprNode* cond, ExprNode* tExpr, ExprNode* eExpr)
            : condition(cond), thenExpr(tExpr), elseExpr(eExpr) {}
    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    Type inferType(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~TernaryExpr();
};

// 数组字面量表达式（如 {1, 2, 3}）
class ArrayLiteralExpr : public ExprNode {
public:
    std::vector<ExprNode*> elements;  // 数组元素列表

    explicit ArrayLiteralExpr(const std::vector<ExprNode*>& elems)
            : elements(elems) {}

    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    Type inferType(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~ArrayLiteralExpr();
};

// new 对象表达式
class NewExpr : public ExprNode {
public:
    mutable ObjectDeclaration* cls = 0;
    mutable FunctionDeclaration* ctor = 0;    // 没有声明构造函数时为空
    Token* constructorName;
    std::vector<ExprNode*> arguments;

    NewExpr(Token* name, const std::vector<ExprNode*> args)
            : constructorName(name), arguments(args) {}
    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    Type inferType(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~NewExpr();
};

// 类型转换表达式 (Type)expr
class TypeCastExpr : public ExprNode {
public:
    Token* typeToken;
    ExprNode* expr;
    TypeCastExpr(Token* type, ExprNode* e) : typeToken(type), expr(e) {}
    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    Type inferType(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~TypeCastExpr();
};


// 表达式语句（如 a = 1; 3 +2;）等
class ExpressionStatement : public ExprNode {
public:
    ExprNode* expr;
    explicit ExpressionStatement(ExprNode* expr) : expr(expr) {}
    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    Type inferType(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~ExpressionStatement();
};


// 类成员的访问级别；缺省为 private。
enum class Access { Public, Protected, Private };

// 变量声明中的单个声明符（如 a[10] 或 matrix[3][4]）。
// dimensions 的每个元素对应一维：数字字面量是声明的初始容量，空指针表示省略(默认 32)。
class VarDeclarator : public ExprNode {
public:
    enum class Storage { Unresolved, Local, Global, Field, StaticField };
    Access access = Access::Private;        // 类成员的访问级别
    mutable Storage storage = Storage::Unresolved;
    mutable ObjectDeclaration* owner = 0;   // Field / StaticField 所属的类
    Token* name;                // 变量名
    Token* type;                // 变量类型
    std::vector<ExprNode*> dimensions; // 数组维度
    ExprNode* initExpr = 0;     // 初始化表达式
    bool isPublic = false;      // 顶层全局变量是否 public
    bool isStatic = false;      // 类静态字段
    bool isConst = false;       // const 变量：必须有初始值，之后不能再被赋值
    std::string module;         // 所属模块；入口文件为空

    // 修改构造函数
    VarDeclarator(Token* type, Token* name,
                  const std::vector<ExprNode*>& dims = {},
                  ExprNode* init = 0)
            : type(type), name(name), dimensions(dims), initExpr(init) {}

    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    Type inferType(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~VarDeclarator();
};

class BlockExprNode : public ExprNode {
public:
    BlockExprNode* parent = 0; // 父级模块
    std::map<std::string, VarDeclarator*> varTable; // 变量表
    std::vector<ExprNode*> body;

    virtual std::string toString() const = 0;
    // 语义分析时的助手函数
    virtual Type inferType(Parser* p, BlockExprNode* b) const = 0;
    virtual bool semanticAnalysis(Parser* p, BlockExprNode* b) const = 0;

    int pushVariable(Token* name, VarDeclarator* v, Lexer* l);
};

// 块语句（如 { a = 1; b = 2; }）
class BlockStatement : public BlockExprNode {
public:
    BlockStatement(BlockExprNode* p) {
        this->parent = p;
    }
    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    Type inferType(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~BlockStatement();
};

// 空语句（单独的 ;）
class EmptyStatement : public ExprNode {
public:
    std::string toString() const override {
        return ";";
    }
    std::string toJsonString(int indent = 0) const override {
        return std::string(indent, ' ') + ";";
    }

    Type inferType(Parser* p, BlockExprNode* b) const override {
        return Type::none();
    }
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override {
        return true;
    }
};

// 函数声明语句
class FunctionDeclaration : public BlockExprNode {
public:
    Token* returnType;            // 返回类型
    Token* name;                  // 函数名
    bool isStatic = false;
    mutable ObjectDeclaration* owner = 0;   // 方法所属的类，自由函数为空
    bool isBuiltin = false;                 // 编译器内建函数(无函数体)
    const char* intrinsic = nullptr;        // 内部函数：对应的运行时符号，只允许标准库调用
    bool cancellable = false;               // 内部函数在等待期间可能被取消
    bool isPublic = false;                  // 顶层声明是否 public(决定能否被 import)
    Access access = Access::Private;        // 类成员方法的访问级别
    std::string module;                     // 所属模块；入口文件为空，决定符号名前缀
    std::map<std::string, Token*> params; // 参数列表
    std::vector<std::pair<std::string, Token*>> paramOrder;
    std::vector<int> paramDims;             // 与 paramOrder 对应的数组维数
    int returnDims = 0;                     // 返回类型的数组维数
    bool isConstructor = false;             // 与类同名、不写返回类型的构造函数
    Token* baseInitType = nullptr;          // `: Base(args)` 里的直接基类；省略则为空
    std::vector<ExprNode*> baseInitArgs;
    mutable FunctionDeclaration* baseCtor = nullptr;

    Type paramType(size_t index) const;     // 第 index 个参数的完整类型
    Type resultType() const;                // 返回类型

    FunctionDeclaration(BlockExprNode* p, Token* retType, Token* id, bool stat = false) {
        parent = p; returnType = retType; name = id; isStatic = stat;
    }
    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    Type inferType(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~FunctionDeclaration();
};

// Return语句节点
class ReturnStatement : public ExprNode {
public:
    ExprNode* value;    // 返回值表达式（可为空）

    ReturnStatement(ExprNode* val = 0)
            : value(val) {}
    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    Type inferType(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~ReturnStatement();
};

// 类声明语句
class ObjectDeclaration : public BlockExprNode {
public:
    Token* name;                 // 类名称
    Token* extends;              // 继承类
    bool isPublic = false;       // 是否 public(决定能否被 import)
    bool isStd = false;          // 是否声明在标准库模块中
    bool isBuiltinClass = false; // 是否编译器预置异常类
    std::string module;          // 所属模块名
    std::vector<FunctionDeclaration*> ctors;   // 全部构造方法(可重载)，按声明顺序
    mutable FunctionDeclaration* implicitBaseCtor = nullptr; // 本类没有构造函数时，要调用的基类无参构造

    ObjectDeclaration(Token* id, Token* extends)
            : name(id), extends(extends) { parent = 0; }
    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    Type inferType(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~ObjectDeclaration();
};

// 添加IF语句
class IfStatement : public ExprNode {
public:
    ExprNode* condition;
    BlockStatement* thenBranch;
    BlockStatement* elseBranch;

    IfStatement(ExprNode* cond, BlockStatement* then, BlockStatement* els = 0)
            : condition(cond), thenBranch(then), elseBranch(els) {}

    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    Type inferType(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~IfStatement();
};

struct SwitchMatch {
    Token* token = nullptr;
    ExprNode* low = nullptr;
    ExprNode* high = nullptr;
    std::string unicode;
    // Semantic-normalized disjoint numeric intervals (raw 64-bit endpoint bits).
    mutable std::vector<std::pair<uint64_t, uint64_t>> ranges;
    mutable std::string stringValue;
};
struct SwitchCase {
    Token* token = nullptr;
    bool isDefault = false;
    std::vector<SwitchMatch> matches;
    BlockStatement* body = nullptr;
};
class SwitchStatement : public ExprNode {
public:
    Token* token;
    ExprNode* value;
    std::vector<SwitchCase> cases;
    mutable bool exhaustive = false;
    SwitchStatement(Token* t, ExprNode* v) : token(t), value(v) {}
    ~SwitchStatement();
    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;
    Type inferType(Parser*, BlockExprNode*) const override;
    bool semanticAnalysis(Parser*, BlockExprNode*) const override;
};

// while语句
class WhileStatement : public ExprNode {
public:
    ExprNode* condition;
    BlockStatement* body;

    WhileStatement(ExprNode* cond, BlockStatement* b)
            : condition(cond), body(b) {}

    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    Type inferType(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~WhileStatement();
};

// do ... while 语句。
class DoWhileStatement : public ExprNode {
public:
    ExprNode* condition;
    BlockStatement* body;

    DoWhileStatement(BlockStatement* b, ExprNode* cond)
            : condition(cond), body(b) {}

    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    Type inferType(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~DoWhileStatement();
};

// for 语句。四种形式：
//   三段式  for (init; cond; update) {}   条件式  for (cond) {}
//   无条件  for {}                        范围    for (Type v : array) {}
class ForStatement : public ExprNode {
public:
    BlockStatement* scope;               // 循环作用域，保存 init 声明的变量
    std::vector<ExprNode*> init;         // VarDeclarator 或表达式
    ExprNode* condition = 0;
    std::vector<ExprNode*> update;
    BlockStatement* body = 0;

    bool isRange = false;
    Token* rangeType = 0;
    Token* rangeName = 0;
    ExprNode* rangeExpr = 0;
    VarDeclarator* rangeVar = 0;

    explicit ForStatement(BlockStatement* s) : scope(s) {}

    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    Type inferType(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~ForStatement();
};

// break / continue 跳转语句
class JumpStatement : public ExprNode {
public:
    Token* token;     // BREAK 或 CONTINUE
    explicit JumpStatement(Token* t) : token(t) {}
    bool isBreak() const;

    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    Type inferType(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
};

// throw 表达式; 语句。value 为空表示 `throw;`，重新抛出当前 catch 捕获的异常。
class ThrowStatement : public ExprNode {
public:
    Token* token;
    ExprNode* value;
    ThrowStatement(Token* t, ExprNode* v) : token(t), value(v) {}

    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    Type inferType(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~ThrowStatement();
};

// defer 语句：在所属块退出时执行。单条语句也包装成块。
class DeferStatement : public ExprNode {
public:
    Token* token;
    BlockStatement* body;
    DeferStatement(Token* t, BlockStatement* b) : token(t), body(b) {}

    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    Type inferType(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~DeferStatement();
};

struct CatchClause {
    Token* type = 0;               // 捕获的异常类
    Token* name = 0;               // 绑定变量名
    BlockStatement* scope = 0;     // 保存绑定变量的作用域
    BlockStatement* body = 0;      // 处理块(父级是 scope)
    VarDeclarator* var = 0;
};

class TryStatement : public ExprNode {
public:
    Token* token;
    BlockStatement* body = 0;
    std::vector<CatchClause> catches;
    explicit TryStatement(Token* t) : token(t) {}

    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    Type inferType(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~TryStatement();
};

// go 调用; —— 启动协程，不等待结果。
class GoStatement : public ExprNode {
public:
    Token* token;
    ExprNode* call;   // 调用表达式 CallExpr
    GoStatement(Token* t, ExprNode* c) : token(t), call(c) {}

    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    Type inferType(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~GoStatement();
};

// await 调用 —— 在新协程中执行调用并等待结果，类型是被调用函数的返回类型。
class AwaitExpr : public ExprNode {
public:
    Token* token;
    ExprNode* call;   // 调用表达式 CallExpr
    AwaitExpr(Token* t, ExprNode* c) : token(t), call(c) {}

    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    Type inferType(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~AwaitExpr();
};

struct AwaitEntry {
    Token* targetToken = 0;         // 可选：接收结果的简单变量标识符
    VariableExpr* target = 0;       // 接收变量的 AST 节点(供绑定与类型检查)
    Token* goToken = 0;
    ExprNode* call = 0;             // 调用表达式 CallExpr
};

// await [ ( canceller ) ] { entry* } —— 结构化并发调用清单语句。
class AwaitGroupStatement : public ExprNode {
public:
    Token* token;
    ExprNode* canceller = 0;
    std::vector<AwaitEntry> entries;
    explicit AwaitGroupStatement(Token* t) : token(t) {}

    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    Type inferType(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~AwaitGroupStatement();
};

// atomic ( target1, target2, ... ) { ... } —— 多目标原子区域语句。
class AtomicStatement : public ExprNode {
public:
    Token* token;
    std::vector<ExprNode*> targets;
    BlockStatement* body = 0;
    explicit AtomicStatement(Token* t) : token(t) {}

    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    Type inferType(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~AtomicStatement();
};

#endif // 结束条件编译：parse__ExprNode_h。
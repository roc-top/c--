#ifndef parse__ExprNode_h
#define parse__ExprNode_h

#include <vector>
#include <string>
#include <map>
#include "../lexer/TokEnum.h"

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
    virtual TokEnum getVarTypeLevel(Parser* p, BlockExprNode* b) const = 0;
    virtual bool semanticAnalysis(Parser* p, BlockExprNode* b) const = 0;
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

    TokEnum getVarTypeLevel(Parser* p, BlockExprNode* b) const override;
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

    TokEnum getVarTypeLevel(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~LiteralExpr();
};

// 变量表达式（标识符）
class VariableExpr : public ExprNode {
public:
    Token* token;
    explicit VariableExpr(Token* token) : token(token) {}
    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    TokEnum getVarTypeLevel(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~VariableExpr();
};

// 二元运算表达式（如 a + b）
class BinaryExpr : public ExprNode {
public:
    Token* opToken;
    ExprNode* left;
    ExprNode* right;
    BinaryExpr(Token* op, ExprNode* l, ExprNode* r)
            : opToken(op), left(l), right(r) {}
    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    TokEnum getVarTypeLevel(Parser* p, BlockExprNode* b) const override;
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

    TokEnum getVarTypeLevel(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~UnaryExpr();
};

// 函数调用表达式（如 foo(1, 2)）
class CallExpr : public ExprNode {
public:
    ExprNode* callee;
    Token* parenToken;
    std::vector<ExprNode*> arguments;
    CallExpr(ExprNode* callee, Token* paren, std::vector<ExprNode*> args)
            : callee(callee), parenToken(paren), arguments(std::move(args)) {}
    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    TokEnum getVarTypeLevel(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~CallExpr();
};

// 数组下标访问表达式（如 arr[5]）
class ArrayAccessExpr : public ExprNode {
public:
    ExprNode* array;
    ExprNode* index;
    ArrayAccessExpr(ExprNode* arr, ExprNode* idx)
            : array(arr), index(idx) {}
    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    TokEnum getVarTypeLevel(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~ArrayAccessExpr();
};

// 成员访问表达式（如 obj.member 或 ptr->member）
class MemberAccessExpr : public ExprNode {
public:
    ExprNode* object;
    Token* opToken;  // . 或 ->
    Token* memberName;
    MemberAccessExpr(ExprNode* obj, Token* op, Token* member)
            : object(obj), opToken(op), memberName(member) {}
    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    TokEnum getVarTypeLevel(Parser* p, BlockExprNode* b) const override;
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

    TokEnum getVarTypeLevel(Parser* p, BlockExprNode* b) const override;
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

    TokEnum getVarTypeLevel(Parser* p, BlockExprNode* b) const override;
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

    TokEnum getVarTypeLevel(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~ArrayLiteralExpr();
};

// new object
class NewExpr : public ExprNode {
public:
    Token* constructorName;
    std::vector<ExprNode*> arguments;

    NewExpr(Token* name, const std::vector<ExprNode*> args)
            : constructorName(name), arguments(args) {}
    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    TokEnum getVarTypeLevel(Parser* p, BlockExprNode* b) const override;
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

    TokEnum getVarTypeLevel(Parser* p, BlockExprNode* b) const override;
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

    TokEnum getVarTypeLevel(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~ExpressionStatement();
};


// 变量声明中的单个声明符（如 a[10] 或 matrix[3][4]）
class VarDeclarator : public ExprNode {
public:
    Token* name;                // 变量名
    Token* type;                // 变量类型
    std::vector<ExprNode*> dimensions; // 数组维度
    ExprNode* initExpr = 0;     // 初始化表达式

    // 修改构造函数
    VarDeclarator(Token* type, Token* name,
                  const std::vector<ExprNode*>& dims = {},
                  ExprNode* init = 0)
            : type(type), name(name), dimensions(dims), initExpr(init) {}

    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    TokEnum getVarTypeLevel(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~VarDeclarator();
};

class BlockExprNode : public ExprNode {
public:
    BlockExprNode* parent; // 父级模块
    std::map<std::string, VarDeclarator*> varTable; // 变量表
    std::vector<ExprNode*> body;

    virtual std::string toString() const = 0;
    // 语义分析时的助手函数
    virtual TokEnum getVarTypeLevel(Parser* p, BlockExprNode* b) const = 0;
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

    TokEnum getVarTypeLevel(Parser* p, BlockExprNode* b) const override;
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

    TokEnum getVarTypeLevel(Parser* p, BlockExprNode* b) const override {
        return TokEnum::RESERVED;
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
    std::map<std::string, Token*> params; // 参数列表

    FunctionDeclaration(BlockExprNode* p, Token* retType, Token* id) {
        parent = p; returnType = retType; name = id;
    }
    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    TokEnum getVarTypeLevel(Parser* p, BlockExprNode* b) const override;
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

    TokEnum getVarTypeLevel(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~ReturnStatement();
};

// 类声明语句
class ObjectDeclaration : public BlockExprNode {
public:
    Token* name;                 // 类名称
    Token* extends;              // 继承类

    ObjectDeclaration(Token* id, Token* extends)
            : name(id), extends(extends){}
    std::string toString() const override;
    std::string toJsonString(int indent = 0) const override;

    TokEnum getVarTypeLevel(Parser* p, BlockExprNode* b) const override;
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

    TokEnum getVarTypeLevel(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~IfStatement();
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

    TokEnum getVarTypeLevel(Parser* p, BlockExprNode* b) const override;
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

    TokEnum getVarTypeLevel(Parser* p, BlockExprNode* b) const override;
    bool semanticAnalysis(Parser* p, BlockExprNode* b) const override;
    ~DoWhileStatement();
};

#endif // parse__ExprNode_h
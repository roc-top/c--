#ifndef parse__ExprNode_h
#define parse__ExprNode_h

#include <vector>
#include <string>
#include <map>

class Lexer;
class Token;

// 基础表达式。
class ExprNode {
public:
    virtual ~ExprNode() = default;
    // 助手函数，将当前类格式化为字符串。
    virtual std::string toString() const = 0;
    // 语义分析器，

    // 语义分析时的助手函数
    int getVarTypeLevel(){
        return 0;
    }
    virtual bool semanticAnalysis() const = 0;
};


// 字面量表达式（整数、浮点数、字符串等）
class LiteralExpr : public ExprNode {
public:
    Token* token;
    explicit LiteralExpr(Token* token) : token(token) {}
    std::string toString() const override;
    bool semanticAnalysis() const override;
    ~LiteralExpr();
};

// 变量表达式（标识符）
class VariableExpr : public ExprNode {
public:
    Token* token;
    explicit VariableExpr(Token* token) : token(token) {}
    std::string toString() const override;
    bool semanticAnalysis() const override;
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
    bool semanticAnalysis() const override;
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
    bool semanticAnalysis() const override;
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
    bool semanticAnalysis() const override;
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
    bool semanticAnalysis() const override;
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
    bool semanticAnalysis() const override;
    ~MemberAccessExpr();
};

// 后缀自增/自减表达式（如 a++、b--）
class PostfixExpr : public ExprNode {
public:
    ExprNode* left;
    Token* opToken; // ++ 或 --
    PostfixExpr(ExprNode* expr, Token* op) : left(expr), opToken(op) {}
    std::string toString() const override;
    bool semanticAnalysis() const override;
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
    bool semanticAnalysis() const override;
    ~TernaryExpr();
};

// 数组字面量表达式（如 {1, 2, 3}）
class ArrayLiteralExpr : public ExprNode {
public:
    std::vector<ExprNode*> elements;  // 数组元素列表

    explicit ArrayLiteralExpr(const std::vector<ExprNode*>& elems)
            : elements(elems) {}

    std::string toString() const override;
    bool semanticAnalysis() const override;
    // 内存管理：释放所有子表达式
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
    bool semanticAnalysis() const override;

    ~NewExpr();
};

// 类型转换表达式 (Type)expr
class TypeCastExpr : public ExprNode {
public:
    Token* typeToken;
    ExprNode* expr;
    TypeCastExpr(Token* type, ExprNode* e) : typeToken(type), expr(e) {}
    std::string toString() const override;
    bool semanticAnalysis() const override;
    ~TypeCastExpr();
};


// 表达式语句（如 a = 1;）
class ExpressionStatement : public ExprNode {
public:
    ExprNode* expr;
    explicit ExpressionStatement(ExprNode* expr) : expr(expr) {}
    std::string toString() const override;
    bool semanticAnalysis() const override;
    ~ExpressionStatement();
};


// 变量声明中的单个声明符（如 a[10] 或 matrix[3][4]）
class VarDeclarator {
public:
    Token* name;                // 变量名
    std::vector<ExprNode*> dimensions; // 数组维度
    ExprNode* initExpr = nullptr; // 新增：初始化表达式

    // 修改构造函数
    VarDeclarator(Token* name,
                  const std::vector<ExprNode*>& dims = {},
                  ExprNode* init = nullptr)
            : name(name), dimensions(dims), initExpr(init) {}

    std::string toString() const;

    ~VarDeclarator();
};

// 变量声明语句（如 int a, b; 或 float x = 5; int a[10], b[2][3];）
class VarDeclStatement : public ExprNode {
public:
    Token* type;                   // 变量类型
    std::vector<VarDeclarator*> declarators; // 声明符列表

    VarDeclStatement(Token* type, const std::vector<VarDeclarator*>& decls)
            : type(type), declarators(decls) {}

    std::string toString() const override;
    bool semanticAnalysis() const override;
    ~VarDeclStatement();
};

// 块语句（如 { a = 1; b = 2; }）
class BlockStatement : public ExprNode {
public:
    BlockStatement* parent;
    std::map<std::string, VarDeclarator*> variables;
    std::vector<ExprNode*> statements;

    explicit BlockStatement(BlockStatement* p) : parent(p) {}
    explicit BlockStatement(std::vector<ExprNode*> stmts, BlockStatement* p)
            : statements(std::move(stmts)), parent(p) {}
    std::string toString() const override;
    bool semanticAnalysis() const override;
    ~BlockStatement();

    int pushVariable(Token* name, VarDeclarator* v, Lexer* l);
};

// 空语句（单独的 ;）
class EmptyStatement : public ExprNode {
public:
    std::string toString() const override {
        return ";";
    }
    bool semanticAnalysis() const override {
        return true;
    }
};

// 函数参数节点
class FunctionParam {
public:
    Token* type;       // 参数类型
    Token* name;        // 参数名
    ExprNode* defaultValue = nullptr; // 默认值（可选）

    FunctionParam(Token* t, Token* id, ExprNode* def = nullptr)
            : type(t), name(id), defaultValue(def) {}

    std::string toString() const;

    ~FunctionParam();
};

// 函数声明语句
class FunctionDeclaration : public ExprNode {
public:
    Token* returnType;          // 返回类型
    Token* name;                 // 函数名
    std::vector<FunctionParam> params; // 参数列表
    BlockStatement* body;        // 函数体

    FunctionDeclaration(Token* retType, Token* id,
                        std::vector<FunctionParam> paramsList,
                        BlockStatement* bodyStmt)
            : returnType(retType), name(id),
              params(std::move(paramsList)), body(bodyStmt) {}

    std::string toString() const override;
    bool semanticAnalysis() const override;

    ~FunctionDeclaration();
};

// Return语句节点
class ReturnStatement : public ExprNode {
public:
    ExprNode* value;    // 返回值表达式（可为空）

    ReturnStatement(ExprNode* val = nullptr)
            : value(val) {}

    std::string toString() const override;
    bool semanticAnalysis() const override;

    ~ReturnStatement();
};

// 类声明语句
class ObjectDeclaration : public ExprNode {
public:
    Token* name;                // 类名称
    Token* extends;             // 继承类
    std::vector<ExprNode*> body;

    ObjectDeclaration(Token* id, Token* extends)
            : name(id), extends(extends){}

    std::string toString() const override;
    bool semanticAnalysis() const override;

    ~ObjectDeclaration();
};

// 添加IF语句
class IfStatement : public ExprNode {
public:
    ExprNode* condition;
    ExprNode* thenBranch;
    ExprNode* elseBranch;

    IfStatement(ExprNode* cond, ExprNode* then, ExprNode* els = nullptr)
            : condition(cond), thenBranch(then), elseBranch(els) {}

    std::string toString() const override;
    bool semanticAnalysis() const override;

    // 内存管理：释放表达式
    ~IfStatement();
};

// while语句
class WhileStatement : public ExprNode {
public:
    ExprNode* condition;
    ExprNode* body;

    WhileStatement(ExprNode* cond, ExprNode* b)
            : condition(cond), body(b) {}

    std::string toString() const override;
    bool semanticAnalysis() const override;

    // 内存管理：释放表达式
    ~WhileStatement();
};

// do ... while 语句。
class DoWhileStatement : public ExprNode {
public:
    ExprNode* body;
    ExprNode* condition;
    DoWhileStatement(ExprNode* b, ExprNode* c) : body(b), condition(c) {}

    std::string toString() const override;
    bool semanticAnalysis() const override;

    ~DoWhileStatement();
};

#endif // parse__ExprNode_h
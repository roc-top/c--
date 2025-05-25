// StatementNode.h
#ifndef lexer__StatementNode_h
#define lexer__StatementNode_h

#include "ExprNode.h"
#include <vector>
#include <string>
#include "../exception/ParseException.h"

// 语句基类
class StatementNode {
public:
    virtual ~StatementNode() = default;
    virtual std::string toString() const = 0;
};

// 表达式语句（如 a = 1;）
class ExpressionStatement : public StatementNode {
public:
    ExprNode* expr;
    explicit ExpressionStatement(ExprNode* expr) : expr(expr) {}
    std::string toString() const override {
        return expr->toString() + ";";
    }
    ~ExpressionStatement(){
        delete expr;
    }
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

    std::string toString() const {
        std::string dimStr;
        for (const auto& dim : dimensions) {
            dimStr += "[" + dim->toString() + "]";
        }
        std::string initStr = initExpr ? " = " + initExpr->toString() : "";
        return name->value + dimStr + initStr; // 包含初始化信息
    }

    ~VarDeclarator() {
        for (auto dim : dimensions) delete dim;
        delete initExpr; // 释放初始化表达式内存
    }
};

// 变量声明语句（如 int a, b; 或 float x = 5; int a[10], b[2][3];）
class VarDeclStatement : public StatementNode {
public:
    Token* type;                   // 变量类型
    std::vector<VarDeclarator*> declarators; // 声明符列表

    VarDeclStatement(Token* type, const std::vector<VarDeclarator*>& decls)
            : type(type), declarators(decls) {}

    std::string toString() const override {
        std::string declStr;
        for (const auto& decl : declarators) {
            declStr += decl->toString() + ", ";
        }
        if (!declarators.empty()) declStr = declStr.substr(0, declStr.size() - 2);
        return "VarDecl(" + type->value + " " + declStr + ");";
    }
    ~VarDeclStatement(){
        for (auto d : declarators) delete d;
    }
};

class FunctionDeclaration;
// 块语句（如 { a = 1; b = 2; }）
class BlockStatement : public StatementNode {
public:
    BlockStatement* parent;
    std::map<std::string, VarDeclarator*> variables;

    std::vector<StatementNode*> statements;
    explicit BlockStatement(BlockStatement* p) : parent(p) {}
    explicit BlockStatement(std::vector<StatementNode*> stmts, BlockStatement* p)
            : statements(std::move(stmts)), parent(p) {}
    std::string toString() const override {
        std::string result = "{\n";
        for (const auto& stmt : statements) {
            result += "  " + stmt->toString() + "\n";
        }
        result += "}";
        return result;
    }
    int pushVariable(Token* name, VarDeclarator* v, Lexer* l){
        std::string vName = name->value;
        if(variables[vName]){
            throw ParseException(l, name, "Repeatedly declaring variables " + vName);
        }
        variables[vName] = v;
        return 0;
    }
    ~BlockStatement(){
        delete parent;
        for (auto d : variables) delete d.second;
        for (auto d : statements) delete d;
    }
};

// 空语句（单独的 ;）
class EmptyStatement : public StatementNode {
public:
    std::string toString() const override {
        return ";";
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

    std::string toString() const {
        std::string defStr = defaultValue ? " = " + defaultValue->toString() : "";
        return type->value + " " + name->value + defStr;
    }

    ~FunctionParam() { delete defaultValue; }
};

// 函数声明语句
class FunctionDeclaration : public StatementNode {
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

    std::string toString() const override {
        std::string paramStr;
        for (const auto& param : params) {
            paramStr += param.toString() + ", ";
        }
        if (!params.empty()) paramStr = paramStr.substr(0, paramStr.size()-2);

        return "FunctionDeclaration: " + returnType->value + " " + name->value
               + "(" + paramStr + ") " + body->toString();
    }

    ~FunctionDeclaration() { delete body; }
};

// Return语句节点
class ReturnStatement : public StatementNode {
public:
    ExprNode* value;    // 返回值表达式（可为空）

    ReturnStatement(ExprNode* val = nullptr)
            : value(val) {}

    std::string toString() const override {
        return "return" + (value ? " " + value->toString() : "") + ";";
    }

    // 内存管理：释放表达式
    ~ReturnStatement() { delete value; }
};

// 类声明语句
class ObjectDeclaration : public StatementNode {
public:
    Token* name;                // 类名称
    Token* extends;             // 继承类
    std::vector<StatementNode*> body;

    ObjectDeclaration(Token* id, Token* extends)
            : name(id), extends(extends){}

    std::string toString() const override {
        std::string bodyStr;
        for (const auto& b : body) {
            bodyStr += b->toString() + "\n";
        }
        return "ObjectDeclaration: " + name->value + " : " + (extends ? extends->value : "none ")
               + "{\n" + bodyStr + "\n}\n";
    }

    ~ObjectDeclaration() {
        for (auto d : body) delete d;
    }
};

// 添加IF语句
class IfStatement : public StatementNode {
public:
    ExprNode* condition;
    StatementNode* thenBranch;
    StatementNode* elseBranch;

    IfStatement(ExprNode* cond, StatementNode* then, StatementNode* els = nullptr)
            : condition(cond), thenBranch(then), elseBranch(els) {}

    std::string toString() const override {
        return "if (" + condition->toString() + ")" + thenBranch->toString() + (elseBranch ? (" else " + elseBranch->toString()) : "");
    }

    // 内存管理：释放表达式
    ~IfStatement() {
        delete condition;
        delete thenBranch;
        delete elseBranch;
    }
};

// 添加while语句
class WhileStatement : public StatementNode {
public:
    ExprNode* condition;
    StatementNode* body;

    WhileStatement(ExprNode* cond, StatementNode* b)
            : condition(cond), body(b) {}

    std::string toString() const override {
        return "while (" + condition->toString() + ")" + body->toString();
    }

    // 内存管理：释放表达式
    ~WhileStatement() {
        delete condition;
        delete body;
    }
};

class DoWhileStatement : public StatementNode {
public:
    StatementNode* body;
    ExprNode* condition;
    DoWhileStatement(StatementNode* b, ExprNode* c) : body(b), condition(c) {}

    std::string toString() const override {
        return "do " + body->toString() + " while " + condition->toString();
    }

    // 内存管理：释放表达式
    ~DoWhileStatement() {
        delete condition;
        delete body;
    }
};

#endif // lexer__StatementNode_h
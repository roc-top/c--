// ExprNode.h
#ifndef lexer__ExprNode_h
#define lexer__ExprNode_h

#include "Token.h"
#include <memory>
#include <vector>
#include <string>

// 表达式基类
class ExprNode {
public:
    virtual ~ExprNode() = default;
    virtual std::string toString() const = 0;
};

// 字面量表达式（整数、浮点数、字符串等）
class LiteralExpr : public ExprNode {
public:
    Token* token;
    explicit LiteralExpr(Token* token) : token(token) {}
    std::string toString() const override {
        return "Literal(" + token->value + ")";
    }
};

// 变量表达式（标识符）
class VariableExpr : public ExprNode {
public:
    Token* token;
    explicit VariableExpr(Token* token) : token(token) {}
    std::string toString() const override {
        return "Var(" + token->value + ")";
    }
};

// 二元运算表达式（如 a + b）
class BinaryExpr : public ExprNode {
public:
    Token* opToken;
    ExprNode* left;
    ExprNode* right;
    BinaryExpr(Token* op, ExprNode* l, ExprNode* r)
            : opToken(op), left(l), right(r) {}
    std::string toString() const override {
        return "Binary(" + left->toString() + " " + opToken->value + " " + right->toString() + ")";
    }
    ~BinaryExpr(){
        delete left;
        delete right;
    }
};

// 一元运算表达式（如 -x, !flag）
class UnaryExpr : public ExprNode {
public:
    Token* opToken;
    ExprNode* operand;
    UnaryExpr(Token* op, ExprNode* expr)
            : opToken(op), operand(expr) {}
    std::string toString() const override {
        return "Unary(" + opToken->value + operand->toString() + ")";
    }
    ~UnaryExpr(){
        delete operand;
    }
};

// 函数调用表达式（如 foo(1, 2)）
class CallExpr : public ExprNode {
public:
    ExprNode* callee;
    Token* parenToken;
    std::vector<ExprNode*> arguments;
    CallExpr(ExprNode* callee, Token* paren, std::vector<ExprNode*> args)
            : callee(callee), parenToken(paren), arguments(std::move(args)) {}
    std::string toString() const override {
        std::string argsStr;
        for (const auto& arg : arguments) {
            argsStr += arg->toString() + ", ";
        }
        if (!arguments.empty()) argsStr = argsStr.substr(0, argsStr.size() - 2);
        return "Call(" + callee->toString() + "(" + argsStr + "))";
    }
    ~CallExpr(){
        delete callee;
        for (const auto& arg : arguments) {
            delete arg;
        }
    }
};

// 数组下标访问表达式（如 arr[5]）
class ArrayAccessExpr : public ExprNode {
public:
    ExprNode* array;
    ExprNode* index;
    ArrayAccessExpr(ExprNode* arr, ExprNode* idx)
            : array(arr), index(idx) {}
    std::string toString() const override {
        return "ArrayAccess(" + array->toString() + "[" + index->toString() + "])";
    }
    ~ArrayAccessExpr(){
        delete array;
        delete index;
    }
};

// 成员访问表达式（如 obj.member 或 ptr->member）
class MemberAccessExpr : public ExprNode {
public:
    ExprNode* object;
    Token* opToken;  // . 或 ->
    Token* memberName;
    MemberAccessExpr(ExprNode* obj, Token* op, Token* member)
            : object(obj), opToken(op), memberName(member) {}
    std::string toString() const override {
        return "MemberAccess(" + object->toString() + opToken->value + memberName->value + ")";
    }
    ~MemberAccessExpr(){
        delete object;
    }
};

// 后缀自增/自减表达式（如 a++、b--）
class PostfixExpr : public ExprNode {
public:
    ExprNode* left;
    Token* opToken; // ++ 或 --
    PostfixExpr(ExprNode* expr, Token* op) : left(expr), opToken(op) {}
    std::string toString() const override {
        return "Postfix(" + left->toString() + opToken->value + ")";
    }
    ~PostfixExpr(){
        delete left;
    }
};

// 三目条件表达式（如 a ? b : c）
class TernaryExpr : public ExprNode {
public:
    ExprNode* condition;
    ExprNode* thenExpr;
    ExprNode* elseExpr;
    TernaryExpr(ExprNode* cond, ExprNode* tExpr, ExprNode* eExpr)
            : condition(cond), thenExpr(tExpr), elseExpr(eExpr) {}
    std::string toString() const override {
        return "Ternary(" + condition->toString() + " ? "
               + thenExpr->toString() + " : " + elseExpr->toString() + ")";
    }
    ~TernaryExpr(){
        delete condition;
        delete thenExpr;
        delete elseExpr;
    }
};

// 数组字面量表达式（如 {1, 2, 3}）
class ArrayLiteralExpr : public ExprNode {
public:
    std::vector<ExprNode*> elements;  // 数组元素列表

    explicit ArrayLiteralExpr(const std::vector<ExprNode*>& elems)
            : elements(elems) {}

    std::string toString() const override {
        std::string elemStr;
        for (const auto& elem : elements) {
            elemStr += elem->toString() + ", ";
        }
        if (!elements.empty()) elemStr = elemStr.substr(0, elemStr.size() - 2);
        return "ArrayLiteral{" + elemStr + "}";
    }
    // 内存管理：释放所有子表达式
    ~ArrayLiteralExpr() {
        for (auto elem : elements) {
            delete elem;
        }
    }
};

class NewExpr : public ExprNode {
public:
    Token* constructorName;
    std::vector<ExprNode*> arguments;

    NewExpr(Token* name, const std::vector<ExprNode*> args)
            : constructorName(name), arguments(args) {}

    std::string toString() const override {
        std::string elemStr;
        for (const auto& elem : arguments) {
            elemStr += elem->toString() + ", ";
        }
        if (!arguments.empty()) elemStr = elemStr.substr(0, elemStr.size() - 2);
        return "NewExpr (" + elemStr + ")";
    }
    // 内存管理：释放所有子表达式
    ~NewExpr() {
        for (auto elem : arguments) {
            delete elem;
        }
    }
};

// 类型转换表达式 (Type)expr
class TypeCastExpr : public ExprNode {
public:
    Token* typeToken;
    ExprNode* expr;
    TypeCastExpr(Token* type, ExprNode* e) : typeToken(type), expr(e) {}
    std::string toString() const override {
        return "Cast<" + typeToken->value + ">(" + expr->toString() + ")";
    }
    ~TypeCastExpr(){
        delete expr;
    }
};

#endif // lexer__ExprNode_h

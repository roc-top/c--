#include "./ExprNode.h"
#include "../lexer/Token.h"
#include "../lexer/Lexer.h"
#include "../parse/Parser.h"
#include "../exception/ParseException.h"

/**
 * 整个文件分两部分，上半部分只是用来管理每个Expr基本信息的，
 * 下半部分代码在 src/parse/SemanticAnalysis.cpp 中。
 */

// 包引用
std::string ImportExpr::toString() const {
    return "ImportExpr()";
}
ImportExpr::~ImportExpr(){ }

std::string ImportExpr::toJsonString(int indent) const {
    std::string pad(indent, ' ');
    std::string padPlus(indent + JsonIdent, ' ');
    std::string padPlusPlus = pad + padPlus;

    std::string s;
    s += pad + "{\n";
    s += padPlus + "\"type\": \"Import\",\n";
    s += padPlus + "\"inProject\": " + std::string(inProject ? "true" : "false") + ",\n";
    s += padPlus + "\"importAll\": " + std::string(importAll ? "true" : "false") + ",\n";
    s += padPlus + "\"path\": [";

    for (size_t i = 0; i < path.size(); ++i) {
        s += "\"" + path[i]->value + "\"";
        if (i + 1 < path.size()) s += ", ";
    }

    s += "],\n";
    s += padPlus + "\"asName\": \"" + asName + "\",\n";
    s += padPlus + "\"symbolTable\": {";
    int cnt = 0;
    for (auto kv : symbolTable) {
        s += "\"" + kv.first + "\": \"" + kv.second + "\"";
        if (cnt + 1 < symbolTable.size()) (s += ", ");
        cnt++;
    }
    s += "}\n";
    s += pad + "}";
    return s;
}

// 字面量表达式（整数、浮点数、字符串等）
std::string LiteralExpr::toString() const {
    return "Literal(" + token->value + ")";
}
LiteralExpr::~LiteralExpr(){ }

std::string LiteralExpr::toJsonString(int indent) const {
    std::string pad = std::string(indent, ' ');
    std::string s = pad + "{\"type\": \"Literal\", \"value\": \"" + token->value + "\"}";
    return s;
}

// 变量表达式（标识符）
std::string VariableExpr::toString() const {
    return "Var(" + token->value + ")";
}
VariableExpr::~VariableExpr() { }

std::string VariableExpr::toJsonString(int indent) const {
    std::string pad = std::string(indent, ' ');
    std::string s = pad + "{\"type\": \"Variable\", \"name\": \"" + token->value + "\"}";
    return s;
}

// 二元运算表达式（如 a + b）
std::string BinaryExpr::toString() const {
    return "Binary(" + left->toString() + " " + opToken->value + " " + right->toString() + ")";
}
BinaryExpr::~BinaryExpr(){
    delete left;
    delete right;
}

std::string BinaryExpr::toJsonString(int indent) const {
    std::string pad(indent, ' ');
    std::string padPlus(indent + JsonIdent, ' ');
    std::string s;
    s += pad + "{\n";
    s += padPlus + "\"type\": \"Binary\",\n";
    s += padPlus + "\"op\": \"" + opToken->value + "\",\n";
    s += padPlus + "\"left\": \n" + left->toJsonString(indent + JsonIdent) + ",\n";
    s += padPlus + "\"right\": \n" + right->toJsonString(indent + JsonIdent) + "\n";
    s += pad + "}";
    return s;
}

// 一元运算表达式（如 -x, !flag）
std::string UnaryExpr::toString() const {
    return "Unary(" + opToken->value + operand->toString() + ")";
}
UnaryExpr::~UnaryExpr() { }

std::string UnaryExpr::toJsonString(int indent) const {
    std::string pad(indent, ' ');
    std::string padPlus(indent + JsonIdent, ' ');
    std::string s;
    s += pad + "{\n";
    s += padPlus + "\"type\": \"Unary\",\n";
    s += padPlus + "\"op\": \"" + opToken->value + "\",\n";
    s += padPlus + "\"operand\": \n" + operand->toJsonString(indent + JsonIdent) + "\n";
    s += pad + "}";
    return s;
}

// 函数调用表达式（如 foo(1, 2)）
std::string CallExpr::toString() const {
    std::string argsStr;
    for (const auto& arg : arguments) {
        argsStr += arg->toString() + ", ";
    }
    if (!arguments.empty()) argsStr = argsStr.substr(0, argsStr.size() - 2);
    return "Call(" + callee->toString() + "(" + argsStr + "))";
}
CallExpr::~CallExpr(){
    delete callee;
    for (const auto& arg : arguments) {
        delete arg;
    }
}

std::string CallExpr::toJsonString(int indent) const {
    std::string pad(indent, ' ');
    std::string padPlus(indent + JsonIdent, ' ');
    std::string s;
    s += pad + "{\n";
    s += padPlus + "\"type\": \"Call\",\n";
    s += padPlus + "\"callee\": \n" + callee->toJsonString(indent + JsonIdent) + ",\n";
    s += padPlus + "\"arguments\": [ \n";
    for (size_t i = 0; i < arguments.size(); ++i) {
        s += arguments[i]->toJsonString(indent + JsonIdent);
        if (i + 1 < arguments.size()) s += ",";
        s += "\n";
    }
    s += padPlus + "]\n";
    s += pad + "}";
    return s;
}

// 数组下标访问表达式（如 arr[5]）
std::string ArrayAccessExpr::toString() const {
    return "ArrayAccess(" + array->toString() + "[" + index->toString() + "])";
}
ArrayAccessExpr::~ArrayAccessExpr(){
    delete array;
    delete index;
}

std::string ArrayAccessExpr::toJsonString(int indent) const {
    std::string pad(indent, ' ');
    std::string padPlus(indent + JsonIdent, ' ');
    std::string s;
    s += pad + "{\n";
    s += padPlus + "\"type\": \"ArrayAccess\",\n";
    s += padPlus + "\"array\": \n" + array->toJsonString(indent + JsonIdent) + ",\n";
    s += padPlus + "\"index\": \n" + index->toJsonString(indent + JsonIdent) + "\n";
    s += pad + "}";
    return s;
}

// 成员访问表达式（如 obj.member 或 ptr->member）
std::string MemberAccessExpr::toString() const {
    return "MemberAccess(" + object->toString() + opToken->value + memberName->value + ")";
}
MemberAccessExpr::~MemberAccessExpr(){
    delete object;
}

std::string MemberAccessExpr::toJsonString(int indent) const {
    std::string pad(indent, ' ');
    std::string padPlus(indent + JsonIdent, ' ');
    std::string s;
    s += pad + "{\n";
    s += padPlus + "\"type\": \"MemberAccess\",\n";
    s += padPlus + "\"object\": \n" + object->toJsonString(indent + JsonIdent) + ",\n";
    s += padPlus + "\"member\": \"" + memberName->value + "\"\n";
    s += pad + "}";
    return s;
}

// 后缀自增/自减表达式（如 a++、b--）
std::string PostfixExpr::toString() const {
    return "Postfix(" + left->toString() + opToken->value + ")";
}
PostfixExpr::~PostfixExpr(){
    delete left;
}

std::string PostfixExpr::toJsonString(int indent) const {
    std::string pad(indent, ' ');
    std::string padPlus(indent + JsonIdent, ' ');
    std::string s;
    s += pad + "{\n";
    s += padPlus + "\"type\": \"Postfix\",\n";
    s += padPlus + "\"op\": \"" + opToken->value + "\",\n";
    s += padPlus + "\"left\": \n" + left->toJsonString(indent + JsonIdent) + "\n";
    s += pad + "}";
    return s;
}

// 三目条件表达式（如 a ? b : c）
std::string TernaryExpr::toString() const {
    return "Ternary(" + condition->toString() + " ? "
           + thenExpr->toString() + " : " + elseExpr->toString() + ")";
}
TernaryExpr::~TernaryExpr(){
    delete condition;
    delete thenExpr;
    delete elseExpr;
}

std::string TernaryExpr::toJsonString(int indent) const {
    std::string pad(indent, ' ');
    std::string padPlus(indent + JsonIdent, ' ');
    std::string s;
    s += pad + "{\n";
    s += padPlus + "\"type\": \"Ternary\",\n";
    s += padPlus + "\"condition\": \n" + condition->toJsonString(indent + JsonIdent) + ",\n";
    s += padPlus + "\"then\": \n" + thenExpr->toJsonString(indent + JsonIdent) + ",\n";
    s += padPlus + "\"else\": \n" + elseExpr->toJsonString(indent + JsonIdent) + "\n";
    s += pad + "}";
    return s;
}

// 数组字面量表达式（如 {1, 2, 3}）
std::string ArrayLiteralExpr::toString() const {
    std::string elemStr;
    for (const auto& elem : elements) {
        elemStr += elem->toString() + ", ";
    }
    if (!elements.empty()) elemStr = elemStr.substr(0, elemStr.size() - 2);
    return "ArrayLiteral{" + elemStr + "}";
}
ArrayLiteralExpr::~ArrayLiteralExpr() {
    for (auto elem : elements) {
        delete elem;
    }
}

std::string ArrayLiteralExpr::toJsonString(int indent) const {
    std::string pad(indent, ' ');
    std::string padPlus(indent + JsonIdent, ' ');
    std::string s;
    s += pad + "{\n";
    s += padPlus + "\"type\": \"ArrayLiteral\",\n";
    s += padPlus + "\"elements\": [\n";
    for (size_t i = 0; i < elements.size(); ++i) {
        s += elements[i]->toJsonString(indent + JsonIdent);
        if (i + 1 < elements.size()) s += ",";
        s += "\n";
    }
    s += padPlus + "]\n";
    s += pad + "}";
    return s;
}

// new Object
std::string NewExpr::toString() const {
    std::string elemStr;
    for (const auto& elem : arguments) {
        elemStr += elem->toString() + ", ";
    }
    if (!arguments.empty()) elemStr = elemStr.substr(0, elemStr.size() - 2);
    return "NewExpr (" + elemStr + ")";
}
NewExpr::~NewExpr() {
    for (auto elem : arguments) {
        delete elem;
    }
}

std::string NewExpr::toJsonString(int indent) const {
    std::string pad(indent, ' ');
    std::string padPlus(indent + JsonIdent, ' ');
    std::string s;
    s += pad + "{\n";
    s += padPlus + "\"type\": \"NewExpr\",\n";
    s += padPlus + "\"class\": \"" + constructorName->value + "\",\n";
    s += padPlus + "\"arguments\": [\n";
    for (size_t i = 0; i < arguments.size(); ++i) {
        s += arguments[i]->toJsonString(indent + JsonIdent);
        if (i + 1 < arguments.size()) s += ",";
        s += "\n";
    }
    s += padPlus + "]\n";
    s += pad + "}";
    return s;
}

// 类型转换表达式 (Type)expr
std::string TypeCastExpr::toString() const {
    return "Cast<" + typeToken->value + ">(" + expr->toString() + ")";
}
TypeCastExpr::~TypeCastExpr(){
    delete expr;
}

std::string TypeCastExpr::toJsonString(int indent) const {
    std::string pad(indent, ' ');
    std::string padPlus(indent + JsonIdent, ' ');
    std::string s;
    s += pad + "{\n";
    s += padPlus + "\"type\": \"TypeCast\",\n";
    s += padPlus + "\"castType\": \"" + typeToken->value + "\",\n";
    s += padPlus + "\"expr\": \n" + expr->toJsonString(indent + JsonIdent) + "\n";
    s += pad + "}";
    return s;
}

// 表达式语句（如 a = 1;）
std::string ExpressionStatement::toString() const {
    return expr->toString() + ";";
}
ExpressionStatement::~ExpressionStatement(){
    delete expr;
}

std::string ExpressionStatement::toJsonString(int indent) const {
    std::string pad(indent, ' ');
    std::string padPlus(indent + JsonIdent, ' ');
    std::string s;
    s += pad + "{\n";
    s += padPlus + "\"type\": \"ExpressionStatement\",\n";
    s += padPlus + "\"expr\": \n" + expr->toJsonString(indent + JsonIdent) + "\n";
    s += pad + "}";
    return s;
}

// 变量声明中的单个声明符（如 a[10] 或 matrix[3][4]）
std::string VarDeclarator::toString() const {
    std::string dimStr;
    for (const auto& dim : dimensions) {
        dimStr += "[" + dim->toString() + "]";
    }
    std::string initStr = initExpr ? " = " + initExpr->toString() : "";
    return "(" + type->value + ")" + name->value + dimStr + initStr;
}
VarDeclarator::~VarDeclarator() {
    for (auto dim : dimensions) delete dim;
    delete initExpr; // 释放初始化表达式内存
}

std::string VarDeclarator::toJsonString(int indent) const {
    std::string pad(indent, ' ');
    std::string padPlus(indent + JsonIdent, ' ');
    std::string s;
    s += pad + "{\n";
    s += padPlus + "\"type\": \"VarDeclarator\",\n";
    s += padPlus + "\"varType\": \"" + type->value + "\",\n";
    s += padPlus + "\"name\": \"" + name->value + "\",\n";
    s += padPlus + "\"dimensions\": [\n";
    for (size_t i = 0; i < dimensions.size(); ++i) {
        s += dimensions[i]->toJsonString(indent + JsonIdent);
        if (i + 1 < dimensions.size()) s += ",";
        s += "\n";
    }
    s += padPlus + "],\n";
    s += padPlus + "\"init\": \n";
    if (initExpr) s += initExpr->toJsonString(indent + JsonIdent);
    else s += padPlus + "null";
    s += "\n";
    s += pad + "}";
    return s;
}

int BlockExprNode::pushVariable(Token* name, VarDeclarator* v, Lexer* l){
    std::string vName = name->value;
    if(varTable[vName]){
        throw ParseException(l, name, "重复声明的变量 " + vName);
    }
    varTable[vName] = v;
    body.push_back(v);
    return 0;
}

// 块语句（如 { a = 1; b = 2; }）
std::string BlockStatement::toString() const {
    std::string result = "{\n";
    for (const auto& stmt : body) {
        result += "  " + stmt->toString() + "\n";
    }
    result += "}";
    return result;
}
BlockStatement::~BlockStatement(){
    delete parent;
    for (auto d : varTable) delete d.second;
    for (auto d : body) delete d;
}

std::string BlockStatement::toJsonString(int indent) const {
    std::string pad(indent, ' ');
    std::string padPlus(indent + JsonIdent, ' ');
    std::string s;
    s += pad + "{\n";
    s += padPlus + "\"type\": \"Block\",\n";
    s += padPlus + "\"body\": [\n";
    for (size_t i = 0; i < body.size(); ++i) {
        s += body[i]->toJsonString(indent + JsonIdent);
        if (i + 1 < body.size()) s += ",";
        s += "\n";
    }
    s += padPlus + "]\n";
    s += pad + "}";
    return s;
}

// 函数声明语句
std::string FunctionDeclaration::toString() const {
    std::string paramStr;
    for (const auto& param : params) {
        paramStr += param.second->value + " " + param.first + ", ";
    }
    if (!params.empty()) paramStr = paramStr.substr(0, paramStr.size()-2);

    std::string bodyStr;
    for (const auto& b : body) {
        bodyStr += b->toString() + "\n";
    }
    return "FunctionDeclaration: " + returnType->value + " " + name->value
           + "(" + paramStr + ") {\n" + bodyStr + "}";
}
FunctionDeclaration::~FunctionDeclaration() {
    for (const auto& b : body) delete b;
}

std::string FunctionDeclaration::toJsonString(int indent) const {
    std::string pad(indent, ' ');
    std::string padPlus(indent + JsonIdent, ' ');
    std::string padPlusPlus(indent + JsonIdent + JsonIdent, ' ');
    std::string s;
    s += pad + "{\n";
    s += padPlus + "\"type\": \"FunctionDeclaration\",\n";
    s += padPlus + "\"returnType\": \"" + returnType->value + "\",\n";
    s += padPlus + "\"name\": \"" + name->value + "\",\n";
    s += padPlus + "\"params\": [";
    size_t cnt = 0;
    for (const auto& param : params) {
        if (cnt++) s += ", ";
        s += "{\"name\": \"" + param.first + "\", \"type\": \"" + param.second->value + "\"}";
    }
    s += "],\n";
    s += padPlus + "\"body\": [\n";
    for (size_t i = 0; i < body.size(); ++i) {
        s += body[i]->toJsonString(indent + JsonIdent);
        if (i + 1 < body.size()) s += ",";
        s += "\n";
    }
    s += padPlus + "]\n";
    s += pad + "}";
    return s;
}

// Return语句节点
std::string ReturnStatement::toString() const {
    return "return" + (value ? " " + value->toString() : "") + ";";
}
ReturnStatement::~ReturnStatement() { delete value; }

std::string ReturnStatement::toJsonString(int indent) const {
    std::string pad(indent, ' ');
    std::string padPlus(indent + JsonIdent, ' ');
    std::string s;
    s += pad + "{\n";
    s += padPlus + "\"type\": \"Return\",\n";
    s += padPlus + "\"value\": \n";
    if (value) s += value->toJsonString(indent + JsonIdent);
    else s += "null";
    s += "\n";
    s += pad + "}";
    return s;
}

// 类声明语句
std::string ObjectDeclaration::toString() const {
    std::string bodyStr;
    for (const auto& b : body) {
        bodyStr += b->toString() + "\n";
    }
    return "ObjectDeclaration: " + name->value + " : " + (extends ? extends->value : "none ")
           + "{\n" + bodyStr + "\n}\n";
}
ObjectDeclaration::~ObjectDeclaration() {
    for (auto d : body) delete d;
}

std::string ObjectDeclaration::toJsonString(int indent) const {
    std::string pad(indent, ' ');
    std::string padPlus(indent + JsonIdent, ' ');
    std::string s;
    s += pad + "{\n";
    s += padPlus + "\"type\": \"ObjectDeclaration\",\n";
    s += padPlus + "\"name\": \"" + name->value + "\",\n";
    s += padPlus + "\"extends\": \"" + (extends ? extends->value : "") + "\",\n";
    s += padPlus + "\"body\": [\n";
    for (size_t i = 0; i < body.size(); ++i) {
        s += body[i]->toJsonString(indent + JsonIdent);
        if (i + 1 < body.size()) s += ",";
        s += "\n";
    }
    s += padPlus + "]\n";
    s += pad + "}";
    return s;
}

// IF语句
std::string IfStatement::toString() const {
    return "if (" + condition->toString() + ")" + thenBranch->toString() + (elseBranch ? (" else " + elseBranch->toString()) : "");
}
IfStatement::~IfStatement() {
    delete condition;
    delete thenBranch;
    delete elseBranch;
}

std::string IfStatement::toJsonString(int indent) const {
    std::string pad(indent, ' ');
    std::string padPlus(indent + JsonIdent, ' ');
    std::string s;
    s += pad + "{\n";
    s += padPlus + "\"type\": \"If\",\n";
    s += padPlus + "\"condition\": \n" + condition->toJsonString(indent + JsonIdent) + ",\n";
    s += padPlus + "\"then\": \n" + thenBranch->toJsonString(indent + JsonIdent);
    if (elseBranch) {
        s += ",\n";
        s += padPlus + "\"else\": \n" + elseBranch->toJsonString(indent + JsonIdent) + "\n";
    } else {
        s += "\n";
    }
    s += pad + "}";
    return s;
}

// while语句
std::string WhileStatement::toString() const {
    return "while (" + condition->toString() + ")" + body->toString();
}
WhileStatement::~WhileStatement() {
    delete condition;
    delete body;
}

std::string WhileStatement::toJsonString(int indent) const {
    std::string pad(indent, ' ');
    std::string padPlus(indent + JsonIdent, ' ');
    std::string s;
    s += pad + "{\n";
    s += padPlus + "\"type\": \"While\",\n";
    s += padPlus + "\"condition\": \n" + condition->toJsonString(indent + JsonIdent) + ",\n";
    s += padPlus + "\"body\": \n" + body->toJsonString(indent + JsonIdent) + "\n";
    s += pad + "}";
    return s;
}

// do...while语句
std::string DoWhileStatement::toString() const {
    return "do " + body->toString() + " while " + condition->toString();
}
DoWhileStatement::~DoWhileStatement() {
    delete condition;
    delete body;
}

std::string DoWhileStatement::toJsonString(int indent) const {
    std::string pad(indent, ' ');
    std::string padPlus(indent + JsonIdent, ' ');
    std::string s;
    s += pad + "{\n";
    s += padPlus + "\"type\": \"DoWhile\",\n";
    s += padPlus + "\"condition\": \n" + condition->toJsonString(indent + JsonIdent) + ",\n";
    s += padPlus + "\"body\": \n" + body->toJsonString(indent + JsonIdent) + "\n";
    s += pad + "}";
    return s;
}

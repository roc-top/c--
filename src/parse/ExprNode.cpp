#include "./ExprNode.h"
#include "../lexer/Token.h"
#include "../lexer/Lexer.h"
#include "../exception/ParseException.h"

/**
 * 整个文件分两部分，上半部分只是用来管理每个Expr基本信息的，
 * 下半部分是用来语义分析并生成IR的。
 */

// 字面量表达式（整数、浮点数、字符串等）
std::string LiteralExpr::toString() const {
    return "Literal(" + token->value + ")";
}
LiteralExpr::~LiteralExpr(){ }

// 变量表达式（标识符）
std::string VariableExpr::toString() const {
    return "Var(" + token->value + ")";
}
VariableExpr::~VariableExpr() { }

// 二元运算表达式（如 a + b）
std::string BinaryExpr::toString() const {
    return "Binary(" + left->toString() + " " + opToken->value + " " + right->toString() + ")";
}
BinaryExpr::~BinaryExpr(){
    delete left;
    delete right;
}

// 一元运算表达式（如 -x, !flag）
std::string UnaryExpr::toString() const {
    return "Unary(" + opToken->value + operand->toString() + ")";
}
UnaryExpr::~UnaryExpr() { }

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

// 数组下标访问表达式（如 arr[5]）
std::string ArrayAccessExpr::toString() const {
    return "ArrayAccess(" + array->toString() + "[" + index->toString() + "])";
}
ArrayAccessExpr::~ArrayAccessExpr(){
    delete array;
    delete index;
}

// 成员访问表达式（如 obj.member 或 ptr->member）
std::string MemberAccessExpr::toString() const {
    return "MemberAccess(" + object->toString() + opToken->value + memberName->value + ")";
}
MemberAccessExpr::~MemberAccessExpr(){
    delete object;
}

// 后缀自增/自减表达式（如 a++、b--）
std::string PostfixExpr::toString() const {
    return "Postfix(" + left->toString() + opToken->value + ")";
}
PostfixExpr::~PostfixExpr(){
    delete left;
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

// 类型转换表达式 (Type)expr
std::string TypeCastExpr::toString() const {
    return "Cast<" + typeToken->value + ">(" + expr->toString() + ")";
}
TypeCastExpr::~TypeCastExpr(){
    delete expr;
}

// 表达式语句（如 a = 1;）
std::string ExpressionStatement::toString() const {
    return expr->toString() + ";";
}
ExpressionStatement::~ExpressionStatement(){
    delete expr;
}

// 变量声明中的单个声明符（如 a[10] 或 matrix[3][4]）
std::string VarDeclarator::toString() const {
    std::string dimStr;
    for (const auto& dim : dimensions) {
        dimStr += "[" + dim->toString() + "]";
    }
    std::string initStr = initExpr ? " = " + initExpr->toString() : "";
    return name->value + dimStr + initStr;
}
VarDeclarator::~VarDeclarator() {
    for (auto dim : dimensions) delete dim;
    delete initExpr; // 释放初始化表达式内存
}

// 变量声明语句（如 int a, b; 或 float x = 5; int a[10], b[2][3];）
std::string VarDeclStatement::toString() const {
    std::string declStr;
    for (const auto& decl : declarators) {
        declStr += decl->toString() + ", ";
    }
    if (!declarators.empty()) declStr = declStr.substr(0, declStr.size() - 2);
    return "VarDecl(" + type->value + " " + declStr + ");";
}
VarDeclStatement::~VarDeclStatement(){
    for (auto d : declarators) delete d;
}

// 块语句（如 { a = 1; b = 2; }）
std::string BlockStatement::toString() const {
    std::string result = "{\n";
    for (const auto& stmt : statements) {
        result += "  " + stmt->toString() + "\n";
    }
    result += "}";
    return result;
}
int BlockStatement::pushVariable(Token* name, VarDeclarator* v, Lexer* l){
    std::string vName = name->value;
    if(variables[vName]){
        throw ParseException(l, name, "Repeatedly declaring variables " + vName);
    }
    variables[vName] = v;
    return 0;
}
BlockStatement::~BlockStatement(){
    delete parent;
    for (auto d : variables) delete d.second;
    for (auto d : statements) delete d;
}

// 函数参数节点
std::string FunctionParam::toString() const {
    std::string defStr = defaultValue ? " = " + defaultValue->toString() : "";
    return type->value + " " + name->value + defStr;
}
FunctionParam::~FunctionParam() { delete defaultValue; }

// 函数声明语句
std::string FunctionDeclaration::toString() const {
    std::string paramStr;
    for (const auto& param : params) {
        paramStr += param.toString() + ", ";
    }
    if (!params.empty()) paramStr = paramStr.substr(0, paramStr.size()-2);

    return "FunctionDeclaration: " + returnType->value + " " + name->value
           + "(" + paramStr + ") " + body->toString();
}
FunctionDeclaration::~FunctionDeclaration() { delete body; }

// Return语句节点
std::string ReturnStatement::toString() const {
    return "return" + (value ? " " + value->toString() : "") + ";";
}
ReturnStatement::~ReturnStatement() { delete value; }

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

// IF语句
std::string IfStatement::toString() const {
    return "if (" + condition->toString() + ")" + thenBranch->toString() + (elseBranch ? (" else " + elseBranch->toString()) : "");
}
IfStatement::~IfStatement() {
    delete condition;
    delete thenBranch;
    delete elseBranch;
}

// while语句
std::string WhileStatement::toString() const {
    return "while (" + condition->toString() + ")" + body->toString();
}
WhileStatement::~WhileStatement() {
    delete condition;
    delete body;
}

// do...while语句
std::string DoWhileStatement::toString() const {
    return "do " + body->toString() + " while " + condition->toString();
}
DoWhileStatement::~DoWhileStatement() {
    delete condition;
    delete body;
}



/**
 * 从这部分开始，项目将开始和编译后端有所衔接。
 * 基本思想是先检查语义是否争取，然后调用IR生成一个简单的三地址符。
 */

bool LiteralExpr::semanticAnalysis() const {
    return true;
}
bool VariableExpr::semanticAnalysis() const {
    return true;
}
bool BinaryExpr::semanticAnalysis() const {
    return true;
}
bool UnaryExpr::semanticAnalysis() const {
    return true;
}
bool CallExpr::semanticAnalysis() const {
    return true;
}
bool ArrayAccessExpr::semanticAnalysis() const {
    return true;
}
bool MemberAccessExpr::semanticAnalysis() const {
    return true;
}
bool PostfixExpr::semanticAnalysis() const {
    return true;
}
bool TernaryExpr::semanticAnalysis() const {
    return true;
}
bool ArrayLiteralExpr::semanticAnalysis() const {
    return true;
}
bool NewExpr::semanticAnalysis() const {
    return true;
}
bool TypeCastExpr::semanticAnalysis() const {
    return true;
}
bool ExpressionStatement::semanticAnalysis() const {
    return true;
}
bool VarDeclStatement::semanticAnalysis() const {
    return true;
}
bool BlockStatement::semanticAnalysis() const {
    return true;
}
bool FunctionDeclaration::semanticAnalysis() const {
    return true;
}
bool ReturnStatement::semanticAnalysis() const {
    return true;
}
bool ObjectDeclaration::semanticAnalysis() const {
    return true;
}
bool IfStatement::semanticAnalysis() const {
    return true;
}
bool WhileStatement::semanticAnalysis() const {
    return true;
}
bool DoWhileStatement::semanticAnalysis() const {
    return true;
}
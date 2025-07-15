#include "./ExprNode.h"
#include "../lexer/Token.h"
#include "../lexer/Lexer.h"
#include "../parse/Parser.h"
#include "../exception/ParseException.h"

/**
 * 在 src/parse/ExprNode.cpp 中详细描述了ast节点的详细信息，这里负责对ast进行语义分析。
 *
 * 语义分析最主要的变量的合规性。
 * 要找到变量的正确位置，通常会借助上下文工具。
 * BlockExprNode.parent 已经指向了上一级BlockExprNode，这本身就是一个上下文线索。
 */

// 一个辅助函数，用来查找变量的
Token* findVar(std::string vName, Parser* p, BlockExprNode* b){
    while(b){
        auto it = b->varTable.find(vName); // 查找迭代器
        if (it != b->varTable.end()) { // 检查是否存在
            return it->second->type;
        }
        auto func = dynamic_cast<FunctionDeclaration*>(b);
        if (func) {
            auto it = func->params.find(vName); // 查找迭代器
            if (it != func->params.end()) { // 检查是否存在
                return it->second;
            }
        }

        b = b->parent;
    }
    // Todo 从包内查找。

    return 0;
}



// 自顶向下，我们先从包、类、函数开始分析。

// 类
TokEnum ImportExpr::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool ImportExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {

    return true;
}

// 类
TokEnum ObjectDeclaration::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool ObjectDeclaration::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    for (auto stmt : body) {
        stmt->semanticAnalysis(p, dynamic_cast<BlockExprNode*>(const_cast<ObjectDeclaration*>(this)));
    }
}

// 函数声明
TokEnum FunctionDeclaration::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool FunctionDeclaration::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    // 检查形参是否被占用。
    if(params.size()){
        for (auto param : params) {
            auto it = varTable.find(param.first); // 查找迭代器
            if (it != varTable.end()) { // 检查是否存在
                VarDeclarator* varDecl = it->second; // 获取指针
                throw ParseException(p->lexer, varDecl->name, "变量名在函数形参中已存在");
            }
        }
    }
    for (auto stmt : body) {
        stmt->semanticAnalysis(p, dynamic_cast<BlockExprNode*>(const_cast<FunctionDeclaration*>(this)));
    }
    return true;
}
// 代码块
TokEnum BlockStatement::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool BlockStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    std::cout << this->toString() << std::endl;

    for (const auto& stmt : body) {
        stmt->semanticAnalysis(p, dynamic_cast<BlockExprNode*>(const_cast<BlockStatement*>(this)));
    }
    return true;
}
// 变量声明。
TokEnum VarDeclarator::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return type->tokenType;
}
bool VarDeclarator::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    if(initExpr && initExpr->semanticAnalysis(p, b)){
        // Todo 获得表达式的值类型。
        TokEnum initExprTypeLevel = initExpr->getVarTypeLevel(p, b);
        if(initExprTypeLevel > type->tokenType){

        }
    }
    return true;
}
// 表达式。
TokEnum BinaryExpr::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool BinaryExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    if(left->semanticAnalysis(p, b) && right->semanticAnalysis(p, b)){
        return true;
    }
    return false;
}
// if语句
TokEnum IfStatement::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool IfStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    this->condition->semanticAnalysis(p, b);
    this->thenBranch->semanticAnalysis(p, b);
    if(this->elseBranch){
        this->elseBranch->semanticAnalysis(p, b);
    }

    return true;
}
// while语句
TokEnum WhileStatement::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool WhileStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    this->condition->semanticAnalysis(p, b);
    this->body->semanticAnalysis(p, b);

    return true;
}

// do ... while
TokEnum DoWhileStatement::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool DoWhileStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    this->condition->semanticAnalysis(p, b);
    this->body->semanticAnalysis(p, b);
    return true;
}


TokEnum VariableExpr::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool VariableExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    // 从当前作用域往上找，
    Token* v = findVar(this->token->value, p, b);
    if(!v){
        throw ParseException(p->lexer, this->token, "未声明的变量无法使用");
    }
    return true;
}


TokEnum LiteralExpr::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool LiteralExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    std::cout << "[DEBUG] LiteralExpr::semanticAnalysis" << std::endl;
    return true;
}

TokEnum UnaryExpr::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool UnaryExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    std::cout << "[DEBUG] UnaryExpr::semanticAnalysis" << std::endl;
    return true;
}

TokEnum CallExpr::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool CallExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    std::cout << "[DEBUG] CallExpr::semanticAnalysis" << std::endl;
    return true;
}

TokEnum ArrayAccessExpr::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool ArrayAccessExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    std::cout << "[DEBUG] ArrayAccessExpr::semanticAnalysis" << std::endl;
    return true;
}

TokEnum MemberAccessExpr::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool MemberAccessExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    std::cout << "[DEBUG] MemberAccessExpr::semanticAnalysis" << std::endl;
    return true;
}

TokEnum PostfixExpr::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool PostfixExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    std::cout << "[DEBUG] PostfixExpr::semanticAnalysis" << std::endl;
    return true;
}

TokEnum TernaryExpr::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool TernaryExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    std::cout << "[DEBUG] TernaryExpr::semanticAnalysis" << std::endl;
    return true;
}

TokEnum ArrayLiteralExpr::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool ArrayLiteralExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    std::cout << "[DEBUG] ArrayLiteralExpr::semanticAnalysis" << std::endl;
    return true;
}

TokEnum NewExpr::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool NewExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    std::cout << "[DEBUG] NewExpr::semanticAnalysis" << std::endl;
    return true;
}

TokEnum TypeCastExpr::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool TypeCastExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    std::cout << "[DEBUG] TypeCastExpr::semanticAnalysis" << std::endl;
    return true;
}

TokEnum ExpressionStatement::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool ExpressionStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    std::cout << "[DEBUG] ExpressionStatement::semanticAnalysis" << std::endl;
    return true;
}

TokEnum ReturnStatement::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool ReturnStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    std::cout << "[DEBUG] ReturnStatement::semanticAnalysis" << std::endl;
    return true;
}

#include "./ExprNode.h"
#include "../lexer/Token.h"
#include "../lexer/Lexer.h"
#include "../parse/Parser.h"
#include "../exception/ParseException.h"

/**
 * 在 src/parse/ExprNode.cpp 中详细描述了ast节点的详细信息，这里负责对ast进行语义分析。
 *
 * 语义分析会涉及到上下文，最主要的变量的合规性。
 * BlockExprNode.parent已经指向了上一级BlockExprNode，这本身就是一个线索。
 */

// 自顶向下，我们先从包、类、函数开始分析。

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
        std::cout << "FunctionDeclaration: " <<  stmt->toString() << std::endl;
        stmt->semanticAnalysis(p, dynamic_cast<BlockExprNode*>(const_cast<FunctionDeclaration*>(this)));
    }
    return true;
}
// 代码块
TokEnum BlockStatement::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool BlockStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    for (auto stmt : body) {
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


TokEnum VariableExpr::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool VariableExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    std::cout << this->toString() << std::endl;
    return true;
}


TokEnum LiteralExpr::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool LiteralExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    std::cout << this->toString() << std::endl;
    return true;
}

TokEnum BinaryExpr::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool BinaryExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    if(left->semanticAnalysis(p, b) && right->semanticAnalysis(p, b)){
        return true;
    }
    return false;
}

TokEnum UnaryExpr::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool UnaryExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    return true;
}

TokEnum CallExpr::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool CallExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    return true;
}

TokEnum ArrayAccessExpr::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool ArrayAccessExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    return true;
}

TokEnum MemberAccessExpr::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool MemberAccessExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    return true;
}

TokEnum PostfixExpr::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool PostfixExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    return true;
}

TokEnum TernaryExpr::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool TernaryExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    return true;
}

TokEnum ArrayLiteralExpr::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool ArrayLiteralExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    return true;
}

TokEnum NewExpr::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool NewExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    return true;
}

TokEnum TypeCastExpr::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool TypeCastExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    return true;
}

TokEnum ExpressionStatement::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool ExpressionStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    return true;
}

TokEnum ReturnStatement::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool ReturnStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    return true;
}

TokEnum IfStatement::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool IfStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    return true;
}

TokEnum WhileStatement::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool WhileStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    return true;
}

TokEnum DoWhileStatement::getVarTypeLevel(Parser* p, BlockExprNode* b) const {
    return TokEnum::RESERVED;
}
bool DoWhileStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    return true;
}

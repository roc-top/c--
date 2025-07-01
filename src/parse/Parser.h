// Parser.h
#ifndef parse__Parse_h
#define parse__Parse_h

#include "ExprNode.h"
#include <vector>
#include "./Helper.h"
#include "../lexer/Token.h"

class Lexer;
class ObjectDeclaration;
class FunctionDeclaration;
class VarDeclarator;

/**
 * 这个地方代码理解起来就稍微复杂了一些，主要分两部分。
 * 第一部分是一些通用的表达式解析，建议先从parseBinOp()开始看起：
 * 你可以理解为 [三元表达式] + [三元表达式] * [三元表达式]
 * 三元表达式 表述为 parsePrimary ? parseBinOp : parseBinOp 问号后面部分是可选的。
 * parsePrimary会先判断一些高优先级权重的前缀表达式，如 +a !a 的一元表达式，
 * 同时 parsePrimary还会尝试获取后缀表达式，如 a() a[] a.b.c 等。
 *
 * 第二部分 StatementNode 这几个都是解析特定语法的，相对来说理解起来比较简单。
 *
 */
class Parser {
private:
    Token* current;
public:
    Lexer* lexer;
    // 引入成员。
    std::map<std::string, std::string> importsTable; // asName => file::varName
    // 包内的对象
    std::map<std::string, ObjectDeclaration*> classTable;
    // 包内方法
    std::map<std::string, FunctionDeclaration*> funcTable;
    // 包内全局变量。
    std::map<std::string, VarDeclarator*> varTable;

    std::vector<ExprNode*> body;

    Parser(Lexer* l);
    ~Parser();
private:
    // 按包的形式解析整个文件
    int parsePackages();
    // 语句。
    bool parseStatement(BlockExprNode* b = 0);
    // 类声明。
    ObjectDeclaration* parseObjectDeclaration(TokEnum SHOW = TokEnum::PRIVATE);
    // 函数声明
    FunctionDeclaration* parseFunctionDeclaration(bool STATIC = false, TokEnum SHOW = TokEnum::PRIVATE, BlockExprNode* o = 0);
    // 变量声明
    std::vector<VarDeclarator*> parseVarDeclaration(bool STATIC = false, TokEnum SHOW = TokEnum::PRIVATE);
    ReturnStatement* parseReturnStatement();
    // 块语句解析
    BlockStatement* parseBlockStatement(BlockExprNode* b = 0);
    ExprNode* parseIfStatement(BlockExprNode* b);
    ExprNode* parseWhileStatement(BlockExprNode* b);
    ExprNode* parseDoWhileStatement(BlockExprNode* b);

    // 表达式解析方法
    // 解析后缀链式 如 a() a[10] a.b
    ExprNode* parsePostfix(ExprNode* expr);
    // 三元表达式 ? :
    ExprNode* parseTernary(int minPrec = 0);
    // 算术表达式
    ExprNode* parseBinOp(int minPrec = 0);
    // 一般性表达式
    ExprNode* parsePrimary();

    // 具体表达式类型
    // 参数集合
    std::vector<ExprNode*> parseArguments();
    // new object
    ExprNode* parseNewExpression();
    // 方法调用
    ExprNode* parseFunctionCall(ExprNode* callee);
    // 数组寻址
    ExprNode* parseArrayAccess(ExprNode* array);
    // 类成员访问或方法调用
    ExprNode* parseMemberAccess(ExprNode* object, Token* op);
    // 类型转换
    ExprNode* parseTypeCast();

    // 辅助方法
    Token* consume(TokEnum type, const std::string& errMsg);
    Token* advance() {current = current->next; return current;}
    int pushObject(Token* name, ObjectDeclaration* o);
    int pushMethods(Token* name, FunctionDeclaration* f, ObjectDeclaration* o = 0);
    int pushVariable(Token* name, VarDeclarator* v, ObjectDeclaration* o = 0);

    bool match(TokEnum type) { return current->tokenType == type; }
    bool isTypeCastStart(){
        // 保存当前状态
        Token* saveCurrent = current;

        // 尝试解析类型转换
        try {
            advance(); // 跳过 '('
            if (isTypeToken(current->tokenType)){
                advance();
                if(current->tokenType == TokEnum::R_PAREN){
                    current = saveCurrent;
                    return true;
                }
            }
        } catch (...) {
        }
        current = saveCurrent;
        return false;
    }
    bool isLambdaStart() {
        // 检查形如 (a, b) => 的模式
        int depth = 0;
        Token* t = current;
        while (t && depth < 4) { // 最多向前看4个token
            if (t->tokenType == TokEnum::GOSE_TO) return true;
            if (t->tokenType == TokEnum::SEMICOLON) break;
            t = t->next;
            depth++;
        }
        return false;
    }
    bool isTypeToken(TokEnum token){
        return (token >= TokEnum::type_char && token < TokEnum::type_end) ||
               (token == TokEnum::IDENTIFIER);
    }
};

#endif // parse__Parse_h
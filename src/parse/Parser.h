// Parser.h：语法分析器声明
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

// 标准异常类声明(Exception、RuntimeError、TimeoutError、CancelledError)。
const std::vector<ObjectDeclaration*>& builtinClasses();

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
    // 包内的对象
    std::map<std::string, ObjectDeclaration*> classTable;
    // 包内方法
    std::map<std::string, FunctionDeclaration*> funcTable;
    // 包内全局变量。
    std::map<std::string, VarDeclarator*> varTable;

    std::vector<ExprNode*> body;

    // 直接 import 的模块，按出现顺序；全局变量的初始化顺序按它先初始化被导入者。
    std::vector<Parser*> imports;

    // 模块名(入口文件为空)与是否属于标准库。标准库才允许调用内部函数(__ 开头)。
    std::string module;
    bool isStd = false;
    // 所属依赖包名(项目自身的模块为空)，以及本文件的本地 import 从哪个根目录查找(空表示项目根)。
    std::string packageName;
    std::string root;

    Parser(Lexer* l, const std::string& module = "", bool isStd = false, const std::string& root = "",
           const std::string& packageName = "");
    ~Parser();
private:
    // 递归下降的嵌套深度。超过上限时报告编译错误，而不是耗尽编译器的原生栈。
    int nesting_ = 0;
    struct NestingScope {
        Parser* parser;
        explicit NestingScope(Parser* p);
        ~NestingScope() { --parser->nesting_; }
        NestingScope(const NestingScope&) = delete;
        NestingScope& operator=(const NestingScope&) = delete;
    };
    // 按包的形式解析整个文件
    int parsePackages();
    // 语句。
    bool parseStatement(BlockExprNode* b = 0);
    ImportExpr* parseImport();
    // 找到并加载被导入的模块，把它 public 的函数、类、全局变量并入本文件的符号表。
    void resolveImport(ImportExpr* import);
    // 类声明。
    ObjectDeclaration* parseObjectDeclaration(TokEnum SHOW = TokEnum::PRIVATE);
    // 函数声明
    FunctionDeclaration* parseFunctionDeclaration(bool STATIC = false, TokEnum SHOW = TokEnum::PRIVATE,
                                                 BlockExprNode* o = 0, bool constructor = false);
    // 变量声明
    std::vector<VarDeclarator*> parseVarDeclaration(bool STATIC = false, TokEnum SHOW = TokEnum::PRIVATE, bool CONST = false);
    ReturnStatement* parseReturnStatement();
    // 块语句解析
    BlockStatement* parseBlockStatement(BlockExprNode* b = 0);
    ExprNode* parseIfStatement(BlockExprNode* b);
    ExprNode* parseWhileStatement(BlockExprNode* b);
    ExprNode* parseDoWhileStatement(BlockExprNode* b);
    ExprNode* parseForStatement(BlockExprNode* b);
    ExprNode* parseJumpStatement();
    ExprNode* parseThrowStatement();
    ExprNode* parseTryStatement(BlockExprNode* b);
    ExprNode* parseDeferStatement(BlockExprNode* b);
    ExprNode* parseGoStatement();
    ExprNode* parseAwaitGroupStatement();
    ExprNode* parseAtomicStatement(BlockExprNode* b);
    bool isAwaitGroupStart() const;
    // defer 块与 catch 块的嵌套层数：前者禁止 return/throw，后者允许 `throw;`。
    int deferDepth = 0;
    int catchDepth = 0;
    // 当前所处的循环嵌套层数，用来拒绝循环外的 break / continue。
    int loopDepth = 0;
    int switchDepth = 0;
    ExprNode* parseSwitchStatement(BlockExprNode* b);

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
    // new 对象表达式
    ExprNode* parseNewExpression();
    // 方法调用
    ExprNode* parseFunctionCall(ExprNode* callee);
    // 数组寻址
    ExprNode* parseArrayAccess(ExprNode* array);
    // 类成员访问或方法调用
    ExprNode* parseMemberAccess(ExprNode* object, Token* op);
    // 类型转换
    ExprNode* parseTypeCast();

    // 类型记号之后连续的 "[]" 对：parseTypeSuffix 消费并返回维数，skipTypeSuffix 只前瞻。
    int parseTypeSuffix();
    static Token* skipTypeSuffix(Token* after);
    // 分析声明中的数组维度：postfix 形式 name[cap]... 与 prefix 形式 type[] 不能混用。
    void parseDeclaratorDims(int prefixDims, std::vector<ExprNode*>& dims, bool allowCapacity);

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
                const bool primitive = current->tokenType != TokEnum::IDENTIFIER;
                advance();
                if(current->tokenType == TokEnum::R_PAREN){
                    // (名字) 既可能是类型转换也可能只是加括号的变量：名字不是基本类型时，
                    // 只有后面紧跟一个操作数的开头才按转换处理，`(a).f()`、`(a)[0]`、`(a) - 1` 都是括号表达式。
                    Token* after = current->next;
                    bool cast = primitive;
                    if (!primitive && after) {
                        switch (after->tokenType) {
                            case TokEnum::IDENTIFIER: case TokEnum::THIS: case TokEnum::NEW: case TokEnum::AWAIT:
                            case TokEnum::L_PAREN: case TokEnum::NOT: case TokEnum::TILDE:
                            case TokEnum::CHAR: case TokEnum::WCHAR: case TokEnum::STR_STRING:
                            case TokEnum::NUM_INT: case TokEnum::NUM_DECIMAL: case TokEnum::NUM_BINARY:
                            case TokEnum::NUM_OCTAL: case TokEnum::NUM_HEX: case TokEnum::NUM_DOUBLE:
                                cast = true;
                                break;
                            default:
                                break;
                        }
                    }
                    current = saveCurrent;
                    return cast;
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

#endif // 结束条件编译：parse__Parse_h。
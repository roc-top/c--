// Parser.h：语法分析器声明
#ifndef parse__Parse_h
#define parse__Parse_h

#include "ExprNode.h"
#include "Pool.h"
#include "Table.h"
#include <set>
#include "../exception/ParseException.h"
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include "./Helper.h"
#include "../lexer/Token.h"
#include "../lexer/Lexer.h"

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
    // 当前记号。在**一个顶层声明之内**保持有效：Lexer::release()（提交）只
    // 移动指针不擦除，因此 `Token* kw = consume(...)` 这类跨越嵌套解析的保存
    // 是安全的。只有 dropLook()（模块别名折叠后立即重取）与顶层声明之间的
    // compactAndCommit/compact() 会 erase。跨顶层声明保存 Token* 仍必须改用
    // lexer->pin() 复制（副本地址稳定）。见 Lexer.h 里 buf 声明处的说明。
    Token* current;
    // import a.b as m 之后，m.成员 在读到这个记号时收成一个名字。
    struct ImportedModule {
        std::string alias;
        std::unordered_set<std::string> classes;
        std::unordered_set<std::string> funcs;
        std::unordered_set<std::string> vars;
        // 存在但不是 public 的成员名。`m.foo` 里 foo 落在这里时，
        // 报「foo 不是 public」而不是「未声明的变量 m」——后者会误导用户
        // 以为导入别名没生效。
        std::unordered_set<std::string> hidden;
    };
    std::vector<ImportedModule> modules;
    int suspendFold = 0;
    void foldModuleAlias();
    // 未选中的 when 分支只做语法检查：不登记符号、不加载 import。
    int ghost_ = 0;
    bool ghost() const { return ghost_ > 0; }
    struct GhostScope {
        Parser* parser;
        explicit GhostScope(Parser* p) : parser(p) {
            ++parser->ghost_;
            ++parser->suspendFold;
        }
        ~GhostScope() {
            --parser->suspendFold;
            --parser->ghost_;
        }
        GhostScope(const GhostScope&) = delete;
        GhostScope& operator=(const GhostScope&) = delete;
    };
public:
    // 本文件的语法树节点都从这里分配。
    Pool pool;
    Lexer* lexer;
    // 包内的类、函数、全局变量。按声明顺序存放。
    Table<ObjectDeclaration> classTable;
    Table<FunctionDeclaration> funcTable;
    // 同名函数/方法的全部重载（含首个）；funcTable 仍指向第一个登记项。
    std::unordered_map<std::string, std::vector<FunctionDeclaration*>> overloads;
    Table<VarDeclarator> varTable;

    std::vector<Node*> body;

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
    // 语义分析已报告的错误数。用于「逐条恢复后仍要判定整体失败」。
    int errorCount_ = 0;
    // 语义求值的递归深度。解析阶段的 NestingScope 只覆盖递归下降的入口，
    // 二元运算用 while 建左深树（a+b+c+...），AST 可以深几万层但解析不递归，
    // 之后的类型推导按树递归就会打穿原生栈。这里单独计数并给出明确诊断。
    int evalDepth_ = 0;
    // 已输出的致命错误条数，与 errorCount_ 分开：后者一直累加（判定失败用），
    // 前者用于「别再刷屏」。
    int reportedErrors_ = 0;
    bool suppressed_ = false;
    // 被引用过的局部变量/形参声明。函数体分析结束时据此报告未使用变量。
    std::set<const VarDeclarator*> usedVars_;

public:
    int errorCount() const { return errorCount_; }
    void addError() { ++errorCount_; }
    Token* tokenForType(const Type& t, Token* fallback);
    // 语义分析 lambda 时记下当前嵌套函数，用来登记捕获。
    std::vector<FunctionDeclaration*> lambdaStack;
    int evalDepth() const { return evalDepth_; }
    void enterEval() { ++evalDepth_; }
    void leaveEval() { --evalDepth_; }
    int reportedErrors() const { return reportedErrors_; }
    void markReported() { ++reportedErrors_; }
    void markSuppressed() { suppressed_ = true; }
    bool suppressed() const { return suppressed_; }
    void noteVarUsed(const VarDeclarator* d) { if (d) usedVars_.insert(d); }
    bool varUsed(const VarDeclarator* d) const { return usedVars_.count(d) != 0; }
    void clearUsedVars() { usedVars_.clear(); }

private:
    // 进入循环/switch/catch/defer 时 +1，离开时自动 -1。
    struct DepthScope {
        int& depth;
        explicit DepthScope(int& d) : depth(d) { ++depth; }
        ~DepthScope() { --depth; }
        DepthScope(const DepthScope&) = delete;
        DepthScope& operator=(const DepthScope&) = delete;
    };
    // 离开时把三个层数一起恢复：defer 体不能跳到外层循环，也不能重新抛出。
    struct RestoreDepth {
        int& a; int& b; int& c; int va, vb, vc;
        RestoreDepth(int& x, int& y, int& z) : a(x), b(y), c(z), va(x), vb(y), vc(z) {}
        ~RestoreDepth() { a = va; b = vb; c = vc; }
        RestoreDepth(const RestoreDepth&) = delete;
        RestoreDepth& operator=(const RestoreDepth&) = delete;
    };
    struct NestingScope {
        Parser* parser;
        explicit NestingScope(Parser* p);
        ~NestingScope() { --parser->nesting_; }
        NestingScope(const NestingScope&) = delete;
        NestingScope& operator=(const NestingScope&) = delete;
    };
    // 按包的形式解析整个文件
    int parsePackages();
    // 一条顶层声明。文件结束时返回 false。
    bool parseTopLevelDecl();
    // 类体里的一条成员。
    void parseClassMember(ObjectDeclaration* o);
    // when / else when / else。条件在解析期求值，未选中的分支进入 ghost。
    void parseWhen(ObjectDeclaration* cls, BlockExprNode* block);
    bool parseWhenCondition();
    bool parseWhenOr();
    bool parseWhenAnd();
    bool parseWhenUnary();
    bool parseWhenPrimary();
    // 语句。
    bool parseStatement(BlockExprNode* b = 0);
    ImportExpr* parseImport();
    // 找到并加载被导入的模块，把它 public 的函数、类、全局变量并入本文件的符号表。
    void resolveImport(ImportExpr* import);
    // 类声明。
    ObjectDeclaration* parseObjectDeclaration();
    // 函数声明
    FunctionDeclaration* parseFunctionDeclaration(bool STATIC = false,
                                                 BlockExprNode* o = 0, bool constructor = false, bool external = false);
    // 变量声明
    std::vector<VarDeclarator*> parseVarDeclaration(bool CONST = false);
    Token* parseTypeSpec(int& dims, bool allowVoid);
    Type parseFunctionType();
    bool isFunctionTypeAhead();
    bool startsWithType();
    ExprNode* parseLambda();
    int lambdaSerial = 0;
    ReturnStatement* parseReturnStatement();
    // 块语句解析
    BlockStatement* parseBlockStatement(BlockExprNode* b = 0);
    Node* parseIfStatement(BlockExprNode* b);
    Node* parseWhileStatement(BlockExprNode* b);
    Node* parseDoWhileStatement(BlockExprNode* b);
    Node* parseForStatement(BlockExprNode* b);
    Node* parseJumpStatement();
    Node* parseThrowStatement();
    Node* parseTryStatement(BlockExprNode* b);
    Node* parseDeferStatement(BlockExprNode* b);
    Node* parseGoStatement();
    Node* parseAwaitGroupStatement();
    Node* parseAtomicStatement(BlockExprNode* b);
    bool isAwaitGroupStart();
    // defer 块与 catch 块的嵌套层数：前者禁止 return/throw，后者允许 `throw;`。
    int deferDepth = 0;
    int catchDepth = 0;
    // 当前所处的循环嵌套层数，用来拒绝循环外的 break / continue。
    int loopDepth = 0;
    int switchDepth = 0;
    Node* parseSwitchStatement(BlockExprNode* b);

    // 表达式解析方法
    // 解析后缀链式 如 a() a[10] a.b
    ExprNode* parsePostfix(ExprNode* expr);
    // 三元表达式 ? :
    ExprNode* parseTernary();
    // 算术表达式
    ExprNode* parseBinOp(int minPrec = 0);
    // 一般性表达式
    ExprNode* parsePrimary();
    // 普通字符串、反引号插值，以及它们的相邻拼接。
    ExprNode* parseStringExpr();
    ExprNode* parseOneString();
    ExprNode* parseInterpString();
    ExprNode* stringLiteral(Token* t);
    Token* concatOp(Token* at);

    // 具体表达式类型
    // 参数集合。位置实参在前，命名实参在后。
    struct ParsedCallArgs {
        std::vector<ExprNode*> values;
        std::vector<CallArgName> names;
        bool named = false;
    };
    ParsedCallArgs parseArguments();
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
    Token* atLook(int n) { return n <= 0 ? current : lexer->look(n); }
    int skipTypeSuffixAt(int idx);
    // 这条语句用过的记号可以丢掉。被语法树留住的已经复制出去了。
    void commit();
    // 顶层声明结束时调用：提交并回收已消费的前缀。
    // 只有在确定没有外部 Token* 存活时才能调用（避免读到已擦除的记号）。
    void commitAndCompact();
    // 语法错误后跳到下一个同步点（';'、'}' 或文件尾），让外层循环能继续解析。
    void synchronize();
    // 分析声明中的数组维度：postfix 形式 name[cap]... 与 prefix 形式 type[] 不能混用。
    void parseDeclaratorDims(int prefixDims, std::vector<ExprNode*>& dims, bool allowCapacity);

    // 辅助方法
    Token* consume(TokEnum type, const char* errMsg);
    Token* advance() {
        current = lexer->pull();
        if (suspendFold == 0) foldModuleAlias();
        return current;
    }
    int pushObject(Loc name, ObjectDeclaration* o);
    int pushMethods(Loc name, FunctionDeclaration* f, ObjectDeclaration* o = 0);
    int pushVariable(Loc name, VarDeclarator* v);

    bool match(TokEnum type) { return current->tokenType == type; }
    // 括号后面是不是类型转换，而不是普通括号表达式。
    // 基本类型看 (int) 就够。类名必须再看右括号后面是不是操作数的开头，
    // 否则 (a).f()、(a)[0]、(a) - 1 都会被误认成转换。
    //
    // 这里会调用 advance()。advance() 可能把 m.成员 折成一个记号。
    // 前瞻失败时只把 current 拨回去，已经折过的记号保持折过的样子。
    bool isTypeCastStart(){
        lexer->mark();
        const size_t save = lexer->tell();
        bool cast = false;
        advance(); // 跳过 '('
        if (isTypeToken(current->tokenType)){
            const bool primitive = current->tokenType != TokEnum::IDENTIFIER;
            advance();
            if(current->tokenType == TokEnum::R_PAREN){
                // (名字) 既可能是类型转换也可能只是加括号的变量：名字不是基本类型时，
                // 只有后面紧跟一个操作数的开头才按转换处理，`(a).f()`、`(a)[0]`、`(a) - 1` 都是括号表达式。
                Token* after = lexer->look(1);
                cast = primitive;
                if (!primitive && after) {
                    switch (after->tokenType) {
                        case TokEnum::IDENTIFIER: case TokEnum::THIS: case TokEnum::NEW: case TokEnum::AWAIT:
                        case TokEnum::L_PAREN: case TokEnum::NOT: case TokEnum::TILDE:
                        case TokEnum::CHAR: case TokEnum::WCHAR: case TokEnum::STR_STRING:
                        case TokEnum::STR_INTERP_PART:
                        case TokEnum::NUM_DECIMAL: case TokEnum::NUM_BINARY:
                        case TokEnum::NUM_OCTAL: case TokEnum::NUM_HEX: case TokEnum::NUM_DOUBLE:
                            cast = true;
                            break;
                        default:
                            break;
                    }
                }
            }
        }
        lexer->seek(save);
        current = lexer->at();
        lexer->unmark();
        return cast;
    }
    // 括号后面是 => 时按 lambda 解析。
    // 括号可以嵌套，最多看 64 个记号。超过就不当成 lambda，交给后面的括号表达式。
    //   (a, b) => a + b     lambda
    //   (a + b) * c         右括号后面不是 =>，按普通表达式解析
    bool isLambdaStart() {
        if (!current || current->tokenType != TokEnum::L_PAREN) return false;
        int depth = 0;
        for (int seen = 0; seen < 64; ++seen) {
            Token* t = atLook(seen);
            if (!t) return false;
            if (t->tokenType == TokEnum::L_PAREN) {
                depth++;
            } else if (t->tokenType == TokEnum::R_PAREN) {
                depth--;
                if (depth == 0) {
                    Token* n = atLook(seen + 1);
                    return n && n->tokenType == TokEnum::GOSE_TO;
                }
            } else if (depth <= 0) {
                break;
            }
        }
        return false;
    }
    bool isTypeToken(TokEnum token){
        return (token >= TokEnum::type_char && token < TokEnum::type_end) ||
               (token == TokEnum::IDENTIFIER) ||
               (token == TokEnum::type_fn);
    }
};

#endif // 结束条件编译：parse__Parse_h。
#ifndef parse_Sem_h
#define parse_Sem_h

// 语义分析按职责拆成几份源文件。
// 这里是它们共用的检查：报错、类型是否匹配、常量能不能算出来、语句能不能执行完、选哪个构造函数。
#include "ExprNode.h"
#include "Parser.h"
#include "../exception/Diagnostic.h"
#include "../exception/LexerException.h"
#include "../exception/ParseException.h"
#include <string>
#include <vector>

namespace sem {

using i128 = __int128;
using u128 = unsigned __int128;

struct ConstInt {
    i128 v = 0;
    Type t;
};

// 只在失败时调用：构造诊断消息并抛出。
[[noreturn]] void requireFail(Parser* p, Loc loc, const std::string& message);
// 消息已经备好时用这两份（只在失败时才走到构造）。
inline void require(Parser* p, Loc loc, bool ok, const std::string& message) {
    if (!ok) requireFail(p, loc, message);
}
inline void require(Parser* p, Loc loc, bool ok, const char* message) {
    if (!ok) requireFail(p, loc, message);
}
// 警告类别。命令行开关按类别控制，例如 -Wno-unused-variable。
enum class WarnKind {
    UnusedVariable,     // 局部变量声明后未使用
    UnreachableCode,    // 前一条语句已返回/跳转，后面执行不到
    Count,
};

// 警告开关。默认全开（与关闭开关之前的行为一致），由命令行参数调整。
// 放在这里而不是 Parser 上：开关是编译选项，对所有模块生效。
namespace warnings {

// 开关名与 -W 选项里的拼写一一对应。
const char* flagName(WarnKind kind);

// 解析一个 -W 系列参数。识别到就返回 true 并改写开关状态。
// 支持：-w（全部关闭）、-Wall（全部打开）、-W<name>、-Wno-<name>、-Werror。
bool parseFlag(const std::string& arg);

bool enabled(WarnKind kind);

// 把一组命令行开关应用到当前进程（用于 build 子命令：每个目标编译前调用）。
// 先复位成默认全开、非 Werror，避免上一个目标的设置泄漏到下一个。
void resetToDefault();
// 解析失败时返回 false，并在 error 里写明原因。
bool apply(const std::vector<std::string>& flags, std::string& error);
// -Werror：警告按错误处理（计入失败，但不中止后续分析）。
bool asError();

// 供 --help 列出全部类别名。
void appendFlagList(std::string& out);

} // 结束命名空间 warnings

// 警告：不影响编译结果，只提示。不参与「整体失败」判定。
// 受 warnings 开关控制：被关掉的类别直接返回，-Werror 时计入错误数。
void warn(Parser* p, Loc loc, WarnKind kind, const std::string& message);

// 找最接近的候选名字（编辑距离最小）。用于「未声明的变量/函数」提示，
// 拼写错误时告诉用户最可能想写的是什么。
// candidates 由调用方按「可见性由近到远」提供；距离超过阈值时返回空。
std::string suggestName(const std::string& name,
                        const std::vector<const std::string*>& candidates);

// 一次编译最多报告多少条致命错误。超过后只汇总一行，避免手误刷屏
// （真实工程里一个漏写的大括号能连带产生上千条错误）。
constexpr int kMaxReportedErrors = 20;

// 统一的错误发射口：计数、上限、去重都在这里。
// 返回 true 表示这条应当输出。
bool emitError(Parser* p, const class ParseException& e);
bool emitError(Parser* p, const class LexerException& e);

// 热路径：成功时完全不算消息字符串。
template <class F>
inline void requireIf(Parser* p, Loc loc, bool ok, F&& build) {
    if (!ok) requireFail(p, loc, build());
}

// 当前作用域栈上，这个名字最内层的声明。没有就是空。
struct NameBind {
    enum class Kind { Local, Param };
    Kind kind = Kind::Local;
    VarDeclarator* decl = nullptr;
    FunctionDeclaration* fn = nullptr;
    int paramIndex = -1;
};
void pushBind(const std::string* name, NameBind bind);
void popBindsTo(size_t depth);
size_t bindDepth();
NameBind* topBind(const std::string* name);
// 按内容查：调用方的名字直接来自源码，不必先驻留成 std::string。
NameBind* topBind(const char* text, size_t length);

// 检查一条语句。这条里面的错误就地输出，后面的语句继续检查。
// 这是恢复点：异常不能继续向外传播，否则一次编译只能报第一个错误。
inline void analyzeStmt(Parser* p, BlockExprNode* scope, Node* stmt) {
    if (!stmt) return;
    try {
        stmt->semanticAnalysis(p, scope);
    } catch (const ParseException& e) {
        emitError(p, e);
    } catch (const LexerException& e) {
        emitError(p, e);
    }
}
Loc exprToken(Node* expr);
void checkCondition(Parser* p, BlockExprNode* b, ExprNode* cond, Loc at, const std::string& what);
void checkAssignable(Parser* p, Loc at, const Type& dst, const Type& src, const std::string& what);
void checkAccess(Parser* p, BlockExprNode* from, Loc at, ObjectDeclaration* owner,
                 Access access, const std::string& what);
void rejectLiteral(Parser* p, ExprNode* e, const std::string& where);
bool hasClass(Parser* p, const char* name, size_t len);
inline bool hasClass(Parser* p, const std::string& name) { return hasClass(p, name.data(), name.size()); }
inline bool hasClass(Parser* p, Text name) { return hasClass(p, name.data(), name.size()); }
Type declaredType(Parser* p, Loc token, int dimensions);
void checkCallArgs(Parser* p, BlockExprNode* b, FunctionDeclaration* fn,
                   ExprSpan args, Loc at,
                   bool ufcs, const Type& receiver, CallArgName* names = nullptr);
void applyExpected(ExprNode* e, const Type& expected);
void noteCapture(Parser* p, BlockExprNode* b, const ResolvedVar& found);
void noteThisCapture(Parser* p);
// 把源码顺序的实参绑到形参槽。成功时写入 names[i].slot；names 为空则按位置对应。
bool bindCallSlots(Parser* p, FunctionDeclaration* fn, ExprSpan args, CallArgName* names,
                   Loc at, bool ufcs, bool report);
bool isIntegerLiteral(ExprNode* expr);
i128 wrapTo(i128 v, const Type& t);
bool fitsType(i128 v, const Type& t);
void constOverflow(Parser* p, Loc at);
bool constEval(Parser* p, const ExprNode* e, ConstInt& out);
// 两个整数常量按运算符合并。constEval 与 switch case 常量共用这一份算术，
// 溢出与非法移位的诊断都从这里发出。
bool applyConstBinary(Parser* p, Loc at, TokEnum op, const ConstInt& left, const ConstInt& right, ConstInt& out);
bool applyConstUnary(Parser* p, Loc at, TokEnum op, const ConstInt& in, ConstInt& out);
void checkConstArithmetic(Parser* p, const ExprNode* e);
void checkShiftAmount(Parser* p, const Type& promotedLeft, ExprNode* right);
void checkLiteralInit(Parser* p, BlockExprNode* b, ArrayLiteralExpr* list, const Type& dst, Loc at);
// 声明维写了长度时，字面量元素个数不能超过该长度。
void checkFixedLiteralLength(Parser* p, VarDeclarator* d, ArrayLiteralExpr* list, Loc at);
// 能从声明看出结果是定长数组时返回真。形参、调用和切片看不出来。
bool knownFixedArray(ExprNode* e);
Type unifyArrayElements(Parser* p, BlockExprNode* b, ExprSpan elements, Loc at);
bool blockCanComplete(const StmtList& body);
bool canComplete(Node* s);
FunctionDeclaration* resolveConstructor(Parser* p, BlockExprNode* b, ObjectDeclaration* cls,
                                        ExprSpan args, Loc at, CallArgName* names = nullptr);
// 在候选重载中按实参选择；ufcs 时 receiver 占第一个形参。
FunctionDeclaration* resolveOverload(Parser* p, BlockExprNode* b,
                                     const std::vector<FunctionDeclaration*>& candidates,
                                     ExprSpan args, Loc at, bool ufcs, const Type& receiver,
                                     const std::string& displayName, CallArgName* names = nullptr);

}

#endif

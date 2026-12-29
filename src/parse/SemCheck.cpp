#include "Sem.h"
#include "../lexer/Token.h"
#include "../lexer/Lexer.h"
#include "../exception/ParseException.h"
#include <deque>
#include <sstream>
#include <unordered_map>
#include <cstdint>
#include <cstring>
#include <vector>

namespace {
struct BindLink {
    sem::NameBind bind;
    BindLink* prev = nullptr;
};

// 绑定栈的键按内容比较：源码里的名字直接查，不用先驻留成 std::string。
// push 时键指向驻留字符串（稳定），查找时指向源码片段，两边都只看内容。
struct BindKey {
    const char* p;
    std::size_t n;
};
struct BindKeyHash {
    std::size_t operator()(const BindKey& k) const {
        std::uint64_t h = 1469598103934665603ull;
        for (std::size_t i = 0; i < k.n; ++i) {
            h ^= static_cast<unsigned char>(k.p[i]);
            h *= 1099511628211ull;
        }
        return static_cast<std::size_t>(h);
    }
};
struct BindKeyEq {
    bool operator()(const BindKey& a, const BindKey& b) const {
        return a.n == b.n && (a.n == 0 || std::memcmp(a.p, b.p, a.n) == 0);
    }
};
std::unordered_map<BindKey, BindLink*, BindKeyHash, BindKeyEq> bindTop;
std::deque<BindLink> bindStore;
std::vector<BindKey> bindStack;
}

namespace sem {

void pushBind(const std::string* name, NameBind bind) {
    if (!name) return;
    const BindKey key{name->data(), name->size()};
    bindStore.push_back(BindLink{bind, bindTop[key]});
    bindTop[key] = &bindStore.back();
    bindStack.push_back(key);
}

void popBindsTo(size_t depth) {
    while (bindStack.size() > depth) {
        const BindKey key = bindStack.back();
        bindStack.pop_back();
        auto it = bindTop.find(key);
        if (it == bindTop.end()) continue;
        BindLink* link = it->second;
        if (link && link->prev) it->second = link->prev;
        else bindTop.erase(it);
    }
    // 整个栈清空后旧的链节点没人再引用，一起收回，避免长文件里持续增长。
    if (bindStack.empty()) bindStore.clear();
}

size_t bindDepth() { return bindStack.size(); }

NameBind* topBind(const std::string* name) {
    if (!name) return nullptr;
    return topBind(name->data(), name->size());
}

NameBind* topBind(const char* text, size_t length) {
    if (!text) return nullptr;
    auto it = bindTop.find(BindKey{text, length});
    if (it == bindTop.end() || !it->second) return nullptr;
    return &it->second->bind;
}

}

// 共用检查：报错、类型是否匹配、常量求值、语句能否执行完、构造函数怎么选。
namespace sem {

// 条件不成立就报错并停在这一处。一次编译只指出第一个错误。
[[noreturn]] void requireFail(Parser* p, Loc loc, const std::string& message) {
    throw ParseException(p->lexer, loc, message);
}

EvalScope::EvalScope(Parser* parser) : p(parser) {
    if (!p) return;
    if (p->evalDepth() >= kMaxEvalDepth) {
        // 用当前节点位置报错；节点的 loc 在调用方那里，这里给通用说明。
        throw ParseException(p->lexer, static_cast<Token*>(nullptr),
                             "表达式嵌套过深，请拆分成多条语句");
    }
    p->enterEval();
}

EvalScope::~EvalScope() {
    if (p) p->leaveEval();
}

namespace {

// 「想写的是不是这个」只对短名字有意义，也只需要知道距离是否超过阈值。
// 两条限制合起来把开销钉死：
//   - kSuggestMaxLen：名字超过这个长度就不再算距离（编辑距离是 O(n·m)，
//     两个 64 KB 的标识符会是 43 亿次单元运算）；
//   - kSuggestMaxDistance：超过阈值直接放弃，不必算出精确值。
constexpr size_t kSuggestMaxLen = 24;
constexpr int kSuggestMaxDistance = 2;

// 有界编辑距离：超过 bound 就提前返回 bound+1。
// 用两条长度 m+1 的栈上小数组（m <= kSuggestMaxLen），全程零分配。
int editDistanceBounded(const std::string& a, const std::string& b, int bound) {
    const size_t n = a.size(), m = b.size();
    if (n == 0) return static_cast<int>(m);
    if (m == 0) return static_cast<int>(n);
    // 长度差本身就超过阈值，不用算。
    const size_t diff = n > m ? n - m : m - n;
    if (diff > static_cast<size_t>(bound)) return bound + 1;

    int prev[kSuggestMaxLen + 1];
    int cur[kSuggestMaxLen + 1];
    for (size_t j = 0; j <= m; ++j) prev[j] = static_cast<int>(j);
    for (size_t i = 1; i <= n; ++i) {
        cur[0] = static_cast<int>(i);
        int rowMin = cur[0];
        for (size_t j = 1; j <= m; ++j) {
            const int cost = a[i - 1] == b[j - 1] ? 0 : 1;
            int best = prev[j] + 1;                                 // 删除
            if (cur[j - 1] + 1 < best) best = cur[j - 1] + 1;        // 插入
            if (prev[j - 1] + cost < best) best = prev[j - 1] + cost; // 替换
            cur[j] = best;
            if (best < rowMin) rowMin = best;
        }
        // 整行都超过阈值：后面的行只会更大，提前放弃。
        if (rowMin > bound) return bound + 1;
        for (size_t j = 0; j <= m; ++j) prev[j] = cur[j];
    }
    return prev[m];
}

} // 结束匿名命名空间

std::string suggestName(const std::string& name,
                        const std::vector<const std::string*>& candidates) {
    // 短名字允许 1 处差异，长名字允许 2 处。差值再大就不像笔误了，
    // 报一个完全不相关的名字反而误导。
    const int limit = name.size() >= 5 ? kSuggestMaxDistance : 1;
    // 超长名字不做建议：编辑距离代价随长度平方增长，而超长标识符本来就
    // 不可能是「笔误」，提示价值为零。
    if (name.size() > kSuggestMaxLen) return std::string();

    const std::string* best = nullptr;
    int bestDistance = limit + 1;
    for (const std::string* c : candidates) {
        if (!c || c->empty() || *c == name) continue;
        if (c->size() > kSuggestMaxLen) continue;
        const int d = editDistanceBounded(name, *c, limit);
        if (d < bestDistance) {
            bestDistance = d;
            best = c;
        }
    }
    return best ? *best : std::string();
}

bool emitError(Parser* p, const ParseException& e) {
    if (p) {
        // 上限以「已输出」为准，与 errorCount 分开：错误计数要一直累加，
        // 但输出到一定数量就停，只留一行汇总（在调用方收尾处输出）。
        if (p->reportedErrors() >= kMaxReportedErrors) {
            p->addError();
            p->markSuppressed();
            return false;
        }
        p->markReported();
    }
    diagnostic::emit(e.report(), diagnostic::colorSupported());
    if (p) p->addError();
    return true;
}

bool emitError(Parser* p, const LexerException& e) {
    if (p && p->reportedErrors() >= kMaxReportedErrors) {
        p->addError();
        p->markSuppressed();
        return false;
    }
    diagnostic::emit(e.report(), diagnostic::colorSupported());
    if (p) { p->markReported(); p->addError(); }
    return true;
}

namespace warnings {

namespace {

// 每个类别的开关状态。默认全开：关闭开关之前的行为就是这样，
// 用户不传任何 -W 参数时看到的诊断与以前完全一致。
//
// **注意这是进程级可变状态**：同一进程内并行编译多个目标会互相踩。
// 目前 build 模式的多目标要么串行、要么 posix_spawn 独立进程，
// 所以安全。若将来引入进程内并行编译，需要把开关改成随编译上下文传递。
//
// 不做显式初始化：`= {true, true}` 这类写法新增类别时会退化成聚合零初始化
// （即「默认关闭」），与上面这条约定正好相反，而且没有任何编译期提示。
// 改成默认构造的数组 + 启动时由 resetToDefault() 统一置为 true。
bool g_enabled[static_cast<int>(WarnKind::Count)] = {};
struct EnableAllWarnings {
    EnableAllWarnings() { for (bool& on : g_enabled) on = true; }
} g_enableAllWarnings;
bool g_asError = false;

} // 结束匿名命名空间

const char* flagName(WarnKind kind) {
    switch (kind) {
        case WarnKind::UnusedVariable: return "unused-variable";
        case WarnKind::UnreachableCode: return "unreachable-code";
        case WarnKind::Count: break;
    }
    return "?";
}

bool enabled(WarnKind kind) {
    const int i = static_cast<int>(kind);
    if (i < 0 || i >= static_cast<int>(WarnKind::Count)) return true;
    return g_enabled[i];
}

bool asError() { return g_asError; }

void appendFlagList(std::string& out) {
    for (int i = 0; i < static_cast<int>(WarnKind::Count); ++i) {
        if (i) out += " / ";
        out += flagName(static_cast<WarnKind>(i));
    }
}

void resetToDefault() {
    for (bool& on : g_enabled) on = true;
    g_asError = false;
}

bool apply(const std::vector<std::string>& flags, std::string& error) {
    resetToDefault();
    for (const std::string& f : flags) {
        if (!parseFlag(f)) {
            std::string list;
            appendFlagList(list);
            error = "未知的警告开关: " + f + "（可用类别为 " + list + "）";
            return false;
        }
    }
    return true;
}

bool parseFlag(const std::string& arg) {
    if (arg == "-w") {
        for (bool& on : g_enabled) on = false;
        return true;
    }
    if (arg == "-Wall") {
        for (bool& on : g_enabled) on = true;
        return true;
    }
    if (arg == "-Werror") {
        g_asError = true;
        return true;
    }
    // -Wno-<name> / -W<name>
    if (arg.rfind("-W", 0) != 0 || arg.size() <= 2) return false;
    std::string name = arg.substr(2);
    bool on = true;
    const std::string kNo = "no-";
    if (name.rfind(kNo, 0) == 0) {
        on = false;
        name = name.substr(kNo.size());
    }
    for (int i = 0; i < static_cast<int>(WarnKind::Count); ++i) {
        if (name == flagName(static_cast<WarnKind>(i))) {
            g_enabled[i] = on;
            return true;
        }
    }
    return false;
}

} // 结束命名空间 warnings

void warn(Parser* p, Loc loc, WarnKind kind, const std::string& message) {
    if (!warnings::enabled(kind)) return;
    // 没有 Parser 就没有源码上下文，位置与 snippet 都拿不到，
    // 与 emitError 一样直接放弃（而不是解引用空指针）。
    if (!p) return;
    // -Werror：按错误处理。计入失败但不中止分析，后面还能继续发现问题。
    const bool fatal = warnings::asError();
    // -Werror 时警告已经等同错误，必须和 emitError 用同一个上限，
    // 否则错误只打 20 条、警告却能刷屏。
    if (fatal && p && p->reportedErrors() >= kMaxReportedErrors) {
        p->addError();
        p->markSuppressed();
        return;
    }
    Token t = loc.token();
    diagnostic::emit(diagnostic::make(p->lexer, loc ? &t : nullptr, message, fatal),
                     diagnostic::colorSupported());
    if (fatal && p) { p->markReported(); p->addError(); }
}

// 给报错找一个位置。数组字面量、三元表达式没有自己的记号，就借用子表达式的。
Loc exprToken(Node* expr) {
    if (!expr) return Loc();
    if (auto x = as<TypeTestExpr>(expr)) return x->target();
    if (auto x = as<LiteralExpr>(expr)) return x->loc();
    if (auto x = as<VariableExpr>(expr)) return x->loc();
    if (auto x = as<BinaryExpr>(expr)) return x->opLoc();
    if (auto x = as<UnaryExpr>(expr)) return x->opLoc();
    if (auto x = as<PostfixExpr>(expr)) return x->opLoc();
    if (auto x = as<CallExpr>(expr)) return x->parenToken();
    if (auto x = as<MemberAccessExpr>(expr)) return x->memberName();
    if (auto x = as<NewExpr>(expr)) return x->constructorName();
    if (auto x = as<TypeCastExpr>(expr)) return x->typeToken();
    if (auto x = as<ArrayAccessExpr>(expr)) return exprToken(x->array);
    if (auto x = as<ArrayAppendExpr>(expr)) return x->bracket();
    if (auto x = as<ArraySliceExpr>(expr)) return x->bracket();
    if (auto x = as<ArrayLiteralExpr>(expr)) return x->elements().empty() ? Loc() : exprToken(x->elements()[0]);
    if (auto x = as<TernaryExpr>(expr)) return exprToken(x->condition);
    if (auto x = as<VarDeclarator>(expr)) return x->name();
    if (auto x = as<AwaitExpr>(expr)) return x->loc();
    if (auto x = as<AwaitGroupStatement>(expr)) return x->loc();
    if (auto x = as<AtomicStatement>(expr)) return x->loc();
    return expr->loc();
}

// if / while / for 的条件。数值、布尔、对象、字符串、var 可以，void 和数组不行。
// 数组既不是「空不空」，也不是「长度是不是 0」，所以这里直接拒绝。
// var 里如果装的是数组，编译期看不见，运行时再报错。
void checkCondition(Parser* p, BlockExprNode* b, ExprNode* cond, Loc at, const std::string& what) {
    Type t = cond->keepType(p, b);
    requireIf(p, at ? at : exprToken(cond), isConditionType(t),
              [&] { return what + "条件不能使用 " + t.toString() + " 类型"; });
}

// 右边能不能放进左边。规则在 assignable：子类可以赋给父类，int 可以赋给 int64，数组必须完全相同。
void checkAssignable(Parser* p, Loc at, const Type& dst, const Type& src, const std::string& what) {
    if (assignable(p, dst, src)) return;
    requireFail(p, at, what + "不能将 " + src.toString() + " 赋给 " + dst.toString());
}

// 私有成员只在声明它的类里能用。受保护成员在这个类和子类里能用。
void checkAccess(Parser* p, BlockExprNode* from, Loc at, ObjectDeclaration* owner,
                        Access access, const std::string& what) {
    if (canAccessMember(p, from, owner, access)) return;
    const std::string cls = owner ? owner->name().spell().str() : std::string();
    if (access == Access::Private) {
        throw ParseException(p->lexer, at, "私有" + what + " 只能在类 " + cls + " 内部访问");
    }
    throw ParseException(p->lexer, at, "受保护" + what + " 只能在类 " + cls + " 及其子类内部访问");
}

// 数组字面量现已允许用于传参、返回值与下标；保留入口供仍禁止的位置调用。
void rejectLiteral(Parser* p, ExprNode* e, const std::string& where) {
    if (as<ArrayLiteralExpr>(e)) {
        throw ParseException(p->lexer, exprToken(e), "数组字面量不能用于" + where + "，请先放入数组变量");
    }
}

// 这个名字是不是已经声明过的类。类的别名和原名指向同一份声明，所以两边都算有。
bool hasClass(Parser* p, const char* name, size_t len) {
    return p->classTable.get(name, len) != nullptr;
}

// 声明里写的类型。类名会收成声明时的原名。
//   import { Counter as C }
//   C x;          类型名记成 Counter，后面和 Counter 比较才对得上
// void 不能当变量类型。void[] 也在这里拒绝。
Type declaredType(Parser* p, Loc token, int dimensions) {
    Type t = Type::fromToken(token, dimensions);
    require(p, token, !t.isNone(), "无法识别的类型");
    if (t.kind == TokEnum::type_void) {
        // void[] 的 isVoid() 为假（它带维数），所以直接看种类。
        throw ParseException(p->lexer, token, "不能声明 void 变量");
    }
    if (t.isFunction() && dimensions > 0) {
        throw ParseException(p->lexer, token, "暂不支持函数类型的数组");
    }
    if (t.isClass() && !hasClass(p, t.name)) {
        throw ParseException(p->lexer, token, "未声明的类型 " + t.name);
    }
    if (t.isClass()) {
        auto it = p->classTable.find(t.name);
        if (it != p->classTable.end() && it->second) t.name = it->second->name().spell();
    }
    return t;
}

// 实参个数和类型。ufcs 时接收者占第一个形参，调用处不再写它。
//   自由函数 f(a, b)     写成 f(1, 2)
//   方法   o.m(a)        接收者是 o，实参从 a 开始
//   UFCS   o.f(a)        实际是 f(o, a)，o 的类型去对第一个形参
static bool sameParamName(const Param& param, Text name) {
    return param.name && param.name->size() == name.size() &&
           (name.empty() || std::memcmp(param.name->data(), name.data(), name.size()) == 0);
}

static ExprNode* argForExplicitSlot(ExprSpan args, CallArgName* names, uint32_t slot) {
    if (!names) return slot < args.size() ? args[slot] : nullptr;
    for (uint32_t i = 0; i < args.size(); ++i) {
        if (names[i].slot == slot) return args[i];
    }
    return nullptr;
}

bool bindCallSlots(Parser* p, FunctionDeclaration* fn, ExprSpan args, CallArgName* names,
                   Loc at, bool ufcs, bool report) {
    const size_t expected = fn->nparams;
    const size_t given = args.size() + (ufcs ? 1 : 0);
    if (expected != given) {
        if (!report) return false;
        std::ostringstream oss;
        oss << "函数 " << fn->name().spell() << " 需要 " << expected << " 个参数，实际 " << given << " 个";
        throw ParseException(p->lexer, at, oss.str());
    }
    const uint32_t explicitCount = static_cast<uint32_t>(args.size());
    if (!names) return true;

    std::vector<char> filled(explicitCount, 0);
    bool sawNamed = false;
    uint32_t nextPos = 0;
    const uint32_t paramBase = ufcs ? 1 : 0;
    for (uint32_t i = 0; i < explicitCount; ++i) {
        if (names[i].named()) {
            sawNamed = true;
            Text want = names[i].spell();
            int found = -1;
            for (uint16_t pidx = 0; pidx < fn->nparams; ++pidx) {
                if (sameParamName(fn->params[pidx], want)) {
                    found = static_cast<int>(pidx);
                    break;
                }
            }
            if (found < 0) {
                if (!report) return false;
                throw ParseException(p->lexer, names[i].loc(),
                                     "函数 " + fn->name().spell().str() + " 没有参数 " + want.str());
            }
            if (ufcs && found == 0) {
                if (!report) return false;
                throw ParseException(p->lexer, names[i].loc(),
                                     "UFCS 调用不能用命名参数指定接收者 " + want.str());
            }
            const uint32_t slot = static_cast<uint32_t>(found) - paramBase;
            if (filled[slot]) {
                if (!report) return false;
                throw ParseException(p->lexer, names[i].loc(),
                                     "参数 " + want.str() + " 已经传入");
            }
            filled[slot] = 1;
            names[i].slot = static_cast<uint16_t>(slot);
        } else {
            if (sawNamed) {
                if (!report) return false;
                throw ParseException(p->lexer, at, "命名参数之后不能再写位置参数");
            }
            if (nextPos >= explicitCount || filled[nextPos]) {
                if (!report) return false;
                throw ParseException(p->lexer, at, "位置参数无法对应到剩余形参");
            }
            filled[nextPos] = 1;
            names[i].slot = static_cast<uint16_t>(nextPos);
            ++nextPos;
        }
    }
    for (uint32_t slot = 0; slot < explicitCount; ++slot) {
        if (filled[slot]) continue;
        if (!report) return false;
        const uint32_t pidx = slot + paramBase;
        const std::string missing = fn->params[pidx].name ? *fn->params[pidx].name : std::to_string(pidx);
        throw ParseException(p->lexer, at, "缺少参数 " + missing);
    }
    return true;
}

void checkCallArgs(Parser* p, BlockExprNode* b, FunctionDeclaration* fn,
                          ExprSpan args, Loc at,
                          bool ufcs, const Type& receiver, CallArgName* names) {
    bindCallSlots(p, fn, args, names, at, ufcs, true);
    const size_t expected = fn->nparams;
    for (size_t i = 0; i < expected; ++i) {
        Type param = fn->paramType(i);
        Type arg;
        if (ufcs && i == 0) {
            arg = receiver;
        } else {
            const uint32_t slot = static_cast<uint32_t>(ufcs ? i - 1 : i);
            ExprNode* a = argForExplicitSlot(args, names, slot);
            if (auto* lit = as<ArrayLiteralExpr>(a)) {
                require(p, at, param.isArray(), "数组字面量只能用于数组参数");
                checkLiteralInit(p, b, lit, param, at);
                arg = param;
            } else {
                applyExpected(a, param);
                arg = a->keepType(p, b);
            }
        }
        checkAssignable(p, at, param, arg, "参数");
    }
}

// 纯整数字面量，不含负号。-1 是一元运算包着字面量 1，由 constEval 另外处理。
bool isIntegerLiteral(ExprNode* expr) {
    auto lit = as<LiteralExpr>(expr);
    if (!lit) return false;
    auto k = lit->tokenType();
    return k == TokEnum::NUM_DECIMAL || k == TokEnum::NUM_BINARY
        || k == TokEnum::NUM_OCTAL || k == TokEnum::NUM_HEX;
}

// 把任意宽的整数收进目标类型的位宽。无符号回绕；有符号收成该宽度的补码。
//   wrapTo(256, uint8) == 0
//   wrapTo(-1,  uint8) == 255
//   wrapTo(128, int8)  == -128
i128 wrapTo(i128 v, const Type& t) {
    const int bits = t.integerBits();
    const i128 mod = static_cast<i128>(1) << bits;
    i128 r = ((v % mod) + mod) % mod;
    if (!t.isUnsigned() && r >= (mod >> 1)) r -= mod;
    return r;
}

// 这个值是不是本来就在目标类型里，收位宽之后没有变。
// 有符号常量溢出用它判断：1 << 31 对 int 放不下，uint 则可以回绕。
bool fitsType(i128 v, const Type& t) { return wrapTo(v, t) == v; }

// 编译期就能看见的有符号溢出。运行时的有符号溢出不在这里管。
void constOverflow(Parser* p, Loc at) {
    throw ParseException(p->lexer, at, "常量表达式的有符号整数运算溢出");
}

// 整数常量的二元运算。移位与算术/位运算的溢出规则都收在这里，
// 字面量求值和 switch case 常量两处共用，避免规则分叉。
bool applyConstBinary(Parser* p, Loc at, TokEnum op, const ConstInt& left, const ConstInt& right, ConstInt& out) {
    const bool shift = op == TokEnum::SH_L || op == TokEnum::SH_R;
    if (!shift && op != TokEnum::ADD && op != TokEnum::MIN && op != TokEnum::MUL && op != TokEnum::DIV
        && op != TokEnum::MOD && op != TokEnum::AND && op != TokEnum::OR && op != TokEnum::XOR) return false;
    if (shift) {
        Type t = integerPromote(left.t);
        const int width = t.integerBits();
        if (right.v < 0) throw ParseException(p->lexer, at, "移位量不能为负数");
        if (right.v >= width) throw ParseException(p->lexer, at, "移位量达到或超过提升后的位宽");
        const int amount = static_cast<int>(right.v);
        const i128 value = wrapTo(left.v, t);
        if (op == TokEnum::SH_R) {
            out.v = value >> amount;
        } else if (t.isUnsigned()) {
            out.v = wrapTo(static_cast<i128>(static_cast<std::uint64_t>(value) << amount), t);
        } else {
            if (value < 0) throw ParseException(p->lexer, at, "负数不能左移");
            const u128 shifted = static_cast<u128>(value) << amount;
            const u128 limit = (static_cast<u128>(1) << (width - 1)) - 1;
            if (shifted > limit) constOverflow(p, at);
            out.v = static_cast<i128>(shifted);
        }
        out.t = t;
        return true;
    }
    Type t = usualArithmetic(left.t, right.t);
    if (!t.isInteger()) return false;
    const i128 a = wrapTo(left.v, t), b = wrapTo(right.v, t);
    const bool isSigned = !t.isUnsigned();
    i128 res = 0;
    switch (op) {
        case TokEnum::ADD:
        case TokEnum::MIN:
        case TokEnum::MUL:
            // 有符号溢出按补码回绕，和常见 C 编译器给出的结果一样。
            if (isSigned) {
                res = op == TokEnum::ADD ? a + b : op == TokEnum::MIN ? a - b : a * b;
            } else {
                const std::uint64_t ua = static_cast<std::uint64_t>(a), ub = static_cast<std::uint64_t>(b);
                const std::uint64_t ur = op == TokEnum::ADD ? ua + ub : op == TokEnum::MIN ? ua - ub : ua * ub;
                res = wrapTo(static_cast<i128>(ur), t);
            }
            break;
        case TokEnum::DIV:
            // 运行时把 INT_MIN / -1 回绕成 INT_MIN（见 irgen 的除法保护），
            // 常量求值跟随同一规则，不再报溢出。
            res = b == 0 ? 0 : a / b;
            break;
        case TokEnum::MOD: res = b == 0 ? 0 : a % b; break;
        case TokEnum::AND: res = a & b; break;
        case TokEnum::OR:  res = a | b; break;
        default:           res = a ^ b; break;
    }
    out.v = wrapTo(res, t);
    out.t = t;
    return true;
}

// 整数常量的一元运算。只处理 + - ~，其余返回 false。
bool applyConstUnary(Parser* p, Loc at, TokEnum op, const ConstInt& in, ConstInt& out) {
    (void)p;
    (void)at;
    if (op != TokEnum::MIN && op != TokEnum::ADD && op != TokEnum::TILDE) return false;
    Type t = integerPromote(in.t);
    const i128 value = wrapTo(in.v, t);
    i128 result = value;
    if (op == TokEnum::MIN) {
        result = -value;
    } else if (op == TokEnum::TILDE) {
        result = ~value;
    }
    out.v = wrapTo(result, t);
    out.t = t;
    return true;
}

// 整数常量表达式求值，只用于编译期诊断，不把语法树折成字面量。
// 只认整数字面量和 + - * / % & | ^ << >> ~。遇到变量、调用就返回 false，交给后面的检查。
//
//   1 + 2 * 3          能算，结果 7
//   x + 1              有变量，放弃
//   1 / 0              结果是 0，语言规定除零得 0，这里不报错
//   int 上限 + 1       有符号按补码回绕，得到 int 最小值
//   uint 上限 + 1      无符号回绕，不报错
//   1 << -1            移位量为负，报错
//   1 << 32            移位量达到 int 的位宽，报错
//   -1 写成字面量      词法是「负号 + 1」，按目标类型决定是 int 还是更宽的整数
bool constEval(Parser* p, const ExprNode* e, ConstInt& out) {
    if (auto lit = as<LiteralExpr>(e)) {
        if (!isIntegerLiteral(const_cast<ExprNode*>(e))) return false;
        std::uint64_t mag = 0;
        if (!parseIntegerLiteralValue(lit->loc(), mag)) return false;
        Type t = Type::fromLiteral(lit->loc());
        if (!t.isInteger()) return false;
        out.v = static_cast<i128>(mag);
        out.t = t;
        return true;
    }
    if (auto u = as<UnaryExpr>(e)) {
        const TokEnum op = u->opKind();
        if (op == TokEnum::MIN && isIntegerLiteral(u->operand)) {
            auto lit = static_cast<LiteralExpr*>(u->operand);
            std::uint64_t mag = 0;
            if (!parseIntegerLiteralValue(lit->loc(), mag)) return false;
            Type t = typeOfNegatedLiteral(lit->loc());
            if (t.isNone() || !t.isInteger()) return false;
            out.v = wrapTo(-static_cast<i128>(mag), t);
            out.t = t;
            return true;
        }
        ConstInt a;
        if (!constEval(p, u->operand, a)) return false;
        return applyConstUnary(p, u->opLoc(), op, a, out);
    }
    if (auto bin = as<BinaryExpr>(e)) {
        const TokEnum op = bin->opKind();
        ConstInt left, right;
        if (!constEval(p, bin->left, left) || !constEval(p, bin->right, right)) return false;
        return applyConstBinary(p, bin->opLoc(), op, left, right, out);
    }
    return false;
}

// 整棵表达式是整数常量时检查它(溢出、非法移位会抛出诊断)。
// 算术和位运算走一遍常量求值。算不出来就跳过；算出来溢出会在 constEval 里抛出。
void checkConstArithmetic(Parser* p, const ExprNode* e) {
    ConstInt ignored;
    constEval(p, e, ignored);
}

// 移位量是常量时检查范围；左操作数不必是常量。
// 移位量必须是编译期非负整数，并且小于左边提升后的位宽。
// 右边不是常量时不在这里报，运行时再处理。
//   1 << 31     int 提升后 32 位，31 合法
//   1 << 32     不合法
void checkShiftAmount(Parser* p, const Type& promotedLeft, ExprNode* right) {
    ConstInt amount;
    if (!constEval(p, right, amount)) return;
    Loc at = exprToken(right);
    if (amount.v < 0) {
        throw ParseException(p->lexer, at, "移位量不能为负数");
    }
    const int width = integerPromote(promotedLeft).integerBits();
    if (amount.v >= width) {
        throw ParseException(p->lexer, at, "移位量达到或超过提升后的位宽");
    }
}

// 用声明或左边的数组类型检查字面量，嵌套也按元素类型再进一层。
//   int a[2] = [1, 2];
//   int b[][] = [[1], [2, 3]];   内层各自按 int[] 检查
void checkLiteralInit(Parser* p, BlockExprNode* b, ArrayLiteralExpr* list, const Type& dst, Loc at) {
    require(p, at, dst.isArray(), "数组字面量只能用于数组");
    list->remember(dst);
    Type elem = dst.element();
    for (auto e : list->elements()) {
        if (auto sub = as<ArrayLiteralExpr>(e)) {
            checkLiteralInit(p, b, sub, elem, at);
        } else {
            checkAssignable(p, exprToken(e) ? exprToken(e) : at, elem, e->keepType(p, b), "数组元素");
        }
    }
}

static bool declFixedAt(VarDeclarator* d, size_t level) {
    if (!d) return false;
    ExprSpan dims = d->dims();
    return level < dims.size() && dims[level] != nullptr;
}

bool knownFixedArray(ExprNode* e) {
    size_t depth = 0;
    while (e) {
        if (auto* access = as<ArrayAccessExpr>(e)) {
            e = access->array;
            ++depth;
            continue;
        }
        if (auto* var = as<VariableExpr>(e)) return declFixedAt(var->decl, depth);
        if (auto* member = as<MemberAccessExpr>(e)) {
            if (member->kind() == MemberAccessExpr::Kind::Field ||
                member->kind() == MemberAccessExpr::Kind::StaticField)
                return declFixedAt(member->field, depth);
        }
        return false;
    }
    return false;
}

static void checkFixedLiteralAt(Parser* p, ExprSpan dims, size_t level, ArrayLiteralExpr* list, Loc at) {
    if (!list) return;
    if (level < dims.size() && dims[level]) {
        if (auto* lit = as<LiteralExpr>(dims[level])) {
            std::uint64_t n = 0;
            if (parseIntegerLiteralValue(lit->loc(), n) && list->elements().size() > n) {
                require(p, at, false, "定长数组的初始化元素不能超过声明长度");
            }
        }
    }
    Type elem = list->semType().element();
    if (!elem.isArray()) return;
    for (ExprNode* item : list->elements()) {
        if (auto* sub = as<ArrayLiteralExpr>(item))
            checkFixedLiteralAt(p, dims, level + 1, sub, at);
    }
}

void checkFixedLiteralLength(Parser* p, VarDeclarator* d, ArrayLiteralExpr* list, Loc at) {
    if (!d || !list) return;
    checkFixedLiteralAt(p, d->dims(), 0, list, at);
}

// 没有目标类型的数组字面量，自己从元素推出类型。空的 [ ] 推不出来。
//   [1, 2, 3]        int[]
//   [1, 2.0]         数值取通常算术转换，得到 double[]
//   [1, "a"]         两边都不能赋给对方，报类型不一致
Type unifyArrayElements(Parser* p, BlockExprNode* b, ExprSpan elements, Loc at) {
    if (elements.empty()) {
        throw ParseException(p->lexer, at, "空数组字面量需要声明类型");
    }
    Type common = elements[0]->keepType(p, b);
    for (size_t i = 1; i < elements.size(); ++i) {
        Type next = elements[i]->keepType(p, b);
        if (common.isNumeric() && next.isNumeric()) {
            common = usualArithmetic(common, next);
            continue;
        }
        if (assignable(p, common, next)) {
            continue;
        }
        if (assignable(p, next, common)) {
            common = next;
            continue;
        }
        throw ParseException(p->lexer, exprToken(elements[i]),
                             "数组元素类型不一致: " + common.toString() + " 与 " + next.toString());
    }
    common.dimensions += 1;
    return common;
}

// 条件是不是字面上的 true。只看记号，不计算表达式，也不看变量绑定。
//
//   while (true) {}       当成永远循环
//   while (1 == 1) {}     不是字面 true，当成可能结束
//   while (!false) {}     同样当成可能结束
//   bool true = false;
//   while (true) {}       记号仍是 true。true 允许被同名变量挡住，这里还没看绑定
static bool isTrueLiteral(ExprNode* e) {
    if (auto v = as<VariableExpr>(e)) return v->spell() == "true";
    if (auto l = as<LiteralExpr>(e)) return l->spell() == "true";
    return false;
}

bool canComplete(ExprNode* s);

// 语句列表能不能按顺序走完。中间有一条走不出去，后面的就不再看。
//   { return 1;  println(2); }    到 return 为止，结果是走不完
bool blockCanComplete(const StmtList& body) {
    for (Node* stmt : body) {
        if (!canComplete(stmt)) return false;
    }
    return true;
}

// 这段语句里有没有留给外层这个循环的 break 或 continue。
// 不进入更里面的循环，也不进入 defer：那里的 break 属于里面的循环。
// switch 自己吃掉 break，所以找 break 时看见 switch 就当没有。
//
//   while (true) { if (x) break; }     有 break，循环能离开
//   while (true) { while (true) break; }  里面的 break 不属于外面
//   while (true) { switch (x) { case 1 { break; } } }  这个 break 结束的是 switch
static bool containsLoopJump(Node* s, bool wantBreak) {
    if (!s) return false;
    if (auto j = as<JumpStatement>(s)) return j->isBreak() == wantBreak;
    if (auto blk = as<BlockStatement>(s)) {
        for (Node* x : blk->body) {
            if (containsLoopJump(x, wantBreak)) return true;
            if (!canComplete(x)) break;
        }
        return false;
    }
    if (auto i = as<IfStatement>(s)) {
        return containsLoopJump(i->thenBranch, wantBreak) || containsLoopJump(i->elseBranch, wantBreak);
    }
    if (auto t = as<TryStatement>(s)) {
        if (containsLoopJump(t->body, wantBreak)) return true;
        for (const CatchClause& c : t->catches) if (containsLoopJump(c.body, wantBreak)) return true;
        return false;
    }
    if (auto sw = as<SwitchStatement>(s)) {
        if (wantBreak) return false;
        for (auto& c : sw->cases) if (containsLoopJump(c.body,false)) return true;
    }
    if (auto a = as<AtomicStatement>(s)) return containsLoopJump(a->body, wantBreak);
    return false;
}

// 这条语句执行完后，能不能继续执行它后面的代码。
// 用来检查非 void 函数是不是每条路径都有 return。
//
//   return 1;            不能继续
//   if (c) return 1;     没有 else，条件为假时能继续
//   if (c) return 1; else return 2;   两边都不能继续
//   while (true) {}      字面 true 且没有 break，不能继续
//   while (true) { break; }   有 break，能继续
//   for (;;) {}          没写条件，和 while (true) 一样
//   for (int x : a) {}   范围可能是空的，能继续
//   switch 覆盖了全部取值，且每个分支都 return 或 throw，不能继续
//   try { return 1; } catch (Exception e) { return 2; }  两边都不能继续
bool canComplete(Node* s) {
    if (!s) return true;
    if (as<ReturnStatement>(s) || as<ThrowStatement>(s) || as<JumpStatement>(s)) {
        return false;
    }
    if (auto blk = as<BlockStatement>(s)) return blockCanComplete(blk->body);
    if (auto i = as<IfStatement>(s)) {
        if (!i->elseBranch) return true;
        return canComplete(i->thenBranch) || canComplete(i->elseBranch);
    }
    if (auto sw = as<SwitchStatement>(s)) {
        for (auto& c : sw->cases) {
            if (containsLoopJump(c.body,true) || canComplete(c.body)) return true;
        }
        return !sw->exhaustive;
    }
    if (auto w = as<WhileStatement>(s)) {
        return !isTrueLiteral(w->condition) || containsLoopJump(w->body, true);
    }
    if (auto d = as<DoWhileStatement>(s)) {
        if (containsLoopJump(d->body, true)) return true;
        if (isTrueLiteral(d->condition)) return false;
        return canComplete(d->body) || containsLoopJump(d->body, false);
    }
    if (as<RangeForStatement>(s)) return true;
    if (auto f = as<ForStatement>(s)) {
        const bool infinite = !f->condition || isTrueLiteral(f->condition);
        return !infinite || containsLoopJump(f->body, true);
    }
    if (auto t = as<TryStatement>(s)) {
        if (canComplete(t->body)) return true;
        for (const CatchClause& c : t->catches) if (canComplete(c.body)) return true;
        return false;
    }
    if (auto a = as<AtomicStatement>(s)) return canComplete(a->body);
    return true;
}
// 一个实参对一个形参有多贴。数字越小越贴。
//   0     类型相同
//   1     整数提升，或 float 到 double
//   2     其他允许的隐式转换，例如 int 到 int64
//   10+距离  对象实参是形参的子类，距离是继承了几层
static int argRank(Parser* p, const Type& param, const Type& arg) {
    if (param == arg) return 0;
    if (param.isClass() && arg.isClass() && param.dimensions == 0 && arg.dimensions == 0) {
        int distance = 0;
        ObjectDeclaration* cls = p->classTable.get(arg.name);
        while (cls) {
            if (cls->name().spell() == param.name.str()) return 10 + distance;
            if (!cls->extends()) break;
            cls = p->classTable.get(cls->extends().text, cls->extends().length);
            ++distance;
        }
        return 10 + distance;
    }
    if (param.dimensions == 0 && arg.dimensions == 0) {
        if (arg.isInteger() && param.isInteger() && integerPromote(arg) == param) return 1;
        if (arg.kind == TokEnum::type_float && param.kind == TokEnum::type_double) return 1;
    }
    return 2;
}

// 构造方法重载。先丢掉参数个数不对或某个参数根本不能赋的候选。
// 剩下的里面，必须有一个在每个参数上都不比别人差，并且至少有一个参数更贴。
// 否则报「需要对实参显式转换」。访问权限等选定之后再查。
//
//   new C(1)     同时有 C(int) 和 C(int64) 时选 C(int)，因为 int 比提升更贴
//   new C(d)     C(Animal) 和 C(Dog)，实参是 Dog 时选更近的 C(Dog)
//   new C(1)     C(int) 和 C(double) 都只是「能赋」，没有一个全面更好，就报错
static FunctionDeclaration* chooseConstructor(Parser* p, BlockExprNode* b, ObjectDeclaration* cls,
                                              ExprSpan args, Loc at, CallArgName* names) {
    std::vector<Type> sourceTypes;
    for (ExprNode* a : args) {
        if (auto* lit = as<ArrayLiteralExpr>(a)) {
            // 重载决议阶段尚不知形参数组类型；先按元素统一出字面量类型。
            sourceTypes.push_back(lit->keepType(p, b));
        } else {
            sourceTypes.push_back(a->keepType(p, b));
        }
    }
    std::vector<std::pair<FunctionDeclaration*, std::vector<int>>> candidates;
    std::vector<CallArgName> scratch;
    for (FunctionDeclaration* ctor : cls->ctors) {
        if (ctor->nparams != args.size()) continue;
        CallArgName* bound = names;
        if (names) {
            scratch.assign(names, names + args.size());
            bound = scratch.data();
        }
        if (!bindCallSlots(p, ctor, args, bound, at, false, false)) continue;
        std::vector<Type> argTypes(args.size());
        for (uint32_t i = 0; i < args.size(); ++i) {
            const uint16_t slot = bound ? bound[i].slot : static_cast<uint16_t>(i);
            argTypes[slot] = sourceTypes[i];
        }
        std::vector<int> ranks;
        bool ok = true;
        for (size_t i = 0; ok && i < args.size(); ++i) {
            Type param = ctor->paramType(i);
            ok = assignable(p, param, argTypes[i]);
            if (ok) ranks.push_back(argRank(p, param, argTypes[i]));
        }
        if (ok) candidates.push_back({ctor, ranks});
    }
    if (candidates.empty()) {
        std::string shown;
        for (size_t i = 0; i < sourceTypes.size(); ++i) shown += (i ? ", " : "") + sourceTypes[i].toString();
        throw ParseException(p->lexer, at, cls->name().spell() + " 没有匹配的构造方法(" + shown + ")");
    }
    for (size_t i = 0; i < candidates.size(); ++i) {
        bool best = true;
        for (size_t j = 0; best && j < candidates.size(); ++j) {
            if (i == j) continue;
            bool noWorse = true, better = false;
            for (size_t k = 0; k < args.size(); ++k) {
                if (candidates[i].second[k] > candidates[j].second[k]) noWorse = false;
                if (candidates[i].second[k] < candidates[j].second[k]) better = true;
            }
            best = noWorse && better;
        }
        if (best) {
            bindCallSlots(p, candidates[i].first, args, names, at, false, true);
            return candidates[i].first;
        }
    }
    throw ParseException(p->lexer, at, "无法唯一选择 " + cls->name().spell() + " 的构造方法，需要对实参显式转换");
}

// 按类上的构造方法决定调哪一个。
//   没有声明构造方法    返回空，调用处用默认构造
//   只有一个            直接按这个检查实参
//   多个                交给 chooseConstructor
FunctionDeclaration* resolveConstructor(Parser* p, BlockExprNode* b, ObjectDeclaration* cls,
                                              ExprSpan args, Loc at, CallArgName* names) {
    if (cls->ctors.empty()) return nullptr;
    if (cls->ctors.size() == 1) {
        checkCallArgs(p, b, cls->ctors[0], args, at, false, Type::none(), names);
        return cls->ctors[0];
    }
    return chooseConstructor(p, b, cls, args, at, names);
}

FunctionDeclaration* resolveOverload(Parser* p, BlockExprNode* b,
                                     const std::vector<FunctionDeclaration*>& candidates,
                                     ExprSpan args, Loc at, bool ufcs, const Type& receiver,
                                     const std::string& displayName, CallArgName* names) {
    if (candidates.empty()) return nullptr;
    if (candidates.size() == 1) {
        checkCallArgs(p, b, candidates[0], args, at, ufcs, receiver, names);
        return candidates[0];
    }
    std::vector<Type> sourceTypes;
    sourceTypes.reserve(args.size());
    for (ExprNode* a : args) {
        if (auto* lit = as<ArrayLiteralExpr>(a)) sourceTypes.push_back(lit->keepType(p, b));
        else sourceTypes.push_back(a->keepType(p, b));
    }
    std::vector<std::pair<FunctionDeclaration*, std::vector<int>>> ok;
    std::vector<CallArgName> scratch;
    const size_t explicitCount = args.size();
    const size_t paramCount = explicitCount + (ufcs ? 1 : 0);
    for (FunctionDeclaration* fn : candidates) {
        if (fn->nparams != paramCount) continue;
        CallArgName* bound = names;
        if (names) {
            scratch.assign(names, names + explicitCount);
            bound = scratch.data();
        }
        if (!bindCallSlots(p, fn, args, bound, at, ufcs, false)) continue;
        std::vector<Type> argTypes;
        argTypes.reserve(paramCount);
        if (ufcs) argTypes.push_back(receiver);
        std::vector<Type> explicitTypes(explicitCount);
        for (uint32_t i = 0; i < explicitCount; ++i) {
            const uint16_t slot = bound ? bound[i].slot : static_cast<uint16_t>(i);
            explicitTypes[slot] = sourceTypes[i];
        }
        for (Type t : explicitTypes) argTypes.push_back(t);
        std::vector<int> ranks;
        bool good = true;
        for (size_t i = 0; good && i < argTypes.size(); ++i) {
            Type param = fn->paramType(i);
            good = assignable(p, param, argTypes[i]);
            if (good) ranks.push_back(argRank(p, param, argTypes[i]));
        }
        if (good) ok.push_back({fn, ranks});
    }
    if (ok.empty()) {
        std::string shown;
        for (size_t i = 0; i < sourceTypes.size(); ++i)
            shown += (shown.empty() ? "" : ", ") + sourceTypes[i].toString();
        throw ParseException(p->lexer, at, displayName + " 没有匹配的重载(" + shown + ")");
    }
    for (size_t i = 0; i < ok.size(); ++i) {
        bool best = true;
        for (size_t j = 0; best && j < ok.size(); ++j) {
            if (i == j) continue;
            bool noWorse = true, better = false;
            for (size_t k = 0; k < paramCount; ++k) {
                if (ok[i].second[k] > ok[j].second[k]) noWorse = false;
                if (ok[i].second[k] < ok[j].second[k]) better = true;
            }
            best = noWorse && better;
        }
        if (best) {
            // 字面量实参按选定形参再定型。
            checkCallArgs(p, b, ok[i].first, args, at, ufcs, receiver, names);
            return ok[i].first;
        }
    }
    throw ParseException(p->lexer, at, "无法唯一选择 " + displayName + " 的重载，需要对实参显式转换");
}

}

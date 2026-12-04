#include "./ExprNode.h"
#include "./Type.h"
#include "../lexer/Token.h"
#include "../lexer/Lexer.h"
#include "../parse/Parser.h"
#include "../exception/ParseException.h"
#include <cmath>
#include "../lexer/Unicode.h"
#include "unicode/SwitchUnicode.h"
#include <algorithm>
#include <set>
#include <sstream>
#include <stdexcept>

static void require(Parser* p, Token* token, bool ok, const std::string& message) {
    if (!ok) {
        throw ParseException(p->lexer, token, message);
    }
}

static Token* exprToken(ExprNode* expr) {
    if (auto x = dynamic_cast<TypeTestExpr*>(expr)) return x->target;
    if (auto x = dynamic_cast<LiteralExpr*>(expr)) return x->token;
    if (auto x = dynamic_cast<VariableExpr*>(expr)) return x->token;
    if (auto x = dynamic_cast<BinaryExpr*>(expr)) return x->opToken;
    if (auto x = dynamic_cast<UnaryExpr*>(expr)) return x->opToken;
    if (auto x = dynamic_cast<PostfixExpr*>(expr)) return x->opToken;
    if (auto x = dynamic_cast<CallExpr*>(expr)) return x->parenToken;
    if (auto x = dynamic_cast<MemberAccessExpr*>(expr)) return x->memberName;
    if (auto x = dynamic_cast<NewExpr*>(expr)) return x->constructorName;
    if (auto x = dynamic_cast<TypeCastExpr*>(expr)) return x->typeToken;
    if (auto x = dynamic_cast<ArrayAccessExpr*>(expr)) return exprToken(x->array);
    if (auto x = dynamic_cast<ArrayAppendExpr*>(expr)) return x->bracket;
    if (auto x = dynamic_cast<ArraySliceExpr*>(expr)) return x->bracket;
    if (auto x = dynamic_cast<ArrayLiteralExpr*>(expr)) return x->elements.empty() ? nullptr : exprToken(x->elements[0]);
    if (auto x = dynamic_cast<TernaryExpr*>(expr)) return exprToken(x->condition);
    if (auto x = dynamic_cast<ExpressionStatement*>(expr)) return exprToken(x->expr);
    if (auto x = dynamic_cast<VarDeclarator*>(expr)) return x->name;
    if (auto x = dynamic_cast<AwaitExpr*>(expr)) return x->token;
    if (auto x = dynamic_cast<AwaitGroupStatement*>(expr)) return x->token;
    if (auto x = dynamic_cast<AtomicStatement*>(expr)) return x->token;
    return nullptr;
}

static void checkCondition(Parser* p, BlockExprNode* b, ExprNode* cond, Token* at, const std::string& what) {
    Type t = cond->inferType(p, b);
    require(p, at ? at : exprToken(cond), isConditionType(t),
            what + "条件不能使用 " + t.toString() + " 类型");
}

static void checkAssignable(Parser* p, Token* at, const Type& dst, const Type& src, const std::string& what) {
    require(p, at, assignable(p, dst, src),
            what + "不能将 " + src.toString() + " 赋给 " + dst.toString());
}

static void checkAccess(Parser* p, BlockExprNode* from, Token* at, ObjectDeclaration* owner,
                        Access access, const std::string& what) {
    if (canAccessMember(p, from, owner, access)) return;
    const std::string cls = owner ? owner->name->value : "";
    if (access == Access::Private) {
        throw ParseException(p->lexer, at, "私有" + what + " 只能在类 " + cls + " 内部访问");
    }
    throw ParseException(p->lexer, at, "受保护" + what + " 只能在类 " + cls + " 及其子类内部访问");
}

// 数组字面量只能出现在声明初始化和赋值右侧，不能作为实参或返回值。
static void rejectLiteral(Parser* p, ExprNode* e, const std::string& where) {
    if (dynamic_cast<ArrayLiteralExpr*>(e)) {
        throw ParseException(p->lexer, exprToken(e), "数组字面量不能用于" + where + "，请先放入数组变量");
    }
}

static bool hasClass(Parser* p, const std::string& name) {
    return p->classTable.find(name) != p->classTable.end();
}

static Type declaredType(Parser* p, Token* token, int dimensions) {
    Type t = Type::fromToken(token, dimensions);
    require(p, token, !t.isNone(), "无法识别的类型");
    if (t.isVoid() && dimensions == 0) {
        throw ParseException(p->lexer, token, "不能声明 void 变量");
    }
    if (t.isClass() && !hasClass(p, t.name)) {
        throw ParseException(p->lexer, token, "未声明的类型 " + t.name);
    }
    return t;
}

static void checkCallArgs(Parser* p, BlockExprNode* b, FunctionDeclaration* fn,
                          const std::vector<ExprNode*>& args, Token* at,
                          bool ufcs, const Type& receiver) {
    const size_t expected = fn->paramOrder.size();
    const size_t given = args.size() + (ufcs ? 1 : 0);
    if (expected != given) {
        std::ostringstream oss;
        oss << "函数 " << fn->name->value << " 需要 " << expected << " 个参数，实际 " << given << " 个";
        throw ParseException(p->lexer, at, oss.str());
    }
    size_t ai = 0;
    for (size_t i = 0; i < expected; ++i) {
        Type param = fn->paramType(i);
        if (!(ufcs && i == 0)) rejectLiteral(p, args[ai], "传参");
        Type arg = (ufcs && i == 0) ? receiver : args[ai++]->inferType(p, b);
        checkAssignable(p, at, param, arg, "参数");
    }
}

static bool isIntegerLiteral(ExprNode* expr) {
    auto lit = dynamic_cast<LiteralExpr*>(expr);
    if (!lit) return false;
    auto k = lit->token->tokenType;
    return k == TokEnum::NUM_INT || k == TokEnum::NUM_DECIMAL || k == TokEnum::NUM_BINARY
        || k == TokEnum::NUM_OCTAL || k == TokEnum::NUM_HEX;
}

// ---------------------------------------------------------------------------
// 整数常量表达式求值(只用于编译期诊断)
// 只覆盖整数字面量及其 + - * / % & | ^ << >> ~ 运算；遇到变量、调用等就放弃(返回 false)。
// 有符号结果溢出、负移位量、移位量超出位宽、负数左移都在这里报错；无符号运算按位宽回绕；
// 除数为零的结果是零(语言规定)。
// ---------------------------------------------------------------------------
using i128 = __int128;
using u128 = unsigned __int128;

struct ConstInt {
    i128 v = 0;
    Type t;
};

static i128 wrapTo(i128 v, const Type& t) {
    const int bits = t.integerBits();
    const i128 mod = static_cast<i128>(1) << bits;
    i128 r = ((v % mod) + mod) % mod;
    if (!t.isUnsigned() && r >= (mod >> 1)) r -= mod;
    return r;
}

static bool fitsType(i128 v, const Type& t) { return wrapTo(v, t) == v; }

static void constOverflow(Parser* p, Token* at) {
    throw ParseException(p->lexer, at, "常量表达式的有符号整数运算溢出");
}

static bool constEval(Parser* p, const ExprNode* e, ConstInt& out) {
    if (auto lit = dynamic_cast<const LiteralExpr*>(e)) {
        if (!isIntegerLiteral(const_cast<ExprNode*>(e))) return false;
        std::uint64_t mag = 0;
        if (!parseIntegerLiteralValue(lit->token, mag)) return false;
        Type t = Type::fromLiteral(lit->token);
        if (!t.isInteger()) return false;
        out.v = static_cast<i128>(mag);
        out.t = t;
        return true;
    }
    if (auto u = dynamic_cast<const UnaryExpr*>(e)) {
        const TokEnum op = u->opToken->tokenType;
        if (op == TokEnum::MIN && isIntegerLiteral(u->operand)) {
            auto lit = static_cast<LiteralExpr*>(u->operand);
            std::uint64_t mag = 0;
            if (!parseIntegerLiteralValue(lit->token, mag)) return false;
            Type t = typeOfNegatedLiteral(lit->token);
            if (t.isNone() || !t.isInteger()) return false;
            out.v = wrapTo(-static_cast<i128>(mag), t);
            out.t = t;
            return true;
        }
        if (op != TokEnum::MIN && op != TokEnum::ADD && op != TokEnum::TILDE) return false;
        ConstInt a;
        if (!constEval(p, u->operand, a)) return false;
        Type t = integerPromote(a.t);
        i128 v = wrapTo(a.v, t);
        i128 r = v;
        if (op == TokEnum::MIN) {
            r = -v;
            if (!t.isUnsigned() && !fitsType(r, t)) constOverflow(p, u->opToken);
        } else if (op == TokEnum::TILDE) {
            r = ~v;
        }
        out.v = wrapTo(r, t);
        out.t = t;
        return true;
    }
    if (auto bin = dynamic_cast<const BinaryExpr*>(e)) {
        const TokEnum op = bin->opToken->tokenType;
        const bool shift = op == TokEnum::SH_L || op == TokEnum::SH_R;
        if (!shift && op != TokEnum::ADD && op != TokEnum::MIN && op != TokEnum::MUL && op != TokEnum::DIV
            && op != TokEnum::MOD && op != TokEnum::AND && op != TokEnum::OR && op != TokEnum::XOR) return false;
        ConstInt l, r;
        if (!constEval(p, bin->left, l) || !constEval(p, bin->right, r)) return false;
        if (shift) {
            Type t = integerPromote(l.t);
            const int width = t.integerBits();
            if (r.v < 0) throw ParseException(p->lexer, bin->opToken, "移位量不能为负数");
            if (r.v >= width) throw ParseException(p->lexer, bin->opToken, "移位量达到或超过提升后的位宽");
            const int amount = static_cast<int>(r.v);
            const i128 lv = wrapTo(l.v, t);
            if (op == TokEnum::SH_R) {
                out.v = lv >> amount;
            } else if (t.isUnsigned()) {
                out.v = wrapTo(static_cast<i128>(static_cast<std::uint64_t>(lv) << amount), t);
            } else {
                if (lv < 0) throw ParseException(p->lexer, bin->opToken, "负数不能左移");
                u128 shifted = static_cast<u128>(lv) << amount;
                u128 limit = (static_cast<u128>(1) << (width - 1)) - 1;
                if (shifted > limit) constOverflow(p, bin->opToken);
                out.v = static_cast<i128>(shifted);
            }
            out.t = t;
            return true;
        }
        Type t = usualArithmetic(l.t, r.t);
        if (!t.isInteger()) return false;
        const i128 a = wrapTo(l.v, t), b = wrapTo(r.v, t);
        const bool isSigned = !t.isUnsigned();
        i128 res = 0;
        switch (op) {
            case TokEnum::ADD:
            case TokEnum::MIN:
            case TokEnum::MUL:
                if (isSigned) {
                    res = op == TokEnum::ADD ? a + b : op == TokEnum::MIN ? a - b : a * b;
                    if (!fitsType(res, t)) constOverflow(p, bin->opToken);
                } else {
                    std::uint64_t ua = static_cast<std::uint64_t>(a), ub = static_cast<std::uint64_t>(b);
                    std::uint64_t ur = op == TokEnum::ADD ? ua + ub : op == TokEnum::MIN ? ua - ub : ua * ub;
                    res = wrapTo(static_cast<i128>(ur), t);
                }
                break;
            case TokEnum::DIV:
                res = b == 0 ? 0 : a / b;
                if (isSigned && !fitsType(res, t)) constOverflow(p, bin->opToken);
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
    return false;
}

// 整棵表达式是整数常量时检查它(溢出、非法移位会抛出诊断)。
static void checkConstArithmetic(Parser* p, const ExprNode* e) {
    ConstInt ignored;
    constEval(p, e, ignored);
}

// 移位量是常量时检查范围；左操作数不必是常量。
static void checkShiftAmount(Parser* p, const Type& promotedLeft, ExprNode* right) {
    ConstInt amount;
    if (!constEval(p, right, amount)) return;
    Token* at = exprToken(right);
    if (amount.v < 0) {
        throw ParseException(p->lexer, at, "移位量不能为负数");
    }
    const int width = integerPromote(promotedLeft).integerBits();
    if (amount.v >= width) {
        throw ParseException(p->lexer, at, "移位量达到或超过提升后的位宽");
    }
}

// 以目标数组类型检查字面量(含嵌套)，每个元素必须能赋给元素类型。
static void checkLiteralInit(Parser* p, BlockExprNode* b, ArrayLiteralExpr* list, const Type& dst, Token* at) {
    require(p, at, dst.isArray(), "数组字面量只能用于数组");
    Type elem = dst.element();
    for (auto e : list->elements) {
        if (auto sub = dynamic_cast<ArrayLiteralExpr*>(e)) {
            checkLiteralInit(p, b, sub, elem, at);
        } else {
            checkAssignable(p, exprToken(e) ? exprToken(e) : at, elem, e->inferType(p, b), "数组元素");
        }
    }
}

static Type unifyArrayElements(Parser* p, BlockExprNode* b, const std::vector<ExprNode*>& elements, Token* at) {
    if (elements.empty()) {
        throw ParseException(p->lexer, at, "空数组字面量需要声明类型");
    }
    Type common = elements[0]->inferType(p, b);
    for (size_t i = 1; i < elements.size(); ++i) {
        Type next = elements[i]->inferType(p, b);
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

// 语句节点没有值类型。
Type ImportExpr::inferType(Parser* p, BlockExprNode* b) const {
    (void)p; (void)b;
    return Type::none();
}
bool ImportExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    (void)p; (void)b;
    return true;
}

Type ObjectDeclaration::inferType(Parser* p, BlockExprNode* b) const {
    (void)p; (void)b;
    return Type::none();
}
static std::string methodSignature(FunctionDeclaration* f) {
    std::string sig = f->resultType().toString() + "(";
    for (size_t i = 0; i < f->paramOrder.size(); ++i) sig += f->paramType(i).toString() + ",";
    return sig + ")";
}

// 子类里与基类同名的实例方法是重写，必须有相同的参数和返回类型，调用才能按实际类分派。
static void checkOverrides(Parser* p, ObjectDeclaration* cls) {
    for (ExprNode* member : cls->body) {
        auto m = dynamic_cast<FunctionDeclaration*>(member);
        if (!m || m->isStatic || m->isConstructor) continue;
        ObjectDeclaration* base = cls;
        for (int depth = 0; depth < 64 && base->extends; ++depth) {
            auto it = p->classTable.find(base->extends->value);
            if (it == p->classTable.end()) break;
            base = it->second;
            FunctionDeclaration* overridden = nullptr;
            for (ExprNode* candidate : base->body) {
                auto f = dynamic_cast<FunctionDeclaration*>(candidate);
                if (f && !f->isStatic && f->name->value == m->name->value) { overridden = f; break; }
            }
            if (!overridden) continue;
            require(p, m->name, methodSignature(m) == methodSignature(overridden),
                    "方法 " + cls->name->value + "." + m->name->value + " 重写了 " + base->name->value + "." +
                    m->name->value + "，但参数或返回类型不一致");
            break;
        }
    }
}

static FunctionDeclaration* resolveConstructor(Parser* p, BlockExprNode* b, ObjectDeclaration* cls,
                                              const std::vector<ExprNode*>& args, Token* at);

bool ObjectDeclaration::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    (void)b;
    ObjectDeclaration* base = nullptr;
    if (extends) {
        require(p, extends, hasClass(p, extends->value), "未声明的基类 " + extends->value);
        base = p->classTable.find(extends->value)->second;
    }
    auto self = const_cast<ObjectDeclaration*>(this);
    for (auto stmt : body) {
        stmt->semanticAnalysis(p, self);
    }
    // 本类没有构造函数时，沿用基类可访问的无参构造；基类只有带参数的构造函数就必须手写。
    if (ctors.empty() && base && !base->ctors.empty()) {
        bool hasNoArg = false;
        for (FunctionDeclaration* c : base->ctors) if (c->paramOrder.empty()) hasNoArg = true;
        require(p, name, hasNoArg,
                "类 " + name->value + " 需要构造函数，并显式调用基类 " + base->name->value + " 的构造函数");
        self->implicitBaseCtor = resolveConstructor(p, self, base, {}, name);
        checkAccess(p, self, name, base, self->implicitBaseCtor->access,
                    "构造函数 " + base->name->value);
    }
    checkOverrides(p, self);
    return true;
}

Type FunctionDeclaration::inferType(Parser* p, BlockExprNode* b) const {
    (void)p; (void)b;
    return resultType();
}
// ---- 控制流：非 void 函数必须每条路径都以 return 或 throw 结束 ----
static bool isTrueLiteral(ExprNode* e) {
    if (auto v = dynamic_cast<VariableExpr*>(e)) return v->token->value == "true";
    if (auto l = dynamic_cast<LiteralExpr*>(e)) return l->token->value == "true";
    return false;
}

static bool canComplete(ExprNode* s);

static bool blockCanComplete(const std::vector<ExprNode*>& body) {
    for (ExprNode* stmt : body) {
        if (!canComplete(stmt)) return false;
    }
    return true;
}

// s 里是否有指向外层这个循环的 break(wantBreak)或 continue。不进入嵌套循环和 defer。
static bool containsLoopJump(ExprNode* s, bool wantBreak) {
    if (!s) return false;
    if (auto j = dynamic_cast<JumpStatement*>(s)) return j->isBreak() == wantBreak;
    if (auto blk = dynamic_cast<BlockStatement*>(s)) {
        for (ExprNode* x : blk->body) {
            if (containsLoopJump(x, wantBreak)) return true;
            if (!canComplete(x)) break;
        }
        return false;
    }
    if (auto i = dynamic_cast<IfStatement*>(s)) {
        return containsLoopJump(i->thenBranch, wantBreak) || containsLoopJump(i->elseBranch, wantBreak);
    }
    if (auto t = dynamic_cast<TryStatement*>(s)) {
        if (containsLoopJump(t->body, wantBreak)) return true;
        for (const CatchClause& c : t->catches) if (containsLoopJump(c.body, wantBreak)) return true;
        return false;
    }
    if (auto sw = dynamic_cast<SwitchStatement*>(s)) {
        if (wantBreak) return false;
        for (auto& c : sw->cases) if (containsLoopJump(c.body,false)) return true;
    }
    if (auto a = dynamic_cast<AtomicStatement*>(s)) return containsLoopJump(a->body, wantBreak);
    return false;
}

// 语句能否正常执行到它后面。return、throw、break、continue 都不能；无限循环只能靠 break 离开。
static bool canComplete(ExprNode* s) {
    if (!s) return true;
    if (dynamic_cast<ReturnStatement*>(s) || dynamic_cast<ThrowStatement*>(s) || dynamic_cast<JumpStatement*>(s)) {
        return false;
    }
    if (auto blk = dynamic_cast<BlockStatement*>(s)) return blockCanComplete(blk->body);
    if (auto i = dynamic_cast<IfStatement*>(s)) {
        if (!i->elseBranch) return true;
        return canComplete(i->thenBranch) || canComplete(i->elseBranch);
    }
    if (auto sw = dynamic_cast<SwitchStatement*>(s)) {
        for (auto& c : sw->cases) {
            if (containsLoopJump(c.body,true) || canComplete(c.body)) return true;
        }
        return !sw->exhaustive;
    }
    if (auto w = dynamic_cast<WhileStatement*>(s)) {
        return !isTrueLiteral(w->condition) || containsLoopJump(w->body, true);
    }
    if (auto d = dynamic_cast<DoWhileStatement*>(s)) {
        if (containsLoopJump(d->body, true)) return true;
        if (isTrueLiteral(d->condition)) return false;
        return canComplete(d->body) || containsLoopJump(d->body, false);
    }
    if (auto f = dynamic_cast<ForStatement*>(s)) {
        if (f->isRange) return true;
        const bool infinite = !f->condition || isTrueLiteral(f->condition);
        return !infinite || containsLoopJump(f->body, true);
    }
    if (auto t = dynamic_cast<TryStatement*>(s)) {
        if (canComplete(t->body)) return true;
        for (const CatchClause& c : t->catches) if (canComplete(c.body)) return true;
        return false;
    }
    if (auto a = dynamic_cast<AtomicStatement*>(s)) return canComplete(a->body);
    return true;
}

static bool usesUnreadyMember(Parser* p, BlockExprNode* scope, ObjectDeclaration* cls, ExprNode* e) {
    if (!e) return false;
    if (auto v = dynamic_cast<VariableExpr*>(e)) {
        if (v->token->tokenType == TokEnum::THIS) return true;
        VarDeclarator* d = lookupVariableDecl(p, scope, v->token);
        if (!d) return false;
        for (ObjectDeclaration* c = cls; c;) {
            auto it = c->varTable.find(v->token->value);
            if (it != c->varTable.end() && it->second == d) return true;
            if (!c->extends) break;
            auto next = p->classTable.find(c->extends->value);
            c = next == p->classTable.end() ? nullptr : next->second;
        }
        return false;
    }
    if (auto x = dynamic_cast<BinaryExpr*>(e)) return usesUnreadyMember(p, scope, cls, x->left) || usesUnreadyMember(p, scope, cls, x->right);
    if (auto x = dynamic_cast<UnaryExpr*>(e)) return usesUnreadyMember(p, scope, cls, x->operand);
    if (auto x = dynamic_cast<PostfixExpr*>(e)) return usesUnreadyMember(p, scope, cls, x->left);
    if (auto x = dynamic_cast<CallExpr*>(e)) {
        if (usesUnreadyMember(p, scope, cls, x->callee)) return true;
        for (ExprNode* a : x->arguments) if (usesUnreadyMember(p, scope, cls, a)) return true;
        return false;
    }
    if (auto x = dynamic_cast<MemberAccessExpr*>(e)) return usesUnreadyMember(p, scope, cls, x->object);
    if (auto x = dynamic_cast<ArrayAccessExpr*>(e)) return usesUnreadyMember(p, scope, cls, x->array) || usesUnreadyMember(p, scope, cls, x->index);
    if (auto x = dynamic_cast<ArrayAppendExpr*>(e)) return usesUnreadyMember(p, scope, cls, x->array);
    if (auto x = dynamic_cast<ArraySliceExpr*>(e))
        return usesUnreadyMember(p, scope, cls, x->array) || usesUnreadyMember(p, scope, cls, x->lo) || usesUnreadyMember(p, scope, cls, x->hi);
    if (auto x = dynamic_cast<TernaryExpr*>(e))
        return usesUnreadyMember(p, scope, cls, x->condition) || usesUnreadyMember(p, scope, cls, x->thenExpr) || usesUnreadyMember(p, scope, cls, x->elseExpr);
    if (auto x = dynamic_cast<ArrayLiteralExpr*>(e)) {
        for (ExprNode* a : x->elements) if (usesUnreadyMember(p, scope, cls, a)) return true;
        return false;
    }
    if (auto x = dynamic_cast<NewExpr*>(e)) {
        for (ExprNode* a : x->arguments) if (usesUnreadyMember(p, scope, cls, a)) return true;
        return false;
    }
    if (auto x = dynamic_cast<TypeTestExpr*>(e)) return usesUnreadyMember(p,scope,cls,x->value);
    if (auto x = dynamic_cast<TypeCastExpr*>(e)) return usesUnreadyMember(p, scope, cls, x->expr);
    if (auto x = dynamic_cast<AwaitExpr*>(e)) return usesUnreadyMember(p, scope, cls, x->call);
    return false;
}

bool FunctionDeclaration::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    (void)b;
    if (isConstructor) {
        auto* cls = dynamic_cast<ObjectDeclaration*>(parent);
        ObjectDeclaration* base = nullptr;
        if (cls && cls->extends) {
            auto it = p->classTable.find(cls->extends->value);
            if (it != p->classTable.end()) base = it->second;
        }
        auto* self = const_cast<FunctionDeclaration*>(this);
        if (baseInitType) {
            require(p, baseInitType, base != nullptr, "没有基类，不能写基类初始化");
            require(p, baseInitType, base && baseInitType->value == base->name->value,
                    "只能初始化当前类的直接基类");
            for (ExprNode* arg : baseInitArgs) {
                require(p, exprToken(arg) ? exprToken(arg) : baseInitType, !usesUnreadyMember(p, self, cls, arg),
                        "基类构造实参不能使用 this 或尚未初始化的字段");
            }
            if (base->ctors.empty()) {
                require(p, baseInitType, baseInitArgs.empty(),
                        "基类 " + base->name->value + " 没有声明构造函数，只能写 " + base->name->value + "()");
            } else {
                self->baseCtor = resolveConstructor(p, self, base, baseInitArgs, baseInitType);
                checkAccess(p, self, baseInitType, base, self->baseCtor->access,
                            "构造函数 " + base->name->value);
            }
        } else if (base && !base->ctors.empty()) {
            throw ParseException(p->lexer, name,
                                 "构造函数必须调用直接基类 " + base->name->value + " 的构造函数");
        }
    }
    Type ret = resultType();
    if (ret.isVoid() && returnDims > 0) {
        throw ParseException(p->lexer, returnType, "void 不能作为数组元素类型");
    }
    if (ret.isClass() && !hasClass(p, ret.name)) {
        throw ParseException(p->lexer, returnType, "未声明的返回类型 " + ret.name);
    }
    for (size_t i = 0; i < paramOrder.size(); ++i) {
        auto it = varTable.find(paramOrder[i].first);
        if (it != varTable.end()) {
            throw ParseException(p->lexer, it->second->name, "变量名在函数形参中已存在");
        }
        Token* tok = paramOrder[i].second;
        Type pt = paramType(i);
        if (pt.isVoid()) {
            throw ParseException(p->lexer, tok, "参数不能是 void");
        }
        if (pt.isClass() && !hasClass(p, pt.name)) {
            throw ParseException(p->lexer, tok, "未声明的参数类型 " + pt.name);
        }
    }
    auto self = const_cast<FunctionDeclaration*>(this);
    for (auto stmt : body) {
        stmt->semanticAnalysis(p, self);
    }
    if (!ret.isVoid() && !isBuiltin && !intrinsic && blockCanComplete(body)) {
        throw ParseException(p->lexer, name, "函数 " + name->value + " 不是所有路径都有 return");
    }
    return true;
}

Type BlockStatement::inferType(Parser* p, BlockExprNode* b) const {
    (void)p; (void)b;
    return Type::none();
}
bool BlockStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    (void)b;
    auto self = const_cast<BlockStatement*>(this);
    for (const auto& stmt : body) {
        stmt->semanticAnalysis(p, self);
    }
    return true;
}

Type VarDeclarator::inferType(Parser* p, BlockExprNode* b) const {
    return declaredType(p, type, static_cast<int>(dimensions.size()));
}
bool VarDeclarator::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    Type dst = declaredType(p, type, static_cast<int>(dimensions.size()));
    if (initExpr) {
        if (auto list = dynamic_cast<ArrayLiteralExpr*>(initExpr)) {
            checkLiteralInit(p, b, list, dst, name);
        } else {
            Type src = initExpr->inferType(p, b);
            checkAssignable(p, name, dst, src, "初始化");
        }
    }
    return true;
}

Type BinaryExpr::inferType(Parser* p, BlockExprNode* b) const {
    const TokEnum op = opToken->tokenType;
    Type leftType = left->inferType(p, b);
    auto* rightList = dynamic_cast<ArrayLiteralExpr*>(right);
    if (rightList) {
        require(p, opToken, op == TokEnum::ASSIGN, "数组字面量只能用于声明初始化或 = 赋值");
    }
    Type rightType = rightList ? Type::none() : right->inferType(p, b);

    if (Token::getAssignment(opToken)) {
        if (dynamic_cast<ArrayAppendExpr*>(left) || dynamic_cast<ArraySliceExpr*>(left)) {
            require(p, opToken, !(dynamic_cast<ArraySliceExpr*>(left) && leftType.isString()), "字符串不支持切片赋值");
            require(p, opToken, op == TokEnum::ASSIGN,
                    dynamic_cast<ArrayAppendExpr*>(left) ? "追加写法 a[] 只支持 = 赋值" : "切片赋值只支持 =");
            if (rightList) {
                checkLiteralInit(p, b, rightList, leftType, opToken);
            } else {
                checkAssignable(p, opToken, leftType, rightType, "赋值");
            }
            return leftType;
        }
        if (auto m = dynamic_cast<MemberAccessExpr*>(left)) {
            Type recv = m->opToken->tokenType == TokEnum::FIND_STATIC ? Type::none() : m->object->inferType(p, b);
            require(p, opToken, !(recv.isArray() && (m->memberName->value == "length" || m->memberName->value == "capacity")),
                    "数组的 length 和 capacity 是只读属性");
            require(p, opToken, !(recv.isString() && (m->memberName->value == "length" || m->memberName->value == "byteLength")),
                    "字符串的 length 和 byteLength 是只读属性");
        }
        if (auto var = dynamic_cast<VariableExpr*>(left)) {
            if ((var->token->value == "true" || var->token->value == "false")
                && lookupVariable(p, b, var->token).isNone()) {
                throw ParseException(p->lexer, opToken, "不能给 true/false 赋值");
            }
            if (var->token->tokenType == TokEnum::THIS) {
                throw ParseException(p->lexer, opToken, "不能给 this 赋值");
            }
        }
        require(p, opToken, writableLocation(left), "赋值左侧需要可写位置");
        if (auto access = dynamic_cast<ArrayAccessExpr*>(left)) {
            Type arr = access->array->inferType(p, b);
            require(p, opToken, !arr.isString(), "字符串不支持按下标修改");
        }
        if (op == TokEnum::ASSIGN) {
            if (rightList) {
                checkLiteralInit(p, b, rightList, leftType, opToken);
            } else {
                checkAssignable(p, opToken, leftType, rightType, "赋值");
            }
            return leftType;
        }
        if (op == TokEnum::TILDE_ASS) {
            require(p, opToken, leftType.isString() || leftType.isArray(),
                    "拼接赋值左侧需要 string 或数组");
            if (leftType.isArray()) {
                require(p, opToken, leftType == rightType, "数组合并要求两边类型相同");
            } else {
                require(p, opToken, isConcatPiece(rightType),
                        "不能把 " + rightType.toString() + " 拼接到 string");
            }
            return leftType;
        }
        Type computed;
        if (op == TokEnum::ADD_ASS || op == TokEnum::MIN_ASS || op == TokEnum::MUL_ASS || op == TokEnum::DIV_ASS) {
            require(p, opToken, leftType.isNumeric() && rightType.isNumeric() && !leftType.isArray(),
                    "算术复合赋值需要数值类型");
            computed = usualArithmetic(leftType, rightType);
        } else {
            require(p, opToken, leftType.isInteger() && rightType.isInteger(),
                    "位运算复合赋值需要整数类型");
            if (op == TokEnum::SHL_ASS || op == TokEnum::SHR_ASS) {
                computed = integerPromote(leftType);
                checkShiftAmount(p, leftType, right);
            } else {
                computed = usualArithmetic(leftType, rightType);
            }
        }
        (void)computed;
        return leftType;
    }

    if (leftType.isNull() || rightType.isNull()) {
        Type other = leftType.isNull() ? rightType : leftType;
        require(p,opToken,(op == TokEnum::EQ || op == TokEnum::NOT_EQ) &&
                (other.isNull() || other.isVar() || other.isClass() || other.isArray()),
                "null 只能与 var 或引用类型进行相等比较");
        return Type::boolean();
    }
    require(p,opToken,!leftType.isVar() && !rightType.isVar(),
            "var 运算前必须显式断言为静态类型");

    if (op == TokEnum::TILDE) {
        if (leftType.isArray() || rightType.isArray()) {
            require(p, opToken, leftType == rightType && leftType.isArray(),
                    "数组合并要求两边是相同的数组类型");
            return leftType;
        }
        require(p, opToken, isConcatPiece(leftType) && isConcatPiece(rightType),
                "拼接不支持 " + leftType.toString() + " ~ " + rightType.toString());
        return Type::str();
    }

    if (op == TokEnum::AND_AND || op == TokEnum::OR_OR) {
        require(p, opToken, isConditionType(leftType) && isConditionType(rightType),
                "逻辑运算需要可判断真假的操作数");
        return Type::boolean();
    }

    if (op == TokEnum::EQ || op == TokEnum::NOT_EQ) {
        if (leftType.isClass() && rightType.isClass()) {
            require(p, opToken, relatedObjects(p, leftType, rightType),
                    "对象比较需要相同或存在继承关系的类型");
            return Type::boolean();
        }
        if (leftType.isString() && rightType.isString()) {
            return Type::boolean();
        }
        if (leftType.isWchar() && rightType.isWchar()) {
            return Type::boolean();
        }
        if (leftType.isWchar() && rightType.isChar()) {
            return Type::boolean();
        }
        if (leftType.isChar() && rightType.isWchar()) {
            return Type::boolean();
        }
        if (leftType.isNumeric() && rightType.isNumeric()) {
            return Type::boolean();
        }
        require(p, opToken, leftType == rightType, "相等比较类型不兼容");
        return Type::boolean();
    }

    if (op == TokEnum::LT || op == TokEnum::GT || op == TokEnum::LE || op == TokEnum::GE) {
        if (leftType.isString() && rightType.isString()) {
            return Type::boolean();
        }
        if ((leftType.isWchar() || leftType.isChar()) && (rightType.isWchar() || rightType.isChar())) {
            return Type::boolean();
        }
        require(p, opToken, leftType.isNumeric() && rightType.isNumeric(),
                "关系比较需要数值或字符串");
        return Type::boolean();
    }

    if (op == TokEnum::SH_L || op == TokEnum::SH_R) {
        require(p, opToken, leftType.isInteger() && rightType.isInteger(), "移位需要整数操作数");
        require(p, opToken, !leftType.isWchar() && !rightType.isWchar(), "wchar 不参与移位");
        checkShiftAmount(p, leftType, right);
        checkConstArithmetic(p, this);
        return integerPromote(leftType);
    }

    if (op == TokEnum::MOD || op == TokEnum::AND || op == TokEnum::OR || op == TokEnum::XOR) {
        require(p, opToken, leftType.isInteger() && rightType.isInteger(),
                opToken->value + " 需要整数操作数");
        checkConstArithmetic(p, this);
        return usualArithmetic(leftType, rightType);
    }

    require(p, opToken, leftType.isNumeric() && rightType.isNumeric(),
            "算术运算需要数值类型，得到 " + leftType.toString() + " 与 " + rightType.toString());
    require(p, opToken, !leftType.isWchar() && !rightType.isWchar(), "wchar 不隐式参与整数算术");
    checkConstArithmetic(p, this);
    return usualArithmetic(leftType, rightType);
}
bool BinaryExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    inferType(p, b);
    return true;
}

Type IfStatement::inferType(Parser* p, BlockExprNode* b) const {
    (void)p; (void)b;
    return Type::none();
}
bool IfStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    checkCondition(p, b, condition, exprToken(condition), "if ");
    thenBranch->semanticAnalysis(p, b);
    if (elseBranch) {
        elseBranch->semanticAnalysis(p, b);
    }
    return true;
}

Type WhileStatement::inferType(Parser* p, BlockExprNode* b) const {
    (void)p; (void)b;
    return Type::none();
}
bool WhileStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    checkCondition(p, b, condition, exprToken(condition), "while ");
    body->semanticAnalysis(p, b);
    return true;
}

Type DoWhileStatement::inferType(Parser* p, BlockExprNode* b) const {
    (void)p; (void)b;
    return Type::none();
}
bool DoWhileStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    body->semanticAnalysis(p, b);
    checkCondition(p, b, condition, exprToken(condition), "do while ");
    return true;
}

Type VariableExpr::inferType(Parser* p, BlockExprNode* b) const {
    if (token->tokenType == TokEnum::THIS) {
        auto fn = enclosingFunction(b);
        require(p, token, fn != nullptr, "this 只能用在方法中");
        require(p, token, !fn->isStatic, "静态方法没有 this");
        auto cls = enclosingClass(b);
        require(p, token, cls != nullptr, "this 只能用在实例方法中");
        return Type::object(cls->name->value);
    }
    Type found = lookupVariable(p, b, token);
    if (found.isNone() && (token->value == "true" || token->value == "false")) {
        return Type::boolean();
    }
    require(p, token, !found.isNone(), "未声明的变量无法使用");
    return found;
}
bool VariableExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    inferType(p, b);
    return true;
}

Type LiteralExpr::inferType(Parser* p, BlockExprNode* b) const {
    (void)b;
    if (token->tokenType == TokEnum::NUM_DOUBLE) {
        try {
            size_t idx = 0;
            double v = std::stod(token->value, &idx);
            if (idx != token->value.size() || !std::isfinite(v)) {
                throw std::runtime_error("bad");
            }
        } catch (...) {
            throw ParseException(p->lexer, token, "无法表示为有限 double 的字面量");
        }
        return Type::floating64();
    }
    if (token->tokenType == TokEnum::NUM_DECIMAL || token->tokenType == TokEnum::NUM_BINARY
        || token->tokenType == TokEnum::NUM_OCTAL || token->tokenType == TokEnum::NUM_HEX
        || token->tokenType == TokEnum::NUM_INT) {
        std::uint64_t value = 0;
        require(p, token, parseIntegerLiteralValue(token, value), "整数字面量超出 uint64 范围");
    }
    Type t = Type::fromLiteral(token);
    require(p, token, !t.isNone(), "无法识别的字面量类型");
    return t;
}
bool LiteralExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    inferType(p, b);
    return true;
}

Type UnaryExpr::inferType(Parser* p, BlockExprNode* b) const {
    const TokEnum op = opToken->tokenType;
    if (op == TokEnum::MIN && isIntegerLiteral(operand)) {
        auto lit = static_cast<LiteralExpr*>(operand);
        std::uint64_t mag = 0;
        require(p, lit->token, parseIntegerLiteralValue(lit->token, mag), "整数字面量超出 uint64 范围");
        Type t = typeOfNegatedLiteral(lit->token);
        require(p, opToken, !t.isNone(), "无法对字面量取负");
        return t;
    }
    Type t = operand->inferType(p, b);
    if (op == TokEnum::NOT) {
        require(p, opToken, isConditionType(t), "逻辑非需要可判断真假的操作数");
        return Type::boolean();
    }
    if (op == TokEnum::TILDE) {
        require(p, opToken, t.isInteger(), "按位取反需要整数");
        checkConstArithmetic(p, this);
        return integerPromote(t);
    }
    if (op == TokEnum::ADD || op == TokEnum::MIN) {
        require(p, opToken, t.isNumeric(), "正负号需要数值类型");
        checkConstArithmetic(p, this);
        if (t.isFloat()) {
            return t.kind == TokEnum::type_double ? Type::floating64() : Type::floating();
        }
        return integerPromote(t);
    }
    if (op == TokEnum::ADD_ADD || op == TokEnum::MIN_MIN) {
        require(p, opToken, writableLocation(operand), "自增或自减需要可写变量");
        require(p, opToken, t.isNumeric() && !t.isWchar(), "wchar 不支持自增减");
        return t;
    }
    throw ParseException(p->lexer, opToken, "无法识别的一元运算");
}
bool UnaryExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    inferType(p, b);
    return true;
}

// 内部函数(__ 开头)直接对应运行时入口，只有标准库可以调用。
static void checkIntrinsic(Parser* p, Token* at, FunctionDeclaration* fn) {
    require(p, at, !fn->intrinsic || p->isStd, "内部函数 " + fn->name->value + " 只能在标准库中使用");
}

Type CallExpr::inferType(Parser* p, BlockExprNode* b) const {
    if (auto member = dynamic_cast<MemberAccessExpr*>(callee)) {
        const std::string& name = member->memberName->value;
        if (member->opToken->tokenType == TokEnum::FIND_STATIC) {
            // 类名::静态方法(...)
            auto cls = dynamic_cast<VariableExpr*>(member->object);
            require(p, member->opToken, cls != nullptr, "静态调用需要类名");
            require(p, cls->token, hasClass(p, cls->token->value), "未声明的类 " + cls->token->value);
            FunctionDeclaration* method = lookupMethod(p, Type::object(cls->token->value), name);
            require(p, member->memberName, method != nullptr, cls->token->value + " 没有方法 " + name);
            require(p, member->memberName, method->isStatic, "实例方法 " + name + " 需要通过对象调用");
            checkAccess(p, b, member->memberName, methodOwner(p, Type::object(cls->token->value), name),
                        method->access, "方法 " + cls->token->value + "::" + name);
            checkCallArgs(p, b, method, arguments, parenToken, false, Type::none());
            return method->resultType();
        }
        Type recv = member->object->inferType(p, b);
        if ((recv.isArray() || recv.isString()) && name == "dup") {
            require(p, parenToken, arguments.empty(), "dup() 不接受参数");
            return recv;
        }
        if (FunctionDeclaration* method = lookupMethod(p, recv, name)) {
            require(p, member->memberName, !method->isStatic, "静态方法 " + name + " 需要通过类名调用(类名::方法)");
            checkAccess(p, b, member->memberName, methodOwner(p, recv, name), method->access,
                        "方法 " + recv.name + "." + name);
            checkCallArgs(p, b, method, arguments, parenToken, false, Type::none());
            return method->resultType();
        }
        // UFCS 规则 1：实例成员(含继承成员)优先；存在但不能按方法调用时直接报错，不回退到自由函数。
        if (recv.isClass() && lookupField(p, recv, name)) {
            throw ParseException(p->lexer, member->memberName, "成员 " + name + " 是字段，不能按方法调用");
        }
        if (FunctionDeclaration* fn = lookupFunction(p, name)) {
            // UFCS 规则 4：自由函数名被局部变量、形参或字段遮蔽时拒绝。
            require(p, member->memberName, lookupVariable(p, b, member->memberName).isNone(),
                    "自由函数 " + name + " 被同名变量遮蔽，不能按 UFCS 调用");
            checkIntrinsic(p, member->memberName, fn);
            checkCallArgs(p, b, fn, arguments, parenToken, true, recv);
            return fn->resultType();
        }
        throw ParseException(p->lexer, member->memberName, "未找到方法 " + name);
    }
    auto var = dynamic_cast<VariableExpr*>(callee);
    require(p, parenToken, var != nullptr, "只能调用函数或方法");
    FunctionDeclaration* fn = lookupFunction(p, var->token->value);
    require(p, var->token, fn != nullptr, "未声明的函数 " + var->token->value);
    checkIntrinsic(p, var->token, fn);
    checkCallArgs(p, b, fn, arguments, parenToken, false, Type::none());
    return fn->resultType();
}
bool CallExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    inferType(p, b);
    return true;
}

Type ArrayAccessExpr::inferType(Parser* p, BlockExprNode* b) const {
    Type arr = array->inferType(p, b);
    rejectLiteral(p, index, "索引");
    Type idx = index->inferType(p, b);
    require(p, exprToken(index), idx.isInteger(), "下标必须是整数");
    if (arr.isString()) {
        return Type::wideChar();
    }
    require(p, exprToken(array), arr.isArray(), arr.toString() + " 不能按下标访问");
    return arr.element();
}
bool ArrayAccessExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    inferType(p, b);
    return true;
}

Type ArrayAppendExpr::inferType(Parser* p, BlockExprNode* b) const {
    require(p, bracket, assignTarget, "追加写法 a[] 只能作为 = 赋值的左侧");
    Type arr = array->inferType(p, b);
    require(p, bracket, arr.isArray(), arr.toString() + " 不能使用追加写法 a[]");
    return arr.element();
}
bool ArrayAppendExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    inferType(p, b);
    return true;
}

Type ArraySliceExpr::inferType(Parser* p, BlockExprNode* b) const {
    Type arr = array->inferType(p, b);
    require(p, bracket, arr.isArray() || arr.isString(), arr.toString() + " 不能切片");
    for (ExprNode* e : {lo, hi}) {
        if (!e) continue;
        rejectLiteral(p, e, "切片端点");
        Type t = e->inferType(p, b);
        require(p, exprToken(e) ? exprToken(e) : bracket, t.isInteger(), "切片端点必须是整数");
    }
    return arr;
}
bool ArraySliceExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    inferType(p, b);
    return true;
}

Type MemberAccessExpr::inferType(Parser* p, BlockExprNode* b) const {
    const bool viaClass = opToken->tokenType == TokEnum::FIND_STATIC;
    Type recv = viaClass ? Type::none() : object->inferType(p, b);   // 类名::成员 的类名不是表达式
    const std::string& name = memberName->value;
    if (viaClass) {
        auto var = dynamic_cast<VariableExpr*>(object);
        require(p, opToken, var != nullptr, "静态访问需要类名");
        Type cls = Type::object(var->token->value);
        require(p, var->token, hasClass(p, var->token->value), "未声明的类 " + var->token->value);
        recv = cls;
    }
    if (recv.isArray() && (name == "length" || name == "capacity")) {
        return Type::unsignedInteger64();
    }
    if (recv.isString() && (name == "length" || name == "byteLength")) {
        return Type::integer();
    }
    if (VarDeclarator* field = lookupField(p, recv, name)) {
        bool viaClass = opToken->tokenType == TokEnum::FIND_STATIC;
        require(p, memberName, field->isStatic == viaClass,
                field->isStatic ? "静态字段 " + name + " 需要通过类名访问(类名::字段)"
                                : "实例字段 " + name + " 需要通过对象访问");
        checkAccess(p, b, memberName, fieldOwner(p, recv, name), field->access,
                    "字段 " + recv.name + (viaClass ? "::" : ".") + name);
        return Type::fromToken(field->type, static_cast<int>(field->dimensions.size()));
    }
    if (lookupMethod(p, recv, name) || lookupFunction(p, name)) {
        throw ParseException(p->lexer, memberName, "方法 " + name + " 需要通过调用使用");
    }
    throw ParseException(p->lexer, memberName, recv.toString() + " 没有成员 " + name);
}
bool MemberAccessExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    inferType(p, b);
    return true;
}

Type PostfixExpr::inferType(Parser* p, BlockExprNode* b) const {
    Type t = left->inferType(p, b);
    require(p, opToken, writableLocation(left), "自增或自减需要可写位置");
    if (auto access = dynamic_cast<ArrayAccessExpr*>(left)) {
        Type arr = access->array->inferType(p, b);
        require(p, opToken, !arr.isString(), "字符串不支持按下标修改");
    }
    require(p, opToken, t.isNumeric() && !t.isWchar(), "wchar 不支持自增减");
    return t;
}
bool PostfixExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    inferType(p, b);
    return true;
}

Type TernaryExpr::inferType(Parser* p, BlockExprNode* b) const {
    checkCondition(p, b, condition, exprToken(condition), "三元表达式");
    Type a = thenExpr->inferType(p, b);
    Type c = elseExpr->inferType(p, b);
    if (a.isNumeric() && c.isNumeric()) {
        return usualArithmetic(a, c);
    }
    if (a == c) {
        return a;
    }
    if (assignable(p, a, c)) {
        return a;
    }
    if (assignable(p, c, a)) {
        return c;
    }
    throw ParseException(p->lexer, exprToken(condition),
                         "三元表达式分支类型不兼容: " + a.toString() + " 与 " + c.toString());
}
bool TernaryExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    inferType(p, b);
    return true;
}

Type ArrayLiteralExpr::inferType(Parser* p, BlockExprNode* b) const {
    if (elements.empty()) {
        return Type::none();
    }
    return unifyArrayElements(p, b, elements, exprToken(elements[0]));
}
bool ArrayLiteralExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    inferType(p, b);
    return true;
}

// 实参到形参的匹配等级，越小越好：0 精确；1 类型提升；2 其他隐式转换；对象参数 10+到基类的距离。
static int argRank(Parser* p, const Type& param, const Type& arg) {
    if (param == arg) return 0;
    if (param.isClass() && arg.isClass() && param.dimensions == 0 && arg.dimensions == 0) {
        int distance = 0;
        auto it = p->classTable.find(arg.name);
        while (it != p->classTable.end() && it->second) {
            if (it->second->name->value == param.name) return 10 + distance;
            if (!it->second->extends) break;
            it = p->classTable.find(it->second->extends->value);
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

// 构造方法重载：优先精确匹配，再考虑提升和其他隐式转换，对象参数优先更近的基类。
// 必须有一个候选在每个参数上都不差于其他候选，否则要求显式转换。选定后才检查访问权限。
static FunctionDeclaration* chooseConstructor(Parser* p, BlockExprNode* b, ObjectDeclaration* cls,
                                              const std::vector<ExprNode*>& args, Token* at) {
    std::vector<Type> argTypes;
    for (ExprNode* a : args) {
        rejectLiteral(p, a, "传参");
        argTypes.push_back(a->inferType(p, b));
    }
    std::vector<std::pair<FunctionDeclaration*, std::vector<int>>> candidates;
    for (FunctionDeclaration* ctor : cls->ctors) {
        if (ctor->paramOrder.size() != args.size()) continue;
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
        for (size_t i = 0; i < argTypes.size(); ++i) shown += (i ? ", " : "") + argTypes[i].toString();
        throw ParseException(p->lexer, at, cls->name->value + " 没有匹配的构造方法(" + shown + ")");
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
        if (best) return candidates[i].first;
    }
    throw ParseException(p->lexer, at, "无法唯一选择 " + cls->name->value + " 的构造方法，需要对实参显式转换");
}

static FunctionDeclaration* resolveConstructor(Parser* p, BlockExprNode* b, ObjectDeclaration* cls,
                                              const std::vector<ExprNode*>& args, Token* at) {
    if (cls->ctors.empty()) return nullptr;
    if (cls->ctors.size() == 1) {
        checkCallArgs(p, b, cls->ctors[0], args, at, false, Type::none());
        return cls->ctors[0];
    }
    return chooseConstructor(p, b, cls, args, at);
}

Type NewExpr::inferType(Parser* p, BlockExprNode* b) const {
    require(p, constructorName, hasClass(p, constructorName->value),
            "未声明的类 " + constructorName->value);
    ObjectDeclaration* found = p->classTable.find(constructorName->value)->second;
    cls = found;
    ctor = resolveConstructor(p, b, found, arguments, constructorName);
    if (ctor) {
        require(p, constructorName, !ctor->isStatic, "构造方法 " + constructorName->value + " 不能是静态方法");
        checkAccess(p, b, constructorName, found, ctor->access, "构造方法 " + constructorName->value);
    } else if (sameClassOrDerived(p, Type::object("Exception"), Type::object(constructorName->value))) {
        // 异常类的隐式构造：可选的 message 字符串。
        require(p, constructorName, arguments.size() <= 1,
                constructorName->value + " 最多接受一个 message 参数");
        if (arguments.size() == 1) {
            checkAssignable(p, constructorName, Type::str(), arguments[0]->inferType(p, b), "异常 message");
        }
    } else {
        require(p, constructorName, arguments.empty(),
                constructorName->value + " 没有匹配的构造函数");
    }
    return Type::object(constructorName->value);
}
bool NewExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    inferType(p, b);
    return true;
}

// 常量浮点值(浮点字面量及其负号)；其他表达式不参与超范围检查。
static bool constFloat(const ExprNode* e, double& out) {
    if (auto lit = dynamic_cast<const LiteralExpr*>(e)) {
        if (lit->token->tokenType != TokEnum::NUM_DOUBLE) return false;
        out = std::stod(lit->token->value);
        return true;
    }
    if (auto u = dynamic_cast<const UnaryExpr*>(e)) {
        if (u->opToken->tokenType != TokEnum::MIN) return false;
        if (!constFloat(u->operand, out)) return false;
        out = -out;
        return true;
    }
    return false;
}

// 浮点转整数向零截断；截断结果必须落在目标整数范围内(NaN 与无穷大不合法)。
static bool floatFitsInt(double d, const Type& dst) {
    if (!(std::fabs(d) < 18446744073709551616.0)) return false;  // 2^64；同时拒绝 NaN
    const i128 t = static_cast<i128>(std::trunc(d));
    const int bits = dst.integerBits();
    const bool uns = dst.isUnsigned();
    const i128 lo = uns ? 0 : -(static_cast<i128>(1) << (bits - 1));
    const i128 hi = uns ? (static_cast<i128>(1) << bits) - 1 : (static_cast<i128>(1) << (bits - 1)) - 1;
    return t >= lo && t <= hi;
}

// wchar 的合法标量：0..0x10FFFF，排除代理项 U+D800..U+DFFF。
static bool validScalarValue(i128 v) {
    return v >= 0 && v <= 0x10FFFF && !(v >= 0xD800 && v <= 0xDFFF);
}

Type TypeCastExpr::inferType(Parser* p, BlockExprNode* b) const {
    Type dst = Type::fromToken(typeToken, 0);
    require(p, typeToken, !dst.isNone() && !dst.isVoid(), "无效的转换目标类型");
    if (dst.isClass() && !hasClass(p, dst.name)) {
        throw ParseException(p->lexer, typeToken, "未声明的类型 " + dst.name);
    }
    Type src = expr->inferType(p, b);
    if (dst == src) { return dst; }
    if (src.isNull()) {
        require(p,typeToken,dst.isVar() || dst.isClass(),"null 只能转换为 var 或引用类型");
        return dst;
    }
    if (dst.isVar() || src.isVar()) {
        require(p,typeToken,(dst.isVar() && src.canBoxVar()) || (src.isVar() && dst.canBoxVar()),
                "var 当前仅支持标量和 string 的包装与严格断言");
        return dst;
    }
    if (dst.isInteger() && src.isFloat()) {
        double d = 0;
        if (constFloat(expr, d) && !floatFitsInt(d, dst)) {
            throw ParseException(p->lexer, exprToken(expr),
                                 "常量浮点数超出 " + dst.toString() + " 的范围");
        }
    }
    if (dst.isNumeric() && src.isNumeric()) {
        return dst;
    }
    if (dst.isWchar() && src.isInteger()) {
        ConstInt c;
        if (constEval(p, expr, c) && !validScalarValue(c.v)) {
            throw ParseException(p->lexer, exprToken(expr),
                                 "常量 " + std::to_string(static_cast<long long>(c.v)) + " 不是合法的 wchar 标量");
        }
    }
    if (dst.isWchar() && (src.isInteger() || src.isChar() || src.isWchar())) {
        return dst;
    }
    if (dst.isInteger() && src.isWchar()) {
        return dst;
    }
    if (dst.isClass() && src.isClass() && relatedObjects(p, dst, src)) {
        return dst;
    }
    throw ParseException(p->lexer, typeToken,
                         "不能将 " + src.toString() + " 转换为 " + dst.toString());
}
bool TypeCastExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    inferType(p, b);
    return true;
}

Type ExpressionStatement::inferType(Parser* p, BlockExprNode* b) const {
    return expr->inferType(p, b);
}
bool ExpressionStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    expr->inferType(p, b);
    return true;
}

Type ReturnStatement::inferType(Parser* p, BlockExprNode* b) const {
    (void)p; (void)b;
    return Type::none();
}
bool ReturnStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    FunctionDeclaration* fn = enclosingFunction(b);
    require(p, value ? exprToken(value) : (fn ? fn->name : nullptr), fn != nullptr, "return 必须写在函数中");
    Type ret = fn->resultType();
    if (ret.isVoid()) {
        require(p, fn->name, value == nullptr, "void 函数不能返回值");
        return true;
    }
    require(p, fn->name, value != nullptr, "非 void 函数需要返回值");
    rejectLiteral(p, value, "返回值");
    Type got = value->inferType(p, b);
    checkAssignable(p, exprToken(value), ret, got, "返回值");
    return true;
}

Type ForStatement::inferType(Parser* p, BlockExprNode* b) const {
    (void)p; (void)b;
    return Type::none();
}
bool ForStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    BlockExprNode* inner = scope;
    if (isRange) {
        // 右侧数组表达式按外层作用域解析。
        Type arr = rangeExpr->inferType(p, b);
        require(p, rangeName, arr.isArray() && arr.dimensions == 1, "范围遍历只支持一维数组");
        Type var = declaredType(p, rangeType, 0);
        checkAssignable(p, rangeName, var, arr.element(), "范围遍历");
    } else {
        for (auto item : init) {
            item->semanticAnalysis(p, inner);
        }
        if (condition) {
            checkCondition(p, inner, condition, exprToken(condition), "for ");
        }
        for (auto item : update) {
            item->inferType(p, inner);
        }
    }
    body->semanticAnalysis(p, inner);
    return true;
}

Type JumpStatement::inferType(Parser* p, BlockExprNode* b) const {
    (void)p; (void)b;
    return Type::none();
}
bool JumpStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    (void)p; (void)b;
    return true;
}

// ---------------------------------------------------------------------------
// 异常、清理与协程
// ---------------------------------------------------------------------------
static bool isExceptionType(Parser* p, const Type& t) {
    return t.isClass() && t.dimensions == 0 && hasClass(p, t.name) &&
           sameClassOrDerived(p, Type::object("Exception"), t);
}

Type ThrowStatement::inferType(Parser* p, BlockExprNode* b) const {
    (void)p; (void)b;
    return Type::none();
}
bool ThrowStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    if (value) {
        Type t = value->inferType(p, b);
        require(p, token, isExceptionType(p, t), "throw 只能抛出 Exception 或其派生类对象，实际 " + t.toString());
    }
    return true;
}

Type DeferStatement::inferType(Parser* p, BlockExprNode* b) const {
    (void)p; (void)b;
    return Type::none();
}
bool DeferStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    (void)b;
    body->semanticAnalysis(p, b);
    return true;
}

Type TryStatement::inferType(Parser* p, BlockExprNode* b) const {
    (void)p; (void)b;
    return Type::none();
}
bool TryStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    body->semanticAnalysis(p, b);
    require(p, token, !catches.empty(), "try 后至少需要一个 catch");
    for (size_t i = 0; i < catches.size(); ++i) {
        const CatchClause& c = catches[i];
        Type t = Type::object(c.type->value);
        require(p, c.type, hasClass(p, c.type->value), "未声明的类型 " + c.type->value);
        require(p, c.type, isExceptionType(p, t), "catch 只能捕获 Exception 或其派生类");
        for (size_t j = 0; j < i; ++j) {
            Type earlier = Type::object(catches[j].type->value);
            require(p, c.type, !sameClassOrDerived(p, earlier, t),
                    "catch (" + c.type->value + ") 已被前面的 catch (" + catches[j].type->value + ") 覆盖");
        }
        c.body->semanticAnalysis(p, c.scope);
    }
    return true;
}

static FunctionDeclaration* concurrentCallee(Parser* p, BlockExprNode* b, ExprNode* call, Token* at, const char* what) {
    auto c = dynamic_cast<CallExpr*>(call);
    require(p, at, c != nullptr, std::string(what) + " 后面必须是函数或方法调用");
    c->inferType(p, b);
    FunctionDeclaration* fn = nullptr;
    size_t extra = 0;
    if (auto m = dynamic_cast<MemberAccessExpr*>(c->callee)) {
        const std::string& name = m->memberName->value;
        if (m->opToken->tokenType == TokEnum::FIND_STATIC) {
            auto cls = dynamic_cast<VariableExpr*>(m->object);
            require(p, at, cls != nullptr, "静态调用需要类名");
            fn = lookupMethod(p, Type::object(cls->token->value), name);
            require(p, at, fn != nullptr, std::string(what) + " 找不到被调用的函数");
            require(p, at, fn->paramOrder.size() <= 32, "协程调用最多 32 个参数(含实例方法的接收者)");
            return fn;
        }
        Type recv = m->object->inferType(p, b);
        require(p, at, !((recv.isArray() || recv.isString()) && name == "dup"), std::string(what) + " 不支持 dup()");
        if ((fn = lookupMethod(p, recv, name))) {
            extra = (enclosingClass(fn->parent) && !fn->isStatic) ? 1 : 0;
        } else {
            fn = lookupFunction(p, name);
        }
    } else if (auto v = dynamic_cast<VariableExpr*>(c->callee)) {
        fn = lookupFunction(p, v->token->value);
    }
    require(p, at, fn != nullptr, std::string(what) + " 找不到被调用的函数");
    require(p, at, !fn->isBuiltin, std::string(what) + " 不能用于内建函数 " + fn->name->value);
    require(p, at, fn->paramOrder.size() + extra <= 32,
            "协程调用最多 32 个参数(含实例方法的接收者)");
    return fn;
}

Type GoStatement::inferType(Parser* p, BlockExprNode* b) const {
    (void)p; (void)b;
    return Type::none();
}
bool GoStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    concurrentCallee(p, b, call, token, "go");
    return true;
}

Type AwaitExpr::inferType(Parser* p, BlockExprNode* b) const {
    FunctionDeclaration* fn = concurrentCallee(p, b, call, token, "await");
    return fn->resultType();
}
bool AwaitExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    inferType(p, b);
    return true;
}

// ---------------------------------------------------------------------------
// 结构化 await 并发清单与 Canceller 校验
// ---------------------------------------------------------------------------

namespace {

struct VarIdentity {
    const VarDeclarator* decl = nullptr;
    const FunctionDeclaration* paramFn = nullptr;
    int paramIndex = -1;
    bool isField = false;

    bool valid() const { return decl != nullptr || paramFn != nullptr; }
    bool operator<(const VarIdentity& o) const {
        if (decl != o.decl) return decl < o.decl;
        if (paramFn != o.paramFn) return paramFn < o.paramFn;
        return paramIndex < o.paramIndex;
    }
    bool operator==(const VarIdentity& o) const {
        return decl == o.decl && paramFn == o.paramFn && paramIndex == o.paramIndex;
    }
};

VarIdentity resolveVarIdentity(Parser* p, BlockExprNode* b, Token* tok, Type* outType = nullptr) {
    VarIdentity id;
    if (!tok || tok->tokenType == TokEnum::THIS) return id;
    for (BlockExprNode* cur = b; cur; cur = cur->parent) {
        auto it = cur->varTable.find(tok->value);
        if (it != cur->varTable.end() && it->second && localVisibleAt(cur, it->second, tok)) {
            id.decl = it->second;
            id.isField = dynamic_cast<ObjectDeclaration*>(cur) != nullptr;
            if (outType) *outType = Type::fromToken(it->second->type, static_cast<int>(it->second->dimensions.size()));
            return id;
        }
        if (auto fn = dynamic_cast<FunctionDeclaration*>(cur)) {
            for (size_t i = 0; i < fn->paramOrder.size(); ++i) {
                if (fn->paramOrder[i].first == tok->value) {
                    id.paramFn = fn;
                    id.paramIndex = static_cast<int>(i);
                    if (outType) *outType = fn->paramType(i);
                    return id;
                }
            }
        }
    }
    if (p) {
        auto git = p->varTable.find(tok->value);
        if (git != p->varTable.end() && git->second) {
            id.decl = git->second;
            if (outType) *outType = Type::fromToken(git->second->type, static_cast<int>(git->second->dimensions.size()));
            return id;
        }
    }
    return id;
}

bool isStdCancellerType(Parser* p, const Type& t) {
    if (!p || !t.isClass()) return false;
    auto it = p->classTable.find(t.name);
    ObjectDeclaration* cls = it == p->classTable.end() ? nullptr : it->second;
    while (cls) {
        if (cls->name->value == "Canceller" && cls->isStd && cls->module == "std.task") return true;
        if (!cls->extends) break;
        auto next = p->classTable.find(cls->extends->value);
        cls = next == p->classTable.end() ? nullptr : next->second;
    }
    return false;
}

void checkNoReceiverRead(Parser* p, BlockExprNode* b, ExprNode* e, const std::set<VarIdentity>& receivers) {
    if (!e) return;
    if (auto* v = dynamic_cast<VariableExpr*>(e)) {
        VarIdentity id = resolveVarIdentity(p, b, v->token);
        if (id.valid() && receivers.count(id)) {
            throw ParseException(p->lexer, v->token,
                                 "await 并发清单中的表达式不能直接读取本组的接收变量 " + v->token->value);
        }
        return;
    }
    if (auto* bin = dynamic_cast<BinaryExpr*>(e)) {
        if (bin->opToken->tokenType == TokEnum::ASSIGN) {
            // 单纯变量赋值 `x = rhs` 只写入 x，不读取 x；下标或成员赋值左侧的基对象/下标仍被读取。
            if (auto* arr = dynamic_cast<ArrayAccessExpr*>(bin->left)) {
                checkNoReceiverRead(p, b, arr->array, receivers);
                checkNoReceiverRead(p, b, arr->index, receivers);
            } else if (auto* ap = dynamic_cast<ArrayAppendExpr*>(bin->left)) {
                checkNoReceiverRead(p, b, ap->array, receivers);
            } else if (auto* sl = dynamic_cast<ArraySliceExpr*>(bin->left)) {
                checkNoReceiverRead(p, b, sl->array, receivers);
                checkNoReceiverRead(p, b, sl->lo, receivers);
                checkNoReceiverRead(p, b, sl->hi, receivers);
            } else if (auto* mem = dynamic_cast<MemberAccessExpr*>(bin->left)) {
                if (mem->opToken->tokenType != TokEnum::FIND_STATIC) {
                    checkNoReceiverRead(p, b, mem->object, receivers);
                }
            } else if (!dynamic_cast<VariableExpr*>(bin->left)) {
                checkNoReceiverRead(p, b, bin->left, receivers);
            }
            checkNoReceiverRead(p, b, bin->right, receivers);
            return;
        }
        checkNoReceiverRead(p, b, bin->left, receivers);
        checkNoReceiverRead(p, b, bin->right, receivers);
        return;
    }
    if (auto* u = dynamic_cast<UnaryExpr*>(e)) {
        checkNoReceiverRead(p, b, u->operand, receivers);
        return;
    }
    if (auto* pf = dynamic_cast<PostfixExpr*>(e)) {
        checkNoReceiverRead(p, b, pf->left, receivers);
        return;
    }
    if (auto* c = dynamic_cast<CallExpr*>(e)) {
        if (auto* m = dynamic_cast<MemberAccessExpr*>(c->callee)) {
            if (m->opToken->tokenType != TokEnum::FIND_STATIC) {
                checkNoReceiverRead(p, b, m->object, receivers);
            }
        }
        for (auto* arg : c->arguments) checkNoReceiverRead(p, b, arg, receivers);
        return;
    }
    if (auto* m = dynamic_cast<MemberAccessExpr*>(e)) {
        if (m->opToken->tokenType != TokEnum::FIND_STATIC) {
            checkNoReceiverRead(p, b, m->object, receivers);
        }
        return;
    }
    if (auto* arr = dynamic_cast<ArrayAccessExpr*>(e)) {
        checkNoReceiverRead(p, b, arr->array, receivers);
        checkNoReceiverRead(p, b, arr->index, receivers);
        return;
    }
    if (auto* ap = dynamic_cast<ArrayAppendExpr*>(e)) {
        checkNoReceiverRead(p, b, ap->array, receivers);
        return;
    }
    if (auto* sl = dynamic_cast<ArraySliceExpr*>(e)) {
        checkNoReceiverRead(p, b, sl->array, receivers);
        checkNoReceiverRead(p, b, sl->lo, receivers);
        checkNoReceiverRead(p, b, sl->hi, receivers);
        return;
    }
    if (auto* t = dynamic_cast<TernaryExpr*>(e)) {
        checkNoReceiverRead(p, b, t->condition, receivers);
        checkNoReceiverRead(p, b, t->thenExpr, receivers);
        checkNoReceiverRead(p, b, t->elseExpr, receivers);
        return;
    }
    if (auto* al = dynamic_cast<ArrayLiteralExpr*>(e)) {
        for (auto* el : al->elements) checkNoReceiverRead(p, b, el, receivers);
        return;
    }
    if (auto* n = dynamic_cast<NewExpr*>(e)) {
        for (auto* arg : n->arguments) checkNoReceiverRead(p, b, arg, receivers);
        return;
    }
    if (auto* tt = dynamic_cast<TypeTestExpr*>(e)) { checkNoReceiverRead(p,b,tt->value,receivers); return; }
    if (auto* tc = dynamic_cast<TypeCastExpr*>(e)) {
        checkNoReceiverRead(p, b, tc->expr, receivers);
        return;
    }
    if (auto* aw = dynamic_cast<AwaitExpr*>(e)) {
        checkNoReceiverRead(p, b, aw->call, receivers);
        return;
    }
}

// ---------------------------------------------------------------------------
// atomic 目标与块内规则校验
// ---------------------------------------------------------------------------

bool isAtomicScalarType(const Type& t) {
    return t.dimensions == 0 && (t.isNumeric() || t.isBool() || t.isWchar() || t.isVar());
}

// 校验纯路径：只允许变量(含 this)与真实字段链(实例字段或类静态字段)，不允许下标、调用或只读属性。
bool validateAtomicPathExpr(Parser* p, BlockExprNode* b, ExprNode* e, bool isLeaf) {
    if (auto* v = dynamic_cast<VariableExpr*>(e)) {
        if (v->token->tokenType == TokEnum::THIS) {
            return !isLeaf; // `this` 可以作为 `this.x` 的根，但对象引用本身不能作为最终目标
        }
        if (v->token->value == "true" || v->token->value == "false") {
            VarIdentity id = resolveVarIdentity(p, b, v->token);
            if (!id.valid()) return false;
        }
        VarIdentity id = resolveVarIdentity(p, b, v->token);
        return id.valid();
    }
    if (auto* m = dynamic_cast<MemberAccessExpr*>(e)) {
        if (m->opToken->tokenType == TokEnum::FIND_STATIC) {
            auto* clsVar = dynamic_cast<VariableExpr*>(m->object);
            if (!clsVar) return false;
            Type clsType = Type::object(clsVar->token->value);
            VarDeclarator* f = lookupField(p, clsType, m->memberName->value);
            return f != nullptr && f->isStatic;
        }
        if (!validateAtomicPathExpr(p, b, m->object, false)) return false;
        Type recv = m->object->inferType(p, b);
        if (!recv.isClass()) return false; // 排除数组/字符串的 .length / .capacity / .byteLength
        VarDeclarator* f = lookupField(p, recv, m->memberName->value);
        return f != nullptr && !f->isStatic;
    }
    return false;
}

// 构造路径的规范键，用于静态拦截 `atomic (p.q.x) { p.q = r; }` 或 `atomic (p.arr) { p.arr = b; }`。
bool buildAtomicPathKey(Parser* p, BlockExprNode* b, ExprNode* e, std::string& out) {
    if (auto* v = dynamic_cast<VariableExpr*>(e)) {
        if (v->token->tokenType == TokEnum::THIS) {
            out = "this";
            return true;
        }
        VarIdentity id = resolveVarIdentity(p, b, v->token);
        if (!id.valid()) return false;
        std::ostringstream oss;
        if (id.isField) {
            oss << "this." << reinterpret_cast<uintptr_t>(id.decl);
        } else if (id.decl) {
            oss << "decl:" << reinterpret_cast<uintptr_t>(id.decl);
        } else {
            oss << "param:" << reinterpret_cast<uintptr_t>(id.paramFn) << ":" << id.paramIndex;
        }
        out = oss.str();
        return true;
    }
    if (auto* m = dynamic_cast<MemberAccessExpr*>(e)) {
        if (m->opToken->tokenType == TokEnum::FIND_STATIC) {
            auto* clsVar = dynamic_cast<VariableExpr*>(m->object);
            if (!clsVar) return false;
            VarDeclarator* f = lookupField(p, Type::object(clsVar->token->value), m->memberName->value);
            if (!f) return false;
            std::ostringstream oss;
            oss << "static:" << reinterpret_cast<uintptr_t>(f);
            out = oss.str();
            return true;
        }
        std::string base;
        if (!buildAtomicPathKey(p, b, m->object, base)) return false;
        VarDeclarator* f = lookupField(p, m->object->inferType(p, b), m->memberName->value);
        if (!f) return false;
        std::ostringstream oss;
        oss << base << "." << reinterpret_cast<uintptr_t>(f);
        out = oss.str();
        return true;
    }
    return false;
}

void collectLockedPathsForTarget(Parser* p, BlockExprNode* b, ExprNode* target, const Type& tt,
                                 std::set<std::string>& lockedPaths) {
    // 数组引用目标：连同最终变量/字段本身也不能改绑(`atomic(a){a=b;}` 或 `atomic(p.arr){p.arr=b;}`)。
    // 标量目标：叶节点允许写入，只有严格前缀路径(`p`、`p.q` 等)不能改绑。
    if (tt.isArray()) {
        std::string fullKey;
        if (buildAtomicPathKey(p, b, target, fullKey)) lockedPaths.insert(fullKey);
    }
    ExprNode* cur = target;
    while (auto* m = dynamic_cast<MemberAccessExpr*>(cur)) {
        if (m->opToken->tokenType == TokEnum::FIND_STATIC) break;
        ExprNode* prefix = m->object;
        std::string key;
        if (buildAtomicPathKey(p, b, prefix, key)) lockedPaths.insert(key);
        cur = prefix;
    }
}

void checkAtomicLhsNotLocked(Parser* p, BlockExprNode* b, ExprNode* lhs, Token* at,
                             const std::set<std::string>& lockedPaths) {
    std::string key;
    if (buildAtomicPathKey(p, b, lhs, key) && lockedPaths.count(key)) {
        throw ParseException(p->lexer, at ? at : exprToken(lhs),
                             "atomic 块内不能修改入口目标的引用路径或改绑目标数组变量");
    }
}

void checkAtomicExpr(Parser* p, BlockExprNode* b, ExprNode* e, const std::set<std::string>& lockedPaths) {
    if (!e) return;
    if (auto* c = dynamic_cast<CallExpr*>(e)) {
        throw ParseException(p->lexer, c->parenToken, "atomic 块内不允许调用函数或方法");
    }
    if (auto* n = dynamic_cast<NewExpr*>(e)) {
        throw ParseException(p->lexer, n->constructorName, "atomic 块内不允许使用 new");
    }
    if (auto* aw = dynamic_cast<AwaitExpr*>(e)) {
        throw ParseException(p->lexer, aw->token, "atomic 块内不允许使用 await");
    }
    if (auto* bin = dynamic_cast<BinaryExpr*>(e)) {
        if (Token::getAssignment(bin->opToken)) {
            checkAtomicLhsNotLocked(p, b, bin->left, bin->opToken, lockedPaths);
        }
        checkAtomicExpr(p, b, bin->left, lockedPaths);
        checkAtomicExpr(p, b, bin->right, lockedPaths);
        return;
    }
    if (auto* u = dynamic_cast<UnaryExpr*>(e)) {
        if (u->opToken->tokenType == TokEnum::ADD_ADD || u->opToken->tokenType == TokEnum::MIN_MIN) {
            checkAtomicLhsNotLocked(p, b, u->operand, u->opToken, lockedPaths);
        }
        checkAtomicExpr(p, b, u->operand, lockedPaths);
        return;
    }
    if (auto* pf = dynamic_cast<PostfixExpr*>(e)) {
        checkAtomicLhsNotLocked(p, b, pf->left, pf->opToken, lockedPaths);
        checkAtomicExpr(p, b, pf->left, lockedPaths);
        return;
    }
    if (auto* m = dynamic_cast<MemberAccessExpr*>(e)) {
        if (m->opToken->tokenType != TokEnum::FIND_STATIC) {
            checkAtomicExpr(p, b, m->object, lockedPaths);
        }
        return;
    }
    if (auto* arr = dynamic_cast<ArrayAccessExpr*>(e)) {
        checkAtomicExpr(p, b, arr->array, lockedPaths);
        checkAtomicExpr(p, b, arr->index, lockedPaths);
        return;
    }
    if (auto* ap = dynamic_cast<ArrayAppendExpr*>(e)) {
        checkAtomicExpr(p, b, ap->array, lockedPaths);
        return;
    }
    if (auto* sl = dynamic_cast<ArraySliceExpr*>(e)) {
        checkAtomicExpr(p, b, sl->array, lockedPaths);
        checkAtomicExpr(p, b, sl->lo, lockedPaths);
        checkAtomicExpr(p, b, sl->hi, lockedPaths);
        return;
    }
    if (auto* t = dynamic_cast<TernaryExpr*>(e)) {
        checkAtomicExpr(p, b, t->condition, lockedPaths);
        checkAtomicExpr(p, b, t->thenExpr, lockedPaths);
        checkAtomicExpr(p, b, t->elseExpr, lockedPaths);
        return;
    }
    if (auto* al = dynamic_cast<ArrayLiteralExpr*>(e)) {
        for (auto* el : al->elements) checkAtomicExpr(p, b, el, lockedPaths);
        return;
    }
    if (auto* tt = dynamic_cast<TypeTestExpr*>(e)) { checkAtomicExpr(p,b,tt->value,lockedPaths); return; }
    if (auto* tc = dynamic_cast<TypeCastExpr*>(e)) {
        checkAtomicExpr(p, b, tc->expr, lockedPaths);
        return;
    }
}

void checkAtomicStmt(Parser* p, BlockExprNode* b, ExprNode* s, const std::set<std::string>& lockedPaths) {
    if (!s) return;
    if (auto* at = dynamic_cast<AtomicStatement*>(s)) {
        throw ParseException(p->lexer, at->token, "atomic 块内不允许嵌套 atomic");
    }
    if (auto* g = dynamic_cast<GoStatement*>(s)) {
        throw ParseException(p->lexer, g->token, "atomic 块内不允许使用 go");
    }
    if (auto* ag = dynamic_cast<AwaitGroupStatement*>(s)) {
        throw ParseException(p->lexer, ag->token, "atomic 块内不允许使用 await");
    }
    if (auto* df = dynamic_cast<DeferStatement*>(s)) {
        throw ParseException(p->lexer, df->token, "atomic 块内不允许登记 defer");
    }
    if (auto* es = dynamic_cast<ExpressionStatement*>(s)) {
        checkAtomicExpr(p, b, es->expr, lockedPaths);
        return;
    }
    if (auto* vd = dynamic_cast<VarDeclarator*>(s)) {
        for (auto* dim : vd->dimensions) checkAtomicExpr(p, b, dim, lockedPaths);
        checkAtomicExpr(p, b, vd->initExpr, lockedPaths);
        return;
    }
    if (auto* ret = dynamic_cast<ReturnStatement*>(s)) {
        checkAtomicExpr(p, b, ret->value, lockedPaths);
        return;
    }
    if (auto* th = dynamic_cast<ThrowStatement*>(s)) {
        checkAtomicExpr(p, b, th->value, lockedPaths);
        return;
    }
    if (auto* blk = dynamic_cast<BlockStatement*>(s)) {
        for (auto* st : blk->body) checkAtomicStmt(p, blk, st, lockedPaths);
        return;
    }
    if (auto* ifs = dynamic_cast<IfStatement*>(s)) {
        checkAtomicExpr(p, b, ifs->condition, lockedPaths);
        checkAtomicStmt(p, ifs->thenBranch, ifs->thenBranch, lockedPaths);
        if (ifs->elseBranch) checkAtomicStmt(p, ifs->elseBranch, ifs->elseBranch, lockedPaths);
        return;
    }
    if (auto* sw = dynamic_cast<SwitchStatement*>(s)) {
        checkAtomicExpr(p,b,sw->value,lockedPaths);
        for (auto& c : sw->cases) checkAtomicStmt(p,c.body,c.body,lockedPaths);
        return;
    }
    if (auto* ws = dynamic_cast<WhileStatement*>(s)) {
        checkAtomicExpr(p, b, ws->condition, lockedPaths);
        checkAtomicStmt(p, ws->body, ws->body, lockedPaths);
        return;
    }
    if (auto* dws = dynamic_cast<DoWhileStatement*>(s)) {
        checkAtomicStmt(p, dws->body, dws->body, lockedPaths);
        checkAtomicExpr(p, b, dws->condition, lockedPaths);
        return;
    }
    if (auto* fs = dynamic_cast<ForStatement*>(s)) {
        if (fs->isRange) {
            checkAtomicExpr(p, b, fs->rangeExpr, lockedPaths);
        } else {
            for (auto* init : fs->init) checkAtomicStmt(p, fs->scope, init, lockedPaths);
            checkAtomicExpr(p, fs->scope, fs->condition, lockedPaths);
            for (auto* upd : fs->update) checkAtomicExpr(p, fs->scope, upd, lockedPaths);
        }
        checkAtomicStmt(p, fs->body, fs->body, lockedPaths);
        return;
    }
    if (auto* ts = dynamic_cast<TryStatement*>(s)) {
        checkAtomicStmt(p, ts->body, ts->body, lockedPaths);
        for (const auto& c : ts->catches) {
            checkAtomicStmt(p, c.body, c.body, lockedPaths);
        }
        return;
    }
}

} // 结束匿名命名空间

Type AwaitGroupStatement::inferType(Parser* p, BlockExprNode* b) const {
    (void)p; (void)b;
    return Type::none();
}

bool AwaitGroupStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    if (canceller) {
        canceller->semanticAnalysis(p, b);
        Type ct = canceller->inferType(p, b);
        require(p, exprToken(canceller), isStdCancellerType(p, ct),
                "await (...) 的取消器必须是标准库 @std.task 的 Canceller 类型，实际为 " + ct.toString());
    }

    std::set<VarIdentity> receivers;
    std::vector<Type> receiverTypes(entries.size(), Type::none());

    for (size_t i = 0; i < entries.size(); ++i) {
        const AwaitEntry& entry = entries[i];
        if (!entry.targetToken) continue;
        require(p, entry.targetToken,
                entry.targetToken->tokenType == TokEnum::IDENTIFIER &&
                entry.targetToken->value != "this",
                "await 接收目标必须是可写的简单变量名");
        Type dstType = Type::none();
        VarIdentity id = resolveVarIdentity(p, b, entry.targetToken, &dstType);
        require(p, entry.targetToken, id.valid(), "未声明的变量 " + entry.targetToken->value);
        require(p, entry.targetToken, !id.isField,
                "await 接收目标必须是外层已声明的局部、形参或全局变量，不能是类字段 " + entry.targetToken->value);
        require(p, entry.targetToken, !receivers.count(id),
                "变量 " + entry.targetToken->value + " 不能在同一 await 清单中重复接收结果");
        receivers.insert(id);
        receiverTypes[i] = dstType;
    }

    for (size_t i = 0; i < entries.size(); ++i) {
        const AwaitEntry& entry = entries[i];
        FunctionDeclaration* fn = concurrentCallee(p, b, entry.call, entry.goToken, "go");
        Type retType = fn->resultType();
        if (entry.targetToken) {
            require(p, entry.targetToken, !retType.isVoid(),
                    "返回 void 的调用结果不能赋给变量 " + entry.targetToken->value);
            checkAssignable(p, entry.targetToken, receiverTypes[i], retType, "await 结果");
        }
        if (!receivers.empty()) {
            checkNoReceiverRead(p, b, entry.call, receivers);
        }
    }
    return true;
}

Type AtomicStatement::inferType(Parser* p, BlockExprNode* b) const {
    (void)p; (void)b;
    return Type::none();
}

bool AtomicStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    require(p, token, !targets.empty(), "atomic 至少需要一个目标");
    std::set<std::string> lockedPaths;
    for (ExprNode* target : targets) {
        target->semanticAnalysis(p, b);
        Type tt = target->inferType(p, b);
        Token* at = exprToken(target);
        require(p, at ? at : token, validateAtomicPathExpr(p, b, target, true),
                "atomic 目标必须是无副作用的可写变量或字段路径(不允许下标、调用、计算或只读属性)");
        require(p, at ? at : token, isAtomicScalarType(tt) || tt.isArray(),
                "atomic 目标只支持标量或数组引用，不支持 " + tt.toString() + " 类型");
        collectLockedPathsForTarget(p, b, target, tt, lockedPaths);
    }
    body->semanticAnalysis(p, b);
    checkAtomicStmt(p, body, body, lockedPaths);
    return true;
}

static bool switchConstant(Parser* p, BlockExprNode* b, ExprNode* e, i128& value,
                           std::set<VarDeclarator*>& active) {
    if (auto l = dynamic_cast<LiteralExpr*>(e)) {
        if (l->token->tokenType == TokEnum::CHAR) {
            value = l->token->value.empty() ? 0 : static_cast<char>(l->token->value[0]); return true;
        }
        if (l->token->tokenType == TokEnum::WCHAR) { value = decodeUtf8(l->token->value, 0).cp; return true; }
    }
    if (auto v = dynamic_cast<VariableExpr*>(e)) {
        if (v->token->value == "true" || v->token->value == "false") { value = v->token->value == "true"; return true; }
        auto d = lookupVariableDecl(p, b, v->token);
        if (!d || !d->isConst || !d->initExpr || !active.insert(d).second) return false;
        bool ok = switchConstant(p, b, d->initExpr, value, active); active.erase(d); return ok;
    }
    if (auto c = dynamic_cast<TypeCastExpr*>(e)) {
        if (!switchConstant(p, b, c->expr, value, active)) return false;
        Type t = c->inferType(p,b);
        if (t.isWchar()) return value >= 0 && value <= 0x10ffff && !(value >= 0xd800 && value <= 0xdfff);
        if (t.isBool()) { value = value != 0; return true; }
        if (t.isInteger() || t.isChar()) { value = wrapTo(value,t); return true; }
        return false;
    }
    ConstInt ci;
    if (constEval(p,e,ci)) { value = ci.v; return true; }
    if (auto bin = dynamic_cast<BinaryExpr*>(e)) {
        const TokEnum op = bin->opToken->tokenType;
        const bool shift = op == TokEnum::SH_L || op == TokEnum::SH_R;
        if (!shift && op != TokEnum::ADD && op != TokEnum::MIN && op != TokEnum::MUL && op != TokEnum::DIV
            && op != TokEnum::MOD && op != TokEnum::AND && op != TokEnum::OR && op != TokEnum::XOR) return false;
        ConstInt l, r;
        if (!switchConstant(p,b,bin->left,l.v,active) || !switchConstant(p,b,bin->right,r.v,active)) return false;
        l.t = bin->left->inferType(p,b); r.t = bin->right->inferType(p,b);
        if (shift) {
            Type t = integerPromote(l.t);
            const int width = t.integerBits();
            if (r.v < 0) throw ParseException(p->lexer, bin->opToken, "移位量不能为负数");
            if (r.v >= width) throw ParseException(p->lexer, bin->opToken, "移位量达到或超过提升后的位宽");
            const int amount = static_cast<int>(r.v);
            const i128 lv = wrapTo(l.v, t);
            if (op == TokEnum::SH_R) {
                value = lv >> amount;
            } else if (t.isUnsigned()) {
                value = wrapTo(static_cast<i128>(static_cast<std::uint64_t>(lv) << amount), t);
            } else {
                if (lv < 0) throw ParseException(p->lexer, bin->opToken, "负数不能左移");
                u128 shifted = static_cast<u128>(lv) << amount;
                u128 limit = (static_cast<u128>(1) << (width - 1)) - 1;
                if (shifted > limit) constOverflow(p, bin->opToken);
                value = static_cast<i128>(shifted);
            }
            return true;
        }
        Type t = usualArithmetic(l.t, r.t);
        if (!t.isInteger()) return false;
        const i128 a = wrapTo(l.v, t), b = wrapTo(r.v, t);
        const bool isSigned = !t.isUnsigned();
        i128 res = 0;
        switch (op) {
            case TokEnum::ADD:
            case TokEnum::MIN:
            case TokEnum::MUL:
                if (isSigned) {
                    res = op == TokEnum::ADD ? a + b : op == TokEnum::MIN ? a - b : a * b;
                    if (!fitsType(res, t)) constOverflow(p, bin->opToken);
                } else {
                    std::uint64_t ua = static_cast<std::uint64_t>(a), ub = static_cast<std::uint64_t>(b);
                    std::uint64_t ur = op == TokEnum::ADD ? ua + ub : op == TokEnum::MIN ? ua - ub : ua * ub;
                    res = wrapTo(static_cast<i128>(ur), t);
                }
                break;
            case TokEnum::DIV:
                res = b == 0 ? 0 : a / b;
                if (isSigned && !fitsType(res, t)) constOverflow(p, bin->opToken);
                break;
            case TokEnum::MOD: res = b == 0 ? 0 : a % b; break;
            case TokEnum::AND: res = a & b; break;
            case TokEnum::OR:  res = a | b; break;
            default:           res = a ^ b; break;
        }
        value = wrapTo(res, t);
        return true;
    }
    if (auto u = dynamic_cast<UnaryExpr*>(e)) {
        i128 n; if (!switchConstant(p,b,u->operand,n,active)) return false;
        Type t = integerPromote(u->operand->inferType(p,b));
        n = wrapTo(n,t);
        if (u->opToken->tokenType == TokEnum::MIN) {
            n = -n; if (!t.isUnsigned() && !fitsType(n,t)) constOverflow(p,u->opToken);
        } else if (u->opToken->tokenType == TokEnum::ADD) {}
        else if (u->opToken->tokenType == TokEnum::TILDE) n = ~n;
        else return false;
        value = wrapTo(n,t); return true;
    }
    return false;
}
static bool switchString(Parser* p, BlockExprNode* b, ExprNode* e, std::string& value,
                         std::set<VarDeclarator*>& active) {
    if (auto l = dynamic_cast<LiteralExpr*>(e)) {
        if (l->token->tokenType != TokEnum::STR_STRING) return false;
        value = l->token->value; return true;
    }
    if (auto v = dynamic_cast<VariableExpr*>(e)) {
        auto d = lookupVariableDecl(p,b,v->token);
        if (!d || !d->isConst || !d->initExpr || !active.insert(d).second) return false;
        bool ok = switchString(p,b,d->initExpr,value,active); active.erase(d); return ok;
    }
    return false;
}
Type SwitchStatement::inferType(Parser*, BlockExprNode*) const { return Type::none(); }
bool SwitchStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    Type t = value->inferType(p,b);
    require(p,token,t.isInteger() || t.isChar() || t.isWchar() || t.isBool() || t.isString(),
            "switch 仅支持整数、字符、bool 和 string");
    struct Seen { i128 a, z; Token* token; };
    std::vector<Seen> seen;
    std::set<std::string> strings;
    exhaustive = false;
    for (const auto& c : cases) {
        exhaustive |= c.isDefault;
        for (const auto& m : c.matches) {
            m.ranges.clear(); std::vector<std::pair<i128,i128>> ranges;
            if (!m.unicode.empty()) {
                require(p,m.token,t.isWchar(),"Unicode 集合匹配仅用于 wchar");
                auto it = switchUnicodeSets().find(m.unicode);
                require(p,m.token,it != switchUnicodeSets().end(),"未知 Unicode 集合: " + m.unicode);
                for (auto r : it->second) ranges.push_back({r.first,r.second});
            } else {
                Type lt = m.low->inferType(p,b);
                std::set<VarDeclarator*> active;
                if (t.isString()) {
                    require(p,m.token,!m.high && lt.isString() && switchString(p,b,m.low,m.stringValue,active),
                            "字符串 case 必须是编译期字符串常量且不能使用范围");
                    require(p,m.token,strings.insert(m.stringValue).second,"switch 匹配集合重叠：重复字符串");
                    continue;
                }
                auto endpoint = [&](ExprNode* e) {
                    Type et = e->inferType(p,b); i128 n = 0; std::set<VarDeclarator*> visiting;
                    require(p,m.token, t.isBool() ? et.isBool() :
                            (t.isChar() || t.isWchar()) ? (et.isChar() || et.isWchar()) :
                            (et.isInteger() || et.isChar() || et.isWchar()), "case 类型与 switch 不匹配");
                    require(p,m.token,switchConstant(p,b,e,n,visiting),"case 必须是编译期常量");
                    bool fits = t.isBool() ? (n == 0 || n == 1) : t.isWchar() ?
                        (n >= 0 && n <= 0x10ffff && !(n >= 0xd800 && n <= 0xdfff)) : fitsType(n,t);
                    require(p,m.token,fits,"case 常量超出 switch 类型范围"); return n;
                };
                i128 lo = endpoint(m.low), hi = m.high ? endpoint(m.high) : lo;
                if (m.high) {
                    Type ht = m.high->inferType(p,b);
                    require(p,m.token,!t.isBool(),"bool 不支持范围");
                    require(p,m.token,(lt.isChar() || lt.isWchar()) == (ht.isChar() || ht.isWchar()),
                            "范围端点不能混用字符与整数");
                    if (lt.isChar() || lt.isWchar()) {
                        auto group = [](i128 n) { return n >= 48 && n <= 57 ? 1 : n >= 65 && n <= 90 ? 2 : n >= 97 && n <= 122 ? 3 : 0; };
                        require(p,m.token,group(lo) && group(lo) == group(hi),"字符范围必须位于同组 ASCII 字母或数字内");
                    }
                    require(p,m.token,lo <= hi,"case 范围下限大于上限");
                }
                ranges.push_back({lo,hi});
            }
            // Check against earlier match items, not against disjoint intervals within this item.
            for (auto r : ranges) for (auto old : seen) {
                if (r.first <= old.z && old.a <= r.second) {
                    i128 overlap = std::max(r.first,old.a);
                    std::ostringstream example;
                    if (t.isWchar() || t.isChar()) example << "U+" << std::hex << static_cast<uint64_t>(overlap);
                    else if (t.isUnsigned()) example << static_cast<uint64_t>(overlap);
                    else example << static_cast<int64_t>(overlap);
                    throw ParseException(p->lexer,m.token,"switch 匹配集合重叠，例如 " + example.str() +
                        "；先前匹配位于 " + std::to_string(old.token->row) + ":" + std::to_string(old.token->col));
                }
            }
            for (auto r : ranges) {
                seen.push_back({r.first,r.second,m.token});
                m.ranges.push_back({static_cast<uint64_t>(r.first),static_cast<uint64_t>(r.second)});
            }
        }
        c.body->semanticAnalysis(p,b);
        require(p,c.token,!canComplete(c.body),"switch 分支必须显式 break、return、throw 或 continue，不能落到分支末尾");
    }
    if (!t.isString() && !exhaustive) {
        const int bits = t.isWchar() ? 32 : t.integerBits();
        i128 lo = t.isBool() || t.isWchar() || t.isUnsigned() ? 0 : -(static_cast<i128>(1) << (bits-1));
        i128 hi = t.isBool() ? 1 : t.isWchar() ? 0x10ffff : t.isUnsigned() ?
            (static_cast<i128>(1) << bits)-1 : (static_cast<i128>(1) << (bits-1))-1;
        std::sort(seen.begin(),seen.end(),[](const Seen& a,const Seen& z) { return a.a < z.a; });
        i128 cursor = lo;
        for (auto r : seen) {
            if (t.isWchar() && cursor == 0xd800) cursor = 0xe000;
            if (r.a != cursor) break;
            cursor = r.z + 1;
        }
        exhaustive = cursor > hi;
    }
    return true;
}

Type TypeTestExpr::inferType(Parser* p, BlockExprNode* b) const {
    Type source = value->inferType(p,b);
    require(p,target,source.isVar() || (target->tokenType == TokEnum::NULL_VALUE &&
            (source.isNull() || source.isClass() || source.isArray())),
            "is 的左侧必须是 var；引用类型仅支持 is null");
    Type t = Type::fromToken(target);
    require(p,target,target->tokenType == TokEnum::NULL_VALUE || t.canBoxVar(),
            "is 仅支持标量、string 或 null");
    return Type::boolean();
}
bool TypeTestExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    inferType(p,b); return true;
}

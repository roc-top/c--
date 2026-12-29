#include "Sem.h"
#include "../lexer/Token.h"
#include "../lexer/Lexer.h"
#include "../exception/ParseException.h"
#include <algorithm>
#include <set>
#include <sstream>
#include "../lexer/Unicode.h"
#include "unicode/SwitchUnicode.h"

// if、循环、switch、return 和异常。
using namespace sem;

Type IfStatement::inferType(Parser* p, BlockExprNode* b) const {
    (void)p; (void)b;
    return Type::none();
}
// 条件必须能判断真假。两个分支各自检查。没有 else 时，条件为假的路径算能继续往下走。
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
// 先判断再执行。循环能不能走完见 canComplete，这里只检查条件和循环体类型。
bool WhileStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    checkCondition(p, b, condition, exprToken(condition), "while ");
    body->semanticAnalysis(p, b);
    return true;
}

Type DoWhileStatement::inferType(Parser* p, BlockExprNode* b) const {
    (void)p; (void)b;
    return Type::none();
}
// 先执行循环体，再判断。条件写在后面，检查顺序也是先体后条件。
bool DoWhileStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    body->semanticAnalysis(p, b);
    checkCondition(p, b, condition, exprToken(condition), "do while ");
    return true;
}
Type ReturnStatement::inferType(Parser* p, BlockExprNode* b) const {
    (void)p; (void)b;
    return Type::none();
}
// 返回值必须能赋给函数的返回类型。void 函数不能带值，非 void 不能空着 return。
bool ReturnStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    FunctionDeclaration* fn = enclosingFunction(b);
    require(p, value ? exprToken(value) : (fn ? fn->name() : Loc()), fn != nullptr, "return 必须写在函数中");
    Type ret = fn->resultType();
    if (ret.isVoid() && !fn->isLambda) {
        require(p, fn->name(), value == nullptr, "void 函数不能返回值");
        return true;
    }
    if (fn->isLambda && ret.isVoid()) {
        if (!value) return true;
        applyExpected(value, Type::voidType());
        Type got = value->keepType(p, b);
        if (got.isVoid() || got.isNone()) return true;
        return true;
    }
    require(p, fn->name(), value != nullptr, "非 void 函数需要返回值");
    Type got;
    if (auto* lit = as<ArrayLiteralExpr>(value)) {
        require(p, exprToken(value), ret.isArray(), "数组字面量只能返回数组类型");
        checkLiteralInit(p, b, lit, ret, exprToken(value));
        got = ret;
    } else {
        applyExpected(value, ret);
        got = value->keepType(p, b);
    }
    checkAssignable(p, exprToken(value), ret, got, "返回值");
    return true;
}

Type ForStatement::inferType(Parser* p, BlockExprNode* b) const {
    (void)p; (void)b;
    return Type::none();
}
// 四种 for：
//   for (int i = 0; i < n; i++) {}   初始化里的变量只在这个循环里可见
//   for (i < n) {}                   只有条件
//   for {}                           一直循环，直到 break、return 或抛出
//   for (int x : a) {}               x 的类型必须能接住数组元素
bool ForStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    (void)b;   // 初始化子句自成作用域，符号绑定记在 scope 上
    const size_t binds = sem::bindDepth();
    BlockExprNode* inner = scope;
    for (auto item : inits()) {
        item->semanticAnalysis(p, inner);
    }
    if (condition) {
        checkCondition(p, inner, condition, exprToken(condition), "for ");
    }
    for (auto item : updates()) {
        item->keepType(p, inner);
    }
    body->semanticAnalysis(p, inner);
    sem::popBindsTo(binds);
    return true;
}

// for (T x : source)。x 只在循环体里可见，右侧按外层作用域解析。
// source：一维/多维数组（扫最外维）、string（按码点）、或 lo..hi 整数闭区间。
bool RangeForStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    const size_t binds = sem::bindDepth();
    const int dims = rangeVar ? static_cast<int>(rangeVar->dims().size()) : 0;
    Type var = declaredType(p, rangeType(), dims);
    if (rangeHi) {
        Type lo = rangeExpr->keepType(p, b);
        Type hi = rangeHi->keepType(p, b);
        require(p, rangeName(), lo.isInteger() && !lo.isBool() && !lo.isWchar() && !lo.isChar(),
                "整数范围下限必须是整数");
        require(p, rangeName(), hi.isInteger() && !hi.isBool() && !hi.isWchar() && !hi.isChar(),
                "整数范围上限必须是整数");
        checkAssignable(p, rangeName(), var, usualArithmetic(lo, hi), "范围遍历");
    } else {
        Type src = rangeExpr->keepType(p, b);
        if (src.isString()) {
            require(p, rangeName(), var.isWchar() || (var.isInteger() && !var.isBool()),
                    "字符串范围遍历的绑定类型应为 wchar 或整数");
            // 码点以 wchar 交付；绑定类型按可赋值检查。
            checkAssignable(p, rangeName(), var, Type::wideChar(), "范围遍历");
        } else if (src.isVar()) {
            // for (var v : 动态对象)：绑定的是插入顺序上的浅值快照。
            require(p, rangeName(), var.isVar() && dims == 0,
                    "动态对象范围遍历的绑定类型应为 var");
        } else {
            require(p, rangeName(), src.isArray() && src.dimensions >= 1,
                    "范围遍历只支持数组、string、整数区间或动态对象");
            // 多维只扫最外维：元素类型为少一维的数组，或一维时的元素类型。
            checkAssignable(p, rangeName(), var, src.element(), "范围遍历");
        }
    }
    rangeVar->storage = VarDeclarator::Storage::Local;
    rangeVar->remember(var);
    sem::NameBind link;
    link.kind = sem::NameBind::Kind::Local;
    link.decl = rangeVar;
    sem::pushBind(internName(rangeName().spell().str()), link);
    body->semanticAnalysis(p, scope);
    sem::popBindsTo(binds);
    return true;
}

Type JumpStatement::inferType(Parser* p, BlockExprNode* b) const {
    (void)p; (void)b;
    return Type::none();
}
// break 和 continue 必须写在循环里。break 也可以写在 switch 分支里。
// 具体是不是在循环或 switch 中，由解析时记下的层数检查。
bool JumpStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    (void)p; (void)b;
    return true;
}

// ---------------------------------------------------------------------------
// 异常、清理与协程
// ---------------------------------------------------------------------------
// throw 和 catch 只接受 Exception 以及它的子类，并且不能是数组。
static bool isExceptionType(Parser* p, const Type& t) {
    return t.isClass() && t.dimensions == 0 && hasClass(p, t.name) &&
           sameClassOrDerived(p, Type::object("Exception"), t);
}

Type ThrowStatement::inferType(Parser* p, BlockExprNode* b) const {
    (void)p; (void)b;
    return Type::none();
}
// throw 值; 必须是异常对象。单独的 throw; 只能写在 catch 里，表示把当前异常再抛出去。
bool ThrowStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    if (value) {
        Type t = value->keepType(p, b);
        require(p, loc(), isExceptionType(p, t), "throw 只能抛出 Exception 或其派生类对象，实际 " + t.toString());
    }
    return true;
}

Type DeferStatement::inferType(Parser* p, BlockExprNode* b) const {
    (void)p; (void)b;
    return Type::none();
}
// defer 的体在离开当前块时执行。检查时和普通块一样看类型，不把它当成「现在就执行」。
bool DeferStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    (void)b;
    body->semanticAnalysis(p, b);
    return true;
}

Type TryStatement::inferType(Parser* p, BlockExprNode* b) const {
    (void)p; (void)b;
    return Type::none();
}
// 每个 catch 捕获一种异常。后面的 catch 不能比前面的更宽，否则前面已经接住了。
//   catch (Exception e) 放在 catch (TimeoutError e) 前面就不合法
// catch 变量是这个子句里的局部变量。
bool TryStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    body->semanticAnalysis(p, b);
    require(p, loc(), !catches.empty(), "try 后至少需要一个 catch");
    for (size_t i = 0; i < catches.size(); ++i) {
        const CatchClause& c = catches[i];
        Type t = Type::object(c.type->spell());
        require(p, c.type, hasClass(p, c.type->spell()), "未声明的类型 " + c.type->spell());
        require(p, c.type, isExceptionType(p, t), "catch 只能捕获 Exception 或其派生类");
        for (size_t j = 0; j < i; ++j) {
            Type earlier = Type::object(catches[j].type->spell());
            require(p, c.type, !sameClassOrDerived(p, earlier, t),
                    "catch (" + c.type->spell() + ") 已被前面的 catch (" + catches[j].type->spell() + ") 覆盖");
        }
        auto cls = p->classTable.find(c.type->spell());
        if (cls != p->classTable.end() && cls->second) t.name = cls->second->name().spell();
        c.var->storage = VarDeclarator::Storage::Local;
        c.var->remember(t);
        c.body->semanticAnalysis(p, c.scope);
    }
    return true;
}
// case 里的整数常量。字面量、const 变量、类型转换和整数运算都可以。
// const 变量顺着初始值再算。active 用来挡住 const a = b; const b = a; 这种环。
// 形参没有变量声明，lookupVariableDecl 会把它当成不是 case 常量。
//
//   case 1 + 2          可以
//   const int N = 3; case N    可以
//   case x              x 不是 const，不行
static bool switchConstant(Parser* p, BlockExprNode* b, ExprNode* e, i128& value,
                           std::set<VarDeclarator*>& active) {
    if (auto l = as<LiteralExpr>(e)) {
        if (l->tokenType() == TokEnum::CHAR) {
            value = l->spell().empty() ? 0 : static_cast<char>(l->spell()[0]); return true;
        }
        if (l->tokenType() == TokEnum::WCHAR) { value = decodeUtf8(l->spell(), 0).cp; return true; }
    }
    if (auto v = as<VariableExpr>(e)) {
        if (v->spell() == "true" || v->spell() == "false") { value = v->spell() == "true"; return true; }
        auto d = lookupVariableDecl(p, b, v->loc());
        if (!d || !d->isConst || !d->initExpr || !active.insert(d).second) return false;
        bool ok = switchConstant(p, b, d->initExpr, value, active); active.erase(d); return ok;
    }
    if (auto c = as<TypeCastExpr>(e)) {
        if (!switchConstant(p, b, c->expr, value, active)) return false;
        Type t = c->keepType(p,b);
        if (t.isWchar()) return value >= 0 && value <= 0x10ffff && !(value >= 0xd800 && value <= 0xdfff);
        if (t.isBool()) { value = value != 0; return true; }
        if (t.isInteger() || t.isChar()) { value = wrapTo(value,t); return true; }
        return false;
    }
    ConstInt ci;
    if (constEval(p,e,ci)) { value = ci.v; return true; }
    if (auto bin = as<BinaryExpr>(e)) {
        ConstInt left, right;
        if (!switchConstant(p, b, bin->left, left.v, active) ||
            !switchConstant(p, b, bin->right, right.v, active)) return false;
        left.t = bin->left->keepType(p, b);
        right.t = bin->right->keepType(p, b);
        ConstInt out;
        if (!applyConstBinary(p, bin->opLoc(), bin->opKind(), left, right, out)) return false;
        value = out.v;
        return true;
    }
    if (auto u = as<UnaryExpr>(e)) {
        ConstInt in;
        if (!switchConstant(p, b, u->operand, in.v, active)) return false;
        in.t = u->operand->keepType(p, b);
        ConstInt out;
        if (!applyConstUnary(p, u->opLoc(), u->opKind(), in, out)) return false;
        value = out.v;
        return true;
    }
    return false;
}
// case 里的字符串常量。只接受字符串字面量，以及初始值也是字符串常量的 const。
static bool switchString(Parser* p, BlockExprNode* b, ExprNode* e, std::string& value,
                         std::set<VarDeclarator*>& active) {
    if (auto l = as<LiteralExpr>(e)) {
        if (l->tokenType() != TokEnum::STR_STRING) return false;
        value = l->spell(); return true;
    }
    if (auto v = as<VariableExpr>(e)) {
        auto d = lookupVariableDecl(p,b,v->loc());
        if (!d || !d->isConst || !d->initExpr || !active.insert(d).second) return false;
        bool ok = switchString(p,b,d->initExpr,value,active); active.erase(d); return ok;
    }
    return false;
}
Type SwitchStatement::inferType(Parser*, BlockExprNode*) const { return Type::none(); }
// switch 的值只能是整数、字符、wchar、布尔或字符串。
// 每个分支必须用 break、return、throw 或 continue 离开，不能落到下一个 case。
// 数值分支的区间不能重叠。整数、字符、布尔如果把整个取值范围都盖住了，记成 exhaustive，
// canComplete 就认为这个 switch 外面不需要再写 return。
bool SwitchStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    Type t = value->keepType(p,b);
    require(p, loc(), t.isInteger() || t.isChar() || t.isWchar() || t.isBool() || t.isString(),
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
                Type lt = m.low->keepType(p,b);
                std::set<VarDeclarator*> active;
                if (t.isString()) {
                    require(p,m.token,!m.high && lt.isString() && switchString(p,b,m.low,m.stringValue,active),
                            "字符串 case 必须是编译期字符串常量且不能使用范围");
                    require(p,m.token,strings.insert(m.stringValue).second,"switch 匹配集合重叠：重复字符串");
                    continue;
                }
                auto endpoint = [&](ExprNode* e) {
                    Type et = e->keepType(p,b); i128 n = 0; std::set<VarDeclarator*> visiting;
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
                    Type ht = m.high->keepType(p,b);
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
                    int oldLine = 0, oldCol = 0;
                    if (old.token && p->lexer) p->lexer->position(old.token, oldLine, oldCol);
                    throw ParseException(p->lexer,m.token,"switch 匹配集合重叠，例如 " + example.str() +
                        "；先前匹配位于 " + std::to_string(oldLine) + ":" + std::to_string(oldCol));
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

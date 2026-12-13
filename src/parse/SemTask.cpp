#include "Sem.h"
#include "../lexer/Token.h"
#include "../lexer/Lexer.h"
#include "../exception/ParseException.h"
#include <set>

// go、await 和 atomic。
using namespace sem;

// go 和 await 后面必须是一次普通调用，不能是 dup()，也不能是内建函数。
// 实例方法把接收者算进 32 个参数的上限。
//   go work(1)
//   await obj.step()
//   go C::create()
static FunctionDeclaration* concurrentCallee(Parser* p, BlockExprNode* b, ExprNode* call, Loc at, const char* what) {
    auto c = as<CallExpr>(call);
    require(p, at, c != nullptr, std::string(what) + " 后面必须是函数或方法调用");
    c->keepType(p, b);
    FunctionDeclaration* fn = nullptr;
    size_t extra = 0;
    if (auto m = as<MemberAccessExpr>(c->callee)) {
        const std::string& name = m->memberName().spell();
        if (m->opKind() == TokEnum::FIND_STATIC) {
            auto cls = as<VariableExpr>(m->object);
            require(p, at, cls != nullptr, "静态调用需要类名");
            fn = lookupMethod(p, Type::object(cls->spell()), name);
            require(p, at, fn != nullptr, std::string(what) + " 找不到被调用的函数");
            require(p, at, fn->nparams <= 32, "协程调用最多 32 个参数(含实例方法的接收者)");
            return fn;
        }
        Type recv = m->object->keepType(p, b);
        require(p, at, !((recv.isArray() || recv.isString()) && name == "dup"), std::string(what) + " 不支持 dup()");
        if ((fn = lookupMethod(p, recv, name))) {
            extra = (enclosingClass(fn->parent) && !fn->isStatic) ? 1 : 0;
        } else {
            fn = lookupFunction(p, name);
        }
    } else if (auto v = as<VariableExpr>(c->callee)) {
        fn = lookupFunction(p, v->spell());
    }
    require(p, at, fn != nullptr, std::string(what) + " 找不到被调用的函数");
    require(p, at, !fn->isBuiltin, std::string(what) + " 不能用于内建函数 " + fn->name().spell());
    require(p, at, fn->nparams + extra <= 32,
            "协程调用最多 32 个参数(含实例方法的接收者)");
    return fn;
}

Type GoStatement::inferType(Parser* p, BlockExprNode* b) const {
    (void)p; (void)b;
    return Type::none();
}
// go 只启动调用，不取返回值。类型检查只确认后面确实是一次合法调用。
bool GoStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    concurrentCallee(p, b, call, loc(), "go");
    return true;
}

Type AwaitExpr::inferType(Parser* p, BlockExprNode* b) const {
    FunctionDeclaration* fn = concurrentCallee(p, b, call, loc(), "await");
    return fn->resultType();
}
// await 调用 的类型就是被调函数的返回类型。inferType 里已经检查过调用本身。
bool AwaitExpr::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    keepType(p, b);
    return true;
}

// ---------------------------------------------------------------------------
// 结构化 await 并发清单与 Canceller 校验
// ---------------------------------------------------------------------------

namespace {

// 同一个变量可能是局部、形参或全局。用声明对象区分同名的不同变量。
// 形参没有 VarDeclarator，就记它所在的函数和第几个参数。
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

// 把一个名字解析成具体的那一个变量。局部和字段用声明对象，形参用函数加下标。
// this 不是变量，返回空身份。和 VariableExpr::inferType 走同一条可见性规则。
VarIdentity resolveVarIdentity(Parser* p, BlockExprNode* b, Loc tok, Type* outType = nullptr) {
    VarIdentity id;
    if (!tok || tok.tokenType() == TokEnum::THIS) return id;
    const ResolvedVar found = resolveVar(p, b, tok);
    switch (found.kind) {
        case ResolvedVar::Kind::Local:
        case ResolvedVar::Kind::Global:
            id.decl = found.decl;
            break;
        case ResolvedVar::Kind::Field:
            id.decl = found.decl;
            id.isField = true;
            break;
        case ResolvedVar::Kind::Param:
            id.paramFn = found.fn;
            id.paramIndex = found.paramIndex;
            break;
        default:
            return id;   // None / BoolLiteral 都不是可引用的变量
    }
    if (outType) *outType = found.type;
    return id;
}

// await (取消器) { ... } 里的取消器必须是标准库 std.task 的 Canceller，或者它的子类。
// 用户自己写一个同名 Canceller 不算。
bool isStdCancellerType(Parser* p, const Type& t) {
    if (!p || !t.isClass()) return false;
    auto it = p->classTable.find(t.name);
    ObjectDeclaration* cls = it == p->classTable.end() ? nullptr : it->second;
    while (cls) {
        if (cls->name().spell() == "Canceller" && cls->isStd && cls->module() == "std.task") return true;
        if (!cls->extends()) break;
        cls = p->classTable.get(cls->extends().text, cls->extends().length);
    }
    return false;
}

// 同一组 await 里，接收结果的变量不能又出现在某个调用的实参里。
// 这些调用是一起发出去的，还没有人拿到结果，读接收变量没有意义。
//
//   await { a = go f(1); b = go g(2); }     可以
//   await { a = go f(b); b = go g(1); }     不行，f 读了还没赋值的 b
//   await { a = go f(1); a[0] = go g(1); }  左边如果是下标，数组本身仍算被读取
//
// 单纯的 x = 右值 只算写入 x。x[i] = 和 x.f = 会读取左边的数组或对象。
void checkNoReceiverRead(Parser* p, BlockExprNode* b, ExprNode* e, const std::set<VarIdentity>& receivers) {
    if (!e) return;
    if (auto* v = as<VariableExpr>(e)) {
        VarIdentity id = resolveVarIdentity(p, b, v->loc());
        if (id.valid() && receivers.count(id)) {
            throw ParseException(p->lexer, v->loc(),
                                 "await 并发清单中的表达式不能直接读取本组的接收变量 " + v->spell());
        }
        return;
    }
    if (auto* bin = as<BinaryExpr>(e)) {
        if (bin->opKind() == TokEnum::ASSIGN) {
            // 单纯变量赋值 `x = rhs` 只写入 x，不读取 x；下标或成员赋值左侧的基对象/下标仍被读取。
            if (auto* arr = as<ArrayAccessExpr>(bin->left)) {
                checkNoReceiverRead(p, b, arr->array, receivers);
                checkNoReceiverRead(p, b, arr->index, receivers);
            } else if (auto* ap = as<ArrayAppendExpr>(bin->left)) {
                checkNoReceiverRead(p, b, ap->array, receivers);
            } else if (auto* sl = as<ArraySliceExpr>(bin->left)) {
                checkNoReceiverRead(p, b, sl->array, receivers);
                checkNoReceiverRead(p, b, sl->lo, receivers);
                checkNoReceiverRead(p, b, sl->hi, receivers);
            } else if (auto* mem = as<MemberAccessExpr>(bin->left)) {
                if (mem->opKind() != TokEnum::FIND_STATIC) {
                    checkNoReceiverRead(p, b, mem->object, receivers);
                }
            } else if (!as<VariableExpr>(bin->left)) {
                checkNoReceiverRead(p, b, bin->left, receivers);
            }
            checkNoReceiverRead(p, b, bin->right, receivers);
            return;
        }
        checkNoReceiverRead(p, b, bin->left, receivers);
        checkNoReceiverRead(p, b, bin->right, receivers);
        return;
    }
    if (auto* u = as<UnaryExpr>(e)) {
        checkNoReceiverRead(p, b, u->operand, receivers);
        return;
    }
    if (auto* pf = as<PostfixExpr>(e)) {
        checkNoReceiverRead(p, b, pf->left, receivers);
        return;
    }
    if (auto* c = as<CallExpr>(e)) {
        if (auto* m = as<MemberAccessExpr>(c->callee)) {
            if (m->opKind() != TokEnum::FIND_STATIC) {
                checkNoReceiverRead(p, b, m->object, receivers);
            }
        }
        for (auto* arg : c->arguments()) checkNoReceiverRead(p, b, arg, receivers);
        return;
    }
    if (auto* m = as<MemberAccessExpr>(e)) {
        if (m->opKind() != TokEnum::FIND_STATIC) {
            checkNoReceiverRead(p, b, m->object, receivers);
        }
        return;
    }
    if (auto* arr = as<ArrayAccessExpr>(e)) {
        checkNoReceiverRead(p, b, arr->array, receivers);
        checkNoReceiverRead(p, b, arr->index, receivers);
        return;
    }
    if (auto* ap = as<ArrayAppendExpr>(e)) {
        checkNoReceiverRead(p, b, ap->array, receivers);
        return;
    }
    if (auto* sl = as<ArraySliceExpr>(e)) {
        checkNoReceiverRead(p, b, sl->array, receivers);
        checkNoReceiverRead(p, b, sl->lo, receivers);
        checkNoReceiverRead(p, b, sl->hi, receivers);
        return;
    }
    if (auto* t = as<TernaryExpr>(e)) {
        checkNoReceiverRead(p, b, t->condition, receivers);
        checkNoReceiverRead(p, b, t->thenExpr, receivers);
        checkNoReceiverRead(p, b, t->elseExpr, receivers);
        return;
    }
    if (auto* al = as<ArrayLiteralExpr>(e)) {
        for (auto* el : al->elements()) checkNoReceiverRead(p, b, el, receivers);
        return;
    }
    if (auto* ol = as<ObjectLiteralExpr>(e)) {
        for (uint32_t i = 0; i < ol->n; ++i)
            checkNoReceiverRead(p, b, ol->fields()[i].value, receivers);
        return;
    }
    if (auto* n = as<NewExpr>(e)) {
        for (auto* arg : n->arguments()) checkNoReceiverRead(p, b, arg, receivers);
        return;
    }
    if (auto* tt = as<TypeTestExpr>(e)) { checkNoReceiverRead(p,b,tt->value,receivers); return; }
    if (auto* tc = as<TypeCastExpr>(e)) {
        checkNoReceiverRead(p, b, tc->expr, receivers);
        return;
    }
    if (auto* aw = as<AwaitExpr>(e)) {
        checkNoReceiverRead(p, b, aw->call, receivers);
        return;
    }
}

// ---------------------------------------------------------------------------
// atomic 目标与块内规则校验
// ---------------------------------------------------------------------------

// atomic 可以锁的标量：数值、布尔、wchar、var。数组整段也可以锁，见调用处。
bool isAtomicScalarType(const Type& t) {
    return t.dimensions == 0 && (t.isNumeric() || t.isBool() || t.isWchar() || t.isVar());
}

// atomic 的目标必须是一条没有副作用的路径：变量，或者变量后面接字段。
// 不能是下标、调用、运算，也不能是 length 这种只读属性。
// this 只能当 this.x 的根，不能单独锁 this。
//
//   atomic (x, obj.field) { ... }   可以
//   atomic (a[0]) { ... }           不行
//   atomic (this) { ... }           不行
bool validateAtomicPathExpr(Parser* p, BlockExprNode* b, ExprNode* e, bool isLeaf) {
    if (auto* v = as<VariableExpr>(e)) {
        if (v->tokenType() == TokEnum::THIS) {
            return !isLeaf; // `this` 可以作为 `this.x` 的根，但对象引用本身不能作为最终目标
        }
        if (v->spell() == "true" || v->spell() == "false") {
            VarIdentity id = resolveVarIdentity(p, b, v->loc());
            if (!id.valid()) return false;
        }
        VarIdentity id = resolveVarIdentity(p, b, v->loc());
        return id.valid();
    }
    if (auto* m = as<MemberAccessExpr>(e)) {
        if (m->opKind() == TokEnum::FIND_STATIC) {
            auto* clsVar = as<VariableExpr>(m->object);
            if (!clsVar) return false;
            Type clsType = Type::object(clsVar->spell());
            VarDeclarator* f = lookupField(p, clsType, m->memberName().spell());
            return f != nullptr && f->isStatic;
        }
        if (!validateAtomicPathExpr(p, b, m->object, false)) return false;
        Type recv = m->object->keepType(p, b);
        if (!recv.isClass()) return false; // 排除数组/字符串的 .length / .capacity / .byteLength
        VarDeclarator* f = lookupField(p, recv, m->memberName().spell());
        return f != nullptr && !f->isStatic;
    }
    return false;
}

// 把一条字段路径收成字符串，后面用集合判断「这块内存是不是被锁住了」。
// 键用声明对象的地址，不用拼出来的名字，这样同名的局部和字段不会撞在一起。
//
//   atomic (p.q.x) { p.q = r; }     p.q 是 p.q.x 的前缀，不能改绑
//   atomic (p.arr) { p.arr = b; }   数组变量本身也不能改绑
bool buildAtomicPathKey(Parser* p, BlockExprNode* b, ExprNode* e, std::string& out) {
    if (auto* v = as<VariableExpr>(e)) {
        if (v->tokenType() == TokEnum::THIS) {
            out = "this";
            return true;
        }
        VarIdentity id = resolveVarIdentity(p, b, v->loc());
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
    if (auto* m = as<MemberAccessExpr>(e)) {
        if (m->opKind() == TokEnum::FIND_STATIC) {
            auto* clsVar = as<VariableExpr>(m->object);
            if (!clsVar) return false;
            VarDeclarator* f = lookupField(p, Type::object(clsVar->spell()), m->memberName().spell());
            if (!f) return false;
            std::ostringstream oss;
            oss << "static:" << reinterpret_cast<uintptr_t>(f);
            out = oss.str();
            return true;
        }
        std::string base;
        if (!buildAtomicPathKey(p, b, m->object, base)) return false;
        VarDeclarator* f = lookupField(p, m->object->keepType(p, b), m->memberName().spell());
        if (!f) return false;
        std::ostringstream oss;
        oss << base << "." << reinterpret_cast<uintptr_t>(f);
        out = oss.str();
        return true;
    }
    return false;
}

// 锁住目标时，同时锁住它的每一段前缀。
// 标量目标的叶子可以写，只是不能把 p 或 p.q 换成别的对象。
// 数组目标连变量自己也锁住，否则 atomic(a) { a = b; } 会把锁着的数组换成另一份。
void collectLockedPathsForTarget(Parser* p, BlockExprNode* b, ExprNode* target, const Type& tt,
                                 std::set<std::string>& lockedPaths) {
    // 数组引用目标：连同最终变量/字段本身也不能改绑(`atomic(a){a=b;}` 或 `atomic(p.arr){p.arr=b;}`)。
    // 标量目标：叶节点允许写入，只有严格前缀路径(`p`、`p.q` 等)不能改绑。
    if (tt.isArray()) {
        std::string fullKey;
        if (buildAtomicPathKey(p, b, target, fullKey)) lockedPaths.insert(fullKey);
    }
    ExprNode* cur = target;
    while (auto* m = as<MemberAccessExpr>(cur)) {
        if (m->opKind() == TokEnum::FIND_STATIC) break;
        ExprNode* prefix = m->object;
        std::string key;
        if (buildAtomicPathKey(p, b, prefix, key)) lockedPaths.insert(key);
        cur = prefix;
    }
}

// 赋值、自增的左边如果正好是一条被锁的路径，就报错。
void checkAtomicLhsNotLocked(Parser* p, BlockExprNode* b, ExprNode* lhs, Loc at,
                             const std::set<std::string>& lockedPaths) {
    std::string key;
    if (buildAtomicPathKey(p, b, lhs, key) && lockedPaths.count(key)) {
        throw ParseException(p->lexer, at ? at : exprToken(lhs),
                             "atomic 块内不能修改入口目标的引用路径或改绑目标数组变量");
    }
}

// atomic 块里的表达式不能调用、new 或 await。赋值和自增再检查左边是不是被锁的路径。
void checkAtomicExpr(Parser* p, BlockExprNode* b, Node* e, const std::set<std::string>& lockedPaths) {
    if (!e) return;
    if (auto* c = as<CallExpr>(e)) {
        throw ParseException(p->lexer, c->parenToken(), "atomic 块内不允许调用函数或方法");
    }
    if (auto* n = as<NewExpr>(e)) {
        throw ParseException(p->lexer, n->constructorName(), "atomic 块内不允许使用 new");
    }
    if (auto* aw = as<AwaitExpr>(e)) {
        throw ParseException(p->lexer, aw->loc(), "atomic 块内不允许使用 await");
    }
    if (auto* bin = as<BinaryExpr>(e)) {
        if (Token::getAssignment(bin->opKind())) {
            checkAtomicLhsNotLocked(p, b, bin->left, bin->opLoc(), lockedPaths);
        }
        checkAtomicExpr(p, b, bin->left, lockedPaths);
        checkAtomicExpr(p, b, bin->right, lockedPaths);
        return;
    }
    if (auto* u = as<UnaryExpr>(e)) {
        if (u->opKind() == TokEnum::ADD_ADD || u->opKind() == TokEnum::MIN_MIN) {
            checkAtomicLhsNotLocked(p, b, u->operand, u->opLoc(), lockedPaths);
        }
        checkAtomicExpr(p, b, u->operand, lockedPaths);
        return;
    }
    if (auto* pf = as<PostfixExpr>(e)) {
        checkAtomicLhsNotLocked(p, b, pf->left, pf->opLoc(), lockedPaths);
        checkAtomicExpr(p, b, pf->left, lockedPaths);
        return;
    }
    if (auto* m = as<MemberAccessExpr>(e)) {
        if (m->opKind() != TokEnum::FIND_STATIC) {
            checkAtomicExpr(p, b, m->object, lockedPaths);
        }
        return;
    }
    if (auto* arr = as<ArrayAccessExpr>(e)) {
        checkAtomicExpr(p, b, arr->array, lockedPaths);
        checkAtomicExpr(p, b, arr->index, lockedPaths);
        return;
    }
    if (auto* ap = as<ArrayAppendExpr>(e)) {
        checkAtomicExpr(p, b, ap->array, lockedPaths);
        return;
    }
    if (auto* sl = as<ArraySliceExpr>(e)) {
        checkAtomicExpr(p, b, sl->array, lockedPaths);
        checkAtomicExpr(p, b, sl->lo, lockedPaths);
        checkAtomicExpr(p, b, sl->hi, lockedPaths);
        return;
    }
    if (auto* t = as<TernaryExpr>(e)) {
        checkAtomicExpr(p, b, t->condition, lockedPaths);
        checkAtomicExpr(p, b, t->thenExpr, lockedPaths);
        checkAtomicExpr(p, b, t->elseExpr, lockedPaths);
        return;
    }
    if (auto* al = as<ArrayLiteralExpr>(e)) {
        for (auto* el : al->elements()) checkAtomicExpr(p, b, el, lockedPaths);
        return;
    }
    if (auto* ol = as<ObjectLiteralExpr>(e)) {
        for (uint32_t i = 0; i < ol->n; ++i)
            checkAtomicExpr(p, b, ol->fields()[i].value, lockedPaths);
        return;
    }
    if (auto* tt = as<TypeTestExpr>(e)) { checkAtomicExpr(p,b,tt->value,lockedPaths); return; }
    if (auto* tc = as<TypeCastExpr>(e)) {
        checkAtomicExpr(p, b, tc->expr, lockedPaths);
        return;
    }
}

// 语句里禁掉嵌套 atomic、go、await 组和 defer。return、throw、if、循环可以写，里面的表达式仍要检查。
void checkAtomicStmt(Parser* p, BlockExprNode* b, Node* s, const std::set<std::string>& lockedPaths) {
    if (!s) return;
    if (auto* at = as<AtomicStatement>(s)) {
        throw ParseException(p->lexer, at->loc(), "atomic 块内不允许嵌套 atomic");
    }
    if (auto* g = as<GoStatement>(s)) {
        throw ParseException(p->lexer, g->loc(), "atomic 块内不允许使用 go");
    }
    if (auto* ag = as<AwaitGroupStatement>(s)) {
        throw ParseException(p->lexer, ag->loc(), "atomic 块内不允许使用 await");
    }
    if (auto* df = as<DeferStatement>(s)) {
        throw ParseException(p->lexer, df->loc(), "atomic 块内不允许登记 defer");
    }
    if (auto* vd = as<VarDeclarator>(s)) {
        for (auto* dim : vd->dims()) checkAtomicExpr(p, b, dim, lockedPaths);
        checkAtomicExpr(p, b, vd->initExpr, lockedPaths);
        return;
    }
    if (auto* ret = as<ReturnStatement>(s)) {
        checkAtomicExpr(p, b, ret->value, lockedPaths);
        return;
    }
    if (auto* th = as<ThrowStatement>(s)) {
        checkAtomicExpr(p, b, th->value, lockedPaths);
        return;
    }
    if (auto* blk = as<BlockStatement>(s)) {
        for (auto* st : blk->body) checkAtomicStmt(p, blk, st, lockedPaths);
        return;
    }
    if (auto* ifs = as<IfStatement>(s)) {
        checkAtomicExpr(p, b, ifs->condition, lockedPaths);
        checkAtomicStmt(p, ifs->thenBranch, ifs->thenBranch, lockedPaths);
        if (ifs->elseBranch) checkAtomicStmt(p, ifs->elseBranch, ifs->elseBranch, lockedPaths);
        return;
    }
    if (auto* sw = as<SwitchStatement>(s)) {
        checkAtomicExpr(p,b,sw->value,lockedPaths);
        for (auto& c : sw->cases) checkAtomicStmt(p,c.body,c.body,lockedPaths);
        return;
    }
    if (auto* ws = as<WhileStatement>(s)) {
        checkAtomicExpr(p, b, ws->condition, lockedPaths);
        checkAtomicStmt(p, ws->body, ws->body, lockedPaths);
        return;
    }
    if (auto* dws = as<DoWhileStatement>(s)) {
        checkAtomicStmt(p, dws->body, dws->body, lockedPaths);
        checkAtomicExpr(p, b, dws->condition, lockedPaths);
        return;
    }
    if (auto* fs = as<ForStatement>(s)) {
        for (auto* init : fs->inits()) checkAtomicStmt(p, fs->scope, init, lockedPaths);
        checkAtomicExpr(p, fs->scope, fs->condition, lockedPaths);
        for (auto* upd : fs->updates()) checkAtomicExpr(p, fs->scope, upd, lockedPaths);
        checkAtomicStmt(p, fs->body, fs->body, lockedPaths);
        return;
    }
    if (auto* rf = as<RangeForStatement>(s)) {
        checkAtomicExpr(p, b, rf->rangeExpr, lockedPaths);
        checkAtomicStmt(p, rf->body, rf->body, lockedPaths);
        return;
    }
    if (auto* ts = as<TryStatement>(s)) {
        checkAtomicStmt(p, ts->body, ts->body, lockedPaths);
        for (const auto& c : ts->catches) {
            checkAtomicStmt(p, c.body, c.body, lockedPaths);
        }
        return;
    }
    checkAtomicExpr(p, b, s, lockedPaths);
}

} // 结束匿名命名空间

Type AwaitGroupStatement::inferType(Parser* p, BlockExprNode* b) const {
    (void)p; (void)b;
    return Type::none();
}

// await { 目标 = go 调用; ... }
// 目标必须是已经声明的局部、形参或全局，不能是字段，也不能在同一组里出现两次。
// 先给每个目标做类型检查，是因为后面生成代码要把结果写进这个变量。
// 调用的返回类型必须能赋给目标。void 函数不能写进变量。
// 一组里的调用不能读取这组正在接收的变量，见 checkNoReceiverRead。
bool AwaitGroupStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    if (canceller) {
        canceller->semanticAnalysis(p, b);
        Type ct = canceller->keepType(p, b);
        require(p, exprToken(canceller), isStdCancellerType(p, ct),
                "await (...) 的取消器必须是标准库 @std.task 的 Canceller 类型，实际为 " + ct.toString());
    }

    std::set<VarIdentity> receivers;
    std::vector<Type> receiverTypes(entries.size(), Type::none());

    for (size_t i = 0; i < entries.size(); ++i) {
        const AwaitEntry& entry = entries[i];
        if (entry.target) entry.target->keepType(p, b);
        if (!entry.targetToken) continue;
        require(p, entry.targetToken,
                entry.targetToken->tokenType == TokEnum::IDENTIFIER &&
                entry.targetToken->spell() != "this",
                "await 接收目标必须是可写的简单变量名");
        Type dstType = Type::none();
        VarIdentity id = resolveVarIdentity(p, b, entry.targetToken, &dstType);
        require(p, entry.targetToken, id.valid(), "未声明的变量 " + entry.targetToken->spell());
        require(p, entry.targetToken, !id.isField,
                "await 接收目标必须是外层已声明的局部、形参或全局变量，不能是类字段 " + entry.targetToken->spell());
        require(p, entry.targetToken, !receivers.count(id),
                "变量 " + entry.targetToken->spell() + " 不能在同一 await 清单中重复接收结果");
        receivers.insert(id);
        receiverTypes[i] = dstType;
    }

    for (size_t i = 0; i < entries.size(); ++i) {
        const AwaitEntry& entry = entries[i];
        FunctionDeclaration* fn = concurrentCallee(p, b, entry.call, entry.goToken, "go");
        Type retType = fn->resultType();
        if (entry.targetToken) {
            require(p, entry.targetToken, !retType.isVoid(),
                    "返回 void 的调用结果不能赋给变量 " + entry.targetToken->spell());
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

// atomic (路径, ...) { 语句 }
// 每条路径在块里被锁住。块里再读或写这些路径必须用 atomic.load 和 atomic.store，
// 不能直接写成 x 或 x = 1。锁的是路径前缀：锁了 obj，就不能再碰 obj.field。
bool AtomicStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    require(p, loc(), !targets.empty(), "atomic 至少需要一个目标");
    std::set<std::string> lockedPaths;
    for (ExprNode* target : targets) {
        target->semanticAnalysis(p, b);
        Type tt = target->keepType(p, b);
        Loc at = exprToken(target);
        require(p, at ? at : loc(), validateAtomicPathExpr(p, b, target, true),
                "atomic 目标必须是无副作用的可写变量或字段路径(不允许下标、调用、计算或只读属性)");
        require(p, at ? at : loc(), isAtomicScalarType(tt) || tt.isArray(),
                "atomic 目标只支持标量或数组引用，不支持 " + tt.toString() + " 类型");
        collectLockedPathsForTarget(p, b, target, tt, lockedPaths);
    }
    body->semanticAnalysis(p, b);
    checkAtomicStmt(p, body, body, lockedPaths);
    return true;
}

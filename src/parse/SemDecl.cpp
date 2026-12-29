#include "Sem.h"
#include <set>
#include <unordered_set>
#include "../lexer/Token.h"
#include "../lexer/Lexer.h"
#include "../exception/ParseException.h"

// 导入、类、函数、块和变量声明。
using namespace sem;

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
// 重写签名是否一致，只看返回类型和每个参数类型，不看参数名。
// 直接比较类型（名字比指针、维数比整数），不拼签名字符串。
static bool sameSignature(FunctionDeclaration* a, FunctionDeclaration* b) {
    if (a->nparams != b->nparams) return false;
    if (!(a->resultType() == b->resultType())) return false;
    for (size_t i = 0; i < a->nparams; ++i) {
        if (!(a->paramType(i) == b->paramType(i))) return false;
    }
    return true;
}

// 子类里和基类同名的实例方法是重写，参数和返回类型必须一样，调用才能按实际类分派。
// 静态方法不参与。找到最近的那个同名基类方法就停，再往上的差异由基类自己的检查负责。
static void checkOverrides(Parser* p, ObjectDeclaration* cls) {
    for (Node* member : cls->body) {
        auto m = as<FunctionDeclaration>(member);
        if (!m || m->isStatic || m->isConstructor) continue;
        ObjectDeclaration* base = cls;
        std::unordered_set<ObjectDeclaration*> visited;
        while (base->extends()) {
            if (!visited.insert(base).second)
                requireFail(p, base->extends(), "循环继承");
            base = p->classTable.get(base->extends().text, base->extends().length);
            if (!base) break;
            bool foundName = false;
            bool matched = false;
            for (Node* candidate : base->body) {
                auto f = as<FunctionDeclaration>(candidate);
                if (!f || f->isStatic || f->name().spell() != m->name().spell()) continue;
                foundName = true;
                if (sameSignature(m, f)) { matched = true; break; }
            }
            if (!foundName) continue;
            // 报错消息只在签名不一致时拼，签名一致的成功路径不产生字符串。
            if (!matched) {
                require(p, m->name(), false,
                        "方法 " + cls->name().spell() + "." + m->name().spell() + " 重写了 " + base->name().spell() + "." +
                        m->name().spell() + "，但参数或返回类型不一致");
            }
            break;
        }
    }
}
// 先检查类体，再补基类构造。
// 本类没写构造方法、基类却只有带参数的构造方法时，必须手写并显式调用基类。
// 基类有无参构造时，这里自动用那个可访问的无参构造。
bool ObjectDeclaration::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    (void)b;
    ObjectDeclaration* base = nullptr;
    if (extends()) {
        base = p->classTable.get(extends().text, extends().length);
        require(p, extends(), base != nullptr, "未声明的基类 " + extends().spell());
        std::unordered_set<const ObjectDeclaration*> visited{this};
        for (auto* ancestor = base; ancestor;) {
            if (!visited.insert(ancestor).second) requireFail(p, extends(), "循环继承");
            const auto parent = ancestor->extends();
            ancestor = parent ? p->classTable.get(parent.text, parent.length) : nullptr;
        }
    }
    auto self = const_cast<ObjectDeclaration*>(this);
    self->baseClass = base;
    for (auto stmt : body) {
        stmt->semanticAnalysis(p, self);
    }
    // 本类没有构造函数时，沿用基类可访问的无参构造；基类只有带参数的构造函数就必须手写。
    if (ctors.empty() && base && !base->ctors.empty()) {
        bool hasNoArg = false;
        for (FunctionDeclaration* c : base->ctors) if (c->nparams == 0) hasNoArg = true;
        require(p, name(), hasNoArg,
                "类 " + name().spell() + " 需要构造函数，并显式调用基类 " + base->name().spell() + " 的构造函数");
        self->implicitBaseCtor = resolveConstructor(p, self, base, {}, name());
        checkAccess(p, self, name(), base, self->implicitBaseCtor->access,
                    "构造函数 " + base->name().spell());
    }
    checkOverrides(p, self);
    return true;
}

Type FunctionDeclaration::inferType(Parser* p, BlockExprNode* b) const {
    (void)p; (void)b;
    return resultType();
}
// 构造方法调用基类构造时，实参还不能用 this，也不能用本类还没初始化的字段。
// 形参和局部变量可以。基类自己的字段这里不拦，它们由基类构造负责。
//
//   C(int n) : Base(n) {}       可以
//   C(int n) : Base(this) {}    不行
//   C(int n) : Base(f) {}       f 是本类字段，不行
static bool usesUnreadyMember(Parser* p, BlockExprNode* scope, ObjectDeclaration* cls, ExprNode* e) {
    if (!e) return false;
    if (auto v = as<VariableExpr>(e)) {
        if (v->tokenType() == TokEnum::THIS) return true;
        VarDeclarator* d = lookupVariableDecl(p, scope, v->loc());
        if (!d) return false;
        for (ObjectDeclaration* c = cls; c;) {
            auto it = c->varTable.find(v->spell());
            if (it != c->varTable.end() && it->second == d) return true;
            if (!c->extends()) break;
            c = p->classTable.get(c->extends().text, c->extends().length);
        }
        return false;
    }
    if (auto x = as<BinaryExpr>(e)) return usesUnreadyMember(p, scope, cls, x->left) || usesUnreadyMember(p, scope, cls, x->right);
    if (auto x = as<UnaryExpr>(e)) return usesUnreadyMember(p, scope, cls, x->operand);
    if (auto x = as<PostfixExpr>(e)) return usesUnreadyMember(p, scope, cls, x->left);
    if (auto x = as<CallExpr>(e)) {
        if (usesUnreadyMember(p, scope, cls, x->callee)) return true;
        for (ExprNode* a : x->arguments()) if (usesUnreadyMember(p, scope, cls, a)) return true;
        return false;
    }
    if (auto x = as<MemberAccessExpr>(e)) return usesUnreadyMember(p, scope, cls, x->object);
    if (auto x = as<ArrayAccessExpr>(e)) return usesUnreadyMember(p, scope, cls, x->array) || usesUnreadyMember(p, scope, cls, x->index);
    if (auto x = as<ArrayAppendExpr>(e)) return usesUnreadyMember(p, scope, cls, x->array);
    if (auto x = as<ArraySliceExpr>(e))
        return usesUnreadyMember(p, scope, cls, x->array) || usesUnreadyMember(p, scope, cls, x->lo) || usesUnreadyMember(p, scope, cls, x->hi);
    if (auto x = as<TernaryExpr>(e))
        return usesUnreadyMember(p, scope, cls, x->condition) || usesUnreadyMember(p, scope, cls, x->thenExpr) || usesUnreadyMember(p, scope, cls, x->elseExpr);
    if (auto x = as<ArrayLiteralExpr>(e)) {
        for (ExprNode* a : x->elements()) if (usesUnreadyMember(p, scope, cls, a)) return true;
        return false;
    }
    if (auto x = as<ObjectLiteralExpr>(e)) {
        for (uint32_t i = 0; i < x->n; ++i)
            if (usesUnreadyMember(p, scope, cls, x->fields()[i].value)) return true;
        return false;
    }
    if (auto x = as<NewExpr>(e)) {
        for (ExprNode* a : x->arguments()) if (usesUnreadyMember(p, scope, cls, a)) return true;
        return false;
    }
    if (auto x = as<TypeTestExpr>(e)) return usesUnreadyMember(p,scope,cls,x->value);
    if (auto x = as<TypeCastExpr>(e)) return usesUnreadyMember(p, scope, cls, x->expr);
    if (auto x = as<AwaitExpr>(e)) return usesUnreadyMember(p, scope, cls, x->call);
    return false;
}

// 检查函数自己：基类构造调用、返回类型、参数类型，然后检查函数体。
// 非 void、又不是内部函数时，每条路径都要 return 或走进走不出来的循环。
// 构造方法如果有基类、且基类声明了构造方法，必须写成 C(...) : Base(...) 的形式。
// 一个块里的「不可达语句」与「未使用局部变量」提示。
// 函数体和嵌套块共用：只在函数顶层做会漏掉 `{ int b; }` 这类嵌套块。
//
// 不可达区域是一个后缀，扫一遍就能同时得到「首个不可达语句」与
// 「落在其中的声明」。绝大多数块一个不可达语句都没有，因此不建集合。
static void diagnoseBlock(Parser* p, BlockExprNode* blk) {
    const Node* firstUnreachable = nullptr;
    std::vector<const VarDeclarator*> unreachableVars;
    bool prevCompletes = true;
    for (Node* stmt : blk->body) {
        if (!stmt || stmt->tag == NodeKind::EmptyStatement) continue;
        if (!prevCompletes) {
            if (!firstUnreachable) firstUnreachable = stmt;
            if (auto v = as<VarDeclarator>(stmt)) unreachableVars.push_back(v);
        }
        prevCompletes = sem::canComplete(stmt);
    }
    if (firstUnreachable) {
        sem::warn(p, firstUnreachable->loc(), sem::WarnKind::UnreachableCode,
                  "这条语句不可达：它前面的语句已经返回或跳转");
    }
    for (const auto& item : blk->varTable) {
        const VarDeclarator* v = item.second;
        if (!v || v->isStatic) continue;
        // 落在不可达区域的声明已经由上面那条提示覆盖，不再报「未使用」。
        bool inUnreachable = false;
        for (const VarDeclarator* u : unreachableVars)
            if (u == v) { inUnreachable = true; break; }
        if (inUnreachable) continue;
        if (!p->varUsed(v))
            sem::warn(p, v->name(), sem::WarnKind::UnusedVariable,
                      "变量 " + v->name().spell().str() + " 声明后未使用");
    }
}

bool FunctionDeclaration::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    (void)b;
    // 未使用变量的记录只在单个函数内有效，进入新函数先清空，
    // 避免跨函数累积（大项目里是几十万条）。
    if (!isLambda) p->clearUsedVars();
    if (!isLambda) owner = enclosingClass(parent);
    if (isConstructor) {
        auto* cls = as<ObjectDeclaration>(parent);
        ObjectDeclaration* base = nullptr;
        if (cls && cls->extends()) base = p->classTable.get(cls->extends().text, cls->extends().length);
        auto* self = const_cast<FunctionDeclaration*>(this);
        if (hasBaseInit()) {
            Loc baseAt = baseInitType();
            require(p, baseAt, base != nullptr, "没有基类，不能写基类初始化");
            require(p, baseAt, base && baseAt.spell() == base->name().spell(),
                    "只能初始化当前类的直接基类");
            for (ExprNode* arg : baseInitArgs()) {
                require(p, exprToken(arg) ? exprToken(arg) : baseAt, !usesUnreadyMember(p, self, cls, arg),
                        "基类构造实参不能使用 this 或尚未初始化的字段");
            }
            if (base->ctors.empty()) {
                require(p, baseAt, baseInitArgs().empty(),
                        "基类 " + base->name().spell() + " 没有声明构造函数，只能写 " + base->name().spell() + "()");
            } else {
                self->baseCtor = resolveConstructor(p, self, base, baseInitArgs(), baseAt, baseArgNames());
                checkAccess(p, self, baseAt, base, self->baseCtor->access,
                            "构造函数 " + base->name().spell());
            }
        } else if (base && !base->ctors.empty()) {
            throw ParseException(p->lexer, name(),
                                 "构造函数必须调用直接基类 " + base->name().spell() + " 的构造函数");
        }
    }
    Type ret = resultType();
    if (isExtern) {
        const std::string symbol = name().spell();
        if (symbol == "main" || symbol.rfind("cm_", 0) == 0 || symbol.rfind("__", 0) == 0)
            throw ParseException(p->lexer, name(), "extern 不能覆盖入口或保留的运行时符号");
        auto scalar = [](const Type& t) {
            return t.isNumeric() || t.isWchar() || t.isCptr();
        };
        if (!ret.isVoid() && !scalar(ret))
            throw ParseException(p->lexer, resultLoc(), "extern 返回值仅支持 C 标量或 cptr；禁止 string/数组/对象");
        if (nparams > 32) throw ParseException(p->lexer, name(), "extern 最多支持 32 个参数");
        for (size_t i = 0; i < nparams; ++i) {
            Type t = paramType(i);
            if (!scalar(t) && !(t.dimensions == 1 && t.kind == TokEnum::type_char))
                throw ParseException(p->lexer, params[i].typeLoc(), "extern 参数仅支持 C 标量、cptr 或 char[]，文本请显式编码");
        }
        return true;
    }
    if (ret.isVoid() && returnDims > 0) {
        throw ParseException(p->lexer, resultLoc(), "void 不能作为数组元素类型");
    }
    if (ret.isClass() && !hasClass(p, ret.name)) {
        throw ParseException(p->lexer, resultLoc(), "未声明的返回类型 " + ret.name);
    }
    for (size_t i = 0; i < nparams; ++i) {
        auto it = varTable.find(*params[i].name);
        if (it != varTable.end()) {
            throw ParseException(p->lexer, it->second->name(), "变量名在函数形参中已存在");
        }
        Loc tok = params[i].typeLoc();
        Type pt = paramType(i);
        if (pt.isVoid()) {
            throw ParseException(p->lexer, tok, "参数不能是 void");
        }
        if (pt.isClass() && !hasClass(p, pt.name)) {
            throw ParseException(p->lexer, tok, "未声明的参数类型 " + pt.name);
        }
    }
    auto self = const_cast<FunctionDeclaration*>(this);
    const size_t binds = sem::bindDepth();
    for (size_t i = 0; i < nparams; ++i) {
        sem::NameBind link;
        link.kind = sem::NameBind::Kind::Param;
        link.fn = self;
        link.paramIndex = static_cast<int>(i);
        sem::pushBind(params[i].name, link);
    }
    const int before = p->errorCount();
    for (auto stmt : body) {
        sem::analyzeStmt(p, self, stmt);
    }
    sem::popBindsTo(binds);
    // 未使用变量与不可达代码：只提示，不影响编译结果。
    // 只在函数体没有错误时检查，避免错误恢复产生的空节点造成误报。
    if (p->errorCount() == before) diagnoseBlock(p, self);

    // 函数体里已经报过错时，不再追加「不是所有路径都有 return」这种溢出错误：
    // 前者通常已经解释了原因，再报一次只会增加噪音。
    if (p->errorCount() == before && !isLambda && !ret.isVoid() && !isBuiltin && !intrinsic &&
        blockCanComplete(body)) {
        throw ParseException(p->lexer, name(), "函数 " + name().spell() + " 不是所有路径都有 return");
    }
    return p->errorCount() == before;
}

Type BlockStatement::inferType(Parser* p, BlockExprNode* b) const {
    (void)p; (void)b;
    return Type::none();
}
bool BlockStatement::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    (void)b;
    auto self = const_cast<BlockStatement*>(this);
    const size_t binds = sem::bindDepth();
    // 逐句分析：一条语句报错后继续检查后面的语句，一次给出尽量多的问题。
    // 类型推导失败会让后续语句拿到 Type::none()，因此只在类型已确定时继续；
    // 这里选择保守策略 —— 记录错误标志并继续，由调用方决定是否使用结果。
    const int before = p->errorCount();
    for (const auto& stmt : body) {
        sem::analyzeStmt(p, self, stmt);
    }
    sem::popBindsTo(binds);
    // 嵌套块同样检查：`{ int b; }` 里的 b 也要报「未使用」，
    // `{ return; f(); }` 里的 f() 也要报不可达。
    if (p->errorCount() == before) diagnoseBlock(p, self);
    return p->errorCount() == before;
}

Type VarDeclarator::inferType(Parser* p, BlockExprNode* b) const {
    (void)b;
    return declaredType(p, type(), static_cast<int>(dims().size()));
}
// 变量声明。类里是字段或静态字段，函数外是全局，函数里是局部。
// 有初始值就按声明类型检查。数组字面量按声明的数组类型检查，不按元素自己统一类型。
//   int a[4] = [1, 2];    类型是 int[]，长度固定为 4，未写出的元素为 0
bool VarDeclarator::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    Type dst = declaredType(p, type(), static_cast<int>(dims().size()));
    remember(dst);
    if (auto cls = as<ObjectDeclaration>(b)) {
        storage = isStatic ? Storage::StaticField : Storage::Field;
        owner = cls;
    } else if (!b) {
        storage = Storage::Global;
    } else {
        storage = Storage::Local;
        sem::NameBind link;
        link.kind = sem::NameBind::Kind::Local;
        link.decl = const_cast<VarDeclarator*>(this);
        sem::pushBind(internName(name().spell().str()), link);
    }
    // 长度维可以是运行期整数表达式（char buf[n]）；非字面量必须是整数类型。
    for (ExprNode* dim : dims()) {
        if (!dim || as<LiteralExpr>(dim)) continue;
        Type dt = dim->keepType(p, b);
        require(p, dim->loc(), dt.isInteger(), "数组长度必须是整数表达式");
    }
    if (initExpr) {
        applyExpected(initExpr, dst);
        if (auto list = as<ArrayLiteralExpr>(initExpr)) {
            if (dst.isVar()) {
                Type arr = Type::primitive(TokEnum::type_var, 1);
                checkLiteralInit(p, b, list, arr, name());
            } else {
                checkLiteralInit(p, b, list, dst, name());
            }
            checkFixedLiteralLength(p, const_cast<VarDeclarator*>(this), list, name());
        } else {
            Type src = initExpr->keepType(p, b);
            checkAssignable(p, name(), dst, src, "初始化");
        }
    }
    return true;
}


// Annotate.cpp：语义分析通过后，把类型与符号绑定写回语法树
// AST：抽象语法树，用树形结构表示源码中的语句和表达式。
// 语义分析通过之后，把类型和符号绑定写回 AST。
//
// 后端只读取这里写入的字段，不再自己做名称查找或调用解析，
// 这样前后端对同一个程序的理解不会分叉。解析顺序与 SemanticAnalysis.cpp 保持一致：
//   调用：dup()，其次对象方法，其次自由函数(UFCS)，最后直接的自由函数；
//   变量：块链从内到外(含函数形参)，最后是包内全局变量。
#include "./ExprNode.h"
#include "./Type.h"
#include "./Parser.h"
#include "../lexer/Token.h"

namespace {

struct Annotator {
    Parser* p;

    explicit Annotator(Parser* parser) : p(parser) {}

    // ---- 名称解析 -----------------------------------------------------------

    void resolveVariable(VariableExpr* v, BlockExprNode* b) {
        Token* name = v->token;
        if (name->tokenType == TokEnum::THIS) {
            v->binding = VariableExpr::Binding::This;
            return;
        }
        for (BlockExprNode* cur = b; cur; cur = cur->parent) {
            auto it = cur->varTable.find(name->value);
            if (it != cur->varTable.end() && it->second && localVisibleAt(cur, it->second, name)) {
                v->decl = it->second;
                v->binding = dynamic_cast<ObjectDeclaration*>(cur)
                                 ? VariableExpr::Binding::Field
                                 : VariableExpr::Binding::Local;
                return;
            }
            if (auto fn = dynamic_cast<FunctionDeclaration*>(cur)) {
                for (size_t i = 0; i < fn->paramOrder.size(); ++i) {
                    if (fn->paramOrder[i].first == name->value) {
                        v->binding = VariableExpr::Binding::Param;
                        v->paramIndex = static_cast<int>(i);
                        return;
                    }
                }
            }
        }
        auto git = p->varTable.find(name->value);
        if (git != p->varTable.end() && git->second) {
            v->decl = git->second;
            v->binding = VariableExpr::Binding::Global;
            return;
        }
        if (name->value == "true" || name->value == "false") {
            v->binding = VariableExpr::Binding::BoolLiteral;
            v->boolValue = name->value == "true";
        }
    }

    // 找到声明某字段的类（沿继承链）。
    ObjectDeclaration* fieldOwner(const Type& objectType, const std::string& member) {
        auto it = p->classTable.find(objectType.name);
        ObjectDeclaration* cls = it == p->classTable.end() ? nullptr : it->second;
        while (cls) {
            if (cls->varTable.count(member)) return cls;
            if (!cls->extends) break;
            auto next = p->classTable.find(cls->extends->value);
            if (next == p->classTable.end()) break;
            cls = next->second;
        }
        return nullptr;
    }

    // ---- 表达式 -------------------------------------------------------------

    void record(ExprNode* e, const Type& t) {
        e->semType = t;
        e->typed = true;
    }

    void expr(ExprNode* e, BlockExprNode* b) {
        if (!e) return;
        if (auto x = dynamic_cast<LiteralExpr*>(e)) {
            record(x, x->inferType(p, b));
        } else if (auto x = dynamic_cast<VariableExpr*>(e)) {
            record(x, x->inferType(p, b));
            resolveVariable(x, b);
        } else if (auto x = dynamic_cast<BinaryExpr*>(e)) {
            expr(x->left, b);
            if (dynamic_cast<ArrayLiteralExpr*>(x->right)) {
                initializer(x->right, x->left->semType, b);   // 字面量按赋值目标类型落位
            } else {
                expr(x->right, b);
            }
            record(x, x->inferType(p, b));
        } else if (auto x = dynamic_cast<UnaryExpr*>(e)) {
            expr(x->operand, b);
            record(x, x->inferType(p, b));
        } else if (auto x = dynamic_cast<PostfixExpr*>(e)) {
            expr(x->left, b);
            record(x, x->inferType(p, b));
        } else if (auto x = dynamic_cast<CallExpr*>(e)) {
            call(x, b);
        } else if (auto x = dynamic_cast<ArrayAccessExpr*>(e)) {
            expr(x->array, b);
            expr(x->index, b);
            record(x, x->inferType(p, b));
        } else if (auto x = dynamic_cast<ArrayAppendExpr*>(e)) {
            expr(x->array, b);
            record(x, x->inferType(p, b));
        } else if (auto x = dynamic_cast<ArraySliceExpr*>(e)) {
            expr(x->array, b);
            expr(x->lo, b);
            expr(x->hi, b);
            record(x, x->inferType(p, b));
        } else if (auto x = dynamic_cast<MemberAccessExpr*>(e)) {
            member(x, b);
        } else if (auto x = dynamic_cast<TernaryExpr*>(e)) {
            expr(x->condition, b);
            expr(x->thenExpr, b);
            expr(x->elseExpr, b);
            record(x, x->inferType(p, b));
        } else if (auto x = dynamic_cast<ArrayLiteralExpr*>(e)) {
            for (auto el : x->elements) expr(el, b);
            record(x, x->inferType(p, b));
        } else if (auto x = dynamic_cast<NewExpr*>(e)) {
            for (auto a : x->arguments) expr(a, b);
            record(x, x->inferType(p, b));
            auto it = p->classTable.find(x->constructorName->value);
            x->cls = it == p->classTable.end() ? nullptr : it->second;
        } else if (auto x = dynamic_cast<TypeTestExpr*>(e)) {
            expr(x->value,b);
            record(x,x->inferType(p,b));
        } else if (auto x = dynamic_cast<TypeCastExpr*>(e)) {
            expr(x->expr, b);
            record(x, x->inferType(p, b));
        } else if (auto x = dynamic_cast<AwaitExpr*>(e)) {
            expr(x->call, b);
            record(x, x->inferType(p, b));
        }
    }

    void call(CallExpr* c, BlockExprNode* b) {
        for (auto a : c->arguments) expr(a, b);
        record(c, c->inferType(p, b));
        if (auto m = dynamic_cast<MemberAccessExpr*>(c->callee)) {
            if (m->opToken->tokenType == TokEnum::FIND_STATIC) {
                // 类名::静态方法：类名不是表达式，调用按自由函数处理(没有接收者)。
                if (auto cls = dynamic_cast<VariableExpr*>(m->object)) {
                    c->function = lookupMethod(p, Type::object(cls->token->value), m->memberName->value);
                    c->target = CallExpr::Target::Function;
                }
                return;
            }
            expr(m->object, b);
            const Type& recv = m->object->semType;
            const std::string& name = m->memberName->value;
            if ((recv.isArray() || recv.isString()) && name == "dup") {
                c->target = CallExpr::Target::Dup;
            } else if (FunctionDeclaration* method = lookupMethod(p, recv, name)) {
                c->target = CallExpr::Target::Method;
                c->function = method;
            } else if (FunctionDeclaration* fn = lookupFunction(p, name)) {
                c->target = CallExpr::Target::Ufcs;
                c->function = fn;
            }
            return;
        }
        if (auto v = dynamic_cast<VariableExpr*>(c->callee)) {
            c->target = CallExpr::Target::Function;
            c->function = lookupFunction(p, v->token->value);
        }
    }

    void member(MemberAccessExpr* m, BlockExprNode* b) {
        const bool viaClass = m->opToken->tokenType == TokEnum::FIND_STATIC;
        if (!viaClass) expr(m->object, b);   // 类名::字段 的类名不是表达式
        record(m, m->inferType(p, b));
        Type recv = viaClass
            ? Type::object(static_cast<VariableExpr*>(m->object)->token->value)
            : m->object->semType;
        const std::string& name = m->memberName->value;
        if (viaClass) {
            m->kind = MemberAccessExpr::Kind::StaticField;
        }
        if (recv.isArray() && name == "length") {
            m->kind = MemberAccessExpr::Kind::ArrayLength;
        } else if (recv.isArray() && name == "capacity") {
            m->kind = MemberAccessExpr::Kind::ArrayCapacity;
        } else if (recv.isString() && name == "length") {
            m->kind = MemberAccessExpr::Kind::StringLength;
        } else if (recv.isString() && name == "byteLength") {
            m->kind = MemberAccessExpr::Kind::StringByteLength;
        } else if (VarDeclarator* field = lookupField(p, recv, name)) {
            if (m->kind == MemberAccessExpr::Kind::Unresolved) m->kind = MemberAccessExpr::Kind::Field;
            m->field = field;
            m->owner = fieldOwner(recv, name);
        }
    }

    // ---- 语句 ---------------------------------------------------------------

    // 数组字面量按目标类型落位，嵌套字面量递归使用元素类型。
    void initializer(ExprNode* init, const Type& target, BlockExprNode* b) {
        if (auto list = dynamic_cast<ArrayLiteralExpr*>(init)) {
            Type elem = target.isArray() ? target.element() : Type::none();
            for (auto el : list->elements) initializer(el, elem, b);
            record(list, target);
            return;
        }
        expr(init, b);
    }

    void varDecl(VarDeclarator* d, BlockExprNode* b) {
        Type declared = d->inferType(p, b);
        record(d, declared);
        if (dynamic_cast<ObjectDeclaration*>(b)) {
            d->storage = d->isStatic ? VarDeclarator::Storage::StaticField : VarDeclarator::Storage::Field;
            d->owner = static_cast<ObjectDeclaration*>(b);
        } else if (!b) {
            d->storage = VarDeclarator::Storage::Global;
        } else {
            d->storage = VarDeclarator::Storage::Local;
        }
        if (d->initExpr) initializer(d->initExpr, declared, b);
    }

    void statement(ExprNode* s, BlockExprNode* b) {
        if (!s) return;
        if (auto x = dynamic_cast<ExpressionStatement*>(s)) {
            expr(x->expr, b);
        } else if (auto x = dynamic_cast<VarDeclarator*>(s)) {
            varDecl(x, b);
        } else if (auto x = dynamic_cast<ReturnStatement*>(s)) {
            expr(x->value, b);
        } else if (auto x = dynamic_cast<IfStatement*>(s)) {
            expr(x->condition, b);
            block(x->thenBranch);
            if (x->elseBranch) block(x->elseBranch);
        } else if (auto x = dynamic_cast<SwitchStatement*>(s)) {
            expr(x->value,b);
            for (auto& c : x->cases) block(c.body);
        } else if (auto x = dynamic_cast<WhileStatement*>(s)) {
            expr(x->condition, b);
            block(x->body);
        } else if (auto x = dynamic_cast<DoWhileStatement*>(s)) {
            block(x->body);
            expr(x->condition, b);
        } else if (auto x = dynamic_cast<ForStatement*>(s)) {
            forLoop(x, b);
        } else if (auto x = dynamic_cast<FunctionDeclaration*>(s)) {
            function(x);
        } else if (auto x = dynamic_cast<ObjectDeclaration*>(s)) {
            for (auto member : x->body) statement(member, x);
        } else if (auto x = dynamic_cast<BlockStatement*>(s)) {
            block(x);
        } else if (auto x = dynamic_cast<ThrowStatement*>(s)) {
            expr(x->value, b);
        } else if (auto x = dynamic_cast<DeferStatement*>(s)) {
            block(x->body);
        } else if (auto x = dynamic_cast<TryStatement*>(s)) {
            block(x->body);
            for (auto& c : x->catches) {
                c.var->storage = VarDeclarator::Storage::Local;
                record(c.var, Type::object(c.type->value));
                block(c.body);
            }
        } else if (auto x = dynamic_cast<GoStatement*>(s)) {
            expr(x->call, b);
        } else if (auto x = dynamic_cast<AwaitGroupStatement*>(s)) {
            expr(x->canceller, b);
            for (auto& e : x->entries) {
                expr(e.target, b);
                expr(e.call, b);
            }
        } else if (auto x = dynamic_cast<AtomicStatement*>(s)) {
            for (auto* t : x->targets) expr(t, b);
            block(x->body);
        }
    }

    void block(BlockStatement* blk) {
        if (!blk) return;
        for (auto stmt : blk->body) statement(stmt, blk);
    }

    void forLoop(ForStatement* f, BlockExprNode* b) {
        if (f->isRange) {
            expr(f->rangeExpr, b);
            Type elem = f->rangeExpr->semType.element();
            // 绑定变量类型取声明类型。
            f->rangeVar->storage = VarDeclarator::Storage::Local;
            record(f->rangeVar, Type::fromToken(f->rangeType, 0));
            (void)elem;
        } else {
            for (auto item : f->init) {
                if (auto d = dynamic_cast<VarDeclarator*>(item)) varDecl(d, f->scope);
                else expr(item, f->scope);
            }
            expr(f->condition, f->scope);
            for (auto item : f->update) expr(item, f->scope);
        }
        block(f->body);
    }

    void function(FunctionDeclaration* fn) {
        fn->owner = enclosingClass(fn->parent);
        for (ExprNode* arg : fn->baseInitArgs) expr(arg, fn);
        for (auto stmt : fn->body) statement(stmt, fn);
    }
};

} // 结束匿名命名空间

void Helper::annotate() {
    if (!Helper::pkg.empty()) {
        Annotator annotator(Helper::pkg.begin()->second);
        for (ObjectDeclaration* cls : builtinClasses()) annotator.statement(cls, nullptr);
    }
    for (auto& entry : Helper::pkg) {
        Annotator annotator(entry.second);
        for (auto node : entry.second->body) {
            annotator.statement(node, nullptr);
        }
    }
}

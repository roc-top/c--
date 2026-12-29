#include "./ExprNode.h"
#include "../lexer/Token.h"
#include "../lexer/Lexer.h"
#include "../parse/Parser.h"
#include "../parse/Pool.h"
#include "../exception/ParseException.h"
#include <cstring>

namespace {
uint32_t spellLen(const Node* n) {
    switch (n->tag) {
        case NodeKind::VariableExpr: return static_cast<const VariableExpr*>(n)->span;
        case NodeKind::VarDeclarator: return static_cast<const VarDeclarator*>(n)->nameLen;
        case NodeKind::FunctionDeclaration: return static_cast<const FunctionDeclaration*>(n)->nameLen;
        case NodeKind::ObjectDeclaration: return static_cast<const ObjectDeclaration*>(n)->nameLen;
        case NodeKind::NewExpr: return static_cast<const NewExpr*>(n)->nameLen;
        case NodeKind::TypeCastExpr: return static_cast<const TypeCastExpr*>(n)->typeLen;
        case NodeKind::TypeTestExpr: return static_cast<const TypeTestExpr*>(n)->typeLen;
        default: return 0;
    }
}
}

void Node::take(const Token* t) {
    if (!t) return;
    At a = locateToken(t);
    file = a.file;
    tok = a.tok;
    at = a.off;
}

Loc Node::loc() const {
    if (tag == NodeKind::LiteralExpr) {
        const LiteralExpr* lit = static_cast<const LiteralExpr*>(this);
        return Loc{lit->text, lit->length, static_cast<uint16_t>(tokenType())};
    }
    if (!tok && !file) return {};
    if (!file) return locFrom(file, tok, at, 0);
    uint32_t n = fixedLen(tok);
    if (!n) n = spellLen(this);
    return locFrom(file, tok, at, n);
}

StmtList::~StmtList() {
    if (cap & kStmtHeap) delete[] data;
}

void StmtList::push(Node* s, Pool& pool) {
    uint32_t c = cap & kStmtCapMask;
    const bool heap = (cap & kStmtHeap) != 0;
    if (n >= c) {
        uint32_t ncap = c ? c * 2 : 1;
        if (!heap && ncap <= 8) {
            Node** p = pool.array<Node*>(ncap);
            if (n) std::memcpy(p, data, n * sizeof(Node*));
            data = p;
            cap = ncap;
        } else {
            Node** p = new Node*[ncap];
            if (n) std::memcpy(p, data, n * sizeof(Node*));
            if (heap) delete[] data;
            data = p;
            cap = ncap | kStmtHeap;
        }
    }
    data[n++] = s;
}

void StmtList::seal(Pool& pool) {
    if ((cap & kStmtHeap) == 0) return;
    Node** p = n ? pool.array<Node*>(n) : nullptr;
    if (n) std::memcpy(p, data, n * sizeof(Node*));
    delete[] data;
    data = p;
    cap = n;
}

CallExpr::CallExpr(ExprNode* calleeIn, Token* paren, ExprNode* const* args, uint32_t count,
                   const CallArgName* names)
        : ExprNode(Tag), callee(calleeIn), argc(count) {
    take(paren);
    auto** slot = reinterpret_cast<ExprNode**>(this + 1);
    for (uint32_t i = 0; i < count; ++i) slot[i] = args ? args[i] : nullptr;
    if (!names) return;
    flags = static_cast<uint8_t>(flags | 2);
    auto* stored = reinterpret_cast<CallArgName*>(slot + count);
    for (uint32_t i = 0; i < count; ++i) {
        stored[i] = names[i];
        stored[i].slot = static_cast<uint16_t>(i);
    }
}

ExprNode* CallExpr::argumentForSlot(uint32_t slot) const {
    if (!hasNamedArgs()) return slot < argc ? arguments()[slot] : nullptr;
    for (uint32_t i = 0; i < argc; ++i) {
        if (argNames()[i].slot == slot) return arguments()[i];
    }
    return nullptr;
}

ArrayLiteralExpr::ArrayLiteralExpr(ExprNode* const* elems, uint32_t count)
        : ExprNode(Tag), n(count) {
    auto** slot = reinterpret_cast<ExprNode**>(this + 1);
    for (uint32_t i = 0; i < count; ++i) slot[i] = elems ? elems[i] : nullptr;
}

ObjectLiteralExpr::ObjectLiteralExpr(const ObjectLitField* fields, uint32_t count)
        : ExprNode(Tag), n(count) {
    auto* slot = reinterpret_cast<ObjectLitField*>(this + 1);
    for (uint32_t i = 0; i < count; ++i) slot[i] = fields ? fields[i] : ObjectLitField{};
}

NewExpr::NewExpr(Token* name, ExprNode* const* args, uint32_t count, const CallArgName* names)
        : ExprNode(Tag), argc(count) {
    take(name);
    nameLen = name ? capLen(name->length) : 0;
    auto** slot = reinterpret_cast<ExprNode**>(this + 1);
    for (uint32_t i = 0; i < count; ++i) slot[i] = args ? args[i] : nullptr;
    if (!names) return;
    flags = static_cast<uint8_t>(flags | 2);
    auto* stored = reinterpret_cast<CallArgName*>(slot + count);
    for (uint32_t i = 0; i < count; ++i) {
        stored[i] = names[i];
        stored[i].slot = static_cast<uint16_t>(i);
    }
}

ExprNode* NewExpr::argumentForSlot(uint32_t slot) const {
    if (!hasNamedArgs()) return slot < argc ? arguments()[slot] : nullptr;
    for (uint32_t i = 0; i < argc; ++i) {
        if (argNames()[i].slot == slot) return arguments()[i];
    }
    return nullptr;
}

MemberAccessExpr::MemberAccessExpr(ExprNode* obj, Token* op, Token* member)
        : ExprNode(Tag), object(obj) {
    take(op);
    At a = locateToken(member);
    nameFile = a.file;
    nameTok = a.tok;
    nameAt = a.off;
    nameLen = capLen(a.len);
}

VarDeclarator::VarDeclarator(Token* ty, Token* id, ExprNode** dims, uint16_t nDims, ExprNode* init)
        : ExprNode(Tag), dimCount(nDims), dimPtr(dims), initExpr(init) {
    take(id);
    nameLen = id ? capLen(id->length) : 0;
    At a = locateToken(ty);
    typeFile = a.file;
    typeTok = a.tok;
    typeAt = a.off;
    typeLen = capLen(a.len);
}

FunctionDeclaration::FunctionDeclaration(BlockExprNode* p, Token* retType, Token* id, bool stat)
        : BlockExprNode(Tag) {
    parent = p;
    take(id);
    nameLen = id ? capLen(id->length) : 0;
    At a = locateToken(retType);
    retFile = a.file;
    retTok = a.tok;
    retAt = a.off;
    retLen = capLen(a.len);
    isStatic = stat ? 1 : 0;
}

void FunctionDeclaration::setBase(Token* type) {
    At a = locateToken(type);
    baseFile = a.file;
    baseTok = a.tok;
    baseAt = a.off;
    baseLen = capLen(a.len);
}

void FunctionDeclaration::setBaseArgs(Pool& pool, const std::vector<ExprNode*>& args,
                                      const CallArgName* names) {
    nbase = static_cast<uint16_t>(args.size());
    if (!nbase) return;
    if (!names) {
        baseArgs = pool.array<ExprNode*>(nbase);
        for (uint16_t i = 0; i < nbase; ++i) baseArgs[i] = args[i];
        return;
    }
    flags = static_cast<uint8_t>(flags | 2);
    const std::size_t bytes = callArgsExtraBytes(nbase, true);
    auto* mem = static_cast<char*>(static_cast<void*>(pool.array<char>(bytes)));
    baseArgs = reinterpret_cast<ExprNode**>(mem);
    for (uint16_t i = 0; i < nbase; ++i) baseArgs[i] = args[i];
    auto* stored = reinterpret_cast<CallArgName*>(baseArgs + nbase);
    for (uint16_t i = 0; i < nbase; ++i) {
        stored[i] = names[i];
        stored[i].slot = i;
    }
}

ExprNode* FunctionDeclaration::baseArgumentForSlot(uint32_t slot) const {
    if (!hasNamedBaseArgs()) return slot < nbase ? baseArgs[slot] : nullptr;
    CallArgName* names = baseArgNames();
    for (uint16_t i = 0; i < nbase; ++i) {
        if (names[i].slot == slot) return baseArgs[i];
    }
    return nullptr;
}

void FunctionDeclaration::addParam(Pool& pool, const std::string& paramName, const Token* type, int dims) {
    if (nparams == paramCap) {
        const uint16_t next = paramCap ? static_cast<uint16_t>(paramCap * 2) : static_cast<uint16_t>(4);
        Param* grown = pool.array<Param>(next);
        if (nparams) std::memcpy(grown, params, nparams * sizeof(Param));
        params = grown;
        paramCap = next;
    }
    At a = locateToken(type);
    Param item;
    item.name = internName(paramName);
    item.at = a.off;
    item.len = capLen(a.len);
    item.dims = static_cast<uint16_t>(dims < 0 ? 0 : dims);
    item.file = a.file;
    item.tok = a.tok;
    params[nparams] = item;
    ++nparams;
}

ObjectDeclaration::ObjectDeclaration(Token* id, Token* ext) : BlockExprNode(Tag) {
    parent = nullptr;
    take(id);
    nameLen = id ? capLen(id->length) : 0;
    if (!ext) return;
    At a = locateToken(ext);
    extFile = a.file;
    extTok = a.tok;
    extAt = a.off;
    extLen = capLen(a.len);
}

ForStatement::ForStatement(BlockStatement* s, ExprNode* cond, uint16_t ni, uint16_t nu,
                           ExprNode* const* init, ExprNode* const* update)
        : Node(Tag), scope(s), condition(cond), ninit(ni), nupdate(nu) {
    auto** slot = reinterpret_cast<ExprNode**>(this + 1);
    for (uint16_t i = 0; i < ni; ++i) slot[i] = init ? init[i] : nullptr;
    for (uint16_t i = 0; i < nu; ++i) slot[ni + i] = update ? update[i] : nullptr;
}

RangeForStatement::RangeForStatement(Token* kw, BlockStatement* s, Token* type, Token* var,
                                     ExprNode* expr, VarDeclarator* decl)
        : Node(Tag), scope(s), rangeExpr(expr), rangeVar(decl) {
    take(kw);
    At ty = locateToken(type);
    typeFile = ty.file;
    typeTok = ty.tok;
    typeAt = ty.off;
    typeLen = capLen(ty.len);
    At nm = locateToken(var);
    nameFile = nm.file;
    nameTok = nm.tok;
    nameAt = nm.off;
    nameLen = capLen(nm.len);
}

// 语义分析按职责拆在 SemDecl.cpp、SemStmt.cpp、SemExpr.cpp、SemTask.cpp 中。

// 包引用
// 字面量表达式（整数、浮点数、字符串等）
// 变量表达式（标识符）
// 二元运算表达式（如 a + b）
// 一元运算表达式（如 -x, !flag）
// 函数调用表达式（如 foo(1, 2)）
// 数组下标访问表达式（如 arr[5]）
BinaryExpr::BinaryExpr(Token* op, ExprNode* l, ExprNode* r)
        : ExprNode(Tag), left(l), right(r) {
    take(op);
    if (auto* ap = as<ArrayAppendExpr>(l)) {
        if (op && op->tokenType == TokEnum::ASSIGN) ap->setAssignTarget();
    }
}


// 成员访问表达式（如 obj.member 或 ptr->member）
// 后缀自增/自减表达式（如 a++、b--）
// 三目条件表达式（如 a ? b : c）
// 数组字面量表达式（如 {1, 2, 3}）
// new 对象表达式
// 类型转换表达式 (Type)expr
// 表达式语句（如 a = 1;）
// 变量声明中的单个声明符（如 a[10] 或 matrix[3][4]）
int BlockExprNode::pushVariable(Loc name, VarDeclarator* v, Lexer* l, Pool& pool){
    std::string vName = name.spell();
    if(varTable.get(vName)){
        throw ParseException(l, name, "重复声明的变量 " + vName);
    }
    varTable.put(vName, v);
    body.push(v, pool);
    return 0;
}

// 块语句（如 { a = 1; b = 2; }）
// 函数声明语句
Type FunctionDeclaration::paramType(size_t index) const {
    return Type::fromToken(params[index].typeLoc(), params[index].dims);
}

Type FunctionDeclaration::resultType() const {
    if (inferredResult) return *inferredResult;
    return Type::fromToken(resultLoc(), returnDims);
}

// Return语句节点
// 类声明语句
// IF语句
// while语句
// do...while语句
// for语句
Type RangeForStatement::inferType(Parser*, BlockExprNode*) const { return Type::none(); }

// break / continue 跳转语句
// ---------------------------------------------------------------------------
// 异常、清理与协程
// ---------------------------------------------------------------------------
// 按种类调用具体节点上的同名函数。具体函数隐藏了基类的这一份，所以不会绕回这里。
Type Node::inferType(Parser* p, BlockExprNode* b) const {
    switch (tag) {
#define NODE(T) case NodeKind::T: return static_cast<const T*>(this)->inferType(p, b);
        NODE(ImportExpr) NODE(LiteralExpr) NODE(VariableExpr) NODE(TypeTestExpr)
        NODE(BinaryExpr) NODE(UnaryExpr) NODE(CallExpr) NODE(ArrayAccessExpr)
        NODE(ArrayAppendExpr) NODE(ArraySliceExpr) NODE(MemberAccessExpr) NODE(PostfixExpr)
        NODE(TernaryExpr) NODE(ArrayLiteralExpr) NODE(ObjectLiteralExpr) NODE(NewExpr) NODE(TypeCastExpr)
        NODE(VarDeclarator) NODE(BlockStatement) NODE(EmptyStatement)
        NODE(FunctionDeclaration) NODE(ReturnStatement) NODE(ObjectDeclaration) NODE(IfStatement)
        NODE(SwitchStatement) NODE(WhileStatement) NODE(DoWhileStatement) NODE(ForStatement) NODE(RangeForStatement)
        NODE(JumpStatement) NODE(ThrowStatement) NODE(DeferStatement) NODE(TryStatement)
        NODE(GoStatement) NODE(AwaitExpr) NODE(AwaitGroupStatement) NODE(AtomicStatement)
        NODE(LambdaExpr)
#undef NODE
    }
    return Type::none();
}

bool Node::semanticAnalysis(Parser* p, BlockExprNode* b) const {
    switch (tag) {
#define NODE(T) case NodeKind::T: return static_cast<const T*>(this)->semanticAnalysis(p, b);
        NODE(ImportExpr) NODE(LiteralExpr) NODE(VariableExpr) NODE(TypeTestExpr)
        NODE(BinaryExpr) NODE(UnaryExpr) NODE(CallExpr) NODE(ArrayAccessExpr)
        NODE(ArrayAppendExpr) NODE(ArraySliceExpr) NODE(MemberAccessExpr) NODE(PostfixExpr)
        NODE(TernaryExpr) NODE(ArrayLiteralExpr) NODE(ObjectLiteralExpr) NODE(NewExpr) NODE(TypeCastExpr)
        NODE(VarDeclarator) NODE(BlockStatement) NODE(EmptyStatement)
        NODE(FunctionDeclaration) NODE(ReturnStatement) NODE(ObjectDeclaration) NODE(IfStatement)
        NODE(SwitchStatement) NODE(WhileStatement) NODE(DoWhileStatement) NODE(ForStatement) NODE(RangeForStatement)
        NODE(JumpStatement) NODE(ThrowStatement) NODE(DeferStatement) NODE(TryStatement)
        NODE(GoStatement) NODE(AwaitExpr) NODE(AwaitGroupStatement) NODE(AtomicStatement)
        NODE(LambdaExpr)
#undef NODE
    }
    return false;
}

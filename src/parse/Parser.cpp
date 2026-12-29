// Parser.cpp：语法分析器实现
#include "Parser.h"
#include "./ExprNode.h"
#include "../lexer/Token.h"
#include "../lexer/Lexer.h"
#include "../exception/ParseException.h"
#include "../exception/Diagnostic.h"
#include "Sem.h"
#include <unistd.h>
#include <algorithm>
#include <memory>

// 嵌套上限（表达式、一元运算符、块语句合计）。远高于正常代码，
// 同时保证递归解析与之后的语义分析与代码生成都留有充足的原生栈。
//
// 与 sem::kMaxEvalDepth（语义期 AST 递归上限）是**两道独立的闸**，不是同一个
// 计数器的两半：
//   - 这道防的是递归下降（parseStatement / parsePrimary 的相互调用）；
//   - sem::kMaxEvalDepth 防的是 AST 递归（类型推导按树递归）。
// 解析用 while 循环拼出左深链/后缀链时并不递归，所以 AST 可能远深于本题
// 允许的嵌套层数；反过来，纯嵌套的块语句在语义阶段几乎不递归。
// 两者各自独立生效，谁先被撞到取决于源码形状。
static constexpr int kMaxNestingDepth = 1000;

Parser::NestingScope::NestingScope(Parser* p) : parser(p) {
    if (parser->nesting_ >= kMaxNestingDepth) {
        throw ParseException(parser->lexer, parser->current,
                             "嵌套层数超过上限 " + std::to_string(kMaxNestingDepth) +
                             "（解析期），请拆分代码");
    }
    ++parser->nesting_;
}

static Token* typeToken(Pool& pool, TokEnum kind, const char* text) {
    return pool.make<Token>(text, kind);
}

// 编译器内建函数：print/println 在任何文件里都可用；__ 开头的内部函数直接对应运行时
// ABI：二进制调用约定，规定参数传递、返回值和寄存器使用方式的 C ABI 入口，只允许标准库调用(语义分析检查)，标准库在它们之上构建 IO 接口。
static void registerBuiltins(Parser* p) {
    const char* names[] = {"println", "print"};
    for (const char* n : names) {
        Token* ret = typeToken(p->pool, TokEnum::type_void, "void");
        Token* id = p->pool.make<Token>(n, TokEnum::IDENTIFIER);
        Token* param = typeToken(p->pool, TokEnum::type_string, "string");
        auto fn = p->pool.make<FunctionDeclaration>(nullptr, ret, id, true);
        fn->isBuiltin = true;
        fn->addParam(p->pool, "text", param, 0);
        p->funcTable.put(n, fn);
    }

    // 参数/返回值描述：i = int64，s = string，c = Canceller，a = char[]，v = void(仅返回值)。
    // 返回值 a 表示 char[]（运行时返回数组对象，失败时为 NULL 并留下待处理异常）。
    struct Intrinsic { const char* name; const char* symbol; const char* params; char ret; bool cancellable; };
    static const Intrinsic table[] = {
        {"__io_open",      "cm_io_open",          "ss",  'i', true},
        {"__io_close",     "cm_io_close",         "i",   'i', false},
        {"__io_read_line", "cm_io_read_line",     "i",   'i', true},
        {"__io_read_all",  "cm_io_read_all",      "i",   'i', true},
        {"__io_read",      "cm_io_read",          "ii",  'i', true},
        {"__io_take",      "cm_io_take",          "i",   's', false},
        {"__io_write",     "cm_io_write",         "is",  'i', false},
        {"__io_flush",     "cm_io_flush",         "i",   'i', false},
        {"__io_seek",      "cm_io_seek",          "iii", 'i', false},
        {"__io_eof",       "cm_io_eof",           "i",   'i', true},
        {"__io_exists",    "cm_io_exists",        "s",   'i', false},
        {"__io_remove",    "cm_io_remove",        "s",   'i', false},
        {"__io_sleep",     "cm_io_sleep",         "i",   'i', true},
        {"__io_strerror",  "cm_io_strerror",      "i",   's', false},
        {"__task_cancel",  "cm_canceller_cancel", "c",   'v', true},
        {"__ffi_errno", "cm_ffi_errno", "", 'i', false},
        {"__gc_collect",   "cm_gc_collect",       "",    'v', false},
        {"__weak_create",  "cm_weak_create_var",  "v",   'i', false},
        {"__weak_get",     "cm_weak_get_var",     "i",   'V', false},
        {"__weak_remove",  "cm_weak_remove",      "i",   'v', false},
        {"__runtime_stat", "cm_runtime_stat",     "i",   'i', false},
        {"__text_check",   "cm_text_check",       "a",   'i', false},
        {"__text_slice_valid", "cm_text_slice_valid", "aii", 's', false},
        {"__text_decode",  "cm_text_decode",      "ai",  's', false},
        {"__text_byte_length", "cm_text_byte_length", "s", 'i', false},
        {"__text_byte_at", "cm_text_byte_at",     "si",  'i', false},
        {"__bytes_append", "cm_bytes_append", "aaiii", 'v', false},
        {"__text_append_bytes", "cm_text_append_bytes", "sai", 'v', false},
        {"__text_nfc",     "cm_text_nfc",         "s",   's', false},
        {"__bytes_index_of", "cm_bytes_index_of", "aii", 'i', false},
        {"__time_monotonic_ms", "cm_time_monotonic_ms", "", 'i', false},
        {"__random_bytes", "cm_random_bytes", "i", 'a', false},
        {"__net_tcp_connect", "cm_net_tcp_connect", "si", 'i', true},
        {"__net_tcp_listen", "cm_net_tcp_listen", "si", 'i', true},
        {"__net_tcp_accept", "cm_net_tcp_accept", "i", 'i', true},
        {"__net_tcp_read_into", "cm_net_tcp_read_into", "iaii", 'i', true},
        {"__net_tcp_read", "cm_net_tcp_read", "ii", 'a', true},
        {"__net_tcp_write", "cm_net_tcp_write", "ia", 'i', true},
        {"__net_tcp_close_write", "cm_net_tcp_close_write", "i", 'i', true},
        {"__net_close",    "cm_net_close",        "i",   'i', false},
        {"__net_local_port", "cm_net_local_port", "i",   'i', true},
        {"__net_remote_address", "cm_net_remote_address", "i", 's', true},
        {"__net_set_deadline", "cm_net_set_deadline", "iii", 'i', true},
        {"__net_udp_listen", "cm_net_udp_listen", "si", 'i', true},
        {"__net_udp_connect", "cm_net_udp_connect", "si", 'i', true},
        {"__net_udp_send_to", "cm_net_udp_send_to", "isia", 'i', true},
        {"__net_udp_send", "cm_net_udp_send", "ia", 'i', true},
        {"__net_udp_receive", "cm_net_udp_receive", "ii", 'i', true},
        {"__net_packet_data", "cm_net_packet_data", "i", 'a', false},
        {"__net_packet_host", "cm_net_packet_host", "i", 's', false},
        {"__net_packet_port", "cm_net_packet_port", "i", 'i', false},
        {"__net_packet_free", "cm_net_packet_free", "i", 'v', false},
    };
    for (const Intrinsic& item : table) {
        Token* ret = item.ret == 's' ? typeToken(p->pool, TokEnum::type_string, "string")
                   : item.ret == 'v' ? typeToken(p->pool, TokEnum::type_void, "void")
                   : item.ret == 'V' ? typeToken(p->pool, TokEnum::type_var, "var")
                   : item.ret == 'a' ? typeToken(p->pool, TokEnum::type_char, "char")
                                     : typeToken(p->pool, TokEnum::type_int64, "int64");
        Token* id = p->pool.make<Token>(item.name, TokEnum::IDENTIFIER);
        auto fn = p->pool.make<FunctionDeclaration>(nullptr, ret, id, true);
        fn->returnDims = item.ret == 'a' ? 1 : 0;
        fn->isBuiltin = true;
        fn->intrinsic = item.symbol;
        fn->cancellable = item.cancellable;
        int index = 0;
        for (const char* c = item.params; *c; ++c, ++index) {
            std::string name = "a" + std::to_string(index);
            Token* type = *c == 's' ? typeToken(p->pool, TokEnum::type_string, "string")
                        : *c == 'c' ? p->pool.make<Token>("Canceller", TokEnum::IDENTIFIER)
                        : *c == 'v' ? typeToken(p->pool, TokEnum::type_var, "var")
                        : *c == 'a' ? typeToken(p->pool, TokEnum::type_char, "char")
                                    : typeToken(p->pool, TokEnum::type_int64, "int64");
            fn->addParam(p->pool, name, type, *c == 'a' ? 1 : 0);
        }
        p->funcTable.put(item.name, fn);
    }
}

// 标准异常类。所有文件共享同一份声明，不属于任何一个 Parser。
// 继承关系：Exception <- RuntimeError / TimeoutError / CancelledError。
const std::vector<ObjectDeclaration*>& builtinClasses() {
    static std::vector<ObjectDeclaration*> classes = [] {
        // 标准异常类与它的记号是进程级单例。记号放进静态 Pool 而不是 new：
        // 它们是常驻对象的组成部分，交给池统一释放，进程退出时不会留下泄漏
        // （LeakSanitizer 会把不可达的 new 报告为泄漏）。
        static Pool builtinPool;
        std::vector<ObjectDeclaration*> out;
        auto make = [&](const char* name, const char* base) {
            Token* id = builtinPool.make<Token>(name, TokEnum::IDENTIFIER);
            Token* ext = base ? builtinPool.make<Token>(base, TokEnum::IDENTIFIER) : nullptr;
            auto cls = builtinPool.make<ObjectDeclaration>(id, ext);
            cls->isPublic = true;
            cls->isStd = true;
            cls->isBuiltinClass = true;
            cls->setModule("std.exception");
            if (!base) {
                Token* type = builtinPool.make<Token>("string", TokEnum::type_string);
                Token* field = builtinPool.make<Token>("message", TokEnum::IDENTIFIER);
                auto* message = builtinPool.make<VarDeclarator>(type, field, nullptr, 0, nullptr);
                message->access = Access::Public;
                cls->pushVariable(field, message, nullptr, builtinPool);
            }
            out.push_back(cls);
        };
        make("Exception", nullptr);
        make("RuntimeError", "Exception");
        make("TimeoutError", "Exception");
        make("CancelledError", "Exception");
        return out;
    }();
    return classes;
}

Parser::Parser(Lexer* l, const std::string& module, bool isStd, const std::string& root,
               const std::string& packageName) {
    // 构造期间抛异常（语法错误）时析构函数不会运行。先由 unique_ptr 接管
    // Lexer，构造成功后再交给 ~Parser：否则每次解析失败都会漏掉整个源码缓冲，
    // 并把源文件槽位永久占住（常驻进程里会一路累积到 255 个文件的上限）。
    std::unique_ptr<Lexer> lexerGuard(l);
    this->module = module;
    this->isStd = isStd;
    this->root = root;
    this->packageName = packageName;
    this->lexer = l;
    this->current = l->token;
    registerBuiltins(this);
    for (ObjectDeclaration* cls : builtinClasses()) classTable.put(cls->name().spell(), cls);

    // 只在解析本文件期间把记号定位绑定到本词法器。
    // 导入会嵌套构造 Parser，用构造函数/析构函数配对会让栈在导入后错位，
    // 因此这里收窄到 parsePackages 的作用域内。
    bindLexer(l);
    struct Unbind {
        ~Unbind() { unbindLexer(); }
    } unbind;
    parsePackages();
    // 构造完成：Lexer 的生命周期转交 ~Parser。
    this->lexer = lexerGuard.release();
}
Parser::~Parser(){
    delete this->lexer;
}

void Parser::synchronize() {
    // 一直跳到能重新开始的位置。上限只为防御：任何情况下都不能死循环。
    int guard = 0;
    while (!match(TokEnum::RESERVED) && !match(TokEnum::R_CURLY) &&
           !match(TokEnum::SEMICOLON)) {
        advance();
        if (++guard > 100000) return;
    }
    if (match(TokEnum::SEMICOLON)) advance();
}

void Parser::commit() {
    if (!lexer || lexer->marking()) return;
    lexer->release();
    current = lexer->at();
}

void Parser::commitAndCompact() {
    if (!lexer || lexer->marking()) return;
    lexer->release();
    // 顶层声明已经解析完，此时没有存活的 Token*：可以安全回收旧记号。
    lexer->compact();
    current = lexer->at();
}

int Parser::skipTypeSuffixAt(int idx) {
    while (true) {
        Token* t = atLook(idx);
        Token* n = atLook(idx + 1);
        if (t && t->tokenType == TokEnum::L_BRACKET && n && n->tokenType == TokEnum::R_BRACKET) {
            idx += 2;
            continue;
        }
        return idx;
    }
}

Token* Parser::consume(TokEnum expected, const char* errMsg) {
    if (current->tokenType == expected) {
        Token* t = current;
        advance();
        return t;
    }
    throw ParseException(lexer, current, errMsg);
}
int Parser::pushObject(Loc t, ObjectDeclaration* o){
    if(classTable.get(t.spell())){
        throw ParseException(lexer, t, "重复声明的类 " + t.spell());
    }
    classTable.put(t.spell(), o);
    return 0;
}
int Parser::pushMethods(Loc t, FunctionDeclaration* f, ObjectDeclaration* o){
    std::string fName = t.spell();
    if(o){
        fName = o->name().spell() + "::" + t.spell();
    }

    f->setModule(this->module);
    if (auto* old = funcTable.get(fName)) {
        if (old->isExtern || f->isExtern)
            throw ParseException(lexer, t, "extern 符号不能重复声明或重载: " + fName);
    }
    auto sameSignature = [&](FunctionDeclaration* other) {
        if (other->nparams != f->nparams) return false;
        for (size_t i = 0; i < f->nparams; ++i) {
            if (other->params[i].typeSpell() != f->params[i].typeSpell() ||
                other->params[i].dims != f->params[i].dims)
                return false;
        }
        return true;
    };
    if (o && t.spell() == o->name().spell()) {
        // 构造方法：funcTable 记第一个，全部放进 ctors。
        f->isConstructor = true;
        for (FunctionDeclaration* other : o->ctors) {
            if (sameSignature(other)) {
                throw ParseException(lexer, t, "重复声明的构造方法 " + fName + "，参数列表相同");
            }
        }
        o->ctors.push_back(f);
        if (!funcTable.get(fName)) funcTable.put(fName, f);
        overloads[fName].push_back(f);
        return 0;
    }
    if (FunctionDeclaration* existing = funcTable.get(fName)) {
        for (FunctionDeclaration* other : overloads[fName]) {
            if (sameSignature(other)) {
                throw ParseException(lexer, t, "重复声明的函数 " + fName + "，参数列表相同");
            }
        }
        // 与首个登记项也比一次（overloads 可能尚未填满历史单例）。
        if (overloads[fName].empty() && sameSignature(existing)) {
            throw ParseException(lexer, t, "重复声明的函数 " + fName + "，参数列表相同");
        }
        if (overloads[fName].empty()) overloads[fName].push_back(existing);
        overloads[fName].push_back(f);
        return 0;
    }
    funcTable.put(fName, f);
    overloads[fName].push_back(f);
    return 0;
}
int Parser::pushVariable(Loc t, VarDeclarator* v){
    std::string vName = t.spell();
    if(varTable.get(vName)){
        throw ParseException(lexer, t, "重复声明的变量 " + vName);
    }
    v->setModule(this->module);
    varTable.put(vName, v);
    return 0;
}


// 解析后缀链式 如 a() a[10] a.b
ExprNode* Parser::parsePostfix(ExprNode* expr) {
    while (true) {
        if (match(TokEnum::L_PAREN)) {
            expr = parseFunctionCall(expr);
        }
        else if (match(TokEnum::L_BRACKET)) {
            expr = parseArrayAccess(expr);
        }
        else if (match(TokEnum::DOT)) {
            expr = parseMemberAccess(expr, current);
        }
        else if (match(TokEnum::FIND_STATIC)) {
            expr = parseMemberAccess(expr, current);
        }
        else if (match(TokEnum::ADD_ADD) || match(TokEnum::MIN_MIN)) {
            expr = pool.make<PostfixExpr>(expr, current);
            advance();
        }
        else {
            break;
        }
    }
    return expr;
}

// 三元表达式 ? :
// 右结合的赋值和三元都在这里递归，不经过 parsePrimary 的计数，所以这一层也要计入嵌套深度。
ExprNode* Parser::parseTernary() {
    NestingScope nesting(this);
    ExprNode* cond = parseBinOp();
    if (match(TokEnum::QUESTION)) {
        advance();
        ExprNode* thenExpr = parseTernary();
        consume(TokEnum::COLON, "三元运算符中缺少 ':'");
        ExprNode* elseExpr = parseTernary();
        return pool.make<TernaryExpr>(cond, thenExpr, elseExpr);
    }
    return cond;
}

// 按优先级折叠二元运算。赋值是右结合，所以右边改走 parseTernary，并且不再继续向左折叠。
//   a = b = c     先解析成 a = (b = c)
//   a + b * c     * 更紧，得到 a + (b * c)
//   a is int      is 的右边是类型、类名、integer/floating/numeric 或 null
ExprNode* Parser::parseBinOp(int minPrec) {
    ExprNode* left = parsePrimary();
    while (true) {
        Token* op = current;
        int prec = Token::getPrecedence(op);
        if (!prec || prec < minPrec) break;
        if (Token::getAssignment(op)) {
            advance();
            ExprNode* right = parseTernary();
            left = pool.make<BinaryExpr>(op, left, right);
            break;
        }
        advance();

        if (op->tokenType == TokEnum::IS) {
            Token* target = current;
            // 允许类名：`a is Dog` 在运行时按 base 链核验对象的动态类型。
            if (target->tokenType != TokEnum::NULL_VALUE &&
                target->tokenType != TokEnum::IDENTIFIER &&
                !(target->tokenType >= TokEnum::type_char && target->tokenType < TokEnum::type_end))
                throw ParseException(lexer,current,"is 后需要类型名、string 或 null");
            advance();
            left = pool.make<TypeTestExpr>(left,target);
            continue;
        }
        ExprNode* right = parseBinOp(prec + 1);
        left = pool.make<BinaryExpr>(op, left, right);
    }
    return left;
}

// 一个「原子」再带上后缀：字面量、名字、括号、new、前缀运算符，然后接 . 调用 下标。
// ( ... ) => 在这里直接报尚未支持，不把它解析成「括号表达式后面跟一个大于号」。
ExprNode* Parser::parsePrimary() {
    NestingScope nesting(this);
    Token* t = current;
    // 一元表达式， !a ~a +a -a 等。
    if (match(TokEnum::MIN) || match(TokEnum::NOT) ||
        match(TokEnum::TILDE) || match(TokEnum::ADD)) {
        Token* op = current;
        advance();
        ExprNode* expr = parsePostfix(parsePrimary());
        return pool.make<UnaryExpr>(op, expr);
    }
    // 前缀++ --
    if (match(TokEnum::ADD_ADD) || match(TokEnum::MIN_MIN)) {
        Token* op = current;
        advance();
        auto var = consume(TokEnum::IDENTIFIER, "自增或自减表达式后需要一个变量");
        auto expr = pool.make<VariableExpr>(var);
        return pool.make<UnaryExpr>(op, parsePostfix(expr));
    }

    switch (t->tokenType) {
        default: throw ParseException(lexer, current, "无法处理的token " + current->toString());
        case TokEnum::NULL_VALUE: advance(); return pool.make<LiteralExpr>(t);
        case TokEnum::CHAR:
        case TokEnum::WCHAR:
        case TokEnum::NUM_DECIMAL:
        case TokEnum::NUM_BINARY:
        case TokEnum::NUM_OCTAL:
        case TokEnum::NUM_HEX:
        case TokEnum::NUM_DOUBLE:
            advance();
            return parsePostfix(pool.make<LiteralExpr>(t));
        case TokEnum::STR_STRING:
        case TokEnum::STR_INTERP_PART:
            return parsePostfix(parseStringExpr());
        case TokEnum::IDENTIFIER:
        case TokEnum::THIS: {
            advance();
            return parsePostfix(pool.make<VariableExpr>(t));
        }
        case TokEnum::NEW:{
            return parsePostfix(parseNewExpression());
        }
        case TokEnum::AWAIT: {
            if (isAwaitGroupStart()) {
                throw ParseException(lexer, t, "并发调用块 await { ... } 只能作为独立语句使用");
            }
            advance();
            ExprNode* callExpr = parsePostfix(parsePrimary());
            return pool.make<AwaitExpr>(t, callExpr);
        }
        case TokEnum::L_PAREN:{
            if (isLambdaStart()) {
                return parsePostfix(parseLambda());
            }
            if(isTypeCastStart()){
                return parseTypeCast();
            }
            advance();
            ExprNode* expr = parseTernary();
            consume(TokEnum::R_PAREN, "未找到匹配的 ')' 符号");
            return parsePostfix(expr);
        }
        case TokEnum::L_BRACKET: { // 数组字面量：[1, 2]、[]、[[1], [2]]
            std::vector<ExprNode*> elements;
            advance();
            while (!match(TokEnum::R_BRACKET)) {
                elements.push_back(parseTernary());
                if (!match(TokEnum::COMMA)) break;
                advance();
                if (match(TokEnum::R_BRACKET)) break;
            }
            consume(TokEnum::R_BRACKET, "数组字面量需要匹配的 ']' 符号");
            return pool.makeExtra<ArrayLiteralExpr>(elements.size() * sizeof(ExprNode*),
                                                    elements.empty() ? nullptr : elements.data(),
                                                    static_cast<uint32_t>(elements.size()));
        }
        case TokEnum::L_CURLY: {
            // 动态对象字面量 {name: expr, "k": expr}；空 {} 合法。
            // 旧数组花括号已废弃：非「键: 值」形态会在解析字段时报错。
            std::vector<ObjectLitField> fields;
            advance();
            while (!match(TokEnum::R_CURLY)) {
                Token* keyTok = current;
                if (keyTok->tokenType != TokEnum::IDENTIFIER &&
                    keyTok->tokenType != TokEnum::STR_STRING) {
                    throw ParseException(lexer, keyTok,
                                         "动态对象字段名需要标识符或字符串；数组请使用 [...]");
                }
                advance();
                consume(TokEnum::COLON, "动态对象字段需要 ':'");
                ExprNode* value = parseTernary();
                ObjectLitField f;
                At a = locateToken(keyTok);
                f.keyFile = a.file;
                f.keyTok = a.tok;
                f.keyAt = a.off;
                f.keyLen = capLen(a.len);
                f.value = value;
                fields.push_back(f);
                if (!match(TokEnum::COMMA)) break;
                advance();
            }
            consume(TokEnum::R_CURLY, "动态对象字面量需要匹配的 '}' 符号");
            return pool.makeExtra<ObjectLiteralExpr>(fields.size() * sizeof(ObjectLitField),
                                                     fields.empty() ? nullptr : fields.data(),
                                                     static_cast<uint32_t>(fields.size()));
        }
    }
    throw ParseException(lexer, current, "无法处理的token " + current->toString());
}

Token* Parser::concatOp(Token* at) {
    if (at && at->text) {
        return pool.make<Token>(at->text, at->length ? at->length : 1, TokEnum::TILDE);
    }
    return pool.make<Token>("~", TokEnum::TILDE);
}

ExprNode* Parser::stringLiteral(Token* t) {
    Token* lit = t;
    if (!t || t->tokenType != TokEnum::STR_STRING) {
        const char* text = t && t->text ? t->text : "";
        const uint32_t n = t ? t->length : 0;
        lit = pool.make<Token>(text, n, TokEnum::STR_STRING);
    }
    return pool.make<LiteralExpr>(lit);
}

ExprNode* Parser::parseInterpString() {
    Token* first = current;
    consume(TokEnum::STR_INTERP_PART, "插值字符串缺少文本片段");
    ExprNode* left = stringLiteral(first);
    if (!match(TokEnum::INTERP_OPEN)) {
        throw ParseException(lexer, current, "插值字符串缺少 '${'");
    }
    while (match(TokEnum::INTERP_OPEN)) {
        Token* open = current;
        advance();
        if (match(TokEnum::INTERP_CLOSE)) {
            throw ParseException(lexer, current, "插值表达式不能为空");
        }
        ExprNode* expr = parseTernary();
        consume(TokEnum::INTERP_CLOSE, "插值需要匹配的 '}'");
        left = pool.make<BinaryExpr>(concatOp(open), left, expr);
        Token* part = consume(TokEnum::STR_INTERP_PART, "插值后需要字符串片段");
        if (part->length > 0) {
            left = pool.make<BinaryExpr>(concatOp(part), left, stringLiteral(part));
        }
    }
    return left;
}

ExprNode* Parser::parseOneString() {
    if (match(TokEnum::STR_INTERP_PART)) {
        return parseInterpString();
    }
    Token* t = current;
    consume(TokEnum::STR_STRING, "需要字符串字面量");
    // 相邻普通字符串字面量在编译期合并为一个字面量。
    if (current->tokenType == TokEnum::STR_STRING) {
        std::string text = t->spell();
        while (current->tokenType == TokEnum::STR_STRING) {
            text += current->spell();
            advance();
        }
        t = pool.make<Token>(lexer->keep(text), static_cast<uint32_t>(text.size()), TokEnum::STR_STRING);
    }
    return pool.make<LiteralExpr>(t);
}

ExprNode* Parser::parseStringExpr() {
    ExprNode* left = parseOneString();
    while (match(TokEnum::STR_STRING) || match(TokEnum::STR_INTERP_PART)) {
        Token* at = current;
        ExprNode* right = parseOneString();
        left = pool.make<BinaryExpr>(concatOp(at), left, right);
    }
    return left;
}

// 参数集合。`name: expr` 是命名实参；命名实参之后不能再写位置实参。
Parser::ParsedCallArgs Parser::parseArguments() {
    ParsedCallArgs args;
    if (match(TokEnum::R_PAREN)) return args;
    do {
        CallArgName name;
        const bool named = match(TokEnum::IDENTIFIER) && atLook(1) &&
                           atLook(1)->tokenType == TokEnum::COLON;
        if (named) {
            Token* id = current;
            advance();
            consume(TokEnum::COLON, "命名参数需要 ':'");
            At a = locateToken(id);
            name.at = a.off;
            name.len = capLen(a.len);
            name.file = a.file;
            name.tok = a.tok;
            for (const CallArgName& prev : args.names) {
                if (prev.named() && prev.spell() == name.spell()) {
                    throw ParseException(lexer, id, "重复的命名参数 " + name.spell().str());
                }
            }
            args.named = true;
        } else if (args.named) {
            Loc at;
            for (const CallArgName& prev : args.names) {
                if (prev.named()) at = prev.loc();
            }
            if (at) throw ParseException(lexer, at, "命名参数之后不能再写位置参数");
            throw ParseException(lexer, current, "命名参数之后不能再写位置参数");
        }
        args.values.push_back(parseTernary());
        args.names.push_back(name);
        if (!match(TokEnum::COMMA)) break;
        advance();
        if (match(TokEnum::R_PAREN)) break;
    } while (true);
    return args;
}
// new 对象表达式
ExprNode* Parser::parseNewExpression() {
    consume(TokEnum::NEW, "需要new关键词");
    Token* type = consume(TokEnum::IDENTIFIER, "请提供一个正确的类名称");
    consume(TokEnum::L_PAREN, "new表达式需要 '(' ");
    auto args = parseArguments();
    consume(TokEnum::R_PAREN, "未找到匹配的 ')' 符号");
    const uint32_t n = static_cast<uint32_t>(args.values.size());
    return pool.makeExtra<NewExpr>(callArgsExtraBytes(n, args.named), type,
                                   args.values.empty() ? nullptr : args.values.data(), n,
                                   args.named ? args.names.data() : nullptr);
}
// 方法调用
ExprNode* Parser::parseFunctionCall(ExprNode* callee){
    consume(TokEnum::L_PAREN, "在函数调用中，未匹配的 '(' 符号");
    auto args = parseArguments();
    Token* paren = consume(TokEnum::R_PAREN, "未找到匹配的 ')' 符号");
    const uint32_t n = static_cast<uint32_t>(args.values.size());
    return pool.makeExtra<CallExpr>(callArgsExtraBytes(n, args.named), callee, paren,
                                    args.values.empty() ? nullptr : args.values.data(), n,
                                    args.named ? args.names.data() : nullptr);
}
// 类型记号之后连续的 "[]" 对。
int Parser::parseTypeSuffix() {
    int dims = 0;
    while (match(TokEnum::L_BRACKET) && atLook(1) && atLook(1)->tokenType == TokEnum::R_BRACKET) {
        advance();
        advance();
        if (++dims > 32) throw ParseException(lexer, current, "数组最多支持 32 维");
    }
    return dims;
}

// 变量声明符后的维度。prefixDims 个来自 `type[]` 前缀(可增长)；否则读取 name[len][len]...，
// 写出的长度必须是正整数，空括号表示可增长数组(默认容量 32)。allowCapacity 为 false(函数形参)时不允许写长度。
void Parser::parseDeclaratorDims(int prefixDims, std::vector<ExprNode*>& dims, bool allowCapacity) {
    for (int i = 0; i < prefixDims; ++i) dims.push_back(nullptr);
    bool hasPostfix = false;
    while (match(TokEnum::L_BRACKET)) {
        if (prefixDims > 0) {
            throw ParseException(lexer, current, "类型和变量名两侧不能同时写数组维度");
        }
        hasPostfix = true;
        advance();
        if (match(TokEnum::R_BRACKET)) {
            dims.push_back(nullptr);
        } else {
            if (!allowCapacity) {
                throw ParseException(lexer, current, "函数签名中的数组维度不能写长度");
            }
            // 字面量：编译期检查为正整数。表达式（如 char buf[n]）：语义期要求整数，
            // 运行时由 irgen 求值并与下限取 max。
            if (current->tokenType >= TokEnum::NUM_DECIMAL && current->tokenType <= TokEnum::NUM_HEX) {
                std::uint64_t cap = 0;
                if (!parseIntegerLiteralValue(current, cap) || cap == 0 || cap > (1ull << 40)) {
                    throw ParseException(lexer, current, "数组长度必须是正整数");
                }
                dims.push_back(pool.make<LiteralExpr>(current));
                advance();
            } else {
                dims.push_back(parseTernary());
            }
        }
        consume(TokEnum::R_BRACKET, "需要 ']'");
        if (dims.size() > 32) throw ParseException(lexer, current, "数组最多支持 32 维");
    }
    (void)hasPostfix;
}

// 数组寻址：a[i]、追加位置 a[]、切片 a[lo:hi]
ExprNode* Parser::parseArrayAccess(ExprNode* array){
    Token* open = consume(TokEnum::L_BRACKET, "在函数调用中，未匹配的 '[' 符号");
    if (match(TokEnum::R_BRACKET)) {
        advance();
        return pool.make<ArrayAppendExpr>(array, open);
    }
    ExprNode* lo = 0;
    if (!match(TokEnum::COLON)) lo = parseTernary();
    if (match(TokEnum::COLON)) {
        advance();
        ExprNode* hi = 0;
        if (!match(TokEnum::R_BRACKET)) hi = parseTernary();
        consume(TokEnum::R_BRACKET, "未找到匹配的 ']' 符号");
        return pool.make<ArraySliceExpr>(array, lo, hi, open);
    }
    consume(TokEnum::R_BRACKET, "未找到匹配的 ']' 符号");
    return pool.make<ArrayAccessExpr>(array, lo, open);
}
// 类成员访问或方法调用
ExprNode* Parser::parseMemberAccess(ExprNode* object, Token* op){
    advance();
    Token* member = consume(TokEnum::IDENTIFIER, "无效的成员名称");
    return pool.make<MemberAccessExpr>(object, op, member);
}
// 类型转换
ExprNode* Parser::parseTypeCast(){
    advance(); // (
    Token* type = current;
    if(!(current->tokenType >= TokEnum::IDENTIFIER && current->tokenType < TokEnum::type_end)){
        throw ParseException(lexer, current, "请提供正确的类型转换");
    }
    advance(); // )
    advance();
    ExprNode* expr = parsePrimary(); // 转换的表达式
    return pool.make<TypeCastExpr>(type, expr);
}


// 一条顶层声明。when 的分支也走这里，所以未选中分支能复用同一套语法。
bool Parser::parseTopLevelDecl() {
    if (match(TokEnum::RESERVED)) return false;
    // 包引用。
    if (match(TokEnum::IMPORT)) {
        Token* at = current;
        ImportExpr* import = parseImport();
        if (!import) {
            throw ParseException(lexer, at, "无效的 import 语句，需要 ';'、'{...}' 或 'as'");
        }
        if (!ghost()) {
            this->body.push_back(import);
            resolveImport(import);
        }
        return true;
    }
    if (match(TokEnum::WHEN)) {
        parseWhen(nullptr, nullptr);
        return true;
    }
    if (match(TokEnum::SEMICOLON)) {
        advance();
        return true;
    }
    // 修饰符：访问级别与 const 可以按任意顺序出现各一次(public const / const public)。
    TokEnum SHOW = TokEnum::PRIVATE;
    bool CONST = false;
    bool EXTERNAL = false;
    bool hasShow = false;
    Token* firstModifier = current;
    while (match(TokEnum::EXTERN) || match(TokEnum::CONST) || (current->tokenType >= TokEnum::ACCESS_MODIFIER_BEGIN &&
                  current->tokenType <= TokEnum::ACCESS_MODIFIER_END)) {
        if (match(TokEnum::EXTERN)) {
            if (EXTERNAL) throw ParseException(lexer, current, "重复 extern 修饰符");
            EXTERNAL = true;
        } else if (match(TokEnum::CONST)) {
            if (CONST) throw ParseException(lexer, current, "重复的 const 修饰符");
            CONST = true;
        } else {
            if (hasShow) throw ParseException(lexer, current, "访问修饰符只能写一个");
            hasShow = true;
            SHOW = current->tokenType;
        }
        advance();
    }
    if (match(TokEnum::CLASS)) {
        if (EXTERNAL) throw ParseException(lexer, firstModifier, "extern 只支持顶层函数");
        if (CONST) throw ParseException(lexer, firstModifier, "const 只能修饰变量");
        auto o = parseObjectDeclaration();
        o->isPublic = SHOW == TokEnum::PUBLIC;
        if (!ghost()) {
            this->body.push_back(o);
            this->pushObject(o->name(), o);
        }
        return true;
    }
    // 检测类型关键字，或 (T) => R 函数类型
    if (isTypeToken(current->tokenType) || (match(TokEnum::L_PAREN) && isFunctionTypeAhead())) {
        // 预读判断是函数还是变量声明
        int nameAt = 1;
        if (match(TokEnum::L_PAREN)) {
            lexer->mark();
            const size_t save = lexer->tell();
            Token* saved = current;
            parseFunctionType();
            nameAt = 0;
            Token* after = current;
            lexer->seek(save);
            current = saved;
            lexer->unmark();
            if (!after || after->tokenType != TokEnum::IDENTIFIER) {
                throw ParseException(lexer, current, "请提供正确的变量(方法)名称");
            }
            Token* lookahead = atLook(1);
            // 函数类型后面的名字在 lookahead 恢复后重新看。
            // 恢复后 current 仍是 '('，名字要再向前看过整个函数类型。
            lexer->mark();
            parseFunctionType();
            Token* nameTok = current;
            Token* afterName = atLook(1);
            lexer->seek(save);
            current = saved;
            lexer->unmark();
            if (afterName && afterName->tokenType == TokEnum::L_PAREN) {
                if (CONST) throw ParseException(lexer, firstModifier, "const 只能修饰变量");
                auto f = parseFunctionDeclaration(true, 0, false, EXTERNAL);
                f->isPublic = SHOW == TokEnum::PUBLIC;
                if (!ghost()) {
                    body.push_back(f);
                    this->pushMethods(f->name(), f, 0);
                }
            } else {
                if (EXTERNAL) throw ParseException(lexer, firstModifier, "extern 只支持函数");
                auto v = parseVarDeclaration(CONST);
                for (auto vv : v) {
                    vv->isPublic = SHOW == TokEnum::PUBLIC;
                    if (!ghost()) {
                        this->pushVariable(vv->name(), vv);
                    }
                }
            }
            (void)nameTok;
            return true;
        }
        nameAt = skipTypeSuffixAt(1);
        Token* lookahead = atLook(nameAt);
        if (lookahead->tokenType != TokEnum::IDENTIFIER) {
            throw ParseException(lexer, current, "请提供正确的变量(方法)名称");
        }
        lookahead = atLook(nameAt + 1);
        if (lookahead->tokenType == TokEnum::L_PAREN) {
            if (CONST) throw ParseException(lexer, firstModifier, "const 只能修饰变量");
            auto f = parseFunctionDeclaration(true, 0, false, EXTERNAL);
            f->isPublic = SHOW == TokEnum::PUBLIC;
            if (!ghost()) {
                body.push_back(f);
                this->pushMethods(f->name(), f, 0);
            }
        } else {
            if (EXTERNAL) throw ParseException(lexer, firstModifier, "extern 只支持函数");
            auto v = parseVarDeclaration(CONST);
            for (auto vv : v) {
                vv->isPublic = SHOW == TokEnum::PUBLIC;
                if (!ghost()) {
                    this->pushVariable(vv->name(), vv);
                    this->body.push_back(vv);
                }
            }
        }
        return true;
    }

    throw ParseException(lexer, current, "无法识别的记号 " + current->toString());
}

// 按包的形式解析整个文件
int Parser::parsePackages() {
    while (!match(TokEnum::RESERVED)) {
        struct CommitGuard {
            Parser* parser;
            ~CommitGuard() { parser->commitAndCompact(); }
        } commitGuard{this};
        // 顶层声明之间也要恢复：函数签名写错不该让后面所有声明都失去检查。
        // CommitGuard 在 try 之外，异常展开时仍会提交已消费的记号。
        const uint32_t startOffset = lexer->offsetOf(current);
        try {
            parseTopLevelDecl();
        } catch (const ParseException& e) {
            sem::emitError(this, e);
            // 跳过当前声明的剩余部分。synchronize 停在 ';' / '}' / 文件尾，
            // 且**不消费** '}'，所以这里必须保证「每轮至少前进一个记号」：
            //   - 顶层多余的 '}' 直接跳过；
            //   - 其余情况若同步后仍在原处，也强制前进一个。
            // 不这样做，停在 '}' 上会与 while 条件形成死循环。
            synchronize();
            // 记号缓冲区可能已经提交。用源码偏移判断是否前进。
            if (match(TokEnum::R_CURLY)) advance();
            else if (!match(TokEnum::RESERVED) && lexer->offsetOf(current) == startOffset) advance();
            continue;
        }
    }

    return 0;
}

void Parser::parseClassMember(ObjectDeclaration* o) {
    if (match(TokEnum::WHEN)) {
        parseWhen(o, nullptr);
        return;
    }
    if (match(TokEnum::IMPORT)) {
        throw ParseException(lexer, current, "import 只能写在模块顶层");
    }
    // 只有函数和变量声明。
    // 成员修饰符：访问级别、static、const 各至多一个，顺序任意。
    TokEnum SHOW = TokEnum::PRIVATE;
    bool STATIC = false;
    bool CONST = false;
    bool hasShow = false;
    Token* firstModifier = current;
    while (match(TokEnum::STATIC) || match(TokEnum::CONST)
           || (current->tokenType >= TokEnum::ACCESS_MODIFIER_BEGIN &&
                  current->tokenType <= TokEnum::ACCESS_MODIFIER_END)) {
        if (match(TokEnum::STATIC)) {
            if (STATIC) throw ParseException(lexer, current, "重复的 static 修饰符");
            STATIC = true;
        } else if (match(TokEnum::CONST)) {
            if (CONST) throw ParseException(lexer, current, "重复的 const 修饰符");
            CONST = true;
        } else {
            if (hasShow) throw ParseException(lexer, current, "访问修饰符只能写一个");
            hasShow = true;
            SHOW = current->tokenType;
        }
        advance();
    }
    const Access access = SHOW == TokEnum::PUBLIC ? Access::Public
                        : SHOW == TokEnum::PROTECTED ? Access::Protected : Access::Private;
    // 构造函数与类同名，不写返回类型：public T(args) [: Base(args)] { }
    if (current->tokenType == TokEnum::IDENTIFIER && current->spell() == o->name().spell() &&
        atLook(1) && atLook(1)->tokenType == TokEnum::L_PAREN) {
        if (STATIC) throw ParseException(lexer, current, "构造函数不能声明为 static");
        if (CONST) throw ParseException(lexer, firstModifier, "const 只能修饰变量");
        auto f = parseFunctionDeclaration(false, o, true);
        f->access = access;
        if (!ghost()) {
            o->body.push(f, pool);
            pushMethods(f->name(), f, o);
        }
        return;
    }
    if (!isTypeToken(current->tokenType) && !(match(TokEnum::L_PAREN) && isFunctionTypeAhead())) {
        throw ParseException(lexer, current, "类成员仅支持方法声明或变量声明");
    }
    if (match(TokEnum::L_PAREN)) {
        lexer->mark();
        const size_t save = lexer->tell();
        Token* saved = current;
        parseFunctionType();
        Token* nameTok = current;
        Token* afterName = atLook(1);
        lexer->seek(save);
        current = saved;
        lexer->unmark();
        if (!nameTok || nameTok->tokenType != TokEnum::IDENTIFIER) {
            throw ParseException(lexer, current, "无效的方法或变量名称");
        }
        if (afterName && afterName->tokenType == TokEnum::L_PAREN) {
            if (CONST) throw ParseException(lexer, firstModifier, "const 只能修饰变量");
            auto f = parseFunctionDeclaration(STATIC, o);
            f->access = access;
            if (!ghost()) {
                o->body.push(f, pool);
                pushMethods(f->name(), f, o);
            }
        } else {
            auto v = parseVarDeclaration(CONST);
            for (auto vv : v) {
                vv->isStatic = STATIC;
                vv->access = access;
                if (!ghost()) o->pushVariable(vv->name(), vv, lexer, pool);
            }
        }
        return;
    }
    // 预读判断是函数还是变量声明
    const int nameAt = skipTypeSuffixAt(1);
    Token* lookahead = atLook(nameAt);
    if (lookahead->tokenType != TokEnum::IDENTIFIER) {
        throw ParseException(lexer, current, "无效的方法或变量名称");
    }
    lookahead = atLook(nameAt + 1);
    if (lookahead->tokenType == TokEnum::L_PAREN) {
        if (CONST) throw ParseException(lexer, firstModifier, "const 只能修饰变量");
        auto f = parseFunctionDeclaration(STATIC, o);
        f->access = access;
        if (!ghost()) {
            o->body.push(f, pool);
            pushMethods(f->name(), f, o);
        }
    } else {
        auto v = parseVarDeclaration(CONST);
        for (auto vv : v) {
            vv->isStatic = STATIC;
            vv->access = access;
            if (!ghost()) o->pushVariable(vv->name(), vv, lexer, pool);
        }
    }
}

static bool knownOs(const std::string& name) {
    return name == "macos" || name == "linux" || name == "windows" || name == "android" ||
           name == "ios" || name == "ios_simulator";
}

static bool knownArch(const std::string& name) {
    return name == "x86_64" || name == "arm64";
}

bool Parser::parseWhenPrimary() {
    NestingScope nesting(this);
    if (match(TokEnum::L_PAREN)) {
        advance();
        const bool value = parseWhenOr();
        consume(TokEnum::R_PAREN, "when 条件需要 ')'");
        return value;
    }
    Token* group = consume(TokEnum::IDENTIFIER, "when 条件只能使用 os、arch 或 feature 谓词");
    const std::string groupName = group->spell().str();
    if (groupName != "os" && groupName != "arch" && groupName != "feature") {
        throw ParseException(lexer, group, "when 条件只能使用 os、arch 或 feature 谓词");
    }
    consume(TokEnum::DOT, "when 谓词需要写成 os.名字、arch.名字 或 feature.名字");
    Token* nameTok = consume(TokEnum::IDENTIFIER, "when 谓词缺少名字");
    const std::string name = nameTok->spell().str();
    if (groupName == "os") {
        if (!knownOs(name)) {
            throw ParseException(lexer, nameTok, "未知的系统谓词 os." + name);
        }
        const std::string platform = Helper::compilePlatform.empty() ? std::string() : Helper::compilePlatform;
        if (name == "ios_simulator") return platform == "ios-simulator";
        return platform == name;
    }
    if (groupName == "arch") {
        if (!knownArch(name)) {
            throw ParseException(lexer, nameTok, "未知的架构谓词 arch." + name);
        }
        return Helper::compileArch == name;
    }
    return Helper::compileFeatures.count(name) != 0;
}

bool Parser::parseWhenUnary() {
    if (match(TokEnum::NOT)) {
        advance();
        return !parseWhenUnary();
    }
    return parseWhenPrimary();
}

bool Parser::parseWhenAnd() {
    bool value = parseWhenUnary();
    while (match(TokEnum::AND_AND)) {
        advance();
        // 两侧都求值，未知谓词不会因为短路被漏掉。
        const bool right = parseWhenUnary();
        value = value && right;
    }
    return value;
}

bool Parser::parseWhenOr() {
    bool value = parseWhenAnd();
    while (match(TokEnum::OR_OR)) {
        advance();
        const bool right = parseWhenAnd();
        value = value || right;
    }
    return value;
}

bool Parser::parseWhenCondition() {
    consume(TokEnum::L_PAREN, "when 条件需要 '('");
    const bool value = parseWhenOr();
    consume(TokEnum::R_PAREN, "when 条件需要 ')'");
    return value;
}

void Parser::parseWhen(ObjectDeclaration* cls, BlockExprNode* block) {
    NestingScope nesting(this);
    Token* kw = consume(TokEnum::WHEN, "需要 'when'");
    bool taken = false;
    bool needCond = true;
    bool sawElse = false;
    while (true) {
        bool value = true;
        if (needCond) {
            try {
                value = parseWhenCondition();
            } catch (const ParseException& e) {
                sem::emitError(this, e);
                // 条件写坏时仍要把后面的分支解析完，避免 else 落到顶层。
                while (!match(TokEnum::L_CURLY) && !match(TokEnum::RESERVED) && !match(TokEnum::R_CURLY)) {
                    advance();
                }
                value = false;
            }
        }
        consume(TokEnum::L_CURLY, "when 分支需要 '{'");
        const bool selected = value && !taken;
        if (selected) taken = true;
        const bool keep = selected && !ghost();

        auto parseStatements = [&](BlockExprNode* into) {
            while (!match(TokEnum::RESERVED) && !match(TokEnum::R_CURLY)) {
                try {
                    parseStatement(into);
                } catch (const ParseException& e) {
                    sem::emitError(this, e);
                    synchronize();
                    continue;
                }
                if (current->tokenType == TokEnum::SEMICOLON) advance();
            }
        };
        auto parseDecls = [&]() {
            if (cls) {
                while (!match(TokEnum::RESERVED) && !match(TokEnum::R_CURLY)) parseClassMember(cls);
            } else {
                while (!match(TokEnum::RESERVED) && !match(TokEnum::R_CURLY)) {
                    try {
                        if (!parseTopLevelDecl()) break;
                    } catch (const ParseException& e) {
                        sem::emitError(this, e);
                        synchronize();
                        if (match(TokEnum::R_CURLY)) break;
                        continue;
                    }
                }
            }
        };

        if (block) {
            // 语句分支单独成块，局部变量不漏到外面。未选中的块解析后丢弃。
            BlockStatement* body = pool.make<BlockStatement>(block);
            if (keep) {
                parseStatements(body);
                body->seal(pool);
                block->body.push(body, pool);
            } else {
                GhostScope ghostScope(this);
                parseStatements(body);
                body->seal(pool);
            }
        } else if (keep) {
            parseDecls();
        } else {
            GhostScope ghostScope(this);
            parseDecls();
        }

        consume(TokEnum::R_CURLY, "when 分支需要 '}'");
        if (!match(TokEnum::ELSE)) break;
        if (sawElse) throw ParseException(lexer, current, "else 只能出现在 when 链的最后");
        advance();
        if (match(TokEnum::WHEN)) {
            advance();
            needCond = true;
            continue;
        }
        if (match(TokEnum::L_CURLY)) {
            sawElse = true;
            needCond = false;
            continue;
        }
        throw ParseException(lexer, current, "else 后面需要 when 或 '{'");
    }
    if (!taken) {
        throw ParseException(lexer, kw, "when 没有选中任何分支，请补上 else { }");
    }
}


ImportExpr* Parser::parseImport() {
    // 包路径里的点号不是「模块别名.成员」，这段先不折叠。
    struct PauseFold {
        Parser* parser;
        explicit PauseFold(Parser* p) : parser(p) { ++parser->suspendFold; }
        ~PauseFold() { --parser->suspendFold; }
    } pause(this);
    // 必须有关键字 import
    consume(TokEnum::IMPORT, "需要 'import' 关键字");
    bool inProject = true;
    if(match(TokEnum::AT)){
        inProject = false;
        advance();
    }
    ImportExpr* importExpr = pool.make<ImportExpr>(inProject);
    // 解析目录 path.path  。先拿到第一个path, 后面的都是 .  path 同组
    if(current->tokenType < TokEnum::IDENTIFIER || current->tokenType >= TokEnum::KEYWORDS_END){
        throw ParseException(lexer, current, "非法的包路径");
    }
    importExpr->path.push_back(lexer->pin(*current));
    advance();

    while(current->tokenType == TokEnum::DOT){
        advance();
        if(current->tokenType < TokEnum::IDENTIFIER || current->tokenType >= TokEnum::KEYWORDS_END){
            throw ParseException(lexer, current, "非法的包路径");
        }
        importExpr->path.push_back(lexer->pin(*current));
        advance();
    }


    // 此时只能遇到三种情况， 分号;结尾 {}解包 和 as对包重命名。
    if(current->tokenType == TokEnum::AS){
        advance();
        if(current->tokenType != TokEnum::IDENTIFIER){
            throw ParseException(lexer, current, "检查别名命名规则");
        }
        importExpr->asName = current->spell();
        advance();
        if(current->tokenType != TokEnum::SEMICOLON){
            throw ParseException(lexer, current, "需要 ';' 结尾");
        }
        advance();
        return importExpr;
    }

    if(current->tokenType == TokEnum::L_CURLY){
        importExpr->importAll = false;
        advance();
        // 解析引入的分包目录。
        // 先解析一个，然后 后面每一组都是 , xx（ as xxx） 的情况
        Token* name   = current;
        Token* asName = current;
        if(current->tokenType == TokEnum::DOT_DOT_DOT || current->tokenType == TokEnum::IDENTIFIER){
            if(current->tokenType == TokEnum::IDENTIFIER){
                name = current;
                advance();
                if(current->tokenType == TokEnum::AS){
                    advance();
                    asName = consume(TokEnum::IDENTIFIER, "检查别名命名规则");
                }
                // 和下面的循环走同一条规则：别名重复要报错，第一个成员也不能例外。
                if (importExpr->symbolTable.find(asName->spell()) != importExpr->symbolTable.end()) {
                    throw ParseException(lexer, asName, "重复的别名，检查别名命名规则");
                }
                importExpr->symbolTable[asName->spell()] = name->spell();
            } else {
                importExpr->importAll = true;
                advance();
            }
        } else {
            throw ParseException(lexer, current, "检查引入成员命名规则");
        }

        while (current->tokenType == TokEnum::COMMA){
            advance();
            if(current->tokenType == TokEnum::DOT_DOT_DOT){
                if(importExpr->importAll){
                    throw ParseException(lexer, current, "已整包引入不需要再通过...展开");
                }
                advance();
                importExpr->importAll = true;
                continue;
            }
            name   = consume(TokEnum::IDENTIFIER, "检查引入成员命名规则");
            asName = name;
            if(match(TokEnum::AS)){
                advance();
                asName = consume(TokEnum::IDENTIFIER, "检查别名命名规则");
            }
            auto it = importExpr->symbolTable.find(asName->spell());
            if(it != importExpr->symbolTable.end()){
                throw ParseException(lexer, asName, "重复的别名，检查别名命名规则");
            }
            importExpr->symbolTable[asName->spell()] = name->spell();
        }
        consume(TokEnum::R_CURLY, "需要 '}' ");
        consume(TokEnum::SEMICOLON, "需要 ';' 结束");
        return importExpr;
    }

    if(current->tokenType == TokEnum::SEMICOLON){
        advance();
        return importExpr;
    }

    return 0;
}

// 块内语句
// 一条语句。先看关键字，再看是不是局部声明，最后才是表达式语句。
// 局部声明和表达式都可能以标识符开头，所以要先向后看一个类型后缀：
//   int x = 1;     类型后面是名字，是声明
//   int + 1;       类型后面不是名字，是表达式（这里会在类型检查失败）
bool Parser::parseStatement(BlockExprNode* b) {
    struct CommitGuard {
        Parser* parser;
        ~CommitGuard() { parser->commit(); }
    } commitGuard{this};
    NestingScope nesting(this);
    // 处理空语句
    if (match(TokEnum::SEMICOLON)) {
        advance();
        b->body.push(pool.make<EmptyStatement>(), pool);
        return true;
    }

    // 处理块语句
    if (match(TokEnum::L_CURLY)) {
        b->body.push(parseBlockStatement(b), pool);
        return true;
    }
    // return 语句处理
    if (match(TokEnum::RETURN)) {
        b->body.push(parseReturnStatement(), pool);
        return true;
    }
    // 处理IF语句
    if (match(TokEnum::IF)) {
        b->body.push(parseIfStatement(b), pool);
        return true;
    }
    if (match(TokEnum::WHEN)) {
        parseWhen(nullptr, b);
        return true;
    }
    if (match(TokEnum::IMPORT)) {
        throw ParseException(lexer, current, "import 只能写在模块顶层");
    }
    if (match(TokEnum::SWITCH)) {
        b->body.push(parseSwitchStatement(b), pool);
        return true;
    }
    // 处理while语句
    if (match(TokEnum::WHILE)) {
        b->body.push(parseWhileStatement(b), pool);
        return true;
    }
    if (match(TokEnum::DO)) {
        b->body.push(parseDoWhileStatement(b), pool);
        return true;
    }
    if (match(TokEnum::FOR)) {
        b->body.push(parseForStatement(b), pool);
        return true;
    }
    if (match(TokEnum::BREAK) || match(TokEnum::CONTINUE)) {
        b->body.push(parseJumpStatement(), pool);
        return true;
    }
    if (match(TokEnum::THROW)) {
        b->body.push(parseThrowStatement(), pool);
        return true;
    }
    if (match(TokEnum::TRY)) {
        b->body.push(parseTryStatement(b), pool);
        return true;
    }
    if (match(TokEnum::DEFER)) {
        b->body.push(parseDeferStatement(b), pool);
        return true;
    }
    if (match(TokEnum::GO)) {
        b->body.push(parseGoStatement(), pool);
        return true;
    }
    if (match(TokEnum::AWAIT) && isAwaitGroupStart()) {
        b->body.push(parseAwaitGroupStatement(), pool);
        return true;
    }
    if (match(TokEnum::ATOMIC)) {
        b->body.push(parseAtomicStatement(b), pool);
        return true;
    }

    bool localConst = false;
    if (match(TokEnum::CONST)) {
        localConst = true;
        Token* constToken = current;
        advance();
        const bool fnType = match(TokEnum::L_PAREN) && isFunctionTypeAhead();
        if (!fnType && (!isTypeToken(current->tokenType) || atLook(skipTypeSuffixAt(1))->tokenType != TokEnum::IDENTIFIER)) {
            throw ParseException(lexer, constToken, "const 只能修饰变量声明");
        }
    }
    if (match(TokEnum::L_PAREN) && isFunctionTypeAhead()) {
        lexer->mark();
        const size_t save = lexer->tell();
        Token* saved = current;
        parseFunctionType();
        Token* nameTok = current;
        lexer->seek(save);
        current = saved;
        lexer->unmark();
        if (nameTok && nameTok->tokenType == TokEnum::IDENTIFIER) {
            auto v = parseVarDeclaration(localConst);
            for (auto vv : v) {
                b->pushVariable(vv->name(), vv, lexer, pool);
            }
            return true;
        }
    }
    if (isTypeToken(current->tokenType)) {
        // 预读判断是不是变量声明
        Token* lookahead = atLook(skipTypeSuffixAt(1));
        if(lookahead->tokenType == TokEnum::IDENTIFIER) {
            auto v = parseVarDeclaration(localConst);
            for (auto vv : v) {
                b->pushVariable(vv->name(), vv, lexer, pool);
            }
            return true;
        }
    }

    // 表达式直接放进语句列表，不再包一层语句节点。
    ExprNode* expr = parseTernary();
    consume(TokEnum::SEMICOLON, "表达式需要 ';' 结尾");
    b->body.push(expr, pool);
    return true;
}

// 类声明解析
ObjectDeclaration* Parser::parseObjectDeclaration() {
    advance(); // 跳过class关键字
    Token* name = consume(TokEnum::IDENTIFIER, "无效的类名");
    Token* extends = 0;
    if (match(TokEnum::COLON)) {
        advance();
        extends = consume(TokEnum::IDENTIFIER, "无效的类名");
    }
    ObjectDeclaration* o = pool.make<ObjectDeclaration>(name, extends);
    o->isStd = this->isStd;
    o->setModule(this->module);

    consume(TokEnum::L_CURLY, "需要 '{' 声明类");

    while (!match(TokEnum::R_CURLY)) {
        parseClassMember(o);
    }
    consume(TokEnum::R_CURLY, "需要 '}' 结束声明类");
    o->seal(pool);
    return o;
}

Token* Parser::tokenForType(const Type& t, Token* fallback) {
    if (!t.isFunction()) return fallback;
    const std::string* spell = internName(t.toString());
    return pool.make<Token>(spell->c_str(), static_cast<uint32_t>(spell->size()), TokEnum::type_fn);
}

bool Parser::startsWithType() {
    return isTypeToken(current->tokenType) || match(TokEnum::L_PAREN);
}

// 函数类型：(T, U) => R。参数位置只写类型，不写名字。
Type Parser::parseFunctionType() {
    consume(TokEnum::L_PAREN, "函数类型需要 '('");
    std::vector<Type> params;
    if (!match(TokEnum::R_PAREN)) {
        do {
            int dims = 0;
            Token* spec = parseTypeSpec(dims, false);
            Type pt = Type::fromToken(spec, dims);
            if (pt.isNone()) throw ParseException(lexer, spec, "无效的函数类型参数");
            params.push_back(pt);
            if (!match(TokEnum::COMMA)) break;
            advance();
            if (match(TokEnum::R_PAREN)) break;
        } while (true);
    }
    consume(TokEnum::R_PAREN, "函数类型需要 ')'");
    consume(TokEnum::GOSE_TO, "函数类型需要 '=>'");
    int retDims = 0;
    Token* retTok = parseTypeSpec(retDims, true);
    Type ret = Type::fromToken(retTok, retDims);
    if (ret.isNone()) throw ParseException(lexer, retTok, "无效的函数类型返回值");
    return Type::function(ret, params);
}

Token* Parser::parseTypeSpec(int& dims, bool allowVoid) {
    dims = 0;
    if (match(TokEnum::L_PAREN)) {
        Type t = parseFunctionType();
        return tokenForType(t, nullptr);
    }
    if (!isTypeToken(current->tokenType)) {
        throw ParseException(lexer, current, "无效的类型");
    }
    if (!allowVoid && match(TokEnum::type_void)) {
        throw ParseException(lexer, current, "void 不能作为该位置的类型");
    }
    Token* type = current;
    advance();
    dims = parseTypeSuffix();
    return type;
}

bool Parser::isFunctionTypeAhead() {
    if (!match(TokEnum::L_PAREN)) return false;
    lexer->mark();
    const size_t save = lexer->tell();
    Token* saved = current;
    bool ok = true;
    try {
        parseFunctionType();
    } catch (...) {
        ok = false;
    }
    lexer->seek(save);
    current = saved;
    lexer->unmark();
    return ok;
}

// (params) => expr 或 (params) => { ... }
ExprNode* Parser::parseLambda() {
    Token* start = current;
    consume(TokEnum::L_PAREN, "lambda 需要 '('");
    struct RawParam {
        Token* type = nullptr;
        Token* name = nullptr;
        int dims = 0;
        bool untyped = false;
    };
    std::vector<RawParam> raw;
    if (!match(TokEnum::R_PAREN)) {
        do {
            RawParam item;
            const bool typed = match(TokEnum::L_PAREN) ||
                (isTypeToken(current->tokenType) && current->tokenType != TokEnum::IDENTIFIER) ||
                (match(TokEnum::IDENTIFIER) && atLook(1) && atLook(1)->tokenType == TokEnum::IDENTIFIER);
            if (typed) {
                item.type = parseTypeSpec(item.dims, false);
                item.name = consume(TokEnum::IDENTIFIER, "lambda 参数需要名字");
                std::vector<ExprNode*> paramDims;
                parseDeclaratorDims(item.dims, paramDims, false);
                item.dims = static_cast<int>(paramDims.size());
            } else {
                item.name = consume(TokEnum::IDENTIFIER, "lambda 参数需要名字或类型");
                item.untyped = true;
                item.type = pool.make<Token>("int", TokEnum::type_int);
            }
            raw.push_back(item);
            if (!match(TokEnum::COMMA)) break;
            advance();
            if (match(TokEnum::R_PAREN)) break;
        } while (true);
    }
    consume(TokEnum::R_PAREN, "lambda 需要 ')'");
    consume(TokEnum::GOSE_TO, "lambda 需要 '=>'");

    const std::string* lambdaName = internName("$lambda" + std::to_string(++lambdaSerial));
    Token* nameTok = pool.make<Token>(lambdaName->c_str(), static_cast<uint32_t>(lambdaName->size()),
                                      TokEnum::IDENTIFIER);
    Token* retTok = pool.make<Token>("void", TokEnum::type_void);
    auto* fn = pool.make<FunctionDeclaration>(nullptr, retTok, nameTok, false);
    fn->isLambda = 1;
    fn->setModule(this->module);
    for (const RawParam& item : raw) {
        for (uint16_t i = 0; i < fn->nparams; ++i) {
            if (*fn->params[i].name == item.name->spell()) {
                throw ParseException(lexer, item.name, "重复的 lambda 参数名称");
            }
        }
        fn->addParam(pool, item.name->spell(), item.type, item.dims);
        if (item.untyped) fn->params[fn->nparams - 1].untyped = 1;
    }

    if (match(TokEnum::L_CURLY)) {
        consume(TokEnum::L_CURLY, "需要 '{'");
        while (!match(TokEnum::RESERVED) && !match(TokEnum::R_CURLY)) {
            try {
                parseStatement(fn);
            } catch (const ParseException& e) {
                sem::emitError(this, e);
                synchronize();
                continue;
            }
            if (current->tokenType == TokEnum::SEMICOLON) advance();
        }
        consume(TokEnum::R_CURLY, "需要 '}'");
    } else {
        ExprNode* value = parseTernary();
        fn->body.push(pool.make<ReturnStatement>(start, value), pool);
    }
    fn->seal(pool);
    return pool.make<LambdaExpr>(start, fn);
}

// 函数声明解析
FunctionDeclaration* Parser::parseFunctionDeclaration(bool STATIC, BlockExprNode* o, bool constructor, bool external) {
    Token* returnType;
    int returnDims = 0;
    Token* name;
    if (constructor) {
        returnType = pool.make<Token>("void", TokEnum::type_void);
        name = consume(TokEnum::IDENTIFIER, "无效的构造函数名称");
    } else {
        returnType = parseTypeSpec(returnDims, true);
        name = consume(TokEnum::IDENTIFIER, "无效的函数名称");
        if (auto cls = as<ObjectDeclaration>(o)) {
            if (name->spell() == cls->name().spell()) {
                throw ParseException(lexer, name, "构造函数不能声明返回类型");
            }
        }
    }
    consume(TokEnum::L_PAREN, "函数声明需要 '(' ");

    auto res = pool.make<FunctionDeclaration>(o, returnType, name, STATIC);
    res->returnDims = returnDims;
    res->isExtern = external;

    // 解析参数列表
    if (!match(TokEnum::R_PAREN)) {
        do {
            if (match(TokEnum::CONST)) {
                throw ParseException(lexer, current, "const 只能修饰变量声明，不能修饰形参");
            }
            int prefixDims = 0;
            Token* paramType = parseTypeSpec(prefixDims, false);
            if (prefixDims > 0 && match(TokEnum::IDENTIFIER) == false) {
                throw ParseException(lexer, current, "无效的参数名称");
            }
            Token* paramName = consume(TokEnum::IDENTIFIER, "无效的参数名称");
            std::vector<ExprNode*> paramDims;
            parseDeclaratorDims(prefixDims, paramDims, false);
            for (uint16_t i = 0; i < res->nparams; ++i) {
                if (*res->params[i].name == paramName->spell()) {
                    throw ParseException(lexer, paramName, "重复的函数形参名称");
                }
            }
            res->addParam(pool, paramName->spell(), paramType, static_cast<int>(paramDims.size()));
            if (!match(TokEnum::COMMA)) break;
            advance();
            if (match(TokEnum::R_PAREN)) break;
        } while (true);
    }
    consume(TokEnum::R_PAREN, "函数声明需要 ')' ");
    if (constructor && match(TokEnum::COLON)) {
        advance();
        res->setBase(consume(TokEnum::IDENTIFIER, "基类初始化需要直接基类的名称"));
        if (match(TokEnum::DOT)) {
            throw ParseException(lexer, current, "基类初始化只写直接基类的名称");
        }
        consume(TokEnum::L_PAREN, "基类初始化需要 '('");
        auto baseArgs = parseArguments();
        res->setBaseArgs(pool, baseArgs.values, baseArgs.named ? baseArgs.names.data() : nullptr);
        consume(TokEnum::R_PAREN, "基类初始化需要 ')'");
    }

    if (external) {
        consume(TokEnum::SEMICOLON, "extern 声明需要分号，不能有函数体");
        res->seal(pool);
        return res;
    }
    // 解析函数体
    consume(TokEnum::L_CURLY, "需要 '{'");
    while (!match(TokEnum::RESERVED) && !match(TokEnum::R_CURLY)) {
        // 与块语句相同的恢复策略：语法错误按语句隔离，不遮蔽后续问题。
        try {
            parseStatement(res);
        } catch (const ParseException& e) {
            // 走统一的错误出口：受 20 条上限约束，与块语句和语义分析一致。
            sem::emitError(this, e);
            synchronize();
            continue;
        }

        if (current->tokenType == TokEnum::SEMICOLON) {
            advance();
        }
    }
    consume(TokEnum::R_CURLY, "需要 '}'");
    res->seal(pool);
    return res;
}

// 变量声明解析
std::vector<VarDeclarator*> Parser::parseVarDeclaration(bool CONST) {
    int typeDims = 0;
    Token* type = parseTypeSpec(typeDims, false);
    if (typeDims > 0) {
        throw ParseException(lexer, type, "数组维度只能写在名称后面，例如 int a[]");
    }
    if (match(TokEnum::L_BRACKET)) {
        throw ParseException(lexer, current, "数组维度只能写在名称后面，例如 int a[]");
    }

    std::vector<VarDeclarator*> decls;
    do {
        Token* name = consume(TokEnum::IDENTIFIER, "无效的变量声明");

        // 数组维度只写在名称后面：`type name[]` 或 `type name[cap]`。返回类型仍写在函数名前。
        std::vector<ExprNode*> dims;
        parseDeclaratorDims(0, dims, true);

        // 解析初始化表达式
        ExprNode* init = 0;
        if (match(TokEnum::ASSIGN)) {
            advance();
            init = parseTernary();
        }

        if (CONST && !init) {
            throw ParseException(lexer, name, "const 变量必须有初始值");
        }
        ExprNode** dimPtr = nullptr;
        if (!dims.empty()) {
            dimPtr = pool.array<ExprNode*>(dims.size());
            for (size_t i = 0; i < dims.size(); ++i) dimPtr[i] = dims[i];
        }
        auto decl = pool.make<VarDeclarator>(type, name, dimPtr, static_cast<uint16_t>(dims.size()), init);
        decl->isConst = CONST;
        decls.push_back(decl);
    } while (match(TokEnum::COMMA) && (advance(), true));

    consume(TokEnum::SEMICOLON, "需要 ';' 结束");
    return decls;
}

// 块语句解析
BlockStatement* Parser::parseBlockStatement(BlockExprNode* b) {
    consume(TokEnum::L_CURLY, "需要 '{'");

    auto block = pool.make<BlockStatement>(b);
    while (!match(TokEnum::RESERVED) && !match(TokEnum::R_CURLY)) {
        // 语法错误按语句恢复：报一条，跳到下一个同步点，继续解析后面的语句。
        // 否则一个手误就会遮住同一函数里其余所有问题。
        try {
            parseStatement(block);
        } catch (const ParseException& e) {
            sem::emitError(this, e);
            // 直接同步：synchronize 会停在 ';'/'}'/文件尾，并吃掉那个 ';'。
            // 这里不要再 advance，否则会连带跳过下一条语句的分号。
            synchronize();
            continue;
        }

        if (current->tokenType == TokEnum::SEMICOLON) {
            advance();
        }
    }

    consume(TokEnum::R_CURLY, "需要 '}'");
    block->seal(pool);
    return block;
}

ReturnStatement* Parser::parseReturnStatement() {
    Token* kw = current;
    if (deferDepth > 0) {
        throw ParseException(lexer, kw, "defer 内不能使用 return");
    }
    advance(); // 消费 return
    // 解析返回值表达式（如果存在）
    ExprNode* returnValue = 0;
    if (current->tokenType != TokEnum::SEMICOLON) {
        returnValue = parseTernary();
    }

    // 3. 强制要求分号结尾
    consume(TokEnum::SEMICOLON, "需要 ';' 结尾");
    return pool.make<ReturnStatement>(kw, returnValue);
}

// if表达式
Node* Parser::parseIfStatement(BlockExprNode* b) {
    Token* kw = consume(TokEnum::IF, "需要 'if' 关键字");

    // 解析条件表达式
    consume(TokEnum::L_PAREN, "需要 '('");
    ExprNode* condition = parseTernary();  // 使用现有表达式解析
    consume(TokEnum::R_PAREN, "需要 ')'");

    // 解析 then 分支
    BlockStatement* thenBranch = parseBlockStatement(b);
    // 解析 else 分支（可选）
    BlockStatement* elseBranch = 0;
    if (match(TokEnum::ELSE)) {
        advance(); // 跳过 else
        elseBranch = pool.make<BlockStatement>(b);
        parseStatement(elseBranch);
        elseBranch->seal(pool);
    }

    return pool.make<IfStatement>(kw, condition, thenBranch, elseBranch);
}
// while循环
Node* Parser::parseWhileStatement(BlockExprNode* b) {
    Token* kw = consume(TokEnum::WHILE, "需要 'while' 关键字");
    // 解析条件表达式
    consume(TokEnum::L_PAREN, "需要 '('");
    ExprNode* condition = parseTernary();  // 使用现有表达式解析
    consume(TokEnum::R_PAREN, "需要 ')'");
    // 解析 body 分支
    DepthScope depth(loopDepth);
    BlockStatement* body = parseBlockStatement(b);
    return pool.make<WhileStatement>(kw, condition, body);
}
// do while循环
Node* Parser::parseDoWhileStatement(BlockExprNode* b) {
    Token* kw = consume(TokEnum::DO, "需要 'do' 关键字");
    DepthScope depth(loopDepth);
    BlockStatement* body = parseBlockStatement(b);
    consume(TokEnum::WHILE, "需要 'while'");
    consume(TokEnum::L_PAREN, "需要 '('");
    ExprNode* condition = parseTernary();
    consume(TokEnum::R_PAREN, "需要 ')'");
    consume(TokEnum::SEMICOLON, "需要 ';'");
    return pool.make<DoWhileStatement>(kw, body, condition);
}

// for循环：三段式、条件式、无条件式和数组范围遍历。
// 范围 for 单独成一种节点，普通 for 不替它留字段。初始化和更新按个数排在节点后面。
Node* Parser::parseForStatement(BlockExprNode* b) {
    Token* kw = consume(TokEnum::FOR, "需要 'for' 关键字");
    auto scope = pool.make<BlockStatement>(b);

    auto finish = [&](Node* loop, BlockStatement*& bodySlot) -> Node* {
        DepthScope depth(loopDepth);
        bodySlot = parseBlockStatement(scope);
        return loop;
    };

    if (match(TokEnum::L_CURLY)) {
        auto* loop = pool.makeExtra<ForStatement>(0, scope, nullptr, static_cast<uint16_t>(0),
                                                  static_cast<uint16_t>(0), nullptr, nullptr);
        return finish(loop, loop->body);
    }

    consume(TokEnum::L_PAREN, "需要 '('");
    if (match(TokEnum::R_PAREN)) {
        throw ParseException(lexer, current, "for () 不合法，需要写 for {} 或 for (;;) {}");
    }

    // 范围 for：type name []* : source 或 lo..hi。名字后可带 [] 维数（如 int row[]）。
    if (isTypeToken(current->tokenType) && atLook(1)->tokenType == TokEnum::IDENTIFIER) {
        int look = 2;
        while (atLook(look)->tokenType == TokEnum::L_BRACKET &&
               atLook(look + 1)->tokenType == TokEnum::R_BRACKET) {
            look += 2;
        }
        if (atLook(look)->tokenType == TokEnum::COLON) {
            Token* type = current;
            advance();
            Token* var = current;
            advance();
            std::vector<ExprNode*> dims;
            parseDeclaratorDims(0, dims, false);
            consume(TokEnum::COLON, "需要 ':'");
            ExprNode* expr = parseTernary();
            ExprNode* hi = nullptr;
            if (match(TokEnum::DOT_DOT)) {
                advance();
                hi = parseTernary();
            }
            consume(TokEnum::R_PAREN, "需要 ')'");
            ExprNode** dimPtr = nullptr;
            if (!dims.empty()) {
                dimPtr = pool.array<ExprNode*>(dims.size());
                for (size_t i = 0; i < dims.size(); ++i) dimPtr[i] = dims[i];
            }
            auto* decl = pool.make<VarDeclarator>(type, var, dimPtr, static_cast<uint16_t>(dims.size()),
                                                  nullptr);
            scope->varTable.put(var->spell(), decl);
            auto* loop = pool.make<RangeForStatement>(kw, scope, type, var, expr, decl);
            loop->rangeHi = hi;
            return finish(loop, loop->body);
        }
    }

    std::vector<ExprNode*> init;
    ExprNode* condition = nullptr;
    if (match(TokEnum::SEMICOLON)) {
        advance();
    } else if ((isTypeToken(current->tokenType) && atLook(1)->tokenType == TokEnum::IDENTIFIER) ||
               (match(TokEnum::L_PAREN) && isFunctionTypeAhead())) {
        auto decls = parseVarDeclaration(false);
        for (auto d : decls) {
            scope->varTable.put(d->name().spell(), d);
            init.push_back(d);
        }
    } else {
        ExprNode* first = parseTernary();
        if (match(TokEnum::R_PAREN)) {
            advance();
            auto* loop = pool.makeExtra<ForStatement>(0, scope, first, static_cast<uint16_t>(0),
                                                      static_cast<uint16_t>(0), nullptr, nullptr);
            return finish(loop, loop->body);
        }
        init.push_back(first);
        while (match(TokEnum::COMMA)) {
            advance();
            init.push_back(parseTernary());
        }
        consume(TokEnum::SEMICOLON, "需要 ';'");
    }

    if (!match(TokEnum::SEMICOLON)) condition = parseTernary();
    consume(TokEnum::SEMICOLON, "需要 ';'");

    std::vector<ExprNode*> update;
    if (!match(TokEnum::R_PAREN)) {
        update.push_back(parseTernary());
        while (match(TokEnum::COMMA)) {
            advance();
            update.push_back(parseTernary());
        }
    }
    consume(TokEnum::R_PAREN, "需要 ')'");
    const uint32_t extra = (init.size() + update.size()) * sizeof(ExprNode*);
    auto* loop = pool.makeExtra<ForStatement>(
            extra, scope, condition, static_cast<uint16_t>(init.size()), static_cast<uint16_t>(update.size()),
            init.empty() ? nullptr : init.data(), update.empty() ? nullptr : update.data());
    return finish(loop, loop->body);
}

// break / continue 跳转语句
Node* Parser::parseJumpStatement() {
    Token* t = current;
    advance();
    if (loopDepth == 0 && (t->tokenType == TokEnum::CONTINUE || switchDepth == 0)) {
        throw ParseException(lexer, t, std::string(t->tokenType == TokEnum::BREAK ? "break" : "continue") +
                                       " 只能用在循环中");
    }
    consume(TokEnum::SEMICOLON, "需要 ';' 结尾");
    return pool.make<JumpStatement>(t);
}

// throw expr; 或 throw;
Node* Parser::parseThrowStatement() {
    Token* t = current;
    if (deferDepth > 0) {
        throw ParseException(lexer, t, "defer 内不能使用 throw");
    }
    advance();
    ExprNode* value = 0;
    if (match(TokEnum::SEMICOLON)) {
        if (catchDepth == 0) {
            throw ParseException(lexer, t, "`throw;` 只能写在 catch 块中");
        }
    } else {
        value = parseTernary();
    }
    consume(TokEnum::SEMICOLON, "需要 ';' 结尾");
    return pool.make<ThrowStatement>(t, value);
}

// 语法：try { } catch (类型 名字) { } ...
Node* Parser::parseTryStatement(BlockExprNode* b) {
    Token* t = consume(TokEnum::TRY, "需要 'try' 关键字");
    auto node = pool.make<TryStatement>(t);
    node->body = parseBlockStatement(b);
    if (!match(TokEnum::CATCH)) {
        throw ParseException(lexer, current, "try 后至少需要一个 catch");
    }
    while (match(TokEnum::CATCH)) {
        advance();
        consume(TokEnum::L_PAREN, "需要 '('");
        CatchClause clause;
        clause.type = lexer->pin(*consume(TokEnum::IDENTIFIER, "catch 需要写出异常类型"));
        clause.name = lexer->pin(*consume(TokEnum::IDENTIFIER, "catch 需要写出变量名"));
        consume(TokEnum::R_PAREN, "需要 ')'");
        clause.scope = pool.make<BlockStatement>(b);
        clause.var = pool.make<VarDeclarator>(clause.type, clause.name, nullptr, static_cast<uint16_t>(0), nullptr);
        clause.scope->varTable.put(clause.name->spell(), clause.var);
        {
            DepthScope depth(catchDepth);
            clause.body = parseBlockStatement(clause.scope);
        }
        node->catches.push_back(clause);
    }
    return node;
}

// defer 语句 / defer { 块 }
Node* Parser::parseDeferStatement(BlockExprNode* b) {
    Token* t = consume(TokEnum::DEFER, "需要 'defer' 关键字");
    // 清理代码里不能跳到外层循环，也不能重新抛出。
    RestoreDepth saved(loopDepth, switchDepth, catchDepth);
    switchDepth = 0;
    loopDepth = 0;
    catchDepth = 0;
    DepthScope depth(deferDepth);
    BlockStatement* body;
    if (match(TokEnum::L_CURLY)) {
        body = parseBlockStatement(b);
    } else {
        body = pool.make<BlockStatement>(b);
        parseStatement(body);
    }
    return pool.make<DeferStatement>(t, body);
}

// 语法：go 调用;
Node* Parser::parseGoStatement() {
    Token* t = consume(TokEnum::GO, "需要 'go' 关键字");
    ExprNode* callExpr = parsePostfix(parsePrimary());
    consume(TokEnum::SEMICOLON, "需要 ';' 结尾");
    return pool.make<GoStatement>(t, callExpr);
}

bool Parser::isAwaitGroupStart() {
    if (!current || current->tokenType != TokEnum::AWAIT) return false;
    Token* t = atLook(1);
    if (!t) return false;
    if (t->tokenType == TokEnum::L_CURLY) return true;
    if (t->tokenType != TokEnum::L_PAREN) return false;
    int depth = 1;
    for (int i = 2; i < 4096; ++i) {
        t = atLook(i);
        if (!t || t->tokenType == TokEnum::RESERVED) return false;
        if (t->tokenType == TokEnum::L_PAREN) ++depth;
        else if (t->tokenType == TokEnum::R_PAREN) {
            --depth;
            if (depth == 0) {
                Token* n = atLook(i + 1);
                return n && n->tokenType == TokEnum::L_CURLY;
            }
        }
    }
    return false;
}

// 语法：await [ ( 取消器 ) ] { 条目* }
Node* Parser::parseAwaitGroupStatement() {
    Token* tok = consume(TokEnum::AWAIT, "需要 'await' 关键字");
    auto* node = pool.make<AwaitGroupStatement>(tok);
    if (match(TokEnum::L_PAREN)) {
        advance();
        if (match(TokEnum::R_PAREN)) {
            throw ParseException(lexer, current, "await (...) 需要取消器表达式");
        }
        node->canceller = parseTernary();
        consume(TokEnum::R_PAREN, "需要 ')'");
    }
    consume(TokEnum::L_CURLY, "await 并发清单需要 '{'");
    while (!match(TokEnum::R_CURLY)) {
        if (match(TokEnum::RESERVED)) {
            throw ParseException(lexer, current, "await 并发清单缺少 '}'");
        }
        AwaitEntry entry;
        if (match(TokEnum::GO)) {
            entry.goToken = lexer->pin(*consume(TokEnum::GO, "需要 'go'"));
            entry.call = parsePostfix(parsePrimary());
            consume(TokEnum::SEMICOLON, "需要 ';' 结尾");
            node->entries.push_back(entry);
            continue;
        }
        if (match(TokEnum::IDENTIFIER) && atLook(1) && atLook(1)->tokenType == TokEnum::ASSIGN) {
            entry.targetToken = lexer->pin(*current);
            advance();
            consume(TokEnum::ASSIGN, "需要 '='");
            if (!match(TokEnum::GO)) {
                throw ParseException(lexer, current, "await 并发清单赋值右侧必须是 'go 调用'");
            }
            entry.goToken = lexer->pin(*consume(TokEnum::GO, "需要 'go'"));
            entry.target = pool.make<VariableExpr>(entry.targetToken);
            entry.call = parsePostfix(parsePrimary());
            consume(TokEnum::SEMICOLON, "需要 ';' 结尾");
            node->entries.push_back(entry);
            continue;
        }
        throw ParseException(lexer, current, "await 并发清单中只允许 'go 调用;' 或 '标识符 = go 调用;'");
    }
    consume(TokEnum::R_CURLY, "需要 '}'");
    return node;
}

// 语法：atomic ( 目标1, 目标2, ... ) { ... }
Node* Parser::parseAtomicStatement(BlockExprNode* b) {
    Token* tok = consume(TokEnum::ATOMIC, "需要 'atomic' 关键字");
    auto* node = pool.make<AtomicStatement>(tok);
    consume(TokEnum::L_PAREN, "atomic 后需要 '('");
    if (match(TokEnum::R_PAREN)) {
        throw ParseException(lexer, current, "atomic 至少需要一个目标");
    }
    node->targets.push_back(parseTernary());
    while (match(TokEnum::COMMA)) {
        advance();
        if (match(TokEnum::R_PAREN)) {
            throw ParseException(lexer, current, "atomic 目标列表不能以 ',' 结尾");
        }
        node->targets.push_back(parseTernary());
    }
    consume(TokEnum::R_PAREN, "需要 ')'");
    if (!match(TokEnum::L_CURLY)) {
        throw ParseException(lexer, current, "atomic 语句体必须使用 '{' ... '}'");
    }
    node->body = parseBlockStatement(b);
    return node;
}


// ---------------------------------------------------------------------------
// 模块导入
// ---------------------------------------------------------------------------

// 把 module 里的类(连同基类链和方法)并入本文件。已经存在同一个声明时跳过。
static void importClass(Parser* into, Parser* from, ObjectDeclaration* cls) {
    for (ObjectDeclaration* c = cls; c;) {
        auto have = into->classTable.find(c->name().spell());
        if (have == into->classTable.end()) {
            into->classTable.put(c->name().spell(), c);
            std::string prefix = c->name().spell() + "::";
            for (auto& entry : from->funcTable) {
                if (entry.first->compare(0, prefix.size(), prefix) == 0) into->funcTable.put(*entry.first, entry.second);
            }
        } else if (have->second != c) {
            throw std::runtime_error("导入冲突：类 " + c->name().spell() + " 已经存在于当前文件");
        }
        if (!c->extends()) break;
        c = from->classTable.get(c->extends().text, c->extends().length);
    }
}

void Parser::resolveImport(ImportExpr* import) {
    Token* at = import->path.front();
    std::string moduleName, relative;
    for (size_t i = 0; i < import->path.size(); ++i) {
        if (i) { moduleName += "."; relative += "/"; }
        moduleName += import->path[i]->spell();
        relative += import->path[i]->spell();
    }
    std::string file;
    bool standard = false;
    // 被导入模块所属的依赖包(空表示项目或标准库)及其根目录。
    std::string targetPackage;
    std::string targetPackageRoot;
    if (!import->inProject) {
        if (at->spell() == "std") {
            if (import->path.size() < 2) {
                throw ParseException(lexer, at, "需要指定标准库模块，例如 import @std.io;");
            }
            if (Helper::stdRoot.empty()) {
                throw ParseException(lexer, at, "找不到标准库目录（应位于 c-- 旁边的 std/）");
            }
            file = Helper::stdRoot + "/" + relative.substr(relative.find('/') + 1) + ".c--";
            standard = true;
        } else {
            // 已声明的带点包名可直接导入，统一加载包根目录的 index.c--。
            // 模块名为 包名$模块，与项目模块的符号区分
            // （标识符不含 $，因此不会与项目模块名冲突，符号中也不含 @ 这类链接器保留字符）。
            if (import->path.size() < 2) {
                throw ParseException(lexer, at, "需要指定依赖包中的模块，例如 import @" + at->spell() + ".module;");
            }
            auto pkg = Helper::packageRoots.find(moduleName);
            std::string modulePath;
            if (pkg != Helper::packageRoots.end()) {
                modulePath = "index";
                moduleName = modulePath;
            } else {
                pkg = Helper::packageRoots.find(at->spell());
                if (pkg == Helper::packageRoots.end()) {
                    throw ParseException(lexer, at, "找不到依赖包 " + at->spell() + "(需要在 config.json 的目标 dependencies 中声明)");
                }
                modulePath = relative.substr(relative.find('/') + 1);
                moduleName = moduleName.substr(moduleName.find('.') + 1);
            }
            targetPackage = pkg->first;
            file = pkg->second + "/" + modulePath + ".c--";
            moduleName = targetPackage + "$" + moduleName;
            targetPackageRoot = pkg->second;
        }
    } else {
        // 本地导入：依赖包内的文件从包根查找，项目内的文件从项目根查找。
        std::string localRoot = !root.empty() ? root : (Helper::projectRoot.empty() ? std::string(".") : Helper::projectRoot);
        file = localRoot + "/" + relative + ".c--";
        if (!packageName.empty()) moduleName = packageName + "$" + moduleName;
        targetPackage = packageName;
        targetPackageRoot = root;
    }
    if (access(file.c_str(), R_OK) != 0) {
        throw ParseException(lexer, at, "找不到模块 " + moduleName + "(" + file + ")");
    }
    const bool qualified = !import->asName.empty();   // import a.b as m：只能写 m.成员 访问
    if (qualified) {
        const std::string& m = import->asName;
        if (classTable.count(m) || funcTable.count(m) || varTable.count(m)) {
            throw ParseException(lexer, at, "模块别名 " + m + " 与已有名称冲突");
        }
    }
    Parser* from = Helper::load(file, moduleName, standard, targetPackageRoot, targetPackage);
    if (!from) {
        throw ParseException(lexer, at, "循环导入 " + moduleName);
    }

    if (std::find(imports.begin(), imports.end(), from) == imports.end()) imports.push_back(from);

    // 业务模块不能隐式再导出标准库函数。保留标准库内部的组合导出（如 task 引入 time）。
    auto exportedFunction = [&](FunctionDeclaration* fn) {
        return !fn->isBuiltin && fn->isPublic &&
               (from->isStd || fn->module().compare(0, 4, "std.") != 0);
    };
    // 要引入的名字：别名 -> 原名。整包引入时是全部 public 成员，再叠加显式列出的改名。
    std::map<std::string, std::string> wanted;
    if (qualified) {
        // 整个模块起别名：全部 public 成员只以 别名$名 登记，源码里的 m.x 稍后改写成它。
        const std::string prefix = import->asName + "$";
        for (auto& entry : from->funcTable)
            if (entry.first->find("::") == std::string::npos && exportedFunction(entry.second))
                wanted[prefix + *entry.first] = *entry.first;
        for (auto& entry : from->classTable)
            if (entry.second->isPublic && (!entry.second->isBuiltinClass || moduleName == "std.exception"))
                wanted[prefix + *entry.first] = *entry.first;
        for (auto& entry : from->varTable)
            if (entry.second->isPublic) wanted[prefix + *entry.first] = *entry.first;
    } else if (import->importAll) {
        for (auto& entry : from->funcTable)
            if (entry.first->find("::") == std::string::npos && exportedFunction(entry.second))
                wanted[*entry.first] = *entry.first;
        for (auto& entry : from->classTable)
            if (entry.second->isPublic && (!entry.second->isBuiltinClass || moduleName == "std.exception"))
                wanted[*entry.first] = *entry.first;
        for (auto& entry : from->varTable)
            if (entry.second->isPublic) wanted[*entry.first] = *entry.first;
    }
    // 显式改名的成员只能用别名访问：`{..., PI as π}` 之后 PI 不再以原名可见(除非另外单独列出)。
    for (auto& entry : import->symbolTable) {
        if (entry.first != entry.second && !import->symbolTable.count(entry.second)) wanted.erase(entry.second);
    }
    for (auto& entry : import->symbolTable) wanted[entry.first] = entry.second;

    try {
        for (auto& entry : wanted) {
            const std::string& alias = entry.first;
            const std::string& name = entry.second;
            bool found = false;
            auto fn = from->funcTable.find(name);
            if (fn != from->funcTable.end() && name.find("::") == std::string::npos && exportedFunction(fn->second)) {
                found = true;
                // 合并显式导入的标准库重载。不同接收类型可共用 UFCS 名字，
                // 其他模块之间的同名冲突及重复签名仍然报错。
                auto* existing = funcTable.get(alias);
                auto& visible = overloads[alias];
                if (existing && visible.empty()) visible.push_back(existing);
                auto addPublic = [&](FunctionDeclaration* candidate) {
                    if (!exportedFunction(candidate)) return;
                    if (std::find(visible.begin(), visible.end(), candidate) != visible.end()) return;
                    for (auto* other : visible) {
                        if (other->module() == candidate->module() && other->name().spell() == candidate->name().spell()) continue;
                        if (other->module().compare(0, 4, "std.") == 0 &&
                            candidate->module().compare(0, 4, "std.") == 0 &&
                            other->nparams && candidate->nparams &&
                            (other->params[0].typeSpell() != candidate->params[0].typeSpell() ||
                             other->params[0].dims != candidate->params[0].dims)) continue;
                        throw std::runtime_error("导入冲突：函数 " + alias + " 已经存在于当前文件");
                    }
                    visible.push_back(candidate);
                };
                auto group = from->overloads.find(name);
                if (group == from->overloads.end()) addPublic(fn->second);
                else for (auto* candidate : group->second) addPublic(candidate);
                if (!existing) funcTable.put(alias, fn->second);
            }
            auto cls = from->classTable.find(name);
            if (cls != from->classTable.end() && cls->second->isPublic &&
                (!cls->second->isBuiltinClass || moduleName == "std.exception")) {
                found = true;
                importClass(this, from, cls->second);
                if (!qualified && alias != name) {
                    // 类别名和原名指向同一份声明。类型检查时再收成类自己的名字。
                    if (classTable.count(alias) || funcTable.count(alias) || varTable.count(alias)) {
                        throw std::runtime_error("导入冲突：类别名 " + alias + " 已经存在于当前文件");
                    }
                    classTable.put(alias, cls->second);
                }
            }
            auto var = from->varTable.find(name);
            if (var != from->varTable.end() && var->second->isPublic) {
                found = true;
                auto have = varTable.find(alias);
                if (have != varTable.end() && have->second && have->second != var->second) {
                    throw std::runtime_error("导入冲突：变量 " + alias + " 已经存在于当前文件");
                }
                varTable.put(alias, var->second);
            }
            if (!found) {
                throw std::runtime_error("模块 " + moduleName + " 没有可导入的 public 成员 " + name);
            }
        }
    } catch (const std::runtime_error& error) {
        throw ParseException(lexer, at, error.what());
    }

    if (qualified) {
        ImportedModule mod;
        mod.alias = import->asName;
        for (auto& entry : from->funcTable)
            if (entry.first->find("::") == std::string::npos && exportedFunction(entry.second))
                mod.funcs.insert(*entry.first);
        for (auto& entry : from->varTable)
            if (entry.second->isPublic) mod.vars.insert(*entry.first);
        for (auto& entry : from->classTable)
            if (entry.second->isPublic && (!entry.second->isBuiltinClass || moduleName == "std.exception"))
                mod.classes.insert(*entry.first);
        // 同时记下非 public 的名字，供 foldModuleAlias 给出更准的诊断。
        for (auto& entry : from->funcTable)
            if (!entry.second->isBuiltin && !entry.second->isPublic) mod.hidden.insert(*entry.first);
        for (auto& entry : from->varTable)
            if (!entry.second->isPublic) mod.hidden.insert(*entry.first);
        for (auto& entry : from->classTable)
            if (!entry.second->isPublic) mod.hidden.insert(*entry.first);
        modules.push_back(std::move(mod));
    }
    foldModuleAlias();
}

// 读到「模块别名.成员」时当场收成一个记号，不再预先改写后面整段源码。
//   import a.b as m
//   m.Counter     类，收成原来的类名 Counter
//   m.foo         函数或变量，收成 m$foo
// 成员不是这个模块的公开名字时不动，留给后面报「未声明」。
// 报错位置上看到的是收成之后的名字，不是用户写的 m.foo。
void Parser::foldModuleAlias() {
    if (modules.empty() || !current || current->tokenType != TokEnum::IDENTIFIER) return;
    for (const ImportedModule& mod : modules) {
        if (mod.alias != current->spell()) continue;
        Token* dot = lexer->look(1);
        if (!dot || dot->tokenType != TokEnum::DOT) return;
        Token* member = lexer->look(2);
        if (!member || member->tokenType != TokEnum::IDENTIFIER) return;
        const std::string name = member->spell().str();
        const char* text = nullptr;
        uint32_t len = 0;
        if (mod.classes.count(name)) {
            text = member->text;
            len = member->length;
        } else if (mod.funcs.count(name) || mod.vars.count(name)) {
            std::string merged = mod.alias + "$" + name;
            text = lexer->keep(merged);
            len = static_cast<uint32_t>(merged.size());
        } else if (mod.hidden.count(name)) {
            // 成员存在但不可见。此时若不在这里报，会一路走到
            // 「未声明的变量 m」（m 是别名），把真正的原因藏起来。
            throw ParseException(lexer, current,
                                 "模块成员 " + name + " 不是 public，无法通过别名 " +
                                     mod.alias + " 访问");
        } else {
            // 模块别名后的成员不存在。不能把它留给后续语义分析，否则会报
            // 「未声明的变量 m」（m 是别名），掩盖真正的问题。
            throw ParseException(lexer, member,
                                 "模块 " + mod.alias + " 没有成员 " + name);
        }
        lexer->dropLook(1, 2);
        current = lexer->at();
        current->retarget(text, len);
        return;
    }
}

// switch (值) { case 常量, 常量..常量 { }  default { } }
// default 只能有一个，并且必须写在最后。case 之间用逗号隔开，也可以写 Unicode 集合。
// 分支体必须是花括号块。语义阶段再要求每个分支显式离开，不能落到下一个 case。
Node* Parser::parseSwitchStatement(BlockExprNode* b) {
    Token* t = consume(TokEnum::SWITCH, "需要 switch");
    consume(TokEnum::L_PAREN, "需要 '('");
    auto* stmt = pool.make<SwitchStatement>(t, parseTernary());
    consume(TokEnum::R_PAREN, "需要 ')'");
    consume(TokEnum::L_CURLY, "需要 '{'");
    DepthScope depth(switchDepth);
    bool seenDefault = false;
    while (!match(TokEnum::R_CURLY)) {
        SwitchCase c; c.token = lexer->pin(*current);
        if (seenDefault) throw ParseException(lexer, current, "default 必须位于最后且只能有一个");
        if (match(TokEnum::DEFAULT)) {
            advance(); c.isDefault = true; seenDefault = true;
        } else {
            consume(TokEnum::CASE, "需要 case 或 default");
            do {
                SwitchMatch m; m.token = lexer->pin(*current);
                if (match(TokEnum::IDENTIFIER) && current->spell() == "Unicode" &&
                    atLook(1)->tokenType == TokEnum::DOT) {
                    advance(); advance();
                    Token* group = consume(TokEnum::IDENTIFIER, "需要 Unicode 分类");
                    consume(TokEnum::DOT, "需要 '.'");
                    Token* name = consume(TokEnum::IDENTIFIER, "需要 Unicode 集合名");
                    m.unicode = group->spell() + "." + name->spell();
                } else {
                    m.low = parseTernary();
                    if (match(TokEnum::DOT_DOT)) { advance(); m.high = parseTernary(); }
                }
                c.matches.push_back(std::move(m));
                if (!match(TokEnum::COMMA)) break;
                advance();
            } while (true);
        }
        c.body = parseBlockStatement(b);
        stmt->cases.push_back(std::move(c));
    }
    consume(TokEnum::R_CURLY, "需要 '}'");
    return stmt;
}

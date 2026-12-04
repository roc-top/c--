// Parser.cpp：语法分析器实现
#include "Parser.h"
#include "./ExprNode.h"
#include "../lexer/Token.h"
#include "../lexer/Lexer.h"
#include "../exception/ParseException.h"
#include <unistd.h>
#include <algorithm>
#include <set>

// 嵌套上限（表达式、一元运算符、块语句合计）。远高于正常代码，
// 同时保证递归解析与之后的语义分析、代码生成都留有充足的原生栈。
static constexpr int kMaxNestingDepth = 1000;

Parser::NestingScope::NestingScope(Parser* p) : parser(p) {
    if (parser->nesting_ >= kMaxNestingDepth) {
        throw ParseException(parser->lexer, parser->current,
                             "嵌套层数超过上限 " + std::to_string(kMaxNestingDepth) + "，请拆分代码");
    }
    ++parser->nesting_;
}

static Token* typeToken(TokEnum kind, const char* text) {
    return new Token(0, 0, 0, kind, text);
}

// 编译器内建函数：print/println 在任何文件里都可用；__ 开头的内部函数直接对应运行时
// ABI：二进制调用约定，规定参数传递、返回值和寄存器使用方式。
// 的 C ABI 入口，只允许标准库调用(语义分析检查)，标准库在它们之上构建 IO 接口。
static void registerBuiltins(Parser* p) {
    const char* names[] = {"println", "print"};
    for (const char* n : names) {
        Token* ret = typeToken(TokEnum::type_void, "void");
        Token* id = new Token(0, 0, 0, TokEnum::IDENTIFIER, n);
        Token* param = typeToken(TokEnum::type_string, "string");
        auto fn = new FunctionDeclaration(0, ret, id, true);
        fn->isBuiltin = true;
        fn->params["text"] = param;
        fn->paramOrder.push_back({"text", param});
        p->funcTable[n] = fn;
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
        {"__text_check",   "cm_text_check",       "a",   'i', false},
        {"__text_decode",  "cm_text_decode",      "ai",  's', false},
        {"__text_byte_length", "cm_text_byte_length", "s", 'i', false},
        {"__text_byte_at", "cm_text_byte_at",     "si",  'i', false},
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
        Token* ret = item.ret == 's' ? typeToken(TokEnum::type_string, "string")
                   : item.ret == 'v' ? typeToken(TokEnum::type_void, "void")
                   : item.ret == 'a' ? typeToken(TokEnum::type_char, "char")
                                     : typeToken(TokEnum::type_int64, "int64");
        Token* id = new Token(0, 0, 0, TokEnum::IDENTIFIER, item.name);
        auto fn = new FunctionDeclaration(0, ret, id, true);
        fn->returnDims = item.ret == 'a' ? 1 : 0;
        fn->isBuiltin = true;
        fn->intrinsic = item.symbol;
        fn->cancellable = item.cancellable;
        int index = 0;
        for (const char* c = item.params; *c; ++c, ++index) {
            std::string name = "a" + std::to_string(index);
            Token* type = *c == 's' ? typeToken(TokEnum::type_string, "string")
                        : *c == 'c' ? new Token(0, 0, 0, TokEnum::IDENTIFIER, "Canceller")
                        : *c == 'a' ? typeToken(TokEnum::type_char, "char")
                                    : typeToken(TokEnum::type_int64, "int64");
            fn->params[name] = type;
            fn->paramOrder.push_back({name, type});
            fn->paramDims.push_back(*c == 'a' ? 1 : 0);
        }
        p->funcTable[item.name] = fn;
    }
}

// 标准异常类。所有文件共享同一份声明，不属于任何一个 Parser。
// 继承关系：Exception <- RuntimeError / TimeoutError / CancelledError。
const std::vector<ObjectDeclaration*>& builtinClasses() {
    static std::vector<ObjectDeclaration*> classes = [] {
        std::vector<ObjectDeclaration*> out;
        auto make = [&](const char* name, const char* base) {
            Token* id = new Token(0, 0, 0, TokEnum::IDENTIFIER, name);
            Token* ext = base ? new Token(0, 0, 0, TokEnum::IDENTIFIER, base) : nullptr;
            auto cls = new ObjectDeclaration(id, ext);
            cls->isPublic = true;
            cls->isStd = true;
            cls->isBuiltinClass = true;
            cls->module = "std.exception";
            if (!base) {
                Token* type = new Token(0, 0, 0, TokEnum::type_string, "string");
                Token* field = new Token(0, 0, 0, TokEnum::IDENTIFIER, "message");
                auto* message = new VarDeclarator(type, field);
                message->access = Access::Public;
                cls->pushVariable(field, message, nullptr);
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
    this->module = module;
    this->isStd = isStd;
    this->root = root;
    this->packageName = packageName;
    this->lexer = l;
    this->current = l->token;
    registerBuiltins(this);
    for (ObjectDeclaration* cls : builtinClasses()) classTable[cls->name->value] = cls;

    parsePackages();
}
Parser::~Parser(){
    delete this->lexer;
    for (auto b : body) {
        delete b;
    }
}

Token* Parser::consume(TokEnum expected, const std::string& errMsg) {
    if (current->tokenType == expected) {
        Token* t = current;
        advance();
        return t;
    }
    throw ParseException(lexer, current, errMsg);
}
int Parser::pushObject(Token* t, ObjectDeclaration* o){
    if(classTable[t->value]){
        throw ParseException(lexer, t, "重复声明的类 " + t->value);
    }
    classTable[t->value] = o;
    return 0;
}
int Parser::pushMethods(Token* t, FunctionDeclaration* f, ObjectDeclaration* o){
    std::string fName = t->value;
    if(o){
        fName = o->name->value + "::" + t->value;
    }

    f->module = this->module;
    if (o && t->value == o->name->value) {
        // 构造方法允许按参数数量、类型和数组维数重载：funcTable 记第一个，全部放进 ctors。
        f->isConstructor = true;
        for (FunctionDeclaration* other : o->ctors) {
            bool same = other->paramOrder.size() == f->paramOrder.size();
            for (size_t i = 0; same && i < f->paramOrder.size(); ++i) {
                same = other->paramOrder[i].second->value == f->paramOrder[i].second->value
                    && other->paramDims[i] == f->paramDims[i];
            }
            if (same) {
                throw ParseException(lexer, t, "重复声明的构造方法 " + fName + "，参数列表相同");
            }
        }
        o->ctors.push_back(f);
        if (!funcTable[fName]) funcTable[fName] = f;
        return 0;
    }
    if(funcTable[fName]){
        throw ParseException(lexer, t, "重复声明的函数 " + fName);
    }
    funcTable[fName] = f;
    return 0;
}
int Parser::pushVariable(Token* t, VarDeclarator* v, ObjectDeclaration* o){
    std::string vName = t->value;
    if(varTable[vName]){
        throw ParseException(lexer, t, "重复声明的变量 " + vName);
    }
    v->module = this->module;
    varTable[vName] = v;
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
            expr = new PostfixExpr(expr, current);
            advance();
        }
        else {
            break;
        }
    }
    return expr;
}

// 三元表达式 ? :
ExprNode* Parser::parseTernary(int minPrec) {
    ExprNode* cond = parseBinOp();
    if (match(TokEnum::QUESTION)) {
        advance();
        ExprNode* thenExpr = parseTernary();
        consume(TokEnum::COLON, "三元运算符中缺少 ':'");
        ExprNode* elseExpr = parseTernary();
        return new TernaryExpr(cond, thenExpr, elseExpr);
    }
    return cond;
}

// 算术表达式
ExprNode* Parser::parseBinOp(int minPrec) {
    ExprNode* left = parsePrimary();
    while (true) {
        Token* op = current;
        int prec = Token::getPrecedence(op);
        if(!prec){
            return left;
        }
        if(Token::getAssignment(op)){ // 赋值表达式，
            advance();
            ExprNode* right = parseTernary(prec + 1);
            left = new BinaryExpr(op, left, right);
            break;
        }
        if (prec < minPrec) break;
        advance();

        if (op->tokenType == TokEnum::IS) {
            Token* target = current;
            if (target->tokenType != TokEnum::NULL_VALUE &&
                !(target->tokenType >= TokEnum::type_char && target->tokenType < TokEnum::type_end))
                throw ParseException(lexer,current,"is 后需要标量类型、string 或 null");
            advance();
            left = new TypeTestExpr(left,target);
            continue;
        }
        ExprNode* right = parseBinOp(prec + 1);
        left = new BinaryExpr(op, left, right);
    }
    return left;
}

// 一般性表达式
ExprNode* Parser::parsePrimary() {
    NestingScope nesting(this);
    Token* t = current;
    // 一元表达式， !a ~a +a -a 等。
    if (match(TokEnum::MIN) || match(TokEnum::NOT) ||
        match(TokEnum::TILDE) || match(TokEnum::ADD)) {
        Token* op = current;
        advance();
        ExprNode* expr = parsePostfix(parsePrimary());
        return new UnaryExpr(op, expr);
    }
    // 前缀++ --
    if (match(TokEnum::ADD_ADD) || match(TokEnum::MIN_MIN)) {
        Token* op = current;
        advance();
        auto var = consume(TokEnum::IDENTIFIER, "自增或自减表达式后需要一个变量");
        auto expr = new VariableExpr(var);
        return new UnaryExpr(op, parsePostfix(expr));
    }

    switch (t->tokenType) {
        case TokEnum::NULL_VALUE: advance(); return new LiteralExpr(t);
        case TokEnum::CHAR:
        case TokEnum::WCHAR:
        case TokEnum::NUM_INT:
        case TokEnum::NUM_DECIMAL:
        case TokEnum::NUM_BINARY:
        case TokEnum::NUM_OCTAL:
        case TokEnum::NUM_HEX:
        case TokEnum::NUM_DOUBLE:
        case TokEnum::STR_STRING:{
            advance();
            // 相邻字符串字面量在编译期合并为一个字面量。
            if (current->tokenType == TokEnum::STR_STRING) {
                std::string text = t->value;
                while (current->tokenType == TokEnum::STR_STRING) {
                    text += current->value;
                    advance();
                }
                t = new Token(t->index, t->row, t->col, TokEnum::STR_STRING, text);
            }
            return parsePostfix(new LiteralExpr(t));
        }
        case TokEnum::IDENTIFIER:
        case TokEnum::THIS: {
            advance();
            return parsePostfix(new VariableExpr(t));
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
            return new AwaitExpr(t, callExpr);
        }
        case TokEnum::L_PAREN:{
            if(isTypeCastStart()){
                return parseTypeCast();
            }
            if(isLambdaStart()){
//                 return parseLambda(); // Todo lambda表达式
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
                elements.push_back(parseTernary(0));
                if (!match(TokEnum::COMMA)) break;
                advance();
            }
            consume(TokEnum::R_BRACKET, "数组字面量需要匹配的 ']' 符号");
            return new ArrayLiteralExpr(elements);
        }
        case TokEnum::L_CURLY:
            throw ParseException(lexer,t,"表达式中的数组字面量请使用 [...]，不再支持 {...}");
    }
    throw ParseException(lexer, current, "无法处理的token " + current->toString());
}

// 参数集合
std::vector<ExprNode*> Parser::parseArguments() {
    std::vector<ExprNode*> args;
    if (!match(TokEnum::R_PAREN)) {
        do {
            args.push_back(parseTernary());
        } while (match(TokEnum::COMMA) && (advance(), true));
    }
    return args;
}
// new 对象表达式
ExprNode* Parser::parseNewExpression() {
    consume(TokEnum::NEW, "需要new关键词");
    Token* type = consume(TokEnum::IDENTIFIER, "请提供一个正确的类名称");
    consume(TokEnum::L_PAREN, "new表达式需要 '(' ");
    auto args = parseArguments();
    consume(TokEnum::R_PAREN, "未找到匹配的 ')' 符号");
    return new NewExpr(type, args);
}
// 方法调用
ExprNode* Parser::parseFunctionCall(ExprNode* callee){
    consume(TokEnum::L_PAREN, "在函数调用中，未匹配的 '(' 符号");
    auto args = parseArguments();
    Token* paren = consume(TokEnum::R_PAREN, "未找到匹配的 ')' 符号");
    return new CallExpr(callee, paren, args);
}
// 类型记号之后连续的 "[]" 对。
Token* Parser::skipTypeSuffix(Token* after) {
    Token* t = after;
    while (t && t->tokenType == TokEnum::L_BRACKET && t->next && t->next->tokenType == TokEnum::R_BRACKET) {
        t = t->next->next;
    }
    return t;
}

int Parser::parseTypeSuffix() {
    int dims = 0;
    while (match(TokEnum::L_BRACKET) && current->next && current->next->tokenType == TokEnum::R_BRACKET) {
        advance();
        advance();
        if (++dims > 32) throw ParseException(lexer, current, "数组最多支持 32 维");
    }
    return dims;
}

// 变量声明符后的维度。prefixDims 个来自 `type[]` 前缀(无容量)；否则读取 name[cap][cap]...，
// 容量必须是正整数数字字面量，空括号表示省略(默认 32)。allowCapacity 为 false(函数形参)时不允许写容量。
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
        } else if (current->tokenType >= TokEnum::NUM_INT && current->tokenType <= TokEnum::NUM_HEX) {
            if (!allowCapacity) {
                throw ParseException(lexer, current, "函数签名中的数组维度不能写容量");
            }
            std::uint64_t cap = 0;
            if (!parseIntegerLiteralValue(current, cap) || cap == 0 || cap > (1ull << 40)) {
                throw ParseException(lexer, current, "数组容量必须是正整数数字字面量");
            }
            dims.push_back(new LiteralExpr(current));
            advance();
        } else {
            throw ParseException(lexer, current, "数组容量必须是正整数数字字面量");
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
        return new ArrayAppendExpr(array, open);
    }
    ExprNode* lo = 0;
    if (!match(TokEnum::COLON)) lo = parseTernary();
    if (match(TokEnum::COLON)) {
        advance();
        ExprNode* hi = 0;
        if (!match(TokEnum::R_BRACKET)) hi = parseTernary();
        consume(TokEnum::R_BRACKET, "未找到匹配的 ']' 符号");
        return new ArraySliceExpr(array, lo, hi, open);
    }
    consume(TokEnum::R_BRACKET, "未找到匹配的 ']' 符号");
    return new ArrayAccessExpr(array, lo, open);
}
// 类成员访问或方法调用
ExprNode* Parser::parseMemberAccess(ExprNode* object, Token* op){
    advance();
    Token* member = consume(TokEnum::IDENTIFIER, "无效的成员名称");
    return new MemberAccessExpr(object, op, member);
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
    return new TypeCastExpr(type, expr);
}


// 按包的形式解析整个文件
int Parser::parsePackages() {
    while (!match(TokEnum::RESERVED)) {
        // 包引用。
        if(match(TokEnum::IMPORT)){
            // 当前包
            Token* at = current;
            ImportExpr* import = parseImport();
            if (!import) {
                throw ParseException(lexer, at, "无效的 import 语句，需要 ';'、'{...}' 或 'as'");
            }
            this->body.push_back(import);
            resolveImport(import);
            continue;
        }
        if (match(TokEnum::SEMICOLON)) {
            advance();
            continue;
        }
        // 修饰符：访问级别与 const 可以按任意顺序出现各一次(public const / const public)。
        TokEnum SHOW = TokEnum::PRIVATE;
        bool CONST = false;
        bool hasShow = false;
        Token* firstModifier = current;
        while (match(TokEnum::CONST) || (current->tokenType >= TokEnum::PUBLIC && current->tokenType <= TokEnum::PROTECTED)) {
            if (match(TokEnum::CONST)) {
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
            if (CONST) throw ParseException(lexer, firstModifier, "const 只能修饰变量");
            auto o = parseObjectDeclaration();
            o->isPublic = SHOW == TokEnum::PUBLIC;
            this->body.push_back(o);
            this->pushObject(o->name, o);
            continue;
        }
        // 检测类型关键字（需要根据实际关键字调整）
        if (isTypeToken(current->tokenType)) {
            // 预读判断是函数还是变量声明
            Token* lookahead = skipTypeSuffix(current->next);
            if(lookahead->tokenType != TokEnum::IDENTIFIER) {
                throw ParseException(lexer, current, "请提供正确的变量(方法)名称");
            }
            lookahead = lookahead->next;
            if (lookahead->tokenType == TokEnum::L_PAREN) {
                if (CONST) throw ParseException(lexer, firstModifier, "const 只能修饰变量");
                auto f = parseFunctionDeclaration(true, SHOW, 0);
                f->isPublic = SHOW == TokEnum::PUBLIC;
                body.push_back(f);
                this->pushMethods(f->name, f, 0);
            } else {
                auto v = parseVarDeclaration(true, SHOW, CONST);
                for (auto vv : v) {
                    vv->isPublic = SHOW == TokEnum::PUBLIC;
                    this->pushVariable(vv->name, vv, 0);
                    this->body.push_back(vv);
                }
            }
            continue;
        }

        throw ParseException(lexer, current, "Unknown token " + current->toString());
    }

    return 0;
}


ImportExpr* Parser::parseImport() {
    // 必须有关键字 import
    consume(TokEnum::IMPORT, "需要 'import' 关键字");
    bool inProject = true;
    if(match(TokEnum::AT)){
        inProject = false;
        advance();
    }
    ImportExpr* importExpr = new ImportExpr(inProject);
    // 解析目录 path.path  。先拿到第一个path, 后面的都是 .  path 同组
    if(current->tokenType < TokEnum::IDENTIFIER || current->tokenType >= TokEnum::KEYWORDS_END){
        throw ParseException(lexer, current, "非法的包路径");
    }
    importExpr->path.push_back(current);
    advance();

    while(current->tokenType == TokEnum::DOT){
        advance();
        if(current->tokenType < TokEnum::IDENTIFIER || current->tokenType >= TokEnum::KEYWORDS_END){
            throw ParseException(lexer, current, "非法的包路径");
        }
        importExpr->path.push_back(current);
        advance();
    }


    // 此时只能遇到三种情况， 分号;结尾 {}解包 和 as对包重命名。
    if(current->tokenType == TokEnum::AS){
        advance();
        if(current->tokenType != TokEnum::IDENTIFIER){
            throw ParseException(lexer, current, "检查别名命名规则");
        }
        importExpr->asName = current->value;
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
                    importExpr->symbolTable[asName->value] = name->value;
                }
                importExpr->symbolTable[asName->value] = name->value;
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
            auto it = importExpr->symbolTable.find(asName->value);
            if(it != importExpr->symbolTable.end()){
                throw ParseException(lexer, asName, "重复的别名，检查别名命名规则");
            }
            importExpr->symbolTable[asName->value] = name->value;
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
bool Parser::parseStatement(BlockExprNode* b) {
    NestingScope nesting(this);
    // 处理空语句
    if (match(TokEnum::SEMICOLON)) {
        advance();
        b->body.push_back(new EmptyStatement());
        return true;
    }

    // 处理块语句
    if (match(TokEnum::L_CURLY)) {
        b->body.push_back(parseBlockStatement(b));
        return true;
    }
    // return 语句处理
    if (match(TokEnum::RETURN)) {
        b->body.push_back(parseReturnStatement());
        return true;
    }
    // 处理IF语句
    if (match(TokEnum::IF)) {
        b->body.push_back(parseIfStatement(b));
        return true;
    }
    if (match(TokEnum::SWITCH)) {
        b->body.push_back(parseSwitchStatement(b));
        return true;
    }
    // 处理while语句
    if (match(TokEnum::WHILE)) {
        b->body.push_back(parseWhileStatement(b));
        return true;
    }
    if (match(TokEnum::DO)) {
        b->body.push_back(parseDoWhileStatement(b));
        return true;
    }
    if (match(TokEnum::FOR)) {
        b->body.push_back(parseForStatement(b));
        return true;
    }
    if (match(TokEnum::BREAK) || match(TokEnum::CONTINUE)) {
        b->body.push_back(parseJumpStatement());
        return true;
    }
    if (match(TokEnum::THROW)) {
        b->body.push_back(parseThrowStatement());
        return true;
    }
    if (match(TokEnum::TRY)) {
        b->body.push_back(parseTryStatement(b));
        return true;
    }
    if (match(TokEnum::DEFER)) {
        b->body.push_back(parseDeferStatement(b));
        return true;
    }
    if (match(TokEnum::GO)) {
        b->body.push_back(parseGoStatement());
        return true;
    }
    if (match(TokEnum::AWAIT) && isAwaitGroupStart()) {
        b->body.push_back(parseAwaitGroupStatement());
        return true;
    }
    if (match(TokEnum::ATOMIC)) {
        b->body.push_back(parseAtomicStatement(b));
        return true;
    }

    bool localConst = false;
    if (match(TokEnum::CONST)) {
        localConst = true;
        Token* constToken = current;
        advance();
        if (!isTypeToken(current->tokenType) || skipTypeSuffix(current->next)->tokenType != TokEnum::IDENTIFIER) {
            throw ParseException(lexer, constToken, "const 只能修饰变量声明");
        }
    }
    if (isTypeToken(current->tokenType)) {
        // 预读判断是不是变量声明
        Token* lookahead = skipTypeSuffix(current->next);
        if(lookahead->tokenType == TokEnum::IDENTIFIER) {
            auto v = parseVarDeclaration(false, TokEnum::PRIVATE, localConst);
            for (auto vv : v) {
                b->pushVariable(vv->name, vv, lexer);
            }
            return true;
        }
    }

    // 处理表达式语句
    ExprNode* expr = parseTernary();
    consume(TokEnum::SEMICOLON, "表达式需要 ';' 结尾");
    b->body.push_back(new ExpressionStatement(expr));
    return true;
}

// 类声明解析
ObjectDeclaration* Parser::parseObjectDeclaration(TokEnum SHOW) {
    advance(); // 跳过class关键字
    Token* name = consume(TokEnum::IDENTIFIER, "无效的类名");
    Token* extends = 0;
    if (match(TokEnum::COLON)) {
        advance();
        extends = consume(TokEnum::IDENTIFIER, "无效的类名");
    }
    ObjectDeclaration* o = new ObjectDeclaration(name, extends);
    o->isStd = this->isStd;
    o->module = this->module;

    consume(TokEnum::L_CURLY, "需要 '{' 声明类");

    while (!match(TokEnum::R_CURLY)) {
        // 只有函数和变量声明。
        // 成员修饰符：访问级别、static、const 各至多一个，顺序任意。
        TokEnum SHOW = TokEnum::PRIVATE;
        bool STATIC = false;
        bool CONST = false;
        bool hasShow = false;
        Token* firstModifier = current;
        while (match(TokEnum::STATIC) || match(TokEnum::CONST)
               || (current->tokenType >= TokEnum::PUBLIC && current->tokenType <= TokEnum::PROTECTED)) {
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
        if (current->tokenType == TokEnum::IDENTIFIER && current->value == o->name->value &&
            current->next && current->next->tokenType == TokEnum::L_PAREN) {
            if (STATIC) throw ParseException(lexer, current, "构造函数不能声明为 static");
            if (CONST) throw ParseException(lexer, firstModifier, "const 只能修饰变量");
            auto f = parseFunctionDeclaration(false, SHOW, o, true);
            f->access = access;
            o->body.push_back(f);
            pushMethods(f->name, f, o);
            continue;
        }
        if(!isTypeToken(current->tokenType)){
            throw ParseException(lexer, current, "类成员仅支持方法声明或变量声明");
        }
        // 预读判断是函数还是变量声明
        Token* lookahead = skipTypeSuffix(current->next);
        if(lookahead->tokenType != TokEnum::IDENTIFIER) {
            throw ParseException(lexer, current, "无效的方法或变量名称");
        }
        lookahead = lookahead->next;
        if (lookahead->tokenType == TokEnum::L_PAREN) {
            if (CONST) throw ParseException(lexer, firstModifier, "const 只能修饰变量");
            auto f = parseFunctionDeclaration(STATIC, SHOW, o);
            f->access = access;
            o->body.push_back(f);
            pushMethods(f->name, f, o);
            continue;
        } else {
            auto v = parseVarDeclaration(STATIC, SHOW, CONST);
            for (auto vv : v) {
                vv->isStatic = STATIC;
                vv->access = access;
                o->pushVariable(vv->name, vv, lexer);
            }
            continue;
        }
    }
    consume(TokEnum::R_CURLY, "需要 '}' 结束声明类");
    return o;
}

// 函数声明解析
FunctionDeclaration* Parser::parseFunctionDeclaration(bool STATIC, TokEnum SHOW, BlockExprNode* o, bool constructor) {
    Token* returnType;
    int returnDims = 0;
    Token* name;
    if (constructor) {
        returnType = new Token(current->index, current->row, current->col, TokEnum::type_void, "void");
        name = consume(TokEnum::IDENTIFIER, "无效的构造函数名称");
    } else {
        returnType = current;
        advance(); // 跳过返回类型
        returnDims = parseTypeSuffix();
        name = consume(TokEnum::IDENTIFIER, "无效的函数名称");
        if (auto cls = dynamic_cast<ObjectDeclaration*>(o)) {
            if (name->value == cls->name->value) {
                throw ParseException(lexer, name, "构造函数不能声明返回类型");
            }
        }
    }
    consume(TokEnum::L_PAREN, "函数声明需要 '(' ");

    auto res = new FunctionDeclaration(o, returnType, name, STATIC);
    res->returnDims = returnDims;

    // 解析参数列表
    if (!match(TokEnum::R_PAREN)) {
        do {
            Token* paramType = current;
            if (match(TokEnum::CONST)) {
                throw ParseException(lexer, current, "const 只能修饰变量声明，不能修饰形参");
            }
            if (!isTypeToken(current->tokenType)) {
                throw ParseException(lexer, current, "无效的参数类型");
            }
            advance();
            if (match(TokEnum::L_BRACKET)) {
                throw ParseException(lexer, current, "数组维度只能写在名称后面，例如 int values[]");
            }
            Token* paramName = consume(TokEnum::IDENTIFIER, "无效的参数名称");
            std::vector<ExprNode*> paramDims;
            parseDeclaratorDims(0, paramDims, false);
            if(res->params[paramName->value]){
                throw ParseException(lexer, paramName, "重复的函数形参名称");
            }
            res->params[paramName->value] = paramType;
            res->paramOrder.push_back({paramName->value, paramType});
            res->paramDims.push_back(static_cast<int>(paramDims.size()));
        } while (match(TokEnum::COMMA) && (advance(), true));
    }
    consume(TokEnum::R_PAREN, "函数声明需要 ')' ");
    if (constructor && match(TokEnum::COLON)) {
        advance();
        res->baseInitType = consume(TokEnum::IDENTIFIER, "基类初始化需要直接基类的名称");
        if (match(TokEnum::DOT)) {
            throw ParseException(lexer, current, "基类初始化只写直接基类的名称");
        }
        consume(TokEnum::L_PAREN, "基类初始化需要 '('");
        res->baseInitArgs = parseArguments();
        consume(TokEnum::R_PAREN, "基类初始化需要 ')'");
    }

    // 解析函数体
    consume(TokEnum::L_CURLY, "需要 '{'");
    while (!match(TokEnum::R_CURLY)) {
        parseStatement(res);

        if (current->tokenType == TokEnum::SEMICOLON) {
            advance();
        }
    }
    consume(TokEnum::R_CURLY, "需要 '}'");

    return res;
}

// 变量声明解析
std::vector<VarDeclarator*> Parser::parseVarDeclaration(bool STATIC, TokEnum SHOW, bool CONST) {
    Token* type = current;
    advance(); // 跳过类型token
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
        auto decl = new VarDeclarator(type, name, dims, init);
        decl->isConst = CONST;
        decls.push_back(decl);
    } while (match(TokEnum::COMMA) && (advance(), true));

    consume(TokEnum::SEMICOLON, "需要 ';' 结束");
    return decls;
}

// 块语句解析
BlockStatement* Parser::parseBlockStatement(BlockExprNode* b) {
    consume(TokEnum::L_CURLY, "需要 '{'");

    auto block = new BlockStatement(b);
    while (!match(TokEnum::R_CURLY)) {
        parseStatement(block);

        if (current->tokenType == TokEnum::SEMICOLON) {
            advance();
        }
    }

    consume(TokEnum::R_CURLY, "需要 '}'");
    return block;
}

ReturnStatement* Parser::parseReturnStatement() {
    if (deferDepth > 0) {
        throw ParseException(lexer, current, "defer 内不能使用 return");
    }
    advance(); // 消费 return
    // 解析返回值表达式（如果存在）
    ExprNode* returnValue = 0;
    if (current->tokenType != TokEnum::SEMICOLON) {
        returnValue = parseTernary();
    }

    // 3. 强制要求分号结尾
    consume(TokEnum::SEMICOLON, "需要 ';' 结尾");
    return new ReturnStatement(returnValue);
}

// if表达式
ExprNode* Parser::parseIfStatement(BlockExprNode* b) {
    consume(TokEnum::IF, "需要 'if' 关键字");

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
        elseBranch = new BlockStatement(b);
        parseStatement(elseBranch);
    }

    return new IfStatement(condition, thenBranch, elseBranch);
}
// while循环
ExprNode* Parser::parseWhileStatement(BlockExprNode* b) {
    consume(TokEnum::WHILE, "需要 'while' 关键字");
    // 解析条件表达式
    consume(TokEnum::L_PAREN, "需要 '('");
    ExprNode* condition = parseTernary();  // 使用现有表达式解析
    consume(TokEnum::R_PAREN, "需要 ')'");
    // 解析 body 分支
    ++loopDepth;
    BlockStatement* body = parseBlockStatement(b);
    --loopDepth;
    return new WhileStatement(condition, body);
}
// do while循环
ExprNode* Parser::parseDoWhileStatement(BlockExprNode* b) {
    consume(TokEnum::DO, "需要 'do' 关键字");
    ++loopDepth;
    BlockStatement* body = parseBlockStatement(b);
    --loopDepth;
    consume(TokEnum::WHILE, "需要 'while'");
    consume(TokEnum::L_PAREN, "需要 '('");
    ExprNode* condition = parseTernary();
    consume(TokEnum::R_PAREN, "需要 ')'");
    consume(TokEnum::SEMICOLON, "需要 ';'");
    return new DoWhileStatement(body, condition);
}

// for循环：三段式、条件式、无条件式和数组范围遍历。
ExprNode* Parser::parseForStatement(BlockExprNode* b) {
    consume(TokEnum::FOR, "需要 'for' 关键字");
    auto scope = new BlockStatement(b);
    auto loop = new ForStatement(scope);

    auto parseBody = [&]() {
        ++loopDepth;
        loop->body = parseBlockStatement(scope);
        --loopDepth;
    };

    // for { }：无条件
    if (match(TokEnum::L_CURLY)) {
        parseBody();
        return loop;
    }

    consume(TokEnum::L_PAREN, "需要 '('");
    if (match(TokEnum::R_PAREN)) {
        throw ParseException(lexer, current, "for () 不合法，需要写 for {} 或 for (;;) {}");
    }

    // 初始化段
    bool hasInit = false;
    if (match(TokEnum::SEMICOLON)) {
        advance();
        hasInit = true;
    } else if (isTypeToken(current->tokenType) && current->next->tokenType == TokEnum::IDENTIFIER) {
        // 声明：for (int v : arr) 或 for (int i = 0, j = 1; ...)
        if (current->next->next->tokenType == TokEnum::COLON) {
            loop->isRange = true;
            loop->rangeType = current;
            advance();
            loop->rangeName = current;
            advance();
            advance(); // :
            loop->rangeExpr = parseTernary();
            consume(TokEnum::R_PAREN, "需要 ')'");
            // 绑定变量只在循环内可见；右侧表达式在外层作用域解析。
            loop->rangeVar = new VarDeclarator(loop->rangeType, loop->rangeName);
            scope->varTable[loop->rangeName->value] = loop->rangeVar;
            parseBody();
            return loop;
        }
        auto decls = parseVarDeclaration(false, TokEnum::PRIVATE);   // 同时吃掉 ';'
        for (auto d : decls) {
            scope->varTable[d->name->value] = d;
            loop->init.push_back(d);
        }
        hasInit = true;
    } else {
        ExprNode* first = parseTernary();
        if (match(TokEnum::R_PAREN)) {
            // 条件式 for (cond)
            advance();
            loop->condition = first;
            parseBody();
            return loop;
        }
        loop->init.push_back(first);
        while (match(TokEnum::COMMA)) {
            advance();
            loop->init.push_back(parseTernary());
        }
        consume(TokEnum::SEMICOLON, "需要 ';'");
        hasInit = true;
    }
    (void)hasInit;

    // 条件段
    if (!match(TokEnum::SEMICOLON)) {
        loop->condition = parseTernary();
    }
    consume(TokEnum::SEMICOLON, "需要 ';'");

    // 更新段
    if (!match(TokEnum::R_PAREN)) {
        loop->update.push_back(parseTernary());
        while (match(TokEnum::COMMA)) {
            advance();
            loop->update.push_back(parseTernary());
        }
    }
    consume(TokEnum::R_PAREN, "需要 ')'");
    parseBody();
    return loop;
}

// break / continue 跳转语句
ExprNode* Parser::parseJumpStatement() {
    Token* t = current;
    advance();
    if (loopDepth == 0 && (t->tokenType == TokEnum::CONTINUE || switchDepth == 0)) {
        throw ParseException(lexer, t, std::string(t->tokenType == TokEnum::BREAK ? "break" : "continue") +
                                       " 只能用在循环中");
    }
    consume(TokEnum::SEMICOLON, "需要 ';' 结尾");
    return new JumpStatement(t);
}

// throw expr; 或 throw;
ExprNode* Parser::parseThrowStatement() {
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
    return new ThrowStatement(t, value);
}

// 语法：try { } catch (类型 名字) { } ...
ExprNode* Parser::parseTryStatement(BlockExprNode* b) {
    Token* t = consume(TokEnum::TRY, "需要 'try' 关键字");
    auto node = new TryStatement(t);
    node->body = parseBlockStatement(b);
    if (!match(TokEnum::CATCH)) {
        throw ParseException(lexer, current, "try 后至少需要一个 catch");
    }
    while (match(TokEnum::CATCH)) {
        advance();
        consume(TokEnum::L_PAREN, "需要 '('");
        CatchClause clause;
        clause.type = consume(TokEnum::IDENTIFIER, "catch 需要写出异常类型");
        clause.name = consume(TokEnum::IDENTIFIER, "catch 需要写出变量名");
        consume(TokEnum::R_PAREN, "需要 ')'");
        clause.scope = new BlockStatement(b);
        clause.var = new VarDeclarator(clause.type, clause.name);
        clause.scope->varTable[clause.name->value] = clause.var;
        ++catchDepth;
        clause.body = parseBlockStatement(clause.scope);
        --catchDepth;
        node->catches.push_back(clause);
    }
    return node;
}

// defer 语句 / defer { 块 }
ExprNode* Parser::parseDeferStatement(BlockExprNode* b) {
    Token* t = consume(TokEnum::DEFER, "需要 'defer' 关键字");
    // 清理代码里不能跳到外层循环，也不能重新抛出。
    int savedLoop = loopDepth, savedCatch = catchDepth, savedSwitch = switchDepth;
    switchDepth = 0;
    loopDepth = 0;
    catchDepth = 0;
    ++deferDepth;
    BlockStatement* body;
    if (match(TokEnum::L_CURLY)) {
        body = parseBlockStatement(b);
    } else {
        body = new BlockStatement(b);
        parseStatement(body);
    }
    --deferDepth;
    loopDepth = savedLoop;
    switchDepth = savedSwitch;
    catchDepth = savedCatch;
    return new DeferStatement(t, body);
}

// 语法：go 调用;
ExprNode* Parser::parseGoStatement() {
    Token* t = consume(TokEnum::GO, "需要 'go' 关键字");
    ExprNode* callExpr = parsePostfix(parsePrimary());
    consume(TokEnum::SEMICOLON, "需要 ';' 结尾");
    return new GoStatement(t, callExpr);
}

bool Parser::isAwaitGroupStart() const {
    if (!current || current->tokenType != TokEnum::AWAIT) return false;
    Token* t = current->next;
    if (!t) return false;
    if (t->tokenType == TokEnum::L_CURLY) return true;
    if (t->tokenType != TokEnum::L_PAREN) return false;
    int depth = 1;
    t = t->next;
    while (t && t->tokenType != TokEnum::RESERVED && depth > 0) {
        if (t->tokenType == TokEnum::L_PAREN) ++depth;
        else if (t->tokenType == TokEnum::R_PAREN) --depth;
        t = t->next;
    }
    return depth == 0 && t && t->tokenType == TokEnum::L_CURLY;
}

// 语法：await [ ( 取消器 ) ] { 条目* }
ExprNode* Parser::parseAwaitGroupStatement() {
    Token* tok = consume(TokEnum::AWAIT, "需要 'await' 关键字");
    auto* node = new AwaitGroupStatement(tok);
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
            entry.goToken = consume(TokEnum::GO, "需要 'go'");
            entry.call = parsePostfix(parsePrimary());
            consume(TokEnum::SEMICOLON, "需要 ';' 结尾");
            node->entries.push_back(entry);
            continue;
        }
        if (match(TokEnum::IDENTIFIER) && current->next && current->next->tokenType == TokEnum::ASSIGN) {
            entry.targetToken = current;
            advance();
            consume(TokEnum::ASSIGN, "需要 '='");
            if (!match(TokEnum::GO)) {
                throw ParseException(lexer, current, "await 并发清单赋值右侧必须是 'go 调用'");
            }
            entry.goToken = consume(TokEnum::GO, "需要 'go'");
            entry.target = new VariableExpr(entry.targetToken);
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
ExprNode* Parser::parseAtomicStatement(BlockExprNode* b) {
    Token* tok = consume(TokEnum::ATOMIC, "需要 'atomic' 关键字");
    auto* node = new AtomicStatement(tok);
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
        auto have = into->classTable.find(c->name->value);
        if (have == into->classTable.end()) {
            into->classTable[c->name->value] = c;
            std::string prefix = c->name->value + "::";
            for (auto& entry : from->funcTable) {
                if (entry.first.compare(0, prefix.size(), prefix) == 0) into->funcTable[entry.first] = entry.second;
            }
        } else if (have->second != c) {
            throw std::runtime_error("导入冲突：类 " + c->name->value + " 已经存在于当前文件");
        }
        if (!c->extends) break;
        auto next = from->classTable.find(c->extends->value);
        c = next == from->classTable.end() ? nullptr : next->second;
    }
}

void Parser::resolveImport(ImportExpr* import) {
    Token* at = import->path.front();
    std::string moduleName, relative;
    for (size_t i = 0; i < import->path.size(); ++i) {
        if (i) { moduleName += "."; relative += "/"; }
        moduleName += import->path[i]->value;
        relative += import->path[i]->value;
    }
    std::string file;
    bool standard = false;
    // 被导入模块所属的依赖包(空表示项目或标准库)及其根目录。
    std::string targetPackage;
    std::string targetPackageRoot;
    if (!import->inProject) {
        if (at->value == "std") {
            if (import->path.size() < 2) {
                throw ParseException(lexer, at, "需要指定标准库模块，例如 import @std.io;");
            }
            if (Helper::stdRoot.empty()) {
                throw ParseException(lexer, at, "找不到标准库目录（应位于 c-- 旁边的 std/）");
            }
            file = Helper::stdRoot + "/" + relative.substr(relative.find('/') + 1) + ".c--";
            standard = true;
        } else {
            // 依赖包：只能导入包内的模块，不支持整个包。模块名为 包名$模块，与项目模块的符号区分
            // （标识符不含 $，因此不会与项目模块名冲突，符号中也不含 @ 这类链接器保留字符）。
            auto pkg = Helper::packageRoots.find(at->value);
            if (pkg == Helper::packageRoots.end()) {
                throw ParseException(lexer, at, "找不到依赖包 " + at->value + "(需要在 config.json 的目标 dependencies 中声明)");
            }
            if (import->path.size() < 2) {
                throw ParseException(lexer, at, "需要指定依赖包中的模块，例如 import @" + at->value + ".module;");
            }
            file = pkg->second + "/" + relative.substr(relative.find('/') + 1) + ".c--";
            // moduleName 目前是 "包名.模块路径"，改写为 "包名$模块路径"。
            moduleName = at->value + "$" + moduleName.substr(moduleName.find('.') + 1);
            targetPackage = at->value;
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

    // 要引入的名字：别名 -> 原名。整包引入时是全部 public 成员，再叠加显式列出的改名。
    std::map<std::string, std::string> wanted;
    if (qualified) {
        // 整个模块起别名：全部 public 成员只以 别名$名 登记，源码里的 m.x 稍后改写成它。
        const std::string prefix = import->asName + "$";
        for (auto& entry : from->funcTable)
            if (entry.first.find("::") == std::string::npos && !entry.second->isBuiltin && entry.second->isPublic)
                wanted[prefix + entry.first] = entry.first;
        for (auto& entry : from->classTable)
            if (entry.second->isPublic && (!entry.second->isBuiltinClass || moduleName == "std.exception"))
                wanted[prefix + entry.first] = entry.first;
        for (auto& entry : from->varTable)
            if (entry.second->isPublic) wanted[prefix + entry.first] = entry.first;
    } else if (import->importAll) {
        for (auto& entry : from->funcTable)
            if (entry.first.find("::") == std::string::npos && !entry.second->isBuiltin && entry.second->isPublic)
                wanted[entry.first] = entry.first;
        for (auto& entry : from->classTable)
            if (entry.second->isPublic && (!entry.second->isBuiltinClass || moduleName == "std.exception"))
                wanted[entry.first] = entry.first;
        for (auto& entry : from->varTable)
            if (entry.second->isPublic) wanted[entry.first] = entry.first;
    }
    // 显式改名的成员只能用别名访问：`{..., PI as π}` 之后 PI 不再以原名可见(除非另外单独列出)。
    for (auto& entry : import->symbolTable) {
        if (entry.first != entry.second && !import->symbolTable.count(entry.second)) wanted.erase(entry.second);
    }
    for (auto& entry : import->symbolTable) wanted[entry.first] = entry.second;

    std::map<std::string, std::string> classRenames;
    try {
        for (auto& entry : wanted) {
            const std::string& alias = entry.first;
            const std::string& name = entry.second;
            bool found = false;
            auto fn = from->funcTable.find(name);
            if (fn != from->funcTable.end() && name.find("::") == std::string::npos && !fn->second->isBuiltin &&
                fn->second->isPublic) {
                found = true;
                auto have = funcTable.find(alias);
                if (have != funcTable.end() && have->second && have->second != fn->second) {
                    throw std::runtime_error("导入冲突：函数 " + alias + " 已经存在于当前文件");
                }
                funcTable[alias] = fn->second;
            }
            auto cls = from->classTable.find(name);
            if (cls != from->classTable.end() && cls->second->isPublic &&
                (!cls->second->isBuiltinClass || moduleName == "std.exception")) {
                found = true;
                importClass(this, from, cls->second);
                if (!qualified && alias != name) {
                    // 类改名：类名在整个程序里是唯一的，别名只是本文件里多出的一种写法。
                    if (classTable.count(alias) || funcTable.count(alias) || varTable.count(alias)) {
                        throw std::runtime_error("导入冲突：类别名 " + alias + " 已经存在于当前文件");
                    }
                    classRenames[alias] = name;
                }
            }
            auto var = from->varTable.find(name);
            if (var != from->varTable.end() && var->second->isPublic) {
                found = true;
                auto have = varTable.find(alias);
                if (have != varTable.end() && have->second && have->second != var->second) {
                    throw std::runtime_error("导入冲突：变量 " + alias + " 已经存在于当前文件");
                }
                varTable[alias] = var->second;
            }
            if (!found) {
                throw std::runtime_error("模块 " + moduleName + " 没有可导入的 public 成员 " + name);
            }
        }
    } catch (const std::runtime_error& error) {
        throw ParseException(lexer, at, error.what());
    }

    // 把本文件后面的源码改写成内部名字：类别名换回原类名；`m.成员` 合成一个记号。
    if (classRenames.empty() && !qualified) return;
    std::set<std::string> publicFns, publicVars, publicClasses;
    for (auto& entry : from->funcTable)
        if (entry.first.find("::") == std::string::npos && !entry.second->isBuiltin && entry.second->isPublic)
            publicFns.insert(entry.first);
    for (auto& entry : from->varTable)
        if (entry.second->isPublic) publicVars.insert(entry.first);
    for (auto& entry : from->classTable)
        if (entry.second->isPublic && (!entry.second->isBuiltinClass || moduleName == "std.exception"))
            publicClasses.insert(entry.first);
    Token* prev = nullptr;
    for (Token* t = current; t && t->tokenType != TokEnum::RESERVED; prev = t, t = t->next) {
        if (t->tokenType == TokEnum::IMPORT) {       // 后面的 import 语句自己处理
            while (t->next && t->tokenType != TokEnum::SEMICOLON) { prev = t; t = t->next; }
            continue;
        }
        if (t->tokenType != TokEnum::IDENTIFIER) continue;
        if (prev && (prev->tokenType == TokEnum::DOT || prev->tokenType == TokEnum::FIND_STATIC)) continue;
        auto rename = classRenames.find(t->value);
        if (rename != classRenames.end()) {
            t->value = rename->second;
            continue;
        }
        if (qualified && t->value == import->asName && t->next && t->next->tokenType == TokEnum::DOT &&
            t->next->next && t->next->next->tokenType == TokEnum::IDENTIFIER) {
            Token* member = t->next->next;
            const std::string& name = member->value;
            if (publicClasses.count(name)) {
                t->value = name;
            } else if (publicFns.count(name) || publicVars.count(name)) {
                t->value = import->asName + "$" + name;
            } else {
                continue;
            }
            t->next = member->next;
        }
    }
}

ExprNode* Parser::parseSwitchStatement(BlockExprNode* b) {
    Token* t = consume(TokEnum::SWITCH, "需要 switch");
    consume(TokEnum::L_PAREN, "需要 '('");
    auto* stmt = new SwitchStatement(t, parseTernary());
    consume(TokEnum::R_PAREN, "需要 ')'");
    consume(TokEnum::L_CURLY, "需要 '{'");
    ++switchDepth;
    bool seenDefault = false;
    while (!match(TokEnum::R_CURLY)) {
        SwitchCase c; c.token = current;
        if (seenDefault) throw ParseException(lexer, current, "default 必须位于最后且只能有一个");
        if (match(TokEnum::DEFAULT)) {
            advance(); c.isDefault = true; seenDefault = true;
        } else {
            consume(TokEnum::CASE, "需要 case 或 default");
            do {
                SwitchMatch m; m.token = current;
                if (match(TokEnum::IDENTIFIER) && current->value == "Unicode" &&
                    current->next->tokenType == TokEnum::DOT) {
                    advance(); advance();
                    Token* group = consume(TokEnum::IDENTIFIER, "需要 Unicode 分类");
                    consume(TokEnum::DOT, "需要 '.'");
                    Token* name = consume(TokEnum::IDENTIFIER, "需要 Unicode 集合名");
                    m.unicode = group->value + "." + name->value;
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
    --switchDepth;
    return stmt;
}

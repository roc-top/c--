// Parser.cpp
#include "Parser.h"
#include "./ExprNode.h"
#include "../lexer/Token.h"
#include "../lexer/Lexer.h"
#include "../exception/ParseException.h"

Parser::Parser(Lexer* l) {
    this->lexer = l;
    this->current = l->token;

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

        ExprNode* right = parseBinOp(prec + 1);
        left = new BinaryExpr(op, left, right);
    }
    return left;
}

// 一般性表达式
ExprNode* Parser::parsePrimary() {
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
        case TokEnum::CHAR:
        case TokEnum::NUM_INT:
        case TokEnum::NUM_DECIMAL:
        case TokEnum::NUM_BINARY:
        case TokEnum::NUM_OCTAL:
        case TokEnum::NUM_HEX:
        case TokEnum::NUM_DOUBLE:
        case TokEnum::STR_STRING:{
            advance();
            return parsePostfix(new LiteralExpr(t));
        }
        case TokEnum::IDENTIFIER:{
            advance();
            return parsePostfix(new VariableExpr(t));
        }
        case TokEnum::NEW:{
            return parsePostfix(parseNewExpression());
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
            return expr;
        }
        case TokEnum::L_CURLY: { // 处理 {1,2} 形式的初始化列表
            std::vector<ExprNode*> elements;
            advance();
            while (!match(TokEnum::R_CURLY)) {
                elements.push_back(parseTernary(0));
                if (!match(TokEnum::COMMA)) break;
                advance();
            }
            consume(TokEnum::R_CURLY, "未找到匹配的 '}' 符号");
            return new ArrayLiteralExpr(elements);
        }
        default:
            throw ParseException(lexer, current, "无法处理的token " + current->toString());
    }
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
// new object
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
// 数组寻址
ExprNode* Parser::parseArrayAccess(ExprNode* array){
    consume(TokEnum::L_BRACKET, "在函数调用中，未匹配的 '[' 符号");
    ExprNode* index = parseTernary();
    consume(TokEnum::R_BRACKET, "未找到匹配的 ']' 符号");
    return new ArrayAccessExpr(array, index);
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
            this->body.push_back(parseImport());
            continue;
        }
        if (match(TokEnum::SEMICOLON)) {
            advance();
            continue;
        }
        TokEnum SHOW = TokEnum::PRIVATE;
        if(current->tokenType >= TokEnum::PUBLIC && current->tokenType <= TokEnum::PROTECTED){
            SHOW = current->tokenType;
            advance();
        }
        if (match(TokEnum::CLASS)) {
            auto o = parseObjectDeclaration();
            this->body.push_back(o);
            this->pushObject(o->name, o);
            continue;
        }
        // 检测类型关键字（需要根据实际关键字调整）
        if (isTypeToken(current->tokenType)) {
            // 预读判断是函数还是变量声明
            Token* lookahead = current->next;
            if(lookahead->tokenType != TokEnum::IDENTIFIER) {
                throw ParseException(lexer, current, "请提供正确的变量(方法)名称");
            }
            lookahead = lookahead->next;
            if (lookahead->tokenType == TokEnum::L_PAREN) {
                auto f = parseFunctionDeclaration(true, SHOW, 0);
                body.push_back(f);
                this->pushMethods(f->name, f, 0);
            } else {
                auto v = parseVarDeclaration(true, SHOW);
                for (auto vv : v) {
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

    throw ParseException(lexer, current, "import 语法错误，未能正确解析");
}

// 块内语句
bool Parser::parseStatement(BlockExprNode* b) {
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
    // 处理while语句
    if (match(TokEnum::WHILE)) {
        b->body.push_back(parseWhileStatement(b));
        return true;
    }
    if (match(TokEnum::DO)) {
        b->body.push_back(parseDoWhileStatement(b));
        return true;
    }

    if (isTypeToken(current->tokenType)) {
        // 预读判断是不是变量声明
        Token* lookahead = current->next;
        if(lookahead->tokenType == TokEnum::IDENTIFIER) {
            auto v = parseVarDeclaration(false, TokEnum::PRIVATE);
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

    consume(TokEnum::L_CURLY, "需要 '{' 声明类");

    while (!match(TokEnum::R_CURLY)) {
        // 只有函数和变量声明。
        TokEnum SHOW = TokEnum::PRIVATE;
        bool STATIC = false;
        if(current->tokenType >= TokEnum::PUBLIC && current->tokenType <= TokEnum::PROTECTED){
            SHOW = current->tokenType;
            advance();
            if(current->tokenType == TokEnum::STATIC){
                STATIC = true;
                advance();
            }
        } else if(current->tokenType == TokEnum::STATIC){
            STATIC = true;
            advance();
            if(current->tokenType >= TokEnum::PUBLIC && current->tokenType <= TokEnum::PROTECTED){
                SHOW = current->tokenType;
                advance();
            }
        }
        //
        if(!isTypeToken(current->tokenType)){
            throw ParseException(lexer, current, "类成员仅支持方法声明或变量声明");
        }
        // 预读判断是函数还是变量声明
        Token* lookahead = current->next;
        if(lookahead->tokenType != TokEnum::IDENTIFIER) {
            throw ParseException(lexer, current, "无效的方法或变量名称");
        }
        lookahead = lookahead->next;
        if (lookahead->tokenType == TokEnum::L_PAREN) {
            auto f = parseFunctionDeclaration(STATIC, SHOW, o);
            o->body.push_back(f);
            pushMethods(f->name, f, o);
            continue;
        } else {
            auto v = parseVarDeclaration(STATIC, SHOW);
            for (auto vv : v) {
                o->pushVariable(vv->name, vv, lexer);
            }
            continue;
        }
    }
    consume(TokEnum::R_CURLY, "需要 '}' 结束声明类");
    return o;
}

// 函数声明解析
FunctionDeclaration* Parser::parseFunctionDeclaration(bool STATIC, TokEnum SHOW, BlockExprNode* o) {
    Token* returnType = current;
    advance(); // 跳过返回类型
    Token* name = consume(TokEnum::IDENTIFIER, "无效的函数名称");
    consume(TokEnum::L_PAREN, "函数声明需要 '(' ");

    auto res = new FunctionDeclaration(o, returnType, name);

    // 解析参数列表
    if (!match(TokEnum::R_PAREN)) {
        do {
            Token* paramType = current;
            if (!isTypeToken(current->tokenType)) {
                throw ParseException(lexer, current, "无效的参数类型");
            }
            advance();
            Token* paramName = consume(TokEnum::IDENTIFIER, "无效的参数名称");
            if(res->params[paramName->value]){
                throw ParseException(lexer, paramName, "重复的函数形参名称");
            }
            res->params[paramName->value] = paramType;
        } while (match(TokEnum::COMMA) && (advance(), true));
    }
    consume(TokEnum::R_PAREN, "函数声明需要 ')' ");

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
std::vector<VarDeclarator*> Parser::parseVarDeclaration(bool STATIC, TokEnum SHOW) {
    Token* type = current;
    advance(); // 跳过类型token

    std::vector<VarDeclarator*> decls;
    do {
        Token* name = consume(TokEnum::IDENTIFIER, "无效的变量声明");

        // 解析数组维度
        std::vector<ExprNode*> dims;
        while (match(TokEnum::L_BRACKET)) {
            advance();
            if (current->tokenType >= TokEnum::NUM_INT && current->tokenType <= TokEnum::NUM_HEX) {
                dims.push_back(new LiteralExpr(current));
                advance();
            } else {
                throw ParseException(lexer, current, "数组数量只能是数组 " + current->toString());
            }
            consume(TokEnum::R_BRACKET, "需要 ']'");
        }

        // 解析初始化表达式
        ExprNode* init = 0;
        if (match(TokEnum::ASSIGN)) {
            advance();
            init = parseTernary();
        }

        decls.push_back(new VarDeclarator(type, name, dims, init));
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
    BlockStatement* body = parseBlockStatement(b);
    return new WhileStatement(condition, body);
}
// do while循环
ExprNode* Parser::parseDoWhileStatement(BlockExprNode* b) {
    consume(TokEnum::DO, "需要 'do' 关键字");
    BlockStatement* body = parseBlockStatement(b);
    consume(TokEnum::WHILE, "需要 'while'");
    consume(TokEnum::L_PAREN, "需要 '('");
    ExprNode* condition = parseTernary();
    consume(TokEnum::R_PAREN, "需要 ')'");
    consume(TokEnum::SEMICOLON, "需要 ';'");
    return new DoWhileStatement(body, condition);
}

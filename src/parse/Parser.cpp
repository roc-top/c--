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
    if(objectsTable[t->value]){
        throw ParseException(lexer, t, "Repeatedly declaring class " + t->value);
    }
    objectsTable[t->value] = o;
    return 0;
}
int Parser::pushMethods(Token* t, FunctionDeclaration* f, ObjectDeclaration* o){
    std::string fName = t->value;
    if(o){
        fName = o->name->value + "::" + t->value;
    }

    if(methodsTable[fName]){
        throw ParseException(lexer, t, "Repeatedly declaring functions " + fName);
    }
    methodsTable[fName] = f;
    return 0;
}
int Parser::pushVariable(Token* t, VarDeclarator* v, ObjectDeclaration* o){
    std::string vName = t->value;
    if(o){
        vName = o->name->value + "::" + t->value;
    }

    if(variablesTable[vName]){
        throw ParseException(lexer, t, "Repeatedly declaring variables " + vName);
    }
    variablesTable[vName] = v;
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
ExprNode* Parser::parseTernary() {
    ExprNode* cond = parsePrimary();
    if (match(TokEnum::QUESTION)) {
        advance();
        ExprNode* thenExpr = parseBinOp();
        consume(TokEnum::COLON, "三元运算符中缺少 ':'");
        ExprNode* elseExpr = parseBinOp();
        return new TernaryExpr(cond, thenExpr, elseExpr);
    }
    return cond;
}

// 算数表达式
ExprNode* Parser::parseBinOp(int minPrec) {
    ExprNode* left = parseTernary();
    while (true) {
        Token* op = current;
        int prec = Token::getPrecedence(op);
        if(!prec){
            return left;
        }
        if(Token::getAssignment(op)){ // 赋值表达式，
            advance();
            ExprNode* right = parseBinOp(prec + 1);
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
            ExprNode* expr = parseBinOp();
            consume(TokEnum::R_PAREN, "未找到匹配的 ')' 符号");
            return expr;
        }
        case TokEnum::L_CURLY: { // 处理 {1,2} 形式的初始化列表
            std::vector<ExprNode*> elements;
            advance();
            while (!match(TokEnum::R_CURLY)) {
                elements.push_back(parseBinOp(0));
                if (!match(TokEnum::COMMA)) break;
                advance();
            }
            consume(TokEnum::R_CURLY, "未找到匹配的 '}' 符号");
            return new ArrayLiteralExpr(elements);
        }
    }
    throw ParseException(lexer, current, "无法处理的token " + current->toString());
}

// 一些具体的语句
// 参数集合
std::vector<ExprNode*> Parser::parseArguments() {
    std::vector<ExprNode*> args;
    if (!match(TokEnum::R_PAREN)) {
        do {
            args.push_back(parseBinOp());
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
    ExprNode* index = parseBinOp();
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
        if(match(TokEnum::IMPORT)){ // Todo
//            pkg->name = parsePackageName();
//            continue;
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
            this->body.push_back(parseObjectDeclaration());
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
                body.push_back(parseFunctionDeclaration(true, SHOW));
            } else {
                body.push_back(parseVarDeclaration(true, SHOW, 0, 0));
            }
            continue;
        }

        throw ParseException(lexer, current, "Unknow token " + current->toString());
    }

    return 0;
}

// 块内语句
ExprNode* Parser::parseStatement(BlockStatement* b) {
    // 处理空语句
    if (match(TokEnum::SEMICOLON)) {
        advance();
        return new EmptyStatement();
    }

    // 处理块语句
    if (match(TokEnum::L_CURLY)) {
        return parseBlockStatement(b);
    }
    // return 语句处理
    if (match(TokEnum::RETURN)) {
        return parseReturnStatement();
    }
    // 处理IF语句
    if (match(TokEnum::IF)) {
        return parseIfStatement(b);
    }
    // 处理while语句
    if (match(TokEnum::WHILE)) {
        return parseWhileStatement(b);
    }
    if (match(TokEnum::DO)) {
        return parseDoWhileStatement(b);
    }

    if (isTypeToken(current->tokenType)) {
        // 预读判断是不是变量声明
        Token* lookahead = current->next;
        if(lookahead->tokenType == TokEnum::IDENTIFIER) {
            return parseVarDeclaration(false, TokEnum::PRIVATE, b);
        }
    }

    // 处理表达式语句
    ExprNode* expr = parseBinOp();
    consume(TokEnum::SEMICOLON, "表达式需要 ';' 结尾");
    return new ExpressionStatement(expr);
}

// 类声明解析
ExprNode* Parser::parseObjectDeclaration(TokEnum SHOW) {
    advance(); // 跳过class关键字
    Token* name = consume(TokEnum::IDENTIFIER, "无效的类名");
    Token* extends = 0;
    if (match(TokEnum::COLON)) {
        advance();
        extends = consume(TokEnum::IDENTIFIER, "无效的类名");
    }
    ObjectDeclaration* o = new ObjectDeclaration(name, extends);
    pushObject(name, o);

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
            o->body.push_back(parseFunctionDeclaration(STATIC, SHOW, o));
            continue;
        } else {
            o->body.push_back(parseVarDeclaration(STATIC, SHOW, 0, o));
            continue;
        }
    }
    consume(TokEnum::R_CURLY, "需要 '}' 结束声明类");
    return o;
}

// 函数声明解析
ExprNode* Parser::parseFunctionDeclaration(bool STATIC, TokEnum SHOW, ObjectDeclaration* o) {
    Token* returnType = current;
    advance(); // 跳过返回类型
    Token* name = consume(TokEnum::IDENTIFIER, "无效的函数名称");
    consume(TokEnum::L_PAREN, "函数声明需要 '(' ");

    // 解析参数列表
    std::vector<FunctionParam> params;
    if (!match(TokEnum::R_PAREN)) {
        do {
            Token* paramType = current;
            if (!isTypeToken(current->tokenType)) {
                throw ParseException(lexer, current, "无效的参数类型");
            }
            advance();
            Token* paramName = consume(TokEnum::IDENTIFIER, "无效的参数名称");
            params.emplace_back(paramType, paramName);
        } while (match(TokEnum::COMMA) && (advance(), true));
    }
    consume(TokEnum::R_PAREN, "函数声明需要 ')' ");

    // 解析函数体
    BlockStatement* body = dynamic_cast<BlockStatement*>(parseBlockStatement(0));
    auto res = new FunctionDeclaration(returnType, name, params, body);
    pushMethods(name, res, o);
    return res;
}

// 变量声明解析
ExprNode* Parser::parseVarDeclaration(bool STATIC, TokEnum SHOW, BlockStatement* b, ObjectDeclaration* o) {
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
        ExprNode* init = nullptr;
        if (match(TokEnum::ASSIGN)) {
            advance();
            init = parseBinOp();
        }

        auto v = new VarDeclarator(name, dims, init);
        if(o){
            pushVariable(name, v, o);
        } else if(b){
            b->pushVariable(name, v, lexer);
        } else {
            pushVariable(name, v);
        }
        decls.push_back(v);
    } while (match(TokEnum::COMMA) && (advance(), true));

    consume(TokEnum::SEMICOLON, "需要 ';' 结束");
    return new VarDeclStatement(type, decls);
}

// 块语句解析
BlockStatement* Parser::parseBlockStatement(BlockStatement* b) {
    consume(TokEnum::L_CURLY, "需要 '{'");
    std::vector<ExprNode*> statements;

    auto block = new BlockStatement(statements, b);
    while (!match(TokEnum::R_CURLY)) {
        statements.push_back(parseStatement(block));

        // 自动插入分号规则（根据语言规范调整）
        if (current->tokenType == TokEnum::SEMICOLON) {
            advance();
        }
    }

    consume(TokEnum::R_CURLY, "需要 '}'");
    block->statements = statements;
    return block;
}

ExprNode* Parser::parseReturnStatement() {
    advance(); // 消费 return
    // 解析返回值表达式（如果存在）
    ExprNode* returnValue = nullptr;
    if (current->tokenType != TokEnum::SEMICOLON) {
        returnValue = parseBinOp();
    }

    // 3. 强制要求分号结尾
    consume(TokEnum::SEMICOLON, "需要 ';' 结尾");
    return new ReturnStatement(returnValue);
}

ExprNode* Parser::parseIfStatement(BlockStatement* b) {
    consume(TokEnum::IF, "需要 'if' 关键字");

    // 解析条件表达式
    consume(TokEnum::L_PAREN, "需要 '('");
    ExprNode* condition = parseBinOp();  // 使用现有表达式解析
    consume(TokEnum::R_PAREN, "需要 ')'");

    // 解析 then 分支
    ExprNode* thenBranch = parseStatement(b);
    // 解析 else 分支（可选）
    ExprNode* elseBranch = nullptr;
    if (match(TokEnum::ELSE)) {
        advance(); // 跳过 else
        elseBranch = parseStatement(b);
    }

    return new IfStatement(condition, thenBranch, elseBranch);
}

ExprNode* Parser::parseWhileStatement(BlockStatement* b) {
    consume(TokEnum::WHILE, "需要 'while' 关键字");
    // 解析条件表达式
    consume(TokEnum::L_PAREN, "需要 '('");
    ExprNode* condition = parseBinOp();  // 使用现有表达式解析
    consume(TokEnum::R_PAREN, "需要 ')'");
    // 解析 body 分支
    ExprNode* body = parseStatement(b);
    return new WhileStatement(condition, body);
}

ExprNode* Parser::parseDoWhileStatement(BlockStatement* b) {
    consume(TokEnum::DO, "需要 'do' 关键字");
    ExprNode* body = parseStatement();
    consume(TokEnum::WHILE, "需要 'while'");
    consume(TokEnum::L_PAREN, "需要 '('");
    ExprNode* condition = parseBinOp();
    consume(TokEnum::R_PAREN, "需要 ')'");
    consume(TokEnum::SEMICOLON, "需要 ';'");
    return new DoWhileStatement(body, condition);
}
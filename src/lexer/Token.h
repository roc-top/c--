// Token.h
#ifndef lexer__Token_h
#define lexer__Token_h
#include <string>
#include <map>
#include <sstream>
#include "TokEnum.h"

class Token {
public:
    TokEnum tokenType;
    std::string value;
    int index = 0;
    int row = 0;
    int col = 0;
    Token* next = 0;

    static std::map<char, int> specialChars;
    static std::map<TokEnum, int> binOpPrecedence;
    static std::map<TokEnum, int> isAssignment;

    Token(int index, int row, int col, TokEnum tokenType, std::string value)
            : index(index), row(row), col(col), tokenType(tokenType), value(value), next(nullptr) {}

    // 设置这些特殊字符用于判断是否为变量开始。
    static void setSpecialChars();

    // 设置运算符优先级，解析 a+b*c 这类表达式的时候会用到。
    static void setBinOpPrecedence();
    static int getPrecedence(Token* token) {
        auto it = binOpPrecedence.find(token->tokenType);
        return (it != Token::binOpPrecedence.end()) ? it->second : 0;
    }
    static int getAssignment(Token* token) {
        auto it = isAssignment.find(token->tokenType);
        return (it != Token::isAssignment.end()) ? it->second : 0;
    }
    std::string toString() const {
        std::ostringstream oss;
        oss << "Token: [" << row << ":" << col << "]@{"
            << "tokenType=" << std::to_string((int)tokenType)
            << ", value=\"" << value << "\"}";
        return oss.str();
    }
};

#endif // lexer__Token_h

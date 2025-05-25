// Lexer.h
#ifndef lexer__Lexer_h
#define lexer__Lexer_h
#include "Token.h"
#include <string>
#include "../exception/LexerException.h"
#include <vector>
#include <fstream>
#include <cstdint>

/**
 * Lexer 将源代码拆解分词，如a+b将拆分为 a + b 三个token。
 */
class Lexer {
public:
    std::string filePath;
    std::string source;
    int index = 0, row=1, col=1;
    Token* token;

    // 读取代码文件，获取代码字符串
    Lexer(std::string filePath);
    void debug();
    // 获取下一个token
    Token* nextToken() {
        if(token->tokenType != TokEnum::RESERVED) {
            token = token->next;
        }

        return token;
    }
    // 获取当前token
    Token* currentToken() {
        return token;
    }
    ~Lexer() {
        Token* current = token;
        while (current) {
            Token* t = current->next;
            delete current;
            current = t;
        }
    }
private:
    Token* next();
    Token* lexStringLiteral();
    std::string lexChar();
    /**
     * 尝试解析数字。
     * 如果出现 12.33.4 会被解析成 12.33  . 4 三个token
     * @return Token
     */
    Token* lexDigit();
    Token* lexBinaryDigit();
    Token* lexOctalDigit();
    Token* lexHexDigit();
    Token* lexDecimalDigit();
    Token* assertId(Token* t);
    std::string unicodeToUTF8(std::uint32_t codePoint);
};

#endif // lexer__Lexer_h

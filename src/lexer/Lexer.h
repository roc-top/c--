// Lexer.h
#ifndef lexer__Lexer_h
#define lexer__Lexer_h
#include <string>

/**
 * Lexer 将源代码拆解分词，如a+b将拆分为 a + b 三个token。
 */

class Token;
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
    Token* nextToken();
    // 获取当前token
    Token* currentToken();
    ~Lexer();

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

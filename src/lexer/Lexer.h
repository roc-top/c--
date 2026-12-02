// Lexer.h：词法分析器声明
#ifndef lexer__Lexer_h
#define lexer__Lexer_h
#include <string>
#include "TokEnum.h"
#include "Unicode.h"

/**
 * Lexer 将源代码拆解分词，如 a+b 将拆分为 a + b 三个 token。
 */

class Token;
class Lexer {
public:
    std::string filePath;
    std::string source;
    int index = 0, row = 1, col = 1;
    Token* token;

    // 读取代码文件，获取代码字符串
    explicit Lexer(std::string filePath);
    // 对已加载的源码分词，filePath 仅用于报错
    Lexer(std::string source, std::string filePath);
    void debug();
    Token* nextToken();
    Token* currentToken();
    ~Lexer();

private:
    Token* first = nullptr;

    void init();
    void skipBom();
    void freeTokens();
    Token* next();
    Token* lexStringLiteral();
    Token* lexCharacterLiteral();
    Token* lexIdentifier();
    std::string lexEscape(bool* unicodeEscape = nullptr);
    /**
     * 尝试解析数字。
     * 如果出现 12.33.4 会被解析成 12.33  . 4 三个 token。
     */
    Token* lexDigit();
    Token* lexInteger(int startIndex, int startCol, int kind);
    Token* lexDecimalDigit(int startIndex, int startCol);
    Token* assertId(Token* t);
    void skipLineComment();
    void skipBlockComment();
    unsigned char at(int i) const;
    bool eof() const;
    void advanceByte();
    Utf8Char consumeUtf8();
};

#endif // 结束条件编译：lexer__Lexer_h。

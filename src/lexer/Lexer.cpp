// Lexer.cpp：词法分析器实现
#include "Lexer.h"
#include "Token.h"
#include "Unicode.h"
#include "../exception/LexerException.h"
#include <fstream>
#include <iostream>
#include <cctype>
#include <cstdint>
#include <map>
#include <stdexcept>

Lexer::Lexer(std::string path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        throw std::runtime_error("无法打开源文件: " + path);
    }
    ifs.seekg(0, std::ios::end);
    const auto size = ifs.tellg();
    ifs.seekg(0, std::ios::beg);
    if (size > 0) {
        source.resize(static_cast<size_t>(size));
        ifs.read(&source[0], size);
        source.resize(static_cast<size_t>(ifs.gcount()));
    }
    ifs.close();
    filePath = std::move(path);
    init();
}

Lexer::Lexer(std::string src, std::string path) {
    source = std::move(src);
    filePath = std::move(path);
    init();
}

void Lexer::init() {
    try {
        skipBom();
        first = token = next();
        Token* current = first;
        while (current->tokenType != TokEnum::RESERVED) {
            current->next = next();
            current = current->next;
        }
    } catch (...) {
        freeTokens();
        throw;
    }
}

void Lexer::skipBom() {
    if (source.size() >= 3 &&
        at(0) == 0xEF && at(1) == 0xBB && at(2) == 0xBF) {
        index = 3;
    } else {
        index = 0;
    }
    row = 1;
    col = 1;
}

void Lexer::freeTokens() {
    Token* current = first;
    while (current) {
        Token* t = current->next;
        delete current;
        current = t;
    }
    first = token = nullptr;
}

Token* Lexer::nextToken() {
    if (token && token->tokenType != TokEnum::RESERVED) {
        token = token->next;
    }
    return token;
}

Token* Lexer::currentToken() {
    return token;
}

Lexer::~Lexer() {
    freeTokens();
}

void Lexer::debug() {
    Token* current = first ? first : token;
    while (current && current->tokenType != TokEnum::RESERVED) {
        std::cout << current->toString() << std::endl;
        current = current->next;
    }
}

bool Lexer::eof() const {
    return index >= static_cast<int>(source.length());
}

unsigned char Lexer::at(int i) const {
    return static_cast<unsigned char>(source[i]);
}

void Lexer::advanceByte() {
    index++;
    col++;
}

Utf8Char Lexer::consumeUtf8() {
    Utf8Char ch = decodeUtf8(source, index);
    if (ch.size <= 0) {
        throw LexerException(index, row, col, source, filePath, "非法的 UTF-8 序列");
    }
    index += ch.size;
    col += ch.size;
    return ch;
}

Token* Lexer::next() {
    while (!eof()) {
        switch (source[index]) {
            case ' ':
            case '\t':
            case '\f':
            case '\v': {
                advanceByte();
                break;
            }
            case '\n': {
                row++;
                col = 1;
                index++;
                break;
            }
            case '\r': {
                if (index + 1 < static_cast<int>(source.length()) && source[index + 1] == '\n') {
                    index++;
                }
                row++;
                col = 1;
                index++;
                break;
            }
            case '0': case '1': case '2': case '3': case '4':
            case '5': case '6': case '7': case '8': case '9': {
                return lexDigit();
            }
            case '(': {
                return new Token(index++, row, col++, TokEnum::L_PAREN, "(");
            }
            case ')': {
                return new Token(index++, row, col++, TokEnum::R_PAREN, ")");
            }
            case '[': {
                return new Token(index++, row, col++, TokEnum::L_BRACKET, "[");
            }
            case ']': {
                return new Token(index++, row, col++, TokEnum::R_BRACKET, "]");
            }
            case '{': {
                return new Token(index++, row, col++, TokEnum::L_CURLY, "{");
            }
            case '}': {
                return new Token(index++, row, col++, TokEnum::R_CURLY, "}");
            }
            case '~': {
                Token* t = new Token(index++, row, col++, TokEnum::TILDE, "~");
                if (!eof() && source[index] == '=') {
                    t->tokenType = TokEnum::TILDE_ASS;
                    t->value = "~=";
                    index++;
                    col++;
                }
                return t;
            }
            case '@': {
                return new Token(index++, row, col++, TokEnum::AT, "@");
            }
            case '.': {
                Token* t = new Token(index++, row, col++, TokEnum::DOT, ".");
                if (!eof() && source[index] == '.') {
                    t->tokenType = TokEnum::DOT_DOT;
                    t->value = "..";
                    int i = index + 1;
                    if (i < static_cast<int>(source.length()) && source[i] == '.') {
                        t->tokenType = TokEnum::DOT_DOT_DOT;
                        t->value = "...";
                        index += 2;
                        col += 2;
                        return t;
                    }
                    index++; col++;
                }
                return t;
            }
            case ',': {
                return new Token(index++, row, col++, TokEnum::COMMA, ",");
            }
            case ';': {
                return new Token(index++, row, col++, TokEnum::SEMICOLON, ";");
            }
            case '?': {
                return new Token(index++, row, col++, TokEnum::QUESTION, "?");
            }
            case '\\': {
                return new Token(index++, row, col++, TokEnum::BACK_SLASH, "\\");
            }
            case '<': { // < << <= <<=
                Token* t = new Token(index++, row, col++, TokEnum::LT, "<");
                if (!eof() && source[index] == '<') {
                    t->tokenType = TokEnum::SH_L;
                    t->value = "<<";
                    index++;
                    col++;
                    if (!eof() && source[index] == '=') {
                        t->tokenType = TokEnum::SHL_ASS;
                        t->value = "<<=";
                        index++;
                        col++;
                    }
                    return t;
                }
                if (!eof() && source[index] == '=') {
                    t->tokenType = TokEnum::LE;
                    t->value = "<=";
                    index++;
                    col++;
                }
                return t;
            }
            case '>': { // > >> >= >>=
                Token* t = new Token(index++, row, col++, TokEnum::GT, ">");
                if (!eof() && source[index] == '>') {
                    t->tokenType = TokEnum::SH_R;
                    t->value = ">>";
                    index++;
                    col++;
                    if (!eof() && source[index] == '=') {
                        t->tokenType = TokEnum::SHR_ASS;
                        t->value = ">>=";
                        index++;
                        col++;
                    }
                    return t;
                }
                if (!eof() && source[index] == '=') {
                    t->tokenType = TokEnum::GE;
                    t->value = ">=";
                    index++;
                    col++;
                }
                return t;
            }
            case '=': { // = == =>
                Token* t = new Token(index++, row, col++, TokEnum::ASSIGN, "=");
                if (!eof() && source[index] == '=') {
                    t->tokenType = TokEnum::EQ;
                    t->value = "==";
                    index++;
                    col++;
                    return t;
                }
                if (!eof() && source[index] == '>') {
                    t->tokenType = TokEnum::GOSE_TO;
                    t->value = "=>";
                    index++;
                    col++;
                }
                return t;
            }
            case '+': { // + ++ +=
                Token* t = new Token(index++, row, col++, TokEnum::ADD, "+");
                if (!eof() && source[index] == '+') {
                    t->tokenType = TokEnum::ADD_ADD;
                    t->value = "++";
                    index++;
                    col++;
                    return t;
                }
                if (!eof() && source[index] == '=') {
                    t->tokenType = TokEnum::ADD_ASS;
                    t->value = "+=";
                    index++;
                    col++;
                }
                return t;
            }
            case '-': { // - -- -= ->
                Token* t = new Token(index++, row, col++, TokEnum::MIN, "-");
                if (!eof() && source[index] == '-') {
                    t->tokenType = TokEnum::MIN_MIN;
                    t->value = "--";
                    index++;
                    col++;
                    return t;
                }
                if (!eof() && source[index] == '=') {
                    t->tokenType = TokEnum::MIN_ASS;
                    t->value = "-=";
                    index++;
                    col++;
                    return t;
                }
                if (!eof() && source[index] == '>') {
                    t->tokenType = TokEnum::FIND;
                    t->value = "->";
                    index++;
                    col++;
                }
                return t;
            }
            case '*': { // * *=
                Token* t = new Token(index++, row, col++, TokEnum::MUL, "*");
                if (!eof() && source[index] == '=') {
                    t->tokenType = TokEnum::MUL_ASS;
                    t->value = "*=";
                    index++;
                    col++;
                }
                return t;
            }
            case '/': { // / /=  //  /*
                if (index + 1 < static_cast<int>(source.length()) && source[index + 1] == '/') {
                    skipLineComment();
                    break;
                }
                if (index + 1 < static_cast<int>(source.length()) && source[index + 1] == '*') {
                    skipBlockComment();
                    break;
                }
                Token* t = new Token(index++, row, col++, TokEnum::DIV, "/");
                if (!eof() && source[index] == '=') {
                    t->tokenType = TokEnum::DIV_ASS;
                    t->value = "/=";
                    index++;
                    col++;
                }
                return t;
            }
            case '%': { // % %=
                Token* t = new Token(index++, row, col++, TokEnum::MOD, "%");
                if (!eof() && source[index] == '=') {
                    t->tokenType = TokEnum::MOD_ASS;
                    t->value = "%=";
                    index++;
                    col++;
                }
                return t;
            }
            case '&': { // & &= &&
                Token* t = new Token(index++, row, col++, TokEnum::AND, "&");
                if (!eof() && source[index] == '=') {
                    t->tokenType = TokEnum::AND_ASS;
                    t->value = "&=";
                    index++;
                    col++;
                    return t;
                }
                if (!eof() && source[index] == '&') {
                    t->tokenType = TokEnum::AND_AND;
                    t->value = "&&";
                    index++;
                    col++;
                }
                return t;
            }
            case '|': { // | |= ||
                Token* t = new Token(index++, row, col++, TokEnum::OR, "|");
                if (!eof() && source[index] == '=') {
                    t->tokenType = TokEnum::OR_ASS;
                    t->value = "|=";
                    index++;
                    col++;
                    return t;
                }
                if (!eof() && source[index] == '|') {
                    t->tokenType = TokEnum::OR_OR;
                    t->value = "||";
                    index++;
                    col++;
                }
                return t;
            }
            case '^': { // ^ ^=
                Token* t = new Token(index++, row, col++, TokEnum::XOR, "^");
                if (!eof() && source[index] == '=') {
                    t->tokenType = TokEnum::XOR_ASS;
                    t->value = "^=";
                    index++;
                    col++;
                }
                return t;
            }
            case '!': { // ! !=
                Token* t = new Token(index++, row, col++, TokEnum::NOT, "!");
                if (!eof() && source[index] == '=') {
                    t->tokenType = TokEnum::NOT_EQ;
                    t->value = "!=";
                    index++;
                    col++;
                }
                return t;
            }
            case ':': { // : ::
                Token* t = new Token(index++, row, col++, TokEnum::COLON, ":");
                if (!eof() && source[index] == ':') {
                    t->tokenType = TokEnum::FIND_STATIC;
                    t->value = "::";
                    index++;
                    col++;
                }
                return t;
            }
            case '\'': {
                return lexCharacterLiteral();
            }
            case '"': {
                return lexStringLiteral();
            }
            default: {
                return lexIdentifier();
            }
        }
    }
    return new Token(index, row, col, TokEnum::RESERVED, "");
}

void Lexer::skipLineComment() {
    index += 2;
    col += 2;
    while (!eof() && source[index] != '\r' && source[index] != '\n') {
        advanceByte();
    }
}

void Lexer::skipBlockComment() {
    const int startIndex = index;
    const int startRow = row;
    const int startCol = col;
    index += 2;
    col += 2;
    while (index + 1 < static_cast<int>(source.length()) &&
           !(source[index] == '*' && source[index + 1] == '/')) {
        if (source[index] == '\n') {
            row++;
            col = 1;
            index++;
            continue;
        }
        if (source[index] == '\r') {
            if (index + 1 < static_cast<int>(source.length()) && source[index + 1] == '\n') {
                index++;
            }
            row++;
            col = 1;
            index++;
            continue;
        }
        advanceByte();
    }
    if (index + 1 >= static_cast<int>(source.length()) ||
        source[index] != '*' || source[index + 1] != '/') {
        throw LexerException(startIndex, startRow, startCol, source, filePath, "未闭合的块注释");
    }
    index += 2;
    col += 2;
}

Token* Lexer::lexStringLiteral() {
    std::string value;
    value.reserve(128);
    const int startIndex = index;
    const int startRow = row;
    const int startCol = col;
    advanceByte(); // 跳过开始的 "
    while (!eof()) {
        if (source[index] == '"') {
            break;
        }
        if (source[index] == '\\') {
            value += lexEscape();
            continue;
        }
        if (source[index] == '\n') {
            value += source[index];
            row++;
            col = 1;
            index++;
            continue;
        }
        if (source[index] == '\r') {
            value += '\n';
            if (index + 1 < static_cast<int>(source.length()) && source[index + 1] == '\n') {
                index++;
            }
            row++;
            col = 1;
            index++;
            continue;
        }
        Utf8Char ch = consumeUtf8();
        value += encodeUtf8(ch.cp);
    }
    if (eof() || source[index] != '"') {
        throw LexerException(startIndex, startRow, startCol, source, filePath, "字符串字面量未正确关闭");
    }
    advanceByte();
    return new Token(startIndex, startRow, startCol, TokEnum::STR_STRING, value);
}

Token* Lexer::lexCharacterLiteral() {
    const int startIndex = index;
    const int startRow = row;
    const int startCol = col;
    advanceByte(); // 跳过 '
    if (eof()) {
        throw LexerException(startIndex, startRow, startCol, source, filePath, "未正确关闭的字符字面量");
    }
    if (source[index] == '\'') {
        throw LexerException(index, row, col, source, filePath, "空字符字面量或未闭合的单引号");
    }
    if (source[index] == '\n' || source[index] == '\r') {
        throw LexerException(startIndex, startRow, startCol, source, filePath, "未正确关闭的字符字面量");
    }

    bool wide = false;
    std::string value;
    if (source[index] == '\\') {
        bool unicodeEscape = false;
        value = lexEscape(&unicodeEscape);
        wide = unicodeEscape;
    } else {
        Utf8Char ch = consumeUtf8();
        value = encodeUtf8(ch.cp);
        wide = ch.cp > 0x7F;
    }

    if (eof() || source[index] != '\'') {
        throw LexerException(startIndex, startRow, startCol, source, filePath, "未正确关闭的字符字面量");
    }
    advanceByte();
    return new Token(startIndex, startRow, startCol, wide ? TokEnum::WCHAR : TokEnum::CHAR, value);
}

std::string Lexer::lexEscape(bool* unicodeEscape) {
    if (unicodeEscape) {
        *unicodeEscape = false;
    }
    if (eof() || source[index] != '\\') {
        throw LexerException(index, row, col, source, filePath, "未闭合的转义序列");
    }
    advanceByte(); // 跳过反斜杠
    if (eof()) {
        throw LexerException(index - 1, row, col - 1, source, filePath, "未闭合的转义序列");
    }

    const char escChar = source[index];
    advanceByte();

    if (escChar >= '0' && escChar <= '7') {
        std::string octalStr(1, escChar);
        for (int i = 0; i < 2; ++i) {
            if (!eof() && source[index] >= '0' && source[index] <= '7') {
                octalStr += source[index];
                advanceByte();
            } else {
                break;
            }
        }
        const int value = std::stoi(octalStr, nullptr, 8);
        if (value > 0xFF) {
            throw LexerException(index - static_cast<int>(octalStr.length()), row,
                                 col - static_cast<int>(octalStr.length()), source, filePath,
                                 "八进制值超过 0xFF");
        }
        return std::string(1, static_cast<char>(value));
    }

    if (escChar == 'x') {
        std::string hexStr;
        for (int i = 0; i < 2; ++i) {
            if (!eof() && std::isxdigit(at(index))) {
                hexStr += source[index];
                advanceByte();
            } else {
                break;
            }
        }
        if (hexStr.empty()) {
            throw LexerException(index, row, col, source, filePath, "空的十六进制转义");
        }
        return std::string(1, static_cast<char>(std::stoi(hexStr, nullptr, 16)));
    }

    if (escChar == 'u' || escChar == 'U') {
        if (unicodeEscape) {
            *unicodeEscape = true;
        }
        const int hexDigits = (escChar == 'u') ? 4 : 8;
        std::string hexStr;
        hexStr.reserve(static_cast<size_t>(hexDigits));
        for (int i = 0; i < hexDigits; ++i) {
            if (eof() || !std::isxdigit(at(index))) {
                throw LexerException(index, row, col, source, filePath, "需要提供 4/8 位十六进制数字");
            }
            hexStr += source[index];
            advanceByte();
        }
        const auto codePoint = static_cast<std::uint32_t>(std::stoul(hexStr, nullptr, 16));
        if (!isUnicodeScalar(codePoint)) {
            throw LexerException(index - hexDigits, row, col - hexDigits, source, filePath,
                                 "无效的 Unicode 码点");
        }
        return encodeUtf8(codePoint);
    }

    switch (escChar) {
        case 'n':  return "\n";
        case 't':  return "\t";
        case 'r':  return "\r";
        case 'b':  return "\b";
        case 'f':  return "\f";
        case '\\': return "\\";
        case '\'': return "'";
        case '\"': return "\"";
        case 'v':  return "\v";
        case 'a':  return "\a";
        default:
            throw LexerException(index - 1, row, col - 1, source, filePath,
                                 "未知的转义序列: \\" + std::string(1, escChar));
    }
}

Token* Lexer::lexIdentifier() {
    const int startIndex = index;
    const int startRow = row;
    const int startCol = col;
    Utf8Char firstChar = decodeUtf8(source, index);
    if (firstChar.size <= 0) {
        throw LexerException(index, row, col, source, filePath, "非法的 UTF-8 序列");
    }
    if (!isIdentStart(firstChar.cp)) {
        throw LexerException(index, row, col, source, filePath,
                             "非法字符");
    }

    std::string buff;
    buff.reserve(32);
    while (!eof()) {
        Utf8Char ch = decodeUtf8(source, index);
        if (ch.size <= 0) {
            throw LexerException(index, row, col, source, filePath, "非法的 UTF-8 序列");
        }
        if (!isIdentContinue(ch.cp)) {
            break;
        }
        buff.append(source, static_cast<size_t>(index), static_cast<size_t>(ch.size));
        index += ch.size;
        col += ch.size;
    }
    return assertId(new Token(startIndex, startRow, startCol, TokEnum::IDENTIFIER, buff));
}

enum {
    DIGIT_BIN = 0,
    DIGIT_OCT = 1,
    DIGIT_HEX = 2
};

static bool isDigitOf(int kind, unsigned char c) {
    if (kind == DIGIT_BIN) return c == '0' || c == '1';
    if (kind == DIGIT_OCT) return c >= '0' && c <= '7';
    return std::isxdigit(c) != 0;
}

static bool isInvalidDigitOf(int kind, unsigned char c) {
    if (!std::isdigit(c) && !((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) {
        return false;
    }
    return !isDigitOf(kind, c);
}

Token* Lexer::lexDigit() {
    const int startIndex = index;
    const int startCol = col;
    if (source[index] != '0') {
        return lexDecimalDigit(startIndex, startCol);
    }

    advanceByte(); // 消费 0
    if (eof()) {
        return new Token(startIndex, row, startCol, TokEnum::NUM_DECIMAL, "0");
    }

    const char c = source[index];
    if (c == 'b' || c == 'B') {
        advanceByte();
        return lexInteger(startIndex, startCol, DIGIT_BIN);
    }
    if (c == 'x' || c == 'X') {
        advanceByte();
        return lexInteger(startIndex, startCol, DIGIT_HEX);
    }
    if (c == '.' || c == 'e' || c == 'E') {
        index--;
        col--;
        return lexDecimalDigit(startIndex, startCol);
    }
    if ((c >= '0' && c <= '7') || c == '_') {
        index--;
        col--;
        return lexInteger(startIndex, startCol, DIGIT_OCT);
    }
    if (c == '8' || c == '9') {
        throw LexerException(index, row, col, source, filePath, "不支持的八进制描述字符");
    }
    return new Token(startIndex, row, startCol, TokEnum::NUM_DECIMAL, "0");
}

Token* Lexer::lexInteger(int startIndex, int startCol, int kind) {
    std::string buff;
    int underscoreCount = 0;
    bool hasDigit = false;
    const char* emptyMsg = "无效的数字";
    const char* badMsg = "不支持的数字描述字符";
    const char* startMsg = "数字不能以下划线开头";
    const char* contMsg = "数字中不能有连续的下划线";
    const char* endMsg = "数字不能以下划线结尾";
    if (kind == DIGIT_BIN) {
        emptyMsg = "无效的二进制";
        badMsg = "不支持的二进制描述字符";
        startMsg = "二进制描述不支持_开始";
        contMsg = "二进制描述不支持连续的_";
        endMsg = "二进制描述不支持_结尾";
    } else if (kind == DIGIT_OCT) {
        emptyMsg = "无效的八进制";
        badMsg = "不支持的八进制描述字符";
        startMsg = "八进制描述不支持_开始";
        contMsg = "八进制描述不支持连续的_";
        endMsg = "八进制描述不支持_结尾";
    } else if (kind == DIGIT_HEX) {
        emptyMsg = "无效的十六进制";
        badMsg = "不支持的十六进制描述字符";
        startMsg = "十六进制描述不支持_开始";
        contMsg = "十六进制描述不支持连续的_";
        endMsg = "十六进制描述不支持_结尾";
    }

    while (!eof()) {
        const unsigned char c = at(index);
        if (isDigitOf(kind, c)) {
            buff += source[index];
            advanceByte();
            hasDigit = true;
            underscoreCount = 0;
            continue;
        }
        if (c == '_') {
            if (!hasDigit) {
                throw LexerException(index, row, col, source, filePath, startMsg);
            }
            if (underscoreCount >= 1) {
                throw LexerException(index, row, col, source, filePath, contMsg);
            }
            underscoreCount++;
            advanceByte();
            continue;
        }
        if (isInvalidDigitOf(kind, c)) {
            throw LexerException(index, row, col, source, filePath, badMsg);
        }
        break;
    }
    if (underscoreCount > 0) {
        throw LexerException(index, row, col, source, filePath, endMsg);
    }
    if (!hasDigit) {
        throw LexerException(index, row, col, source, filePath, emptyMsg);
    }

    TokEnum type = TokEnum::NUM_DECIMAL;
    if (kind == DIGIT_BIN) type = TokEnum::NUM_BINARY;
    else if (kind == DIGIT_OCT) type = TokEnum::NUM_OCTAL;
    else if (kind == DIGIT_HEX) type = TokEnum::NUM_HEX;
    return new Token(startIndex, row, startCol, type, buff);
}

Token* Lexer::lexDecimalDigit(int startIndex, int startCol) {
    std::string buff;
    bool isDouble = false;
    bool hasDigit = false;
    int underscoreCount = 0;

    while (!eof()) {
        const unsigned char c = at(index);
        if (std::isdigit(c)) {
            buff += source[index];
            advanceByte();
            hasDigit = true;
            underscoreCount = 0;
        } else if (c == '_') {
            if (!hasDigit) {
                throw LexerException(index, row, col, source, filePath, "数字不能以下划线开头");
            }
            if (underscoreCount >= 1) {
                throw LexerException(index, row, col, source, filePath, "数字中不能有连续的下划线");
            }
            underscoreCount++;
            advanceByte();
        } else {
            break;
        }
    }
    if (underscoreCount > 0) {
        throw LexerException(index, row, col, source, filePath, "数字不能以下划线结尾");
    }

    if (!eof() && source[index] == '.' &&
        !(index + 1 < static_cast<int>(source.size()) && source[index + 1] == '.')) {
        isDouble = true;
        buff += '.';
        advanceByte();

        bool hasDecimal = false;
        underscoreCount = 0;
        while (!eof()) {
            const unsigned char c = at(index);
            if (std::isdigit(c)) {
                buff += source[index];
                advanceByte();
                hasDecimal = true;
                underscoreCount = 0;
            } else if (c == '_') {
                if (!hasDecimal) {
                    throw LexerException(index, row, col, source, filePath, "小数部分不能以下划线开头");
                }
                if (underscoreCount >= 1) {
                    throw LexerException(index, row, col, source, filePath, "小数部分不能有连续的下划线");
                }
                underscoreCount++;
                advanceByte();
            } else {
                break;
            }
        }
        if (underscoreCount > 0) {
            throw LexerException(index, row, col, source, filePath, "小数部分不能以下划线结尾");
        }
        if (!hasDecimal && !hasDigit) {
            throw LexerException(index, row, col, source, filePath, "无效的小数格式");
        }
    }

    if (!eof() && (source[index] == 'e' || source[index] == 'E')) {
        isDouble = true;
        buff += source[index];
        advanceByte();
        if (!eof() && (source[index] == '+' || source[index] == '-')) {
            buff += source[index];
            advanceByte();
        }

        bool hasExponent = false;
        underscoreCount = 0;
        while (!eof()) {
            const unsigned char c = at(index);
            if (std::isdigit(c)) {
                buff += source[index];
                advanceByte();
                hasExponent = true;
                underscoreCount = 0;
            } else if (c == '_') {
                if (!hasExponent) {
                    throw LexerException(index, row, col, source, filePath, "指数部分不能以下划线开头");
                }
                if (underscoreCount >= 1) {
                    throw LexerException(index, row, col, source, filePath, "指数部分不能有连续的下划线");
                }
                underscoreCount++;
                advanceByte();
            } else {
                break;
            }
        }
        if (underscoreCount > 0) {
            throw LexerException(index, row, col, source, filePath, "指数部分不能以下划线结尾");
        }
        if (!hasExponent) {
            throw LexerException(index, row, col, source, filePath, "指数部分缺少数字");
        }
    }

    if (!hasDigit && buff.empty()) {
        throw LexerException(index, row, col, source, filePath, "无效的数字格式");
    }

    const TokEnum type = isDouble ? TokEnum::NUM_DOUBLE : TokEnum::NUM_DECIMAL;
    return new Token(startIndex, row, startCol, type, buff);
}

static const std::map<std::string, TokEnum> keywords = {
    {"module",    TokEnum::MODULE},
    {"import",    TokEnum::IMPORT},
    {"from",      TokEnum::FROM},
    {"as",        TokEnum::AS},

    {"return",    TokEnum::RETURN},
    {"if",        TokEnum::IF},
    {"else",      TokEnum::ELSE},
    {"for",       TokEnum::FOR},
    {"do",        TokEnum::DO},
    {"while",     TokEnum::WHILE},
    {"switch",    TokEnum::SWITCH},
    {"case",      TokEnum::CASE},
    {"default",   TokEnum::DEFAULT},
    {"continue",  TokEnum::CONTINUE},
    {"break",     TokEnum::BREAK},

    {"char",      TokEnum::type_char},
    {"var", TokEnum::type_var},
    {"is", TokEnum::IS},
    {"null", TokEnum::NULL_VALUE},
    {"wchar",     TokEnum::type_wchar},
    {"bool",      TokEnum::type_bool},
    {"void",      TokEnum::type_void},
    {"int8",      TokEnum::type_int8},
    {"uint8",     TokEnum::type_uint8},
    {"int16",     TokEnum::type_int16},
    {"uint16",    TokEnum::type_uint16},
    {"int",       TokEnum::type_int},
    {"uint",      TokEnum::type_uint},
    {"int64",     TokEnum::type_int64},
    {"uint64",    TokEnum::type_uint64},
    {"float",     TokEnum::type_float},
    {"double",    TokEnum::type_double},
    {"string",    TokEnum::type_string},

    {"enum",      TokEnum::ENUM},
    {"new",       TokEnum::NEW},
    {"class",     TokEnum::CLASS},
    {"public",    TokEnum::PUBLIC},
    {"private",   TokEnum::PRIVATE},
    {"protected", TokEnum::PROTECTED},
    {"static",    TokEnum::STATIC},
    {"const",     TokEnum::CONST},
    {"this",      TokEnum::THIS},
    {"extern",    TokEnum::EXTERN},

    {"try",       TokEnum::TRY},
    {"catch",     TokEnum::CATCH},
    {"throw",     TokEnum::THROW},
    {"defer",     TokEnum::DEFER},
    {"go",        TokEnum::GO},
    {"await",     TokEnum::AWAIT},
    {"atomic",    TokEnum::ATOMIC},
    // true / false 保持为标识符，允许被同名变量遮蔽。
};

Token* Lexer::assertId(Token* t) {
    auto it = keywords.find(t->value);
    if (it != keywords.end()) {
        t->tokenType = it->second;
    }
    return t;
}

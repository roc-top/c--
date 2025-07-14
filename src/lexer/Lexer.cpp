// Lexer.cpp
#include "Lexer.h"
#include "Token.h"
#include <string>
#include "../exception/LexerException.h"
#include <fstream>
#include <cstdint>

/**
 * 构造函数会检测并跳过 UTF-8 BOM 头 (EF BB FF)
 * 注意：不支持 UTF-16/UTF-32 的 BOM
 */
Lexer::Lexer(std::string path){
    std::ifstream ifs(path, std::ios::binary);
    if(!ifs){
        throw std::runtime_error("无法打开源文件: " + path);
    }
    // 读取文件内容
    ifs.seekg(0, std::ios::end);
    size_t size = ifs.tellg();
    ifs.seekg(0, std::ios::beg);
    source.resize(size);
    ifs.read(&source[0], size);
    ifs.close();
    filePath = path;

    // UTF-8 BOM 检测（关键修改）
    if (source.size() >= 3 &&
        static_cast<unsigned char>(source[0]) == 0xEF &&
        static_cast<unsigned char>(source[1]) == 0xBB &&
        static_cast<unsigned char>(source[2]) == 0xBF) {
        index = 3;  // 跳过 BOM 头
    } else {
        index = 0;  // 无 BOM 头
    }

    Token* current = token = next();
    while (true) {
        Token* nextToken = next();
        if (nextToken->tokenType == TokEnum::RESERVED) {
            current->next = nextToken;
            break;
        }
        current->next = nextToken;
        current = current->next;
    }
}

Token* Lexer::nextToken() {
    if(token->tokenType != TokEnum::RESERVED) {
        token = token->next;
    }

    return token;
}
// 获取当前token
Token* Lexer::currentToken() {
    return token;
}
Lexer::~Lexer() {
    Token* current = token;
    while (current) {
        Token* t = current->next;
        delete current;
        current = t;
    }
}

void Lexer::debug() {
    Token* current = token;
    while (current->tokenType != TokEnum::RESERVED) {
        std::cout << current->toString() << std::endl;
        current = current->next;
    }
}

Token* Lexer::next(){
    while (index < source.length()){
        switch (source[index]) {
            case ' ': // 跳过空白符
            case '\t':
            case '\f':{index++; col++; break;}
            case '\n': {
                row++;   col = 1;
                index++; break;
            }
            case '\r':{ // windows CRLF
                if ((index+1) < source.length() && source[index+1] == '\n') {
                    index++;
                }
                row++;   col = 1;
                index++; break;
            }
            case '0': case '1': case '2': case '3': case '4':
            case '5': case '6': case '7': case '8': case '9': {
                return lexDigit();
            }
            // 开始解析符号 很长，很啰嗦 建议直接折叠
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
                return new Token(index++, row, col++, TokEnum::TILDE, "~");
            }
            case '@': {
                return new Token(index++, row, col++, TokEnum::AT, "@");
            }
            case '.': {
                Token* t = new Token(index++, row, col++, TokEnum::DOT, ".");
                if (index < source.length() && source[index] == '.') {
                    int i = index + 1;
                    if (i < source.length() && source[i] == '.') {
                        t->tokenType = TokEnum::DOT_DOT_DOT;
                        t->value = "...";
                        index+=2; col+=2;
                        return t;
                    }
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
                // 预读一个字符，才能判断是不是 < 或者 <=
                if (index < source.length() && source[index] == '<') {
                    t->tokenType = TokEnum::SH_L;
                    t->value = "<<";
                    index++; col++;
                    if (index < source.length() && source[index] == '=') {
                        t->tokenType = TokEnum::SHL_ASS;
                        t->value = "<<=";
                        index++; col++;
                        return t;
                    }
                    return t;
                }
                if (index < source.length() && source[index] == '=') {
                    t->tokenType = TokEnum::LE;
                    t->value = "<=";
                    index++; col++;
                    return t;
                }
                return t;
            }
            case '>': { // > >> >= >>=
                Token* t = new Token(index++, row, col++, TokEnum::GT, ">");
                if (index < source.length() && source[index] == '>') {
                    t->tokenType = TokEnum::SH_R;
                    t->value = ">>";
                    index++; col++;
                    if (index < source.length() && source[index] == '=') {
                        t->tokenType = TokEnum::SHR_ASS;
                        t->value = ">>=";
                        index++; col++;
                        return t;
                    }
                    return t;
                }
                if (index < source.length() && source[index] == '=') {
                    t->tokenType = TokEnum::GE;
                    t->value = ">=";
                    index++; col++;
                    return t;
                }
                return t;
            }
            case '=': { // = == =>
                Token* t = new Token(index++, row, col++, TokEnum::ASSIGN, "=");
                if (index < source.length() && source[index] == '=') {
                    t->tokenType = TokEnum::EQ;
                    t->value = "==";
                    index++; col++;
                    return t;
                }
                if (index < source.length() && source[index] == '>') {
                    t->tokenType = TokEnum::GOSE_TO;
                    t->value = "=>";
                    index++; col++;
                    return t;
                }
                return t;
            }
            case '+': { // + ++ +=
                Token* t = new Token(index++, row, col++, TokEnum::ADD, "+");
                if (index < source.length() && source[index] == '+') {
                    t->tokenType = TokEnum::ADD_ADD;
                    t->value = "++";
                    index++; col++;
                    return t;
                }
                if (index < source.length() && source[index] == '=') {
                    t->tokenType = TokEnum::ADD_ASS;
                    t->value = "+=";
                    index++; col++;
                    return t;
                }
                return t;
            }
            case '-': { // - -- -= ->
                Token* t = new Token(index++, row, col++, TokEnum::MIN, "-");
                if (index < source.length() && source[index] == '-') {
                    t->tokenType = TokEnum::MIN_MIN;
                    t->value = "--";
                    index++; col++;
                    return t;
                }
                if (index < source.length() && source[index] == '=') {
                    t->tokenType = TokEnum::MIN_ASS;
                    t->value = "-=";
                    index++; col++;
                    return t;
                }
                if (index < source.length() && source[index] == '>') {
                    t->tokenType = TokEnum::FIND;
                    t->value = "->";
                    index++; col++;
                    return t;
                }
                return t;
            }
            case '*': { // * *=
                Token* t = new Token(index++, row, col++, TokEnum::MUL, "*");
                if (index < source.length() && source[index] == '=') {
                    t->tokenType = TokEnum::MUL_ASS;
                    t->value = "*=";
                    index++; col++;
                    return t;
                }
                return t;
            }
            case '/': {// 有 / /= 和注释 // /**/
                Token* t = new Token(index++, row, col++, TokEnum::DIV, "/");
                if (index < source.length() && source[index] == '=') {
                    t->tokenType = TokEnum::DIV_ASS;
                    t->value = "/=";
                    index++; col++;
                    return t;
                }
                if (index < source.length() &&source[index] == '/') {
                    // 跳过当前行后面的全部内容。
                    index++; col++;
                    while ((index) < source.length() && !(source[index] == '\r' || source[index] == '\n')) {
                        index++; col++;
                    }
                    // 此时index指向了最后一个换行符，break掉，上面有专门过滤空白符的逻辑。
                    break;
                }
                // 处理/**/注释
                if (index < source.length() && source[index] == '*') {
                    index++; col++;
                    while ((index+1) < source.length() && !(source[index] == '*' && source[index+1] == '/')) {
                        if(source[index] == '\n'){
                            row++; col=0;
                        }
                        index++; col++;
                    }
                    col+=2; index+=2;
                    break;
                }
                return t;
            }
            case '%': { // % %=
                Token* t = new Token(index++, row, col++, TokEnum::MOD, "%");
                if (index < source.length() && source[index] == '=') {
                    t->tokenType = TokEnum::MOD_ASS;
                    t->value = "%=";
                    index++; col++;
                    return t;
                }
                return t;
            }
            case '&': { // & &= &&
                Token* t = new Token(index++, row, col++, TokEnum::AND, "&");
                if (index < source.length() && source[index] == '=') {
                    t->tokenType = TokEnum::AND_ASS;
                    t->value = "&=";
                    index++; col++;
                    return t;
                }
                if (index < source.length() && source[index] == '&') {
                    t->tokenType = TokEnum::AND_AND;
                    t->value = "&&";
                    index++; col++;
                    return t;
                }
                return t;
            }
            case '|': { // |  |=  ||
                Token* t = new Token(index++, row, col++, TokEnum::OR, "|");
                if (index < source.length() && source[index] == '=') {
                    t->tokenType = TokEnum::OR_ASS;
                    t->value = "|=";
                    index++; col++;
                    return t;
                }
                if (index < source.length() && source[index] == '|') {
                    t->tokenType = TokEnum::OR_OR;
                    t->value = "||";
                    index++; col++;
                    return t;
                }
                return t;
            }
            case '^': { // ^ ^=
                Token* t = new Token(index++, row, col++, TokEnum::XOR, "^");
                if (index < source.length() && source[index] == '=') {
                    t->tokenType = TokEnum::XOR_ASS;
                    t->value = "^=";
                    index++; col++;
                    return t;
                }
                return t;
            }
            case '!': { // ! !=
                Token* t = new Token(index++, row, col++, TokEnum::NOT, "!");
                if (index < source.length() && source[index] == '=') {
                    t->tokenType = TokEnum::NOT_EQ;
                    t->value = "!=";
                    index++; col++;
                    return t;
                }
                return t;
            }
            case ':': { // : ::
                Token* t = new Token(index++, row, col++, TokEnum::COLON, ":");
                if (index < source.length() && source[index] == ':') {
                    t->tokenType = TokEnum::FIND_STATIC;
                    t->value = "::";
                    index++; col++;
                    return t;
                }
                return t;
            }
            case '\'' : {
                int startIndex = index++; // 跳过开始的 '
                int startCol = col++;
                std::string v = lexChar();
                if ((index>=source.length()) || (source[index] != '\'')) {
                    throw LexerException(index, row, col, source, filePath, "未正确关闭的字符字面量");
                }
                col++; index++; // 跳过结尾的 '
                Token* t = new Token(startIndex, row, startCol, TokEnum::CHAR, v);
                return t;
            }
            case '"' : {
                return lexStringLiteral();
            }
            default: {
                int startIndex = index;
                int startCol = col;
                std::string buff;
                buff.reserve(128); // 预留128个字符的空间
                while(index < source.length()) {
                    char c = source[index];
                    // 出现了上面规则字符的时候。
                    if (Token::specialChars[c] == 1) {
                        break;
                    }
                    index++; col++;
                    buff += c;
                }
                Token* t = new Token(startIndex, row, startCol, TokEnum::IDENTIFIER, buff);
                return assertId(t);
            }
        }
    }
    return new Token(source.length()-1, row, col++, TokEnum::RESERVED, "");
}

Token* Lexer::lexStringLiteral() {
    std::string value;
    value.reserve(128); // 预留128个字符的空间
    int startIndex = index++; // 跳过开始的双引号
    int startRow = row, startCol = col++;
    while (index < source.length()) {
        if (source[index] == '\n') {
            row++; col=1;
        }
        if (source[index] == '\\') { // 转义字符
            value += lexChar();
            continue;
        }
        if (source[index] == '"') {
            break; // 找到闭合的双引号，退出循环
        }
        value += source[index++];
        col++;
    }
    // 循环结束后，检查字符串是否正确关闭
    if(index >= source.length() || source[index] != '"'){
        throw LexerException(index - 1, row, col, source, filePath, "字符串字面量未正确关闭");
    }
    index++; //跳过结尾的 "
    col++;
    return new Token(startIndex, startRow, startCol, TokEnum::STR_STRING, value);
}

// 辅助函数：将 Unicode 码点转换为 UTF-8
std::string Lexer::unicodeToUTF8(std::uint32_t codePoint) {
    std::string utf8 = "";
    if (codePoint <= 0x7F) { // 1-byte
        utf8 += static_cast<char>(codePoint);
    } else if (codePoint <= 0x7FF) { // 2-byte
        utf8 += static_cast<char>(0xC0 | ((codePoint >> 6) & 0x1F));
        utf8 += static_cast<char>(0x80 | (codePoint & 0x3F));
    } else if (codePoint <= 0xFFFF) { // 3-byte
        if (codePoint >= 0xD800 && codePoint <= 0xDFFF) {
            throw LexerException(index, row, col, source, filePath, "代理对码点不能单独存在");
        }
        utf8 += static_cast<char>(0xE0 | ((codePoint >> 12) & 0x0F));
        utf8 += static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F));
        utf8 += static_cast<char>(0x80 | (codePoint & 0x3F));
    } else if (codePoint <= 0x10FFFF) { // 4-byte
        utf8 += static_cast<char>(0xF0 | ((codePoint >> 18) & 0x07));
        utf8 += static_cast<char>(0x80 | ((codePoint >> 12) & 0x3F));
        utf8 += static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F));
        utf8 += static_cast<char>(0x80 | (codePoint & 0x3F));
    } else {
        throw LexerException(index, row, col, source, filePath, "无效的 Unicode 码点");
    }
    return utf8;
}

std::string Lexer::lexChar() {
    std::string charValue = "";
    if (index >= source.length()) {
        throw LexerException(index-1, row, col-1, source, filePath, "未闭合的转义序列");
    }

    if (source[index] != '\\') {
        if (source[index] == '\'') {
            throw LexerException(index, row, col, source, filePath, "空字符字面量或未闭合的单引号");
        }
        charValue += source[index];
        index++; col++;

        return charValue;
    }
    // 处理转义字符
    index++; col++; // 跳过反斜杠
    char escChar = source[index];
    index++; col++; // 跳过转义标识符

    // 处理八进制转义（格式：\1 \12 \123）
    if (escChar >= '0' && escChar <= '7') {
        std::string octalStr;
        octalStr += escChar;
        // 最多再读取两个额外的八进制数字
        for (int i = 0; i < 2; ++i) {
            if (index < source.length() && (source[index] >= '0' && source[index] <= '7')) {
                octalStr += source[index];
                index++; col++;
            } else {
                break;
            }
        }
        int value = std::stoi(octalStr, 0, 8);
        if (value > 0xFF) {
            throw LexerException(index - octalStr.length(), row, col - octalStr.length(), source, filePath,"八进制值超过 0xFF");
        }
        charValue += static_cast<char>(value);
        return charValue;
    }
    // 十六进制转义（格式：\x1 \x12）
    if(escChar == 'x'){
        std::string hexStr;
        // 最多再读取两个额外的十六进制数字
        for (int i = 0; i < 2; ++i) {
            if (index < source.length() && isxdigit(source[index])) {
                hexStr += source[index];
                index++; col++;
            } else {
                break;
            }
        }
        if(hexStr.empty()){
            throw LexerException(index, row, col, source, filePath,"空的十六进制描述");
        }
        charValue += static_cast<char>(std::stoi(hexStr, 0, 16));
        return charValue;
    }
    // 处理 Unicode 转义
    if (escChar == 'u' || escChar == 'U') {
        int hexDigits = (escChar == 'u') ? 4 : 8;
        std::string hexStr;

        for (int i = 0; i < hexDigits; ++i) {
            if (index >= source.length() || !isxdigit(source[index])) {
                throw LexerException(index, row, col, source, filePath, "需要提供 4/8 位十六进制数字");
            }
            hexStr += source[index];
            index++; col++;
        }

        try {
            std::uint32_t codePoint = std::stoul(hexStr, 0, 16);
            // 码点有效性检查
            if (codePoint > 0x10FFFF || (codePoint >= 0xD800 && codePoint <= 0xDFFF)) {
                throw std::runtime_error("无效的 Unicode 码点");
            }
            auto ttt = unicodeToUTF8(codePoint);
            return ttt;
        } catch (...) {
            throw LexerException(index, row,col - hexStr.length(), source, filePath,"无效的 Unicode 转义序列");
        }
    }

    // 其他转义序列
    switch (escChar) {
        case 'n':  return "\n";
        case 't':  return "\t";
        case 'r':  return "\r";
        case 'b':  return "\b";
        case 'f':  return "\f";
        case '\\': return "\\";
        case '\'': return "\'";
        case '\"': return "\"";
        case 'v':  return "\v";   // 垂直制表符
        case 'a':  return "\a";   // 响铃
        default:
            throw LexerException(index-1, row, col-1, source, filePath,"未知的转义序列: \\" + std::string(1, escChar));
    }
}

Token* Lexer::lexDigit() {
    if (source[index] != '0') {
        return lexDecimalDigit();
    }
    index++;
    if(index >= source.length()){
        return new Token(index-1, row, col, TokEnum::NUM_DECIMAL, "0");
    }
    // 处理进制前缀，0开头的只能是2 8 16进制，
    char c = source[index];
    if (c == 'b' || c == 'B') {
        col+=2;
        return lexBinaryDigit();
    }
    else if (c == 'x' || c == 'X') {
        col+=2;
        return lexHexDigit();
    }
    // 此时只能是八进制或者十进制，
    if (c == '.' || c == 'e' || c == 'E') {
        index--;
        return lexDecimalDigit();
    }
    // 符合八进制规则，
    if(c>='0' && c<='7'){
        index--;
        return lexOctalDigit();
    }
    return new Token(index, row, col, TokEnum::NUM_DECIMAL, "0");
}
Token* Lexer::lexBinaryDigit(){
    std::string buff;

    while (index < source.length()){
        char c = source[index];
        switch(c){
            case '0':
            case '1': {
                col++;
                index++;
                buff += c;
                continue;
            }
            case '2': case '3': case '4': case '5':
            case '6': case '7': case '8': case '9': {
                throw LexerException(index, row, col, source, filePath, "不支持的二进制描述字符");
            }
        }
        break;
    }
    if(source[index] == '_'){
        if(buff.empty()){
            throw LexerException(index, row, col, source, filePath, "二进制描述不支持_开始");
        }
        int _count = 0;
        while (index < source.length()){
            char c = source[index];
            switch(c){
                case '_': {
                    if(_count){
                        throw LexerException(index, row, col, source, filePath, "二进制描述不支持连续的_");
                    }
                    col++;
                    _count++;
                    index++;
                    continue;
                }
                case '0':
                case '1': {
                    col++;
                    _count = 0;
                    index++;
                    buff += c;
                    continue;
                }
                case '2': case '3': case '4': case '5':
                case '6': case '7': case '8': case '9': {
                    throw LexerException(index, row, col, source, filePath, "不支持的二进制描述字符");
                }
            }
            break;
        }
        if(_count){
            throw LexerException(index, row, col, source, filePath, "二进制描述不支持_结尾");
        }
    }
    if(buff.empty()){
        throw LexerException(index, row, col, source, filePath, "无效的二进制");
    }
    return new Token(index, row, col, TokEnum::NUM_BINARY, buff);
}
Token* Lexer::lexOctalDigit(){
    std::string buff;

    while (index < source.length()){
        char c = source[index];
        switch(c){
            case '0': case '1': case '2': case '3':
            case '4': case '5': case '6': case '7': {
                col++;
                buff += source[index++];
                continue;
            }
            case '8': case '9': {
                throw LexerException(index, row, col, source, filePath, "不支持的八进制描述字符");
            }
        }
        break;
    }
    if(source[index] == '_'){
        if(buff.empty()){
            throw LexerException(index, row, col, source, filePath, "八进制描述不支持_开始");
        }
        int _count = 0;
        while (index < source.length()){
            char c = source[index];
            switch(c){
                case '_': {
                    if(_count){
                        throw LexerException(index, row, col, source, filePath, "八进制描述不支持连续的_");
                    }
                    col++;
                    _count++;
                    index++;
                    continue;
                }
                case '0': case '1': case '2': case '3':
                case '4': case '5': case '6': case '7': {
                    col++;
                    _count = 0;
                    index++;
                    buff += c;
                    continue;
                }
                case '8': case '9': {
                    throw LexerException(index, row, col, source, filePath, "不支持的八进制描述字符");
                }
                default: {
                    break;
                }
            }
        }
        if(_count){
            throw LexerException(index, row, col, source, filePath, "八进制描述不支持_结尾");
        }
    }
    if(buff.empty()){
        throw LexerException(index, row, col, source, filePath, "无效的八进制");
    }
    return new Token(index, row, col, TokEnum::NUM_OCTAL, buff);
}
Token* Lexer::lexHexDigit(){
    std::string buff;

    while (index < source.length()){
        char c = source[index];
        if(isxdigit(c)){
            col++;
            index++;
            buff += c;
        } else {
            if((c>'f' && c<'z') || (c>'F' && c<'Z')){
                throw LexerException(index, row, col, source, filePath, "不支持的十六进制描述字符");
            }
            break;
        }
    }
    if(source[index] == '_'){
        if(buff.empty()){
            throw LexerException(index, row, col, source, filePath, "十六进制描述不支持_开始");
        }
        int _count = 0;
        while (index < source.length()){
            char c = source[index];
            if(c == '_'){
                if(_count > 1){
                    throw LexerException(index, row, col, source, filePath, "十六进制描述不支持连续的_");
                }
                col++;
                index++;
                _count++;
                continue;
            }
            if(isxdigit(c)){
                col++;
                index++;
                _count = 0;
                buff += c;
            } else {
                if((c>'f' && c<'z') || (c>'F' && c<'Z')){
                    throw LexerException(index, row, col, source, filePath, "不支持的十六进制描述字符");
                }
                break;
            }
        }
        if(_count){
            throw LexerException(index, row, col, source, filePath, "十六进制描述不支持_结尾");
        }
    }
    if(buff.empty()){
        throw LexerException(index, row, col, source, filePath, "无效的十六进制");
    }
    return new Token(index, row, col, TokEnum::NUM_HEX, buff);
}
Token* Lexer::lexDecimalDigit(){
    std::string buff;
    bool is_double = false;
    bool has_digit = false;
    int underscore_count = 0;

    // 处理整数部分
    while (index < source.length()) {
        char c = source[index];
        if (isdigit(c)) {
            buff += c;
            index++;
            col++;
            has_digit = true;
            underscore_count = 0;
        } else if (c == '_') {
            if (!has_digit) {
                throw LexerException(index, row, col, source, filePath, "数字不能以下划线开头");
            }
            if (underscore_count >= 1) {
                throw LexerException(index, row, col, source, filePath, "数字中不能有连续的下划线");
            }
            underscore_count++;
            index++; // 跳过下划线
        } else {
            break;
        }
    }

    // 检查整数部分是否以下划线结尾
    if (underscore_count > 0) {
        throw LexerException(index, row, col, source, filePath, "数字不能以下划线结尾");
    }

    // 处理小数点
    if (index < source.length() && source[index] == '.') {
        is_double = true;
        buff += '.';
        index++;
        col++;

        bool has_decimal = false;
        underscore_count = 0;

        // 处理小数部分
        while (index < source.length()) {
            char c = source[index];
            if (isdigit(c)) {
                buff += c;
                index++;
                col++;
                has_decimal = true;
                underscore_count = 0;
            } else if (c == '_') {
                if (!has_decimal) {
                    throw LexerException(index, row, col, source, filePath, "小数部分不能以下划线开头");
                }
                if (underscore_count >= 1) {
                    throw LexerException(index, row, col, source, filePath, "小数部分不能有连续的下划线");
                }
                underscore_count++;
                index++;
            } else {
                break;
            }
        }

        // 检查小数部分结尾的下划线
        if (underscore_count > 0) {
            throw LexerException(index, row, col, source, filePath, "小数部分不能以下划线结尾");
        }

        // 小数点后没有数字且整数部分无数字（如 ".", "._123"）
        if (!has_decimal && !has_digit) {
            throw LexerException(index, row, col, source, filePath, "无效的小数格式");
        }
    }

    // 处理指数部分（e/E）
    if (index < source.length() && (source[index] == 'e' || source[index] == 'E')) {
        is_double = true;
        buff += source[index];
        index++;
        col++;

        // 处理指数符号
        if (index < source.length() && (source[index] == '+' || source[index] == '-')) {
            buff += source[index];
            index++;
            col++;
        }

        bool has_exponent = false;
        underscore_count = 0;

        // 处理指数数字
        while (index < source.length()) {
            char c = source[index];
            if (isdigit(c)) {
                buff += c;
                index++;
                col++;
                has_exponent = true;
                underscore_count = 0;
            } else if (c == '_') {
                if (!has_exponent) {
                    throw LexerException(index, row, col, source, filePath, "指数部分不能以下划线开头");
                }
                if (underscore_count >= 1) {
                    throw LexerException(index, row, col, source, filePath, "指数部分不能有连续的下划线");
                }
                underscore_count++;
                index++;
            } else {
                break;
            }
        }

        // 检查指数部分结尾的下划线
        if (underscore_count > 0) {
            throw LexerException(index, row, col, source, filePath, "指数部分不能以下划线结尾");
        }

        // 指数部分必须有数字
        if (!has_exponent) {
            throw LexerException(index, row, col, source, filePath, "指数部分缺少数字");
        }
    }

    // 检查是否有有效数字（如输入为全下划线）
    if (!has_digit && buff.empty()) {
        throw LexerException(index, row, col, source, filePath, "无效的数字格式");
    }

    // 确定 Token 类型
    TokEnum type = is_double ? TokEnum::NUM_DOUBLE : TokEnum::NUM_DECIMAL;
    return new Token(index, row, col, type, buff);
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

    {"try",       TokEnum::TRY},
    {"catch",     TokEnum::CATCH},
    {"throw",     TokEnum::THROW},
    {"throws",    TokEnum::THROW},
};


Token* Lexer::assertId(Token* t){
    auto it = keywords.find(t->value);

    if (it != keywords.end()){
        t->tokenType = it->second;
    }
    return t;
}
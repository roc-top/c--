#ifndef exception__Tips_h
#define exception__Tips_h
#include <string>

class Lexer;
class Token;

// 文本里的码点数。UTF-8 续字节（10xxxxxx）不占一列。
inline std::size_t columnCount(const std::string& text) {
    std::size_t cols = 0;
    for (unsigned char c : text) {
        if ((c & 0xC0) != 0x80) ++cols;
    }
    return cols;
}

// 第 col 个码点在 text 里的字节偏移。越界时返回 text.size()。
// 截断必须落在字符边界上：按字节 substr 会切出半个汉字，输出不是合法 UTF-8。
inline std::size_t byteOffsetOfColumn(const std::string& text, std::size_t col) {
    std::size_t i = 0;
    for (std::size_t c = 0; c < col && i < text.size(); ++c) {
        ++i;   // 跳过当前字符的首字节
        while (i < text.size() &&
               (static_cast<unsigned char>(text[i]) & 0xC0) == 0x80)
            ++i;   // 再跳过它的续字节
    }
    return i;
}

// 出错那一行太长时，只留记号附近的一段。短内容原样保留。
//
// 列一律按码点算：`caret` 是码点列（诊断渲染时就是这么生成的），所以
// 这里的截断、补白、比较都得用码点，不能用字节长度 —— 一行中文按字节算
// 会偏 3 倍，substr 还可能切在字符中间产出非法 UTF-8。
inline void fitDiagnosticLine(std::string& shown, std::string& caret) {
    if (shown.size() <= 240) return;
    std::size_t nl = shown.rfind('\n');
    std::size_t lineStart = nl == std::string::npos ? 0 : nl + 1;
    std::string line = shown.substr(lineStart);
    if (line.size() <= 200 && shown.size() <= 400) return;

    const std::size_t totalCols = columnCount(line);
    std::size_t col = caret.size();
    if (col > totalCols) col = totalCols;
    std::size_t from = col > 60 ? col - 60 : 0;
    std::size_t to = col + 80 < totalCols ? col + 80 : totalCols;

    const std::size_t fromByte = byteOffsetOfColumn(line, from);
    const std::size_t toByte = byteOffsetOfColumn(line, to);
    std::string slice = line.substr(fromByte, toByte - fromByte);
    std::string mark(col - from, ' ');
    if (from > 0) {
        slice = "..." + slice;
        mark = "   " + mark;
    }
    if (to < totalCols) slice += "...";
    shown = slice;
    caret = mark;
}

class Tips{
private:
    Tips(){}
    static int print(Lexer* lexer, Token* token, std::string message, char level);
public:
    static int error(Lexer* lexer, Token* token, std::string message){
        return Tips::print(lexer, token, message, 3);
    }
    static int waring(Lexer* lexer, Token* token, std::string message){
        return Tips::print(lexer, token, message, 2);
    }
    static int remind(Lexer* lexer, Token* token, std::string message){
        return Tips::print(lexer, token, message, 1);
    }
};

#endif // 结束条件编译：exception__Tips_h。

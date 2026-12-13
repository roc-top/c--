// LexerException.h：词法错误。
// 构造只记录位置和消息，不产生 I/O；由 main 统一打印。
#ifndef exception__LexException_h
#define exception__LexException_h
#include <exception>
#include <string>
#include "Diagnostic.h"
#include "Tips.h"

class LexerException : public std::exception {
private:
    std::string message;
    diagnostic::Report report_;

public:
    LexerException(int offset, int row, int col, const std::string& source, const std::string& filePath,
                   std::string text)
            : message(std::move(text)) {
        // 词法器抛错时还没走到 position()，这里用已知的行列和偏移切出错行。
        report_.file = filePath;
        report_.line = row;
        report_.column = col;
        report_.message = message;
        report_.fatal = true;
        const int limit = static_cast<int>(source.size());
        const int at = offset > limit ? limit : (offset < 0 ? 0 : offset);
        int begin = at;
        while (begin > 0 && source[begin - 1] != '\n' && source[begin - 1] != '\r') --begin;
        int end = at;
        while (end < limit && source[end] != '\n' && source[end] != '\r') ++end;
        report_.snippet = source.substr(static_cast<size_t>(begin), static_cast<size_t>(end - begin));
        // 插入符按**码点**补空格，与 Lexer 的 col、diagnostic 的 caret 口径一致。
        // 按字节补会让中文行上的插入符偏两三倍（一个汉字 3 字节但只占 1 列）。
        report_.caret.clear();
        for (int i = begin; i < at; ++i) {
            if ((static_cast<unsigned char>(source[i]) & 0xC0) != 0x80) report_.caret += ' ';
        }
        fitDiagnosticLine(report_.snippet, report_.caret);
    }

    virtual const char* what() const noexcept override {
        return message.c_str();
    }
    const diagnostic::Report& report() const { return report_; }
};

#endif // 结束条件编译：exception__LexException_h。

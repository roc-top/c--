// ParseException.h：语法与语义错误。
// 构造只记录位置和消息，不产生 I/O；由 main 统一打印。
#ifndef exception__ParseException_h
#define exception__ParseException_h
#include <exception>
#include <string>
#include "Diagnostic.h"
#include "Tips.h"
#include "../lexer/Token.h"

class Lexer;

class ParseException : public std::exception {
private:
    std::string message;
    diagnostic::Report report_;

public:
    ParseException(Lexer* lexer, Token* token, std::string text)
            : message(text), report_(diagnostic::make(lexer, token, message)) {}
    ParseException(Lexer* lexer, Loc loc, std::string text)
            : message(std::move(text)) {
        Token t = loc.token();
        report_ = diagnostic::make(lexer, loc ? &t : nullptr, message);
    }

    virtual const char* what() const noexcept override {
        return message.c_str();
    }
    const diagnostic::Report& report() const { return report_; }
};

// 错误已经在别处打印过（语义分析逐条恢复时会就地输出），
// 只用来把「本次编译失败」传到 main，避免重复打印同一段诊断。
class ReportedError : public std::exception {
public:
    const char* what() const noexcept override { return "诊断已输出"; }
};

#endif // 结束条件编译：exception__ParseException_h。

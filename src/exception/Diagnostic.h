// Diagnostic.h：把报错信息渲染成文本，与是否立即输出解耦。
// 异常只携带位置和消息；打印由 main 统一负责（写 stderr，按 TTY 决定颜色）。
#ifndef exception__Diagnostic_h
#define exception__Diagnostic_h
#include <string>

class Lexer;
class Token;

namespace diagnostic {

// 一条诊断。render() 返回完整的多行文本（含源码片段与 ^~~~ 标记）。
struct Report {
    // 没有可用位置时 file 为空，渲染退化成一行消息。
    std::string file;
    int line = 0;
    int column = 0;
    std::string snippet;    // 出错那一行（过长时截取记号附近）
    std::string caret;      // 与 snippet 对应的空白，末尾跟 ^~~~~
    std::string message;
    bool fatal = true;

    std::string render() const;
};

// 由词法器位置构造一条报告。token 为空时只保留消息。
Report make(Lexer* lexer, Token* token, std::string message, bool fatal = true);

// 输出到 stderr。color 为 false 时不带 ANSI 转义。
void emit(const Report& report, bool color);

// 终端是否支持 ANSI 颜色（Windows 下同时尝试开启 VT 处理）。
bool colorSupported();

} // namespace diagnostic

#endif // 结束条件编译：exception__Diagnostic_h。

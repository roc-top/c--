// Diagnostic.cpp：诊断信息的渲染与输出。
#include "Diagnostic.h"
#include "Tips.h"
#include "../lexer/Lexer.h"
#include "../lexer/Token.h"
#include <cstdio>
#include <cstdlib>

#ifdef _WIN32
#include <io.h>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace diagnostic {
namespace {

// 从 source 里切出 index 所在的那一行，并给 caret 留出对应位置的空白。
//
// 扫描距离必须封顶。单行可以非常长（生成代码、压缩成一行的源），原来的
// 实现从 index 一路回看到文件开头，于是每条诊断都是 O(文件大小)：
// 5000 条「未使用变量」警告配一行 50 KB 的源码，实测要 20 秒以上。
constexpr int kScanLimit = 4096;

void extractSnippet(const std::string& source, int index, std::string& shown, std::string& caret) {
    shown.clear();
    caret.clear();
    const int limit = static_cast<int>(source.size());
    if (index > limit) index = limit;
    if (index < 0) index = 0;
    const char* const s = source.data();

    // 回看最多 3 个换行（给上下文），总距离不超过 kScanLimit。
    int start = index;
    int newlines = 0;
    const int leftBound = index > kScanLimit ? index - kScanLimit : 0;
    while (start > leftBound) {
        const char c = s[start - 1];
        if (c == '\n' || c == '\r') {
            if (++newlines == 3) break;
        }
        --start;
    }
    // 撞到上限时说明这一行比 kScanLimit 还长，左边要写省略号。
    const bool headCut =
        start == leftBound && start > 0 && s[start - 1] != '\n' && s[start - 1] != '\r';

    // 当前行的行首，caret 只对齐当前行内的部分。
    int lineStart = index;
    while (lineStart > start && s[lineStart - 1] != '\n' && s[lineStart - 1] != '\r')
        --lineStart;

    // 前看到当前行尾，同样封顶。
    int end = index;
    const int rightBound = index + kScanLimit < limit ? index + kScanLimit : limit;
    while (end < rightBound && s[end] != '\n' && s[end] != '\r') ++end;
    const bool tailCut = end == rightBound && end < limit;

    if (headCut) {
        shown += "...";
        caret += "   ";   // 省略号占 3 列，caret 一起让位
    }
    // 插入符按「显示列」对齐，不是字节数：中文一行里一个字符占 3 字节，
    // 用字节差会让 caret 偏出去两三倍。UTF-8 续字节（10xxxxxx）不占新列。
    size_t columns = 0;
    for (int i = lineStart; i < index; ++i) {
        if ((static_cast<unsigned char>(s[i]) & 0xC0) != 0x80) ++columns;
    }
    caret.append(columns, ' ');
    shown.append(s + start, static_cast<size_t>(end - start));
    if (tailCut) shown += "...";
    fitDiagnosticLine(shown, caret);
}

} // 结束匿名命名空间

Report make(Lexer* lexer, Token* token, std::string message, bool fatal) {
    Report report;
    report.message = std::move(message);
    report.fatal = fatal;
    if (!lexer) return report;
    report.file = lexer->filePath;
    if (!token) return report;
    lexer->position(token, report.line, report.column);
    extractSnippet(lexer->source, static_cast<int>(lexer->offsetOf(token)), report.snippet, report.caret);
    return report;
}

std::string Report::render() const {
    if (file.empty()) {
        return std::string(fatal ? "[致命错误]: " : "[警告]: ") + message + "\n";
    }
    if (snippet.empty()) {
        return file + " [" + std::to_string(line) + ":" + std::to_string(column) + "]\n" +
               std::string(fatal ? "[致命错误]: " : "[警告]: ") + message + "\n";
    }
    return file + " [" + std::to_string(line) + ":" + std::to_string(column) + "]\n" +
           snippet + "\n" +
           caret + "^~~~~ " + (fatal ? "[致命错误]: " : "[警告]: ") + message + "\n";
}

namespace {

// 真正去问一次终端。只在 colorSupported() 的静态初始化里调用一次。
bool detectColorSupport() {
#ifdef _WIN32
    // Windows 10+ 需要显式打开 VT 处理，否则 ANSI 转义会原样显示。
    HANDLE out = GetStdHandle(STD_ERROR_HANDLE);
    if (out == INVALID_HANDLE_VALUE) return false;
    if (!_isatty(_fileno(stderr))) return false;
    DWORD mode = 0;
    if (!GetConsoleMode(out, &mode)) return false;
    if (mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING) return true;
    return SetConsoleMode(out, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING) != 0;
#else
    return isatty(fileno(stderr)) != 0;
#endif
}

} // 结束匿名命名空间

bool colorSupported() {
    // 每条诊断都调一次，而结果是进程级常量（stderr 是不是终端不会变）。
    // Windows 上原来还要每次开两次句柄 + 一次 GetConsoleMode syscall，
    // 上千条诊断时这笔开销是白付的。
    static const bool cached = detectColorSupport();
    return cached;
}

void emit(const Report& report, bool color) {
    // 文本只由 render() 生成，这里只负责着色，避免两处格式各自演化。
    const char* head = color ? (report.fatal ? "\033[1;31m" : "\033[1;35m") : "";
    const char* reset = color ? "\033[0m" : "";
    const std::string text = report.render();
    if (color) {
        // 把整段包上颜色：头部行与 caret 行一起变色，末行不留转义。
        const std::string painted = std::string(head) + text;
        std::fwrite(painted.data(), 1, painted.size(), stderr);
        std::fputs(reset, stderr);
    } else {
        std::fwrite(text.data(), 1, text.size(), stderr);
    }
    std::fflush(stderr);
}

} // 结束命名空间 diagnostic

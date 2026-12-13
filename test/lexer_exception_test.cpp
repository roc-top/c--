// 词法器构造失败不能留下源文件槽位。
//
// 场景：源文件第一个记号就是非法 UTF-8。Lexer 构造函数抛异常时析构函数
// 不会运行；若不就地注销，源文件表里会留下指向已释放对象的槽位，后续
// 记号定位读到它（use-after-free），槽位本身也永久泄漏。
//
// 可观测结果：下一次成功构造的 Lexer 复用被释放的槽位（fileId == 1），
// 而不是排在泄漏槽位之后拿到 2。
#include "../src/lexer/Lexer.h"
#include "../src/exception/LexerException.h"

#include <cstdio>
#include <exception>
#include <string>

static int failures = 0;

static void expect(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++failures;
}

int main() {
    bool threw = false;
    try {
        const std::string badSource(1, static_cast<char>(0xFF));
        Lexer bad(badSource, "bad.c--");
    } catch (const LexerException&) {
        threw = true;
    } catch (const std::exception& e) {
        std::printf("FAIL 构造失败抛出了非词法异常: %s\n", e.what());
        return 1;
    }
    expect(threw, "invalid UTF-8 rejected during construction");

    // 失败构造不应占位：第一个成功构造的文件拿到 1 号槽位。
    Lexer good(std::string("int x;\n"), "good.c--");
    expect(good.fileId == 1, "failed construction released its file slot");
    expect(good.owns(good.token), "new lexer owns its first token");

    return failures ? 1 : 0;
}

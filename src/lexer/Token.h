// Token.h：词法单元。
// 一个记号 16 字节：文本指向源码或一块不再搬迁的缓冲区，不自己持有字符串。
// 标点和关键字的种类已经说明是什么；标识符和字面量用 text/length 切出拼写。
// 下一个记号通常就是数组里的后一个（skip == 1）。模块别名折叠时把 skip 加大，跳过点和成员。
#ifndef lexer__Token_h
#define lexer__Token_h
#include <cassert>
#include <cstdint>
#include <cstring>
#include <string>
#include <sstream>
#include "TokEnum.h"

// 记号上的一段文本。比较不分配内存；需要 std::string 时再转。
struct Text {
    const char* p = "";
    uint32_t n = 0;

    bool empty() const { return n == 0; }
    uint32_t size() const { return n; }
    char operator[](uint32_t i) const { return p[i]; }
    const char* data() const { return p ? p : ""; }
    std::string str() const { return std::string(data(), n); }
    operator std::string() const { return str(); }

    bool operator==(const char* s) const {
        if (!s) return n == 0;
        const uint32_t m = static_cast<uint32_t>(std::strlen(s));
        return m == n && (n == 0 || std::memcmp(data(), s, n) == 0);
    }
    bool operator==(const std::string& s) const {
        return s.size() == n && (n == 0 || std::memcmp(data(), s.data(), n) == 0);
    }
    bool operator==(const Text& o) const {
        return n == o.n && (n == 0 || std::memcmp(data(), o.data(), n) == 0);
    }
    bool operator!=(const char* s) const { return !(*this == s); }
    bool operator!=(const std::string& s) const { return !(*this == s); }
    bool operator!=(const Text& o) const { return !(*this == o); }
};

inline std::ostream& operator<<(std::ostream& os, const Text& t) {
    return os.write(t.data(), static_cast<std::streamsize>(t.n));
}

inline bool operator==(const char* s, const Text& t) { return t == s; }
inline bool operator==(const std::string& s, const Text& t) { return t == s; }
inline bool operator!=(const char* s, const Text& t) { return !(t == s); }
inline bool operator!=(const std::string& s, const Text& t) { return !(t == s); }
inline std::string operator+(const Text& a, const Text& b) { return a.str() + b.str(); }
inline std::string operator+(const Text& a, const std::string& b) { return a.str() + b; }
inline std::string operator+(const std::string& a, const Text& b) { return a + b.str(); }
inline std::string operator+(const Text& a, const char* b) { return a.str() + (b ? b : ""); }
inline std::string operator+(const char* a, const Text& b) { return std::string(a ? a : "") + b.str(); }

class Token {
public:
    // 指向 Lexer::source，或 Lexer 持有的稳定副本（转义后的字符串、折叠后的名字）。
    const char* text = "";
    uint32_t length = 0;
    // 距下一个记号的步数。0 表示没有下一个。文件里的记号排成数组，步数 1 就是后一个。
    uint16_t skip = 0;
    TokEnum tokenType = TokEnum::RESERVED;

    Token() = default;
    Token(const char* lit, TokEnum kind)
            : text(lit ? lit : ""), length(lit ? static_cast<uint32_t>(std::strlen(lit)) : 0), tokenType(kind) {}
    Token(const char* p, uint32_t n, TokEnum kind)
            : text(p ? p : ""), length(n), tokenType(kind) {}

    Text spell() const { return Text{text ? text : "", length}; }
    // 换成一段已经稳定的文本（字符串字面量，或 Lexer::keep 的副本）。
    void retarget(const char* p, uint32_t n) {
        text = p ? p : "";
        length = n;
    }
    Token* next() const { return skip ? const_cast<Token*>(this) + skip : nullptr; }
    // to 必须和 this 在同一块记号数组里，并且在 this 之后。
    void jump(Token* to) {
        assert(!to || (to >= this && to - this <= 0xFFFF));
        skip = to ? static_cast<uint16_t>(to - this) : 0;
    }

    static int precOf[512];
    static unsigned char assignOf[512];

    static void setBinOpPrecedence();
    static int getPrecedence(Token* token) {
        unsigned v = static_cast<unsigned>(token->tokenType);
        return v < 512 ? precOf[v] : 0;
    }
    static int getAssignment(Token* token) {
        unsigned v = token ? static_cast<unsigned>(token->tokenType) : 0;
        return v < 512 ? assignOf[v] : 0;
    }
    static int getAssignment(TokEnum kind) {
        unsigned v = static_cast<unsigned>(kind);
        return v < 512 ? assignOf[v] : 0;
    }
    std::string toString() const {
        std::ostringstream oss;
        oss << "Token: {tokenType=" << tokenName(tokenType)
            << ", value=\"" << spell().str() << "\"}";
        return oss.str();
    }
};

static_assert(sizeof(Token) == 16, "Token 应是 16 字节");

// 语法节点上留下的位置。只有拼写和种类，不再单独占一个 Token 对象。
// 报错时再在栈上拼出一个 Token，用完即弃。
struct Loc {
    const char* text = "";
    uint32_t length = 0;
    uint16_t kind = 0;

    Loc() = default;
    Loc(const Token* t)
            : text(t && t->text ? t->text : ""),
              length(t ? t->length : 0),
              kind(t ? static_cast<uint16_t>(t->tokenType) : 0) {}
    Loc(const char* p, uint32_t n, uint16_t k) : text(p ? p : ""), length(n), kind(k) {}

    Text spell() const { return Text{text ? text : "", length}; }
    TokEnum tokenType() const { return static_cast<TokEnum>(kind); }
    explicit operator bool() const { return kind != 0; }
    Token token() const { return Token(text ? text : "", length, tokenType()); }
};

#endif

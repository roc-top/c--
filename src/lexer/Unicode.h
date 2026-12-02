// Unicode.h：Unicode 字符范围表（用于判断标识符字符）
// UTF-8 解码、标识符字符判定。列号按源码字节计，不按显示宽度。
#ifndef lexer__Unicode_h
#define lexer__Unicode_h

#include <cstdint>
#include <string>

struct Utf8Char {
    std::uint32_t cp = 0;
    int size = 0; // 0 表示非法序列
};

inline bool isUnicodeScalar(std::uint32_t cp) {
    return cp <= 0x10FFFF && !(cp >= 0xD800 && cp <= 0xDFFF);
}

// 汉字基本区、扩展区、兼容区，以及表意数字 〇 (U+3007)。
inline bool isCjkIdent(std::uint32_t cp) {
    if (cp == 0x3007) return true;
    if (cp >= 0x3400 && cp <= 0x4DBF) return true;   // 扩展 A 区
    if (cp >= 0x4E00 && cp <= 0x9FFF) return true;   // 基本统一表意文字区
    if (cp >= 0xF900 && cp <= 0xFAFF) return true;   // 兼容表意文字区
    if (cp >= 0x20000 && cp <= 0x2A6DF) return true; // 扩展 B 区
    if (cp >= 0x2A700 && cp <= 0x2B73F) return true; // 扩展 C 区
    if (cp >= 0x2B740 && cp <= 0x2B81F) return true; // 扩展 D 区
    if (cp >= 0x2B820 && cp <= 0x2CEAF) return true; // 扩展 E 区
    if (cp >= 0x2CEB0 && cp <= 0x2EBEF) return true; // 扩展 F 区
    if (cp >= 0x2EBF0 && cp <= 0x2EE5F) return true; // 扩展 I 区
    if (cp >= 0x30000 && cp <= 0x3134F) return true; // 扩展 G 区
    if (cp >= 0x31350 && cp <= 0x323AF) return true; // 扩展 H 区
    return false;
}

// 希腊字母(含带重音的)，用于 `PI as π` 这类改名。
inline bool isGreekIdent(std::uint32_t cp) {
    if (cp == 0x386 || cp == 0x38C) return true;
    if (cp >= 0x388 && cp <= 0x38A) return true;
    if (cp >= 0x38E && cp <= 0x3A1) return true;
    return cp >= 0x3A3 && cp <= 0x3CE;
}

inline bool isAsciiIdentStart(std::uint32_t cp) {
    return (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z') || cp == '_';
}

inline bool isAsciiDigit(std::uint32_t cp) {
    return cp >= '0' && cp <= '9';
}

inline bool isIdentStart(std::uint32_t cp) {
    return isAsciiIdentStart(cp) || isCjkIdent(cp) || isGreekIdent(cp);
}

inline bool isIdentContinue(std::uint32_t cp) {
    return isIdentStart(cp) || isAsciiDigit(cp);
}

inline Utf8Char decodeUtf8(const std::string& s, int index) {
    Utf8Char out;
    if (index < 0 || static_cast<size_t>(index) >= s.length()) {
        return out;
    }
    const auto* p = reinterpret_cast<const unsigned char*>(&s[index]);
    const int remaining = static_cast<int>(s.length()) - index;
    const unsigned char b0 = p[0];

    if (b0 <= 0x7F) {
        out.cp = b0;
        out.size = 1;
        return out;
    }
    if ((b0 & 0xE0) == 0xC0) {
        if (remaining < 2 || (p[1] & 0xC0) != 0x80) return out;
        std::uint32_t cp = ((b0 & 0x1F) << 6) | (p[1] & 0x3F);
        if (cp < 0x80) return out; // 过长编码
        out.cp = cp;
        out.size = 2;
        return out;
    }
    if ((b0 & 0xF0) == 0xE0) {
        if (remaining < 3 || (p[1] & 0xC0) != 0x80 || (p[2] & 0xC0) != 0x80) return out;
        std::uint32_t cp = ((b0 & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F);
        if (cp < 0x800) return out;
        if (!isUnicodeScalar(cp)) return out;
        out.cp = cp;
        out.size = 3;
        return out;
    }
    if ((b0 & 0xF8) == 0xF0) {
        if (remaining < 4 || (p[1] & 0xC0) != 0x80 || (p[2] & 0xC0) != 0x80 || (p[3] & 0xC0) != 0x80) {
            return out;
        }
        std::uint32_t cp = ((b0 & 0x07) << 18) | ((p[1] & 0x3F) << 12) | ((p[2] & 0x3F) << 6) | (p[3] & 0x3F);
        if (cp < 0x10000 || cp > 0x10FFFF) return out;
        out.cp = cp;
        out.size = 4;
        return out;
    }
    return out;
}

inline std::string encodeUtf8(std::uint32_t cp) {
    std::string utf8;
    if (cp <= 0x7F) {
        utf8 += static_cast<char>(cp);
    } else if (cp <= 0x7FF) {
        utf8 += static_cast<char>(0xC0 | (cp >> 6));
        utf8 += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp <= 0xFFFF) {
        utf8 += static_cast<char>(0xE0 | (cp >> 12));
        utf8 += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        utf8 += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        utf8 += static_cast<char>(0xF0 | (cp >> 18));
        utf8 += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        utf8 += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        utf8 += static_cast<char>(0x80 | (cp & 0x3F));
    }
    return utf8;
}

#endif // 结束条件编译：lexer__Unicode_h。

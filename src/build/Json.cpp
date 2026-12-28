#include "Json.h"

#include <cstdio>
#include <stdexcept>

namespace build {

const JsonValue* JsonValue::find(const std::string& key) const {
    for (const auto& member : members) {
        if (member.first == key) return &member.second;
    }
    return nullptr;
}

namespace {

class Parser {
public:
    explicit Parser(const std::string& text) : text_(text) {}

    JsonValue parseDocument() {
        skipSpace();
        JsonValue value = parseValue();
        skipSpace();
        if (pos_ != text_.size()) fail("JSON 末尾有多余内容");
        return value;
    }

private:
    const std::string& text_;
    size_t pos_ = 0;
    size_t depth_ = 0;
    static constexpr size_t kMaxDepth = 256;

    [[noreturn]] void fail(const std::string& what) const {
        int line = 1, col = 1;
        for (size_t i = 0; i < pos_ && i < text_.size(); ++i) {
            if (text_[i] == '\n') { line++; col = 1; } else { col++; }
        }
        throw std::runtime_error("JSON 错误 (" + std::to_string(line) + ":" + std::to_string(col) + "): " + what);
    }

    void skipSpace() {
        while (pos_ < text_.size()) {
            char c = text_[pos_];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') pos_++;
            else break;
        }
    }

    bool consumeWord(const char* word) {
        size_t n = std::char_traits<char>::length(word);
        if (text_.compare(pos_, n, word) == 0) {
            pos_ += n;
            return true;
        }
        return false;
    }

    JsonValue parseValue() {
        if (depth_ >= kMaxDepth)
            fail("JSON 嵌套层数超过上限 " + std::to_string(kMaxDepth));
        struct DepthGuard {
            size_t& depth;
            explicit DepthGuard(size_t& d) : depth(d) { ++depth; }
            ~DepthGuard() { --depth; }
        } guard(depth_);
        if (pos_ >= text_.size()) fail("意外的文件结束");
        char c = text_[pos_];
        JsonValue v;
        if (c == '{') return parseObject();
        if (c == '[') return parseArray();
        if (c == '"') {
            v.kind = JsonValue::Kind::String;
            v.text = parseString();
            return v;
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            v.kind = JsonValue::Kind::Number;
            v.text = parseNumber();
            return v;
        }
        if (consumeWord("true")) { v.kind = JsonValue::Kind::Bool; v.boolValue = true; return v; }
        if (consumeWord("false")) { v.kind = JsonValue::Kind::Bool; v.boolValue = false; return v; }
        if (consumeWord("null")) { v.kind = JsonValue::Kind::Null; return v; }
        fail("无法识别的内容");
    }

    JsonValue parseObject() {
        JsonValue v;
        v.kind = JsonValue::Kind::Object;
        pos_++;  // {
        skipSpace();
        if (pos_ < text_.size() && text_[pos_] == '}') {
            pos_++;
            return v;
        }
        for (;;) {
            skipSpace();
            if (pos_ >= text_.size() || text_[pos_] != '"') fail("对象的键必须是字符串");
            std::string key = parseString();
            for (const auto& member : v.members) {
                if (member.first == key) fail("重复的键 \"" + key + "\"");
            }
            skipSpace();
            if (pos_ >= text_.size() || text_[pos_] != ':') fail("键之后需要 ':'");
            pos_++;
            skipSpace();
            JsonValue value = parseValue();
            v.members.emplace_back(key, std::move(value));
            skipSpace();
            if (pos_ >= text_.size()) fail("对象未闭合");
            if (text_[pos_] == ',') { pos_++; continue; }
            if (text_[pos_] == '}') { pos_++; return v; }
            fail("对象中需要 ',' 或 '}'");
        }
    }

    JsonValue parseArray() {
        JsonValue v;
        v.kind = JsonValue::Kind::Array;
        pos_++;  // [
        skipSpace();
        if (pos_ < text_.size() && text_[pos_] == ']') {
            pos_++;
            return v;
        }
        for (;;) {
            skipSpace();
            v.items.push_back(parseValue());
            skipSpace();
            if (pos_ >= text_.size()) fail("数组未闭合");
            if (text_[pos_] == ',') { pos_++; continue; }
            if (text_[pos_] == ']') { pos_++; return v; }
            fail("数组中需要 ',' 或 ']'");
        }
    }

    static void appendUtf8(std::string& out, unsigned cp) {
        if (cp < 0x80) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }

    unsigned parseHex4() {
        if (pos_ + 4 > text_.size()) fail("\\u 之后需要四位十六进制数字");
        unsigned value = 0;
        for (int i = 0; i < 4; ++i) {
            char c = text_[pos_++];
            value <<= 4;
            if (c >= '0' && c <= '9') value |= static_cast<unsigned>(c - '0');
            else if (c >= 'a' && c <= 'f') value |= static_cast<unsigned>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') value |= static_cast<unsigned>(c - 'A' + 10);
            else fail("\\u 之后需要四位十六进制数字");
        }
        return value;
    }

    std::string parseString() {
        pos_++;  // "
        std::string out;
        for (;;) {
            if (pos_ >= text_.size()) fail("字符串未闭合");
            unsigned char c = static_cast<unsigned char>(text_[pos_++]);
            if (c == '"') return out;
            if (c < 0x20) fail("字符串中不允许未转义的控制字符");
            if (c != '\\') {
                out += static_cast<char>(c);
                continue;
            }
            if (pos_ >= text_.size()) fail("转义序列未完成");
            char e = text_[pos_++];
            switch (e) {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u': {
                    unsigned cp = parseHex4();
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        if (pos_ + 2 > text_.size() || text_[pos_] != '\\' || text_[pos_ + 1] != 'u') {
                            fail("高代理项之后需要低代理项");
                        }
                        pos_ += 2;
                        unsigned low = parseHex4();
                        if (low < 0xDC00 || low > 0xDFFF) fail("无效的低代理项");
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                    } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                        fail("孤立的低代理项");
                    }
                    appendUtf8(out, cp);
                    break;
                }
                default:
                    fail("无效的转义字符");
            }
        }
    }

    std::string parseNumber() {
        size_t start = pos_;
        if (text_[pos_] == '-') pos_++;
        if (pos_ >= text_.size()) fail("数字不完整");
        if (text_[pos_] == '0') {
            pos_++;
        } else if (text_[pos_] >= '1' && text_[pos_] <= '9') {
            while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9') pos_++;
        } else {
            fail("数字不完整");
        }
        if (pos_ < text_.size() && text_[pos_] == '.') {
            pos_++;
            if (pos_ >= text_.size() || text_[pos_] < '0' || text_[pos_] > '9') fail("小数点之后需要数字");
            while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9') pos_++;
        }
        if (pos_ < text_.size() && (text_[pos_] == 'e' || text_[pos_] == 'E')) {
            pos_++;
            if (pos_ < text_.size() && (text_[pos_] == '+' || text_[pos_] == '-')) pos_++;
            if (pos_ >= text_.size() || text_[pos_] < '0' || text_[pos_] > '9') fail("指数部分需要数字");
            while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9') pos_++;
        }
        return text_.substr(start, pos_ - start);
    }
};

void writeString(std::string& out, const std::string& s) {
    out += '"';
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof buf, "\\u%04x", c);
                    out += buf;
                } else {
                    out += static_cast<char>(c);
                }
        }
    }
    out += '"';
}

void writeValue(std::string& out, const JsonValue& v, int depth) {
    std::string pad(static_cast<size_t>(depth) * 2, ' ');
    std::string inner(static_cast<size_t>(depth + 1) * 2, ' ');
    switch (v.kind) {
        case JsonValue::Kind::Null: out += "null"; break;
        case JsonValue::Kind::Bool: out += v.boolValue ? "true" : "false"; break;
        case JsonValue::Kind::Number: out += v.text; break;
        case JsonValue::Kind::String: writeString(out, v.text); break;
        case JsonValue::Kind::Array: {
            if (v.items.empty()) { out += "[]"; break; }
            out += "[\n";
            for (size_t i = 0; i < v.items.size(); ++i) {
                out += inner;
                writeValue(out, v.items[i], depth + 1);
                out += i + 1 < v.items.size() ? ",\n" : "\n";
            }
            out += pad + "]";
            break;
        }
        case JsonValue::Kind::Object: {
            if (v.members.empty()) { out += "{}"; break; }
            out += "{\n";
            for (size_t i = 0; i < v.members.size(); ++i) {
                out += inner;
                writeString(out, v.members[i].first);
                out += ": ";
                writeValue(out, v.members[i].second, depth + 1);
                out += i + 1 < v.members.size() ? ",\n" : "\n";
            }
            out += pad + "}";
            break;
        }
    }
}

} // 结束匿名命名空间。

JsonValue parseJson(const std::string& text) {
    Parser parser(text);
    return parser.parseDocument();
}

std::string writeJson(const JsonValue& value) {
    std::string out;
    writeValue(out, value, 0);
    out += "\n";
    return out;
}

} // 结束 build 命名空间。

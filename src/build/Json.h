// 严格 JSON 解析：不允许注释、尾逗号和重复键。用于 config.json 与 cminus.lock。
#ifndef build__Json_h
#define build__Json_h

#include <string>
#include <utility>
#include <vector>

namespace build {

struct JsonValue {
    enum class Kind { Null, Bool, Number, String, Array, Object };
    Kind kind = Kind::Null;
    bool boolValue = false;
    std::string text;                                        // String 的内容；Number 保存原文
    std::vector<JsonValue> items;                            // 数组元素列表，按输入顺序保存每个元素。
    std::vector<std::pair<std::string, JsonValue>> members;  // Object，保持声明顺序

    const JsonValue* find(const std::string& key) const;
};

// 解析失败抛出 std::runtime_error，消息包含行号和列号。
JsonValue parseJson(const std::string& text);

// 输出带两空格缩进的 JSON 文本(末尾换行)。
std::string writeJson(const JsonValue& value);

} // 结束 build 命名空间。

#endif // 结束条件编译：build__Json_h。

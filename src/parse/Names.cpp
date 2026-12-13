#include "Names.h"
#include <unordered_set>

// 空名字固定指这一份，避免每个默认类型都再查一次表。
static const std::string& emptyName() {
    static const std::string empty;
    return empty;
}

const std::string* internName(const char* text) {
    if (!text || !text[0]) return &emptyName();
    return internName(std::string(text));
}

const std::string* internName(const std::string& text) {
    if (text.empty()) return &emptyName();
    // unordered_set 插入不让已有元素的引用失效，所以返回的指针可以一直用。
    static std::unordered_set<std::string> pool;
    return &*pool.insert(text).first;
}

Name::Name() : p(&emptyName()) {}
Name::Name(const std::string& text) : p(internName(text)) {}
Name::Name(const char* text) : p(internName(text)) {}
Name& Name::operator=(const std::string& text) { p = internName(text); return *this; }
Name& Name::operator=(const char* text) { p = internName(text); return *this; }

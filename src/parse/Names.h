#ifndef parse_Names_h
#define parse_Names_h

#include <string>

// 编译过程里出现过的名字只存一份。相同拼写得到同一个指针，类型比较和符号表查找比指针。
// 放进池里的字符串一直留到进程结束，指针不会失效。
const std::string* internName(const std::string& text);
const std::string* internName(const char* text);

// 类型名、符号表键用的名字。相等看指针，不逐个字符比。
struct Name {
    const std::string* p;

    Name();
    Name(const std::string& text);
    Name(const char* text);
    Name& operator=(const std::string& text);
    Name& operator=(const char* text);

    const std::string& str() const { return *p; }
    bool empty() const { return p->empty(); }
    std::size_t size() const { return p->size(); }
    const char* c_str() const { return p->c_str(); }
    operator const std::string&() const { return *p; }

    bool operator==(const Name& other) const { return p == other.p; }
    bool operator!=(const Name& other) const { return p != other.p; }
    bool operator==(const std::string& text) const { return *p == text; }
    bool operator!=(const std::string& text) const { return *p != text; }
    bool operator==(const char* text) const { return *p == (text ? text : ""); }
    bool operator!=(const char* text) const { return !(*this == text); }
};

inline bool operator==(const std::string& text, const Name& name) { return name == text; }
inline bool operator!=(const std::string& text, const Name& name) { return name != text; }
inline bool operator==(const char* text, const Name& name) { return name == text; }
inline bool operator!=(const char* text, const Name& name) { return !(name == text); }

inline std::string operator+(const std::string& left, const Name& right) { return left + right.str(); }
inline std::string operator+(const Name& left, const std::string& right) { return left.str() + right; }
inline std::string operator+(const char* left, const Name& right) { return std::string(left ? left : "") + right.str(); }
inline std::string operator+(const Name& left, const char* right) { return left.str() + (right ? right : ""); }

#endif

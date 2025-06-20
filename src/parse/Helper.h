#ifndef parse__Helper_h
#define parse__Helper_h
#include <map>
#include <vector>
#include <string>

class Token;
class Lexer;
class Parser;
class Packages;

/**
 * 包管理。
 */
class Packages{
public:
    std::string name;
    Lexer*  lexer;
    Parser* parser;
};

/**
 * 一个简单的助手函数。
 */
class Helper {
public:
    static std::map<std::string, Packages*> pkg;
    static int drive(std::string file);
    static void debug();
};

#endif // parse__Helper_h




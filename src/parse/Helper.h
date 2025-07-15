#ifndef parse__Helper_h
#define parse__Helper_h
#include <map>
#include <vector>
#include <string>

class Parser;

/**
 * 一个简单的助手函数。
 */
class Helper {
public:
    static std::map<std::string, Parser*> pkg;
    static int drive(std::string file);
    static void debug();
    static void printJsonAst();
    static void semanticAnalysis();
};

#endif // parse__Helper_h




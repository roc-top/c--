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
    // 标准库目录(`import @std.x` 从这里找 x.c--)。由命令行入口设置，空表示未找到。
    static std::string stdRoot;
    // 项目根目录：本地 `import a.b` 从这里找 a/b.c--。默认取第一个入口文件所在目录。
    static std::string projectRoot;
    // 当前构建可用的依赖包：包名 -> 源码快照根目录。`import @包名.模块` 从这里查找。
    static std::map<std::string, std::string> packageRoots;
    // 加载(或取回已加载的)模块文件。module 是模块名("std.io"、"utils.math"、依赖包内为 "json$parse")，
    // 决定其中函数与全局变量的符号前缀。root 与 packageName 对依赖包内的文件有效。
    // 出现循环导入时返回空指针。
    static Parser* load(const std::string& file, const std::string& module, bool isStd,
                        const std::string& root = "", const std::string& packageName = "");
    static void debug();
    static void printJsonAst();
    static void semanticAnalysis();
    // AST：抽象语法树，用树形结构表示源码中的语句和表达式。
    // 语义分析通过后，把类型与符号绑定写回 AST，供后端使用。
    static void annotate();
};

#endif // 结束条件编译：parse__Helper_h。




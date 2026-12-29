#ifndef parse__Helper_h
#define parse__Helper_h
#include "../backend/Driver.h"
#include <map>
#include <vector>
#include <string>
#include <unordered_set>

class Parser;

/**
 * 一个简单的助手函数。
 *
 * **会话约束**：本类的静态成员，以及前端其它驻留状态（Lexer 的源文件定位表、
 * 名字与类型驻留、语义分析的绑定栈）都是进程级单例，同一个进程内一次只能
 * 有一个编译会话。命令行入口由 CompileSession 守卫；嵌入方需要并行编译时，
 * 应为每个任务启动独立进程，或先把这些状态收敛进会话对象。
 */
class Helper {
public:
    static std::map<std::string, Parser*> pkg;
    static int drive(std::string file);
    // 解析命令行参数，填好编译选项与源文件列表。
    // 返回 true 表示应继续编译；返回 false 表示已处理（显示帮助或报错），exitCode 为进程退出码。
    static bool parseArguments(int argc, char* argv[], backend::Options& options,
                               std::vector<std::string>& files, int& exitCode);
    // 标准库目录(`import @std.x` 从这里找 x.c--)。由命令行入口设置，空表示未找到。
    static std::string stdRoot;
    // 第一个入口文件的规范路径，由 drive() 记录。跨模块的语义分析(标准异常类)用它做上下文。
    static std::string entry;
    // 项目根目录：本地 `import a.b` 从这里找 a/b.c--。默认取第一个入口文件所在目录。
    static std::string projectRoot;
    // 当前构建可用的依赖包：包名 -> 源码快照根目录。`import @包名.模块` 从这里查找。
    static std::map<std::string, std::string> packageRoots;
    // 当前编译目标，供 when 条件使用。platform 为 macos/linux/windows/android/ios/ios-simulator，
    // arch 为 x86_64/arm64。未设置时按宿主。
    static std::string compilePlatform;
    static std::string compileArch;
    static std::unordered_set<std::string> compileFeatures;
    // 从编译选项填好上面三个字段。target 为空或含 host 时取宿主系统与架构。
    static void setCompileContext(const backend::Options& options);
    // 加载(或取回已加载的)模块文件。module 是模块名("std.io"、"utils.math"、依赖包内为 "json$parse")，
    // 决定其中函数与全局变量的符号前缀。root 与 packageName 对依赖包内的文件有效。
    // 出现循环导入时返回空指针。
    static Parser* load(const std::string& file, const std::string& module, bool isStd,
                        const std::string& root = "", const std::string& packageName = "");
    static void semanticAnalysis();
    // 释放所有已加载模块（Parser 及其 Lexer、AST）。
    //
    // Parser 归 Helper::pkg 持有，构造后没有任何地方 delete —— 单次编译进程
    // 退出时被操作系统回收，但常驻进程（LSP、增量驱动）会线性累积，
    // 而且它正是「打印前无法释放 AST」的根因。
    // build 模式下每个目标编译**前**调用，避免上一个目标的 Parser 泄漏到下一个。
    // 注意：调用后 entry / projectRoot / packageRoots 都会清空，
    // 下一次 drive() 会重新解析。
    static void reset();
    // 不属于任何文件的声明(标准异常类)做语义分析时使用的上下文：
    // 优先入口文件，其次任意已加载模块；没有模块时返回空指针。
    static Parser* contextParser();
};

#endif // 结束条件编译：parse__Helper_h。




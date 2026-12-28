// 项目配置(config.json)、依赖解析、源码快照、cminus.lock 与 `c-- build` 子命令。
// 规则见 document/impl/project-build.md 与 document/impl/package.md。缺少的 Hub 版本会从远端注册表拉取并校验摘要。
#ifndef build__Project_h
#define build__Project_h

#include "../backend/Driver.h"

#include <functional>
#include <map>
#include <string>
#include <vector>

namespace build {

struct DependencySpec {
    std::string name;
    bool fromPath = false;       // true: path；false: version(精确版本，从本地 Hub 取)
    std::string value;           // path 原文或 version
    std::string declaredDir;     // 声明该依赖的配置文件所在目录(绝对路径)
};

struct TargetSpec {
    std::string name;
    std::string entry;           // 相对项目根
    std::string args;            // 编译选项，与直接编译的选项相同，按空白切分
    std::vector<DependencySpec> dependencies;
};

struct ProjectConfig {
    std::string root;            // 项目根(绝对路径)
    std::string defaultTarget;
    std::vector<TargetSpec> targets;  // 按声明顺序
    backend::PackageOptions package;  // 顶层 package：应用包名、图标、签名等
    const TargetSpec* find(const std::string& name) const;
};

struct PackageInfo {
    std::string name;
    std::string version;         // path 依赖为空
    std::string source;          // 来源目录的绝对路径
    std::string sha256;          // 源码快照摘要
    std::string snapshotDir;     // 依赖包快照目录：.cminus/packages/<name>/<sha256>，按包名和内容摘要区分不同快照。
};

// 每个目标的依赖闭包：包名 -> 包信息。
using Closure = std::map<std::string, PackageInfo>;

// 编译一个入口所需的全部信息，由 build 子命令交给编译器入口执行。
struct CompileRequest {
    std::string entry;                             // 入口源文件绝对路径
    std::string projectRoot;                       // 项目根
    std::map<std::string, std::string> packageRoots;  // 依赖包名 -> 快照根目录
    backend::Options options;
    // 该目标 args 里的警告开关（-w / -Wall / -Werror / -W<类别>），
    // 由调用方在编译前应用，使不同目标可以用不同的警告策略。
    std::vector<std::string> warningFlags;
};

using CompileFn = std::function<int(const CompileRequest&)>;

// 从 startDir 向上查找最近的 config.json；找到则返回 true 并给出项目根。
bool findProjectRoot(const std::string& startDir, std::string& root);

// 解析并校验配置文件。configFile 为空时读取 root/config.json。isPackage 为真时 entry 可以省略。失败抛出 std::runtime_error。
ProjectConfig loadProjectConfig(const std::string& root, bool isPackage = false, const std::string& configFile = "");

// 解析给定目标的依赖闭包。forBuild 为真（c-- build）时复制源码快照并更新 cminus.lock；
// 为假（直接编译）时只读取源码目录或已有快照，不写入项目中的任何文件。返回值按目标名索引。
std::map<std::string, Closure> resolveClosures(const ProjectConfig& project,
                                               const std::vector<const TargetSpec*>& targets, bool forBuild);

// `c-- build` 子命令。args 不含程序名与 "build"；base 提供 exeDir 等编译器共享选项。返回进程退出码。
int runBuild(const std::vector<std::string>& args, const std::string& argv0, const backend::Options& base,
             const CompileFn& compileOne);

// 直接编译入口文件：若入口恰是某个目标的 entry，则准备该目标的依赖包路径。
// 打 --type=app 时同时把 config.json 的 package 填进 options。
void prepareDirectCompile(const std::string& entryFile, std::map<std::string, std::string>& packageRoots,
                          std::string& projectRoot, backend::Options* options = nullptr);

} // 结束 build 命名空间。

#endif // 结束条件编译：build__Project_h。

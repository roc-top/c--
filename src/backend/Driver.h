// Driver.h：后端驱动的声明（降级 -> 代码生成 -> 目标文件 -> 链接）
// 后端驱动：降级 -> 代码生成 -> 目标文件 -> 链接。
#ifndef backend_Driver_h
#define backend_Driver_h

#include <string>
#include <vector>

namespace backend {

enum class Emit {
    None,      // 只检查，不生成产物（--check）
    Object,    // 只写目标文件（--type=obj）
    Executable // 链接成可执行文件（--type=cli）
};

struct Options {
    Emit emit = Emit::None;
    std::string output;            // 输出文件路径，对应命令行的 -o 参数。
    std::string exeDir;            // 编译器自身所在目录
    std::string target;            // 目标平台，如 macos-x64；为空时用宿主平台
    std::vector<std::string> links;  // 额外的链接输入(目标文件或静态库)，按顺序传给链接器
    // 整程序目标文件缓存：非空时写入该路径；objectCacheHit 为真且文件可读时直接使用缓存，跳过降级与代码生成。
    std::string objectCache;
    bool objectCacheHit = false;
    bool asyncSafepoints = true; // native async mode, with portable Poll fallback
    bool pollSafepoints = true; // false keeps unconditional checks for comparison
};

// 由 --platform 与 --arch 合成内部目标名（如 linux-x64）。两者都为空时 target 留空，表示宿主。
// 未指定的一项取宿主值。平台或架构尚未实现、或取值未知时返回 false，error 说明原因。
bool composeTarget(const std::string& platform, const std::string& arch, std::string& target, std::string& error);

// 命令行中已预留但尚未实现的选项（目前只有 --deep-optimize）。
// 传入的参数可带 =值，只按选项名判断。
bool isReservedOption(const std::string& arg);

// 返回进程退出码：0 成功，非 0 失败，并在标准错误输出诊断。
int compile(const Options& options);

} // 结束 backend 命名空间

#endif // 结束条件编译：backend_Driver_h。

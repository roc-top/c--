// Driver.h：LLVM 风格后端驱动的声明。
// 后端流程：IR -> SelectionDAG -> MachineFunction -> MachineCode -> MC 输出。
#ifndef backend_Driver_h
#define backend_Driver_h

#include <string>
#include <vector>

#include "../irgen/Generator.h"

namespace backend {

enum class Emit {
    Auto,      // 旧路径：未指定产物时写 LLVM IR；现已改为默认 cli，仅诊断保留。
    IRText,    // 显式文本 IR（--emit-ir）
    None,      // 只检查，不生成产物（--check）
    Object,    // 只写目标文件（--type=obj）
    Executable // 链接成可执行文件（--type=cli）
};

// Android / iOS --type=app 打包参数。未指定的字段使用与旧打包脚本相同的默认值。
struct PackageOptions {
    std::string packageName;          // Android package 或 iOS CFBundleIdentifier
    std::string label;                // Android label 或 iOS 显示名
    std::string versionName;          // Android versionName 或 iOS CFBundleShortVersionString
    std::string versionCode;          // Android versionCode 或 iOS CFBundleVersion
    int minSdk = 24;
    int targetSdk = 35;
    std::string keystore;
    std::string keyAlias;
    std::string ksPass;
    std::string keyPass;
    std::string androidHome;
    std::string identity;
    std::string provisioningProfile;
    std::string entitlements;
    std::string icon;                 // PNG 图标路径；空表示不打包图标
    bool timestamp = false;
    bool universalAndroid = false;    // --arch=all，同时打 arm64 与 x86_64
};

struct Options {
    Emit emit = Emit::None;
    std::string output;            // 输出文件路径，对应命令行的 -o 参数。
    std::string exeDir;            // 编译器自身所在目录
    std::string target;            // 目标平台，如 macos-x64；为空时用宿主平台
    std::vector<std::string> links;  // 额外的链接输入(目标文件或静态库)，按顺序传给链接器
    std::vector<std::string> features; // --feature=名字，供 when (feature.名字) 判断
    // 整程序目标文件缓存：非空时写入该路径；objectCacheHit 为真且文件可读时直接使用缓存，跳过降级与代码生成。
    std::string objectCache;
    bool objectCacheHit = false;
    // 调试元数据开关：-1 默认（输出，CM_NO_DEBUG_INFO 可关闭），0 关闭，1 开启。
    irgen::DebugInfo debugInfo = irgen::DebugInfo::Default;
    // 默认不在循环头插完整安全点；写过根槽的循环回边 poll。空转 while 要响应取消时用 --safepoints=poll|always。
    bool loopSafepoints = false;
    // 深度优化：在默认管线之后加重内联，并在 SelectionDAG 收位运算惯用法。
    bool deepOptimize = false;
    // --time-phases：把 IR 翻译、机器 Pass、寄存器分配、指令选择、MC 编码和
    // 对象写出耗时打印到 stderr。
    bool timePhases = false;
    bool pollSafepoints = true; // loopSafepoints 时：true=Poll，false=每轮 cm_safepoint
    bool loopBackedgePoll = true; // 默认根槽回边 poll；--safepoints=off 关闭
    // iOS / iOS 模拟器：链完后打成没有窗口的 .app。
    bool bundleApp = false;
    // Android --type=app 打 APK；iOS --type=app 打 IPA。
    // 由 packageMobile 编排，compile() 只生成中间产物。
    bool packageApk = false;
    bool packageIosApp = false;
    PackageOptions package;
};

// 由 --platform 与 --arch 合成内部目标名（如 linux-x64）。两者都为空时 target 留空，表示宿主。
// 未指定的一项取宿主值。平台或架构尚未实现、或取值未知时返回 false，error 说明原因。
bool composeTarget(const std::string& platform, const std::string& arch, std::string& target, std::string& error);

// 命令行中已预留但尚未实现的选项。传入的参数可带 =值，只按选项名判断。
// 当前没有已实现的预留选项。
bool isReservedOption(const std::string& arg);

// 返回进程退出码：0 成功，非 0 失败，并在标准错误输出诊断。
int compile(const Options& options);

} // 结束 backend 命名空间

#endif // 结束条件编译：backend_Driver_h。

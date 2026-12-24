#ifndef cminus_backend_Linker_h
#define cminus_backend_Linker_h

#include <string>
#include <vector>

namespace backend {

// 系统链接器调用。
//
// 发行版不携带链接器，也不依赖 clang：直接调用系统自带的 ld（macOS）或
// cc（Linux）。参数用数组传给子进程，不拼 shell 命令；找不到工具时给出
// 具体原因、搜索过的 PATH 和安装方法。
class Linker {
public:
    struct Input {
        std::string objectPath;    // 我们生成的 .o
        std::vector<std::string> extraObjects; // User-supplied files in command-line order.
        std::string runtimeLib;    // libcminus_rt.a 的路径
        std::string outputPath;    // 最终可执行文件（临时路径，成功后改名）
        std::string arch = "x86_64";
        // 空或 macos/linux/windows 走宿主链接。android、ios、ios-simulator 走交叉链接。
        std::string platform;
        // macOS：最低部署版本与 SDK。空则由 xcrun 查询。
        std::string minVersion;
        std::string sdkVersion;
        std::string sdkPath;
        // 宿主运行时库用 sanitizer 构建时，生成程序的链接命令必须带同一组
        // -fsanitize 参数，否则运行时里的 __asan_* 引用会链接失败。
        // 生成 C-- 源码本身不经过 clang 插桩；这里只负责链接 sanitizer 运行时。
        std::string sanitize;
    };

    // 链接成功返回 0。失败时 stderr 已输出诊断并返回非 0。
    int link(const Input& input);
};

} // namespace backend

#endif

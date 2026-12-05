#include "lexer/Token.h"
#include "lexer/Lexer.h"
#include "parse/Helper.h"
#include "backend/Driver.h"
#include "build/Project.h"
#include <cstdlib>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>
#include <sys/stat.h>
#ifndef _WIN32
#include <climits>
#include <cstdlib>
#else
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#ifndef S_ISDIR
#define S_ISDIR(m) (((m) & S_IFMT) == S_IFDIR)
#endif
// 控制台与管道统一按 UTF-8 字节进出，避免中文诊断在 ACP 下乱码。
static void initWindowsUtf8Io() {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);
}
#endif

static bool isDirectory(const std::string& path) {
    struct stat info;
    return stat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
}

// 标准库目录：优先编译器旁边的 std/，其次是构建时记录的源码树 std/。
static std::string findStdRoot(const std::string& exeDir) {
    if (isDirectory(exeDir + "/std")) return exeDir + "/std";
#ifdef CMINUS_STD_DIR
    if (isDirectory(CMINUS_STD_DIR)) return CMINUS_STD_DIR;
#endif
    return "";
}

// 直接编译时的默认可执行文件名：第一个源文件去掉扩展名。没有扩展名则追加 .out。
// Windows 再追加 .exe。路径保留源文件所在目录。
static std::string defaultExecutableName(const std::string& source) {
    std::string path = source;
    size_t slash = path.find_last_of("/\\");
    size_t name = slash == std::string::npos ? 0 : slash + 1;
    size_t dot = path.find_last_of('.');
    if (dot != std::string::npos && dot > name) path.resize(dot);
    else path += ".out";
#ifdef _WIN32
    path += ".exe";
#endif
    return path;
}

// --type=obj 的默认输出：与源文件同目录，扩展名换成 .o；没有扩展名则直接追加 .o。
static std::string defaultObjectName(const std::string& source) {
    std::string path = source;
    size_t slash = path.find_last_of("/\\");
    size_t name = slash == std::string::npos ? 0 : slash + 1;
    size_t dot = path.find_last_of('.');
    if (dot != std::string::npos && dot > name) path.resize(dot);
    return path + ".o";
}

// 已预留但尚未实现的选项：明确报错，不静默忽略。
static int reservedOption(const std::string& name) {
    std::cerr << "错误: " << name << " 尚未实现\n"
              << "  处理: 该选项已预留，当前版本请去掉它\n";
    return 1;
}

// 选项缺少 =值 时给出正确写法。已删除的选项不在此列，统一报无法识别。
static std::string usageHint(const std::string& arg) {
    if (arg == "--link") return "--link 需写成 --link=文件";
    if (arg == "--platform") return "--platform 需写成 --platform=平台";
    if (arg == "--safepoints") return "--safepoints 需写成 --safepoints=async|poll|always";
    if (arg == "--arch") return "--arch 需写成 --arch=架构";
    return "";
}

// 输出命令行用法。已实现的选项与已预留、尚未实现的选项分开列出。
static void printUsage(std::ostream& out) {
    out << "用法：c-- [选项] 源文件...\n"
        << "       c-- build [目标名...] [--all] [--config=路径]\n"
        << "\n"
        << "选项：\n"
        << "  --type=cli|obj         构建类型：cli 生成可执行文件（默认），obj 只生成目标文件 .o\n"
        << "  --safepoints=async|poll|always 安全点：异步抢占（默认）、轻量轮询或每轮检查\n"
        << "  --check                只做前端检查（语法、语义），不生成产物\n"
        << "  -o 路径                指定输出路径，默认与源文件同名（obj 时为 .o）\n"
        << "  --platform=平台        目标系统：macos、linux、windows；默认宿主系统\n"
        << "  --arch=架构            目标架构：x86_64、arm64；默认宿主架构\n"
        << "  --link=文件            添加目标文件或静态库，可重复指定\n"
        << "  --                     后续参数全部作为文件名\n"
        << "  -h, --help             显示本帮助\n"
        << "\n"
        << "尚未实现（android、ios、ipados、riscv64 调用时报错）：\n"
        << "  --deep-optimize                启用深度优化\n"
        << "  --platform=android|ios|ipados  移动平台目标\n"
        << "  --arch=riscv64                 RISC-V 目标架构\n"
        << "  --type=desktop|app|web         桌面应用、移动应用、H5\n"
        << "\n"
        << "默认直接生成可执行文件，并按需链接运行时。\n"
        << "\n"
        << "环境变量：\n"
        << "  CMINUS_HUB_ROOT      依赖包 Hub 目录，默认 ~/.cminus/hub（仅 c-- build）\n"
        << "  CMINUS_CACHE_DIR     build 模块缓存目录，默认 <项目根>/.cminus/native（仅 c-- build）\n"
        << "  CMINUS_WORKERS       生成程序的工作线程数，1 到 256，默认等于 CPU 核心数\n"
        << "  CMINUS_GC_GROWTH     生成程序的 GC 增长百分比，0 到 100000，默认 100\n"
        << "  CMINUS_GC_BUDGET     生成程序的 GC 字节预算，0 表示不限制\n";
}

// 编译一组已经准备好的入口：先做前端检查，再交给后端。
static int compileEntry(const std::string& entry, const std::string& projectRoot,
                        const std::map<std::string, std::string>& packageRoots, const backend::Options& options) {
    if (!projectRoot.empty()) Helper::projectRoot = projectRoot;
    Helper::packageRoots = packageRoots;
    try {
        Helper::drive(entry);
        Helper::semanticAnalysis();
        Helper::annotate();
        return backend::compile(options);
    } catch (const std::runtime_error& e) {
        std::cerr << "错误: " << e.what() << "\n";
        return 1;
    } catch (...) {
        return 1;
    }
}

/**
 * 朋友，终于来了。非常感谢您会对c--项目感兴趣并阅读。
 * 处于学习和交流的目的，我们尽量将注释写的很仔细。
 * 这里是整个编译器的入口，您需要有一定的编译原理和基础才能读懂这些代码。
 * 祝你好运，骚年。
 *
 * @author c-- 团队
 * @email little.c@roc.top
 */

int main(int argc, char* argv[]){
#ifdef _WIN32
    initWindowsUtf8Io();
#endif
    Token::setSpecialChars();
    Token::setBinOpPrecedence();

    if (argc < 2) {
        printUsage(std::cout);
        return 0;
    }
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            printUsage(std::cout);
            return 0;
        }
    }

    backend::Options options;
    {
        std::string self = argv[0];
        size_t slash = self.find_last_of("/\\");
        options.exeDir = slash == std::string::npos ? "." : self.substr(0, slash);
#ifndef _WIN32
        // 解析为绝对路径，使发行清单展开出的运行时等路径不依赖当前目录。
        char resolved[PATH_MAX];
        if (realpath(options.exeDir.c_str(), resolved)) options.exeDir = resolved;
#else
        // Windows：尽量换成绝对路径，避免 cwd 变化后找不到 libcminus_rt.a。
        char resolved[MAX_PATH];
        DWORD n = GetFullPathNameA(options.exeDir.c_str(), MAX_PATH, resolved, nullptr);
        if (n > 0 && n < MAX_PATH) options.exeDir = resolved;
#endif
        Helper::stdRoot = findStdRoot(options.exeDir);
    }

    // `c-- build [目标名...] [--all]`：按项目配置构建。
    if (argc >= 2 && std::string(argv[1]) == "build") {
        std::vector<std::string> args(argv + 2, argv + argc);
        return build::runBuild(args, argv[0], options,
                               [](const build::CompileRequest& request) {
                                   return compileEntry(request.entry, request.projectRoot, request.packageRoots,
                                                       request.options);
                               });
    }

    std::string type = "cli";
    bool checkOnly = false;
    bool endOfOptions = false;
    std::string platform, arch;
    std::vector<std::string> files;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (endOfOptions || arg.size() <= 1 || arg[0] != '-') {
            files.push_back(arg);
        } else if (arg == "--") {
            endOfOptions = true;
        } else if (arg.rfind("--type=", 0) == 0) {
            std::string value = arg.substr(sizeof("--type=") - 1);
            if (value == "desktop" || value == "app" || value == "web") return reservedOption(arg);
            if (value != "cli" && value != "obj") {
                std::cerr << "错误: 未知的构建类型: " << value << "\n"
                          << "  处理: --type 可取 cli 或 obj\n";
                return 1;
            }
            type = value;
        } else if (arg.rfind("--safepoints=", 0) == 0) {
            std::string mode = arg.substr(sizeof("--safepoints=") - 1);
            if (mode != "async" && mode != "poll" && mode != "always") {
                std::cerr << "错误: --safepoints 仅支持 async、poll 或 always\n";
                return 1;
            }
            options.asyncSafepoints = mode == "async";
            options.pollSafepoints = mode != "always";
        } else if (arg == "--check") {
            checkOnly = true;
        } else if (arg == "-o" && i + 1 < argc) {
            options.output = argv[++i];
        } else if (arg.rfind("--platform=", 0) == 0) {
            platform = arg.substr(sizeof("--platform=") - 1);
        } else if (arg.rfind("--arch=", 0) == 0) {
            arch = arg.substr(sizeof("--arch=") - 1);
        } else if (arg.rfind("--link=", 0) == 0) {
            options.links.push_back(arg.substr(sizeof("--link=") - 1));
        } else if (backend::isReservedOption(arg)) {
            return reservedOption(arg.substr(0, arg.find('=')));
        } else {
            std::cerr << "错误: 无法识别的编译选项: " << arg << "\n";
            std::string hint = usageHint(arg);
            std::cerr << "  处理: " << (hint.empty() ? "使用 c-- --help 查看支持的选项" : hint) << "\n";
            return 1;
        }
    }

    // --platform 与 --arch 合成内部目标名；未指定时为宿主。
    std::string target, targetError;
    if (!backend::composeTarget(platform, arch, target, targetError)) {
        std::cerr << "错误: " << targetError << "\n"
                  << "  处理: 目标平台使用 windows、linux、macos，架构使用 x86_64、arm64\n";
        return 1;
    }
    options.target = target;


    if (checkOnly && type == "obj") {
        std::cerr << "错误: --check 与 --type=obj 不能同时使用\n"
                  << "  处理: 只做检查时去掉 --type=obj；要生成目标文件时去掉 --check\n";
        return 1;
    }
    if (type == "obj" && !options.links.empty()) {
        std::cerr << "错误: --link 只用于生成可执行文件，不能与 --type=obj 同时使用\n"
                  << "  处理: 去掉 --link，或去掉 --type=obj 以链接可执行文件\n";
        return 1;
    }
    if (files.empty()) {
        std::cerr << "错误: 没有指定源文件\n"
                  << "  处理: 用 c-- 源文件... 编译，或在项目目录中用 c-- build 构建\n";
        return 1;
    }
    if (checkOnly) {
        options.emit = backend::Emit::None;
    } else if (type == "obj") {
        // 多个源文件与可执行文件一样合并为同一个程序，输出一个 .o；默认名取第一个源文件。
        options.emit = backend::Emit::Object;
        if (options.output.empty()) options.output = defaultObjectName(files.front());
    } else {
        options.emit = backend::Emit::Executable;
        if (options.output.empty()) options.output = defaultExecutableName(files.front());
    }

    // 直接编译时，若入口属于某个项目目标，则准备该目标的依赖包。
    std::map<std::string, std::string> packageRoots;
    std::string projectRoot;
    try {
        for (const std::string& file : files) build::prepareDirectCompile(file, packageRoots, projectRoot);
    } catch (const std::runtime_error& e) {
        std::cerr << "错误: " << e.what() << "\n";
        return 1;
    }

    try {
        for (const std::string& file : files) {
            if (!projectRoot.empty()) Helper::projectRoot = projectRoot;
            Helper::packageRoots = packageRoots;
            Helper::drive(file);
        }

        Helper::semanticAnalysis();
        Helper::annotate();
        return backend::compile(options);
    } catch (const std::runtime_error& e) {
        std::cerr << "错误: " << e.what() << "\n";
        return 1;
    } catch (...) {
        // 编译诊断已在抛出时打印；这里把编译期异常转为普通的失败退出码，而不是让进程异常终止。
        return 1;
    }
}

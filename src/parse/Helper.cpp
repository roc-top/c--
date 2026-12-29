#include "Helper.h"
#include "../backend/Driver.h"
#include "../exception/ParseException.h"
#include "../exception/LexerException.h"
#include "../exception/Diagnostic.h"
#include "Parser.h"
#include <cstdlib>
#include <iostream>
#include <memory>
#include <set>
#include <unistd.h>
#include "ExprNode.h"
#include "Sem.h"

std::map<std::string, Parser*> Helper::pkg;
std::string Helper::stdRoot;
std::string Helper::entry;
std::string Helper::projectRoot;
std::map<std::string, std::string> Helper::packageRoots;
std::string Helper::compilePlatform;
std::string Helper::compileArch;
std::unordered_set<std::string> Helper::compileFeatures;

static std::string hostPlatformName() {
#if defined(__APPLE__)
    return "macos";
#elif defined(_WIN32)
    return "windows";
#else
    return "linux";
#endif
}

static std::string hostArchName() {
#if defined(__aarch64__) || defined(_M_ARM64)
    return "arm64";
#else
    return "x86_64";
#endif
}

void Helper::setCompileContext(const backend::Options& options) {
    compileFeatures.clear();
    for (const std::string& feature : options.features) compileFeatures.insert(feature);

    std::string platform = hostPlatformName();
    std::string arch = hostArchName();
    const std::string& target = options.target;
    if (!target.empty()) {
        const size_t dash = target.find_last_of('-');
        std::string os = dash == std::string::npos ? target : target.substr(0, dash);
        std::string cpu = dash == std::string::npos ? std::string() : target.substr(dash + 1);
        if (!os.empty() && os != "host") platform = os;
        if (cpu == "arm64" || cpu == "aarch64") arch = "arm64";
        else if (cpu == "x86_64" || cpu == "x64" || cpu == "x86") arch = "x86_64";
        else if (cpu.empty() || cpu == "host") arch = hostArchName();
    }
    compilePlatform = platform;
    compileArch = arch;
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
    if (arg == "--safepoints") return "--safepoints 需写成 --safepoints=poll|always";
    if (arg == "--arch") return "--arch 需写成 --arch=架构";
    if (arg == "--feature") return "--feature 需写成 --feature=名字";
    return "";
}

static bool isPackagingOption(const std::string& arg) {
    const char* names[] = {
        "--package", "--label", "--app-version", "--build-number", "--min-sdk", "--target-sdk",
        "--keystore", "--key-alias", "--ks-pass", "--key-pass", "--android-home",
        "--identity", "--provisioning-profile", "--entitlements", "--timestamp", "--icon"
    };
    for (const char* name : names) {
        const std::string prefix = std::string(name) + "=";
        if (arg == name || arg.rfind(prefix, 0) == 0) return true;
    }
    return false;
}

// 输出命令行用法。已实现的选项与已预留、尚未实现的选项分开列出。
static void printUsage(std::ostream& out) {
    out << "用法：c-- [选项] 源文件...\n"
        << "       c-- build [目标名...] [--all] [--config=路径]\n"
        << "\n"
        << "选项：\n"
        << "  --type=cli|obj|app     构建类型：cli 可执行文件（默认），obj 目标文件，app 平台应用包\n"
        << "  --safepoints=poll|always 在循环头插入安全点（默认仅根槽回边 poll）\n"
        << "  --safepoints=off         不在循环插安全点（仅靠函数入口协作）\n"
        << "  --emit-ir              输出 IR 文本（.ll）\n"
        << "  -g                     输出调试元数据（默认开启）\n"
        << "  --no-debug-info        不输出调试元数据（产物更小、编译更快）\n"
        << "  --check                只做前端检查（语法、语义），不生成产物\n"
        << "  -o 路径                指定输出路径，默认按输出类型选用扩展名\n"
        << "  --platform=平台        目标系统：macos、linux、windows、android、ios、ios-simulator；默认宿主系统\n"
        << "  --arch=架构            目标架构：x86_64、arm64；默认宿主架构。Android APK 还可用 all\n"
        << "  --feature=名字         打开 when (feature.名字)，可重复指定\n"
        << "  --link=文件            添加目标文件或静态库，可重复指定\n"
        << "  --deep-optimize        深度优化（默认 -O2 管线之后加重内联 + DAG 惯用法→ror/rol 等）\n"
        << "  --time-phases          打印后端阶段耗时（mid-end、IR 翻译、机器 Pass、寄存器分配、指令选择、MC 编码、对象写出）\n"
        << "  -w / -Wall             关闭 / 打开全部警告（默认全开）\n"
        << "  -W<类别> / -Wno-<类别>  打开 / 关闭某一类警告\n"
        << "  -Werror                警告按错误处理（计入失败退出码）\n"
        << "  --                     后续参数全部作为文件名\n"
        << "  -h, --help             显示本帮助\n"
        << "\n"
        << "尚未实现（调用时报错）：\n"
        << "  --platform=ipados              不单列，iPhone/iPad 用 ios\n"
        << "  --arch=riscv64                 RISC-V 目标架构\n"
        << "  --type=desktop|web             桌面应用、H5\n"
        << "\n"
        << "移动目标不带界面：\n"
        << "  Android 用 --type=cli 得到可执行文件，用 adb 运行；用 --platform=android --type=app 打控制台 APK。\n"
        << "  iOS 没有命令行程序，用 --platform=ios 或 ios-simulator 加 --type=app 打 IPA。\n"
        << "  包名、显示名、版本、图标、签名身份和描述文件写在项目 config.json 的 package 中。\n"
        << "  --type=app 的入口会让 main 独占主线程，不用再设 CMINUS_MAIN_EXCLUSIVE。\n"
        << "\n"
        << "未指定 --type 时，桌面和 Android 默认生成可执行文件（cli）。输出 IR 文本请使用 --emit-ir。\n"
        << "\n"
        << "环境变量：\n"
        << "  ANDROID_HOME         Android SDK 路径；也可用 ANDROID_SDK_ROOT\n"
        << "  CMINUS_ANDROID_KS_PASS  Android 发行 keystore 密码\n"
        << "  CMINUS_ANDROID_KEY_PASS Android 发行密钥密码；省略则与 keystore 密码相同\n"
        << "  CMINUS_HUB_ROOT      依赖包 Hub 目录，默认 ~/.cminus/hub（仅 c-- build）\n"
        << "  CMINUS_CACHE_DIR     build 模块缓存目录，默认 <项目根>/.cminus/native（仅 c-- build）\n"
        << "  CMINUS_CACHE_KEEP    build 模块缓存保留个数，默认 128\n"
        << "  CMINUS_LINK_TIMEOUT_MS 系统链接器超时毫秒数，默认 600000\n"
        << "  CMINUS_WORKERS       生成程序的工作线程数，1 到 256，默认等于 CPU 核心数\n"
        << "  CMINUS_MAIN_EXCLUSIVE  命令行程序设为 1 时，main 独占进入运行时的那条线程；默认 0。app 入口已打开\n"
        << "  CMINUS_GC_GROWTH     生成程序的 GC 增长百分比，0 到 100000，默认 100\n"
        << "  CMINUS_GC_BUDGET     生成程序的 GC 字节预算，0 表示不限制\n"
        << "  （生成程序的上述变量取值无效时打印警告并使用默认值）\n";
}

// 直接编译时的默认输出：第一个源文件去掉扩展名，再追加 suffix（cli 无后缀，obj 为 .o，--emit-ir 为 .ll）。
static std::string defaultOutputName(const std::string& source, const char* suffix) {
    std::string path = source;
    size_t slash = path.find_last_of("/\\");
    size_t name = slash == std::string::npos ? 0 : slash + 1;
    size_t dot = path.find_last_of('.');
    if (dot != std::string::npos && dot > name) path.resize(dot);
    return path + suffix;
}

bool Helper::parseArguments(int argc, char* argv[], backend::Options& options,
                            std::vector<std::string>& files, int& exitCode) {
    exitCode = 0;
    if (argc < 2) {
        printUsage(std::cout);
        return false;
    }
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            printUsage(std::cout);
            return false;
        }
    }

    std::string type;
    bool emitIR = false;
    bool checkOnly = false;
    bool endOfOptions = false;
    std::string platform, arch;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (endOfOptions || arg.size() <= 1 || arg[0] != '-') {
            files.push_back(arg);
        } else if (arg == "--") {
            endOfOptions = true;
        } else if (arg.rfind("--type=", 0) == 0) {
            std::string value = arg.substr(sizeof("--type=") - 1);
            if (value == "desktop" || value == "web") {
                exitCode = reservedOption(arg);
                return false;
            }
            if (value == "app") {
                type = value;
                continue;
            }
            if (value != "cli" && value != "obj") {
                std::cerr << "错误: 未知的构建类型: " << value << "\n"
                          << "  处理: --type 可取 cli、obj 或 app\n";
                exitCode = 1;
                return false;
            }
            type = value;
        } else if (arg.rfind("--safepoints=", 0) == 0) {
            std::string mode = arg.substr(sizeof("--safepoints=") - 1);
            if (mode == "off" || mode == "none") {
                options.loopSafepoints = false;
                options.loopBackedgePoll = false;
            } else if (mode == "poll" || mode == "always") {
                options.loopSafepoints = true;
                options.pollSafepoints = mode == "poll";
            } else {
                std::cerr << "错误: --safepoints 仅支持 poll、always 或 off\n";
                exitCode = 1;
                return false;
            }
        } else if (arg == "--emit-ir") {
            emitIR = true;
        } else if (arg == "--check") {
            checkOnly = true;
        } else if (arg == "-w" || arg.rfind("-W", 0) == 0) {
            // 警告开关：-w / -Wall / -Werror / -W<名字> / -Wno-<名字>。
            // 认不出的类别名直接报错，避免 -Wno-unused-varible 这种笔误
            // 静默失效（用户会以为警告关掉了）。
            if (!sem::warnings::parseFlag(arg)) {
                std::string list;
                sem::warnings::appendFlagList(list);
                std::cerr << "错误: 未知的警告开关: " << arg << "\n"
                          << "  处理: 可用类别为 " << list
                          << "；也可用 -w 关闭全部、-Wall 打开全部、-Werror 按错误处理\n";
                exitCode = 1;
                return false;
            }
        } else if (arg == "-o" && i + 1 < argc) {
            options.output = argv[++i];
        } else if (arg.rfind("--platform=", 0) == 0) {
            platform = arg.substr(sizeof("--platform=") - 1);
        } else if (arg.rfind("--arch=", 0) == 0) {
            arch = arg.substr(sizeof("--arch=") - 1);
        } else if (arg.rfind("--feature=", 0) == 0) {
            const std::string feature = arg.substr(sizeof("--feature=") - 1);
            bool ok = !feature.empty() && (feature[0] == '_' || (feature[0] >= 'A' && feature[0] <= 'Z') ||
                                           (feature[0] >= 'a' && feature[0] <= 'z'));
            for (size_t i = 1; ok && i < feature.size(); ++i) {
                const unsigned char c = static_cast<unsigned char>(feature[i]);
                ok = c == '_' || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
            }
            if (!ok) {
                std::cerr << "错误: --feature 的名字必须是标识符: " << feature << "\n"
                          << "  处理: 写成 --feature=名字，名字以字母或下划线开头\n";
                exitCode = 1;
                return false;
            }
            options.features.push_back(feature);
        } else if (isPackagingOption(arg)) {
            std::cerr << "错误: 打包信息写在 config.json 的 package 中，不使用 " << arg << "\n"
                      << "  处理: 在项目 config.json 里配置 package.id、package.label、package.icon、package.android、package.ios 等字段\n";
            exitCode = 1;
            return false;
        } else if (arg.rfind("--link=", 0) == 0) {
            options.links.push_back(arg.substr(sizeof("--link=") - 1));
        } else if (arg == "--deep-optimize") {
            options.deepOptimize = true;
        } else if (arg == "--time-phases") {
            options.timePhases = true;
        } else if (arg == "-g") {
            options.debugInfo = irgen::DebugInfo::On;
        } else if (arg == "--no-debug-info") {
            options.debugInfo = irgen::DebugInfo::Off;
        } else if (backend::isReservedOption(arg)) {
            exitCode = reservedOption(arg.substr(0, arg.find('=')));
            return false;
        } else {
            std::cerr << "错误: 无法识别的编译选项: " << arg << "\n";
            std::string hint = usageHint(arg);
            std::cerr << "  处理: " << (hint.empty() ? "使用 c-- --help 查看支持的选项" : hint) << "\n";
            exitCode = 1;
            return false;
        }
    }

    const bool universalAndroid = arch == "all";
    if (universalAndroid) {
        if (type != "app" || platform != "android") {
            std::cerr << "错误: --arch=all 只用于 Android 应用包\n"
                      << "  处理: 使用 --platform=android --arch=all --type=app\n";
            exitCode = 1;
            return false;
        }
        options.package.universalAndroid = true;
        arch = "arm64";
    }

    // --platform 与 --arch 合成内部目标名；未指定时为宿主。
    std::string target, targetError;
    if (!backend::composeTarget(platform, arch, target, targetError)) {
        std::cerr << "错误: " << targetError << "\n"
                  << "  处理: 桌面平台使用 windows、linux、macos。移动平台使用 android、ios、ios-simulator，并且必须写 --arch。架构使用 x86_64、arm64。ios 真机只支持 arm64。\n";
        exitCode = 1;
        return false;
    }
    options.target = target;
    Helper::setCompileContext(options);

    if (checkOnly && type == "obj") {
        std::cerr << "错误: --check 与 --type=obj 不能同时使用\n"
                  << "  处理: 只做检查时去掉 --type=obj；要生成目标文件时去掉 --check\n";
        exitCode = 1;
        return false;
    }
    if (type == "obj" && !options.links.empty()) {
        std::cerr << "错误: --link 只用于生成可执行文件，不能与 --type=obj 同时使用\n"
                  << "  处理: 去掉 --link，或去掉 --type=obj 以链接可执行文件\n";
        exitCode = 1;
        return false;
    }
    if (files.empty()) {
        std::cerr << "错误: 没有指定源文件\n"
                  << "  处理: 用 c-- 源文件... 编译，或在项目目录中用 c-- build 构建\n";
        exitCode = 1;
        return false;
    }
    if (emitIR && (checkOnly || !type.empty() || !options.links.empty())) {
        std::cerr << "错误: --emit-ir 不能与 --check、--type 或 --link 同时使用\n";
        exitCode = 1;
        return false;
    }
    if (checkOnly && !options.links.empty()) {
        std::cerr << "错误: --check 不执行链接，不能与 --link 同时使用\n";
        exitCode = 1;
        return false;
    }
    const bool ios = platform == "ios" || platform == "ios-simulator";
    const bool android = platform == "android";
    if (type == "app" && !ios && !android) {
        std::cerr << "错误: --type=app 目前只用于 android、ios 和 ios-simulator\n"
                  << "  处理: 桌面程序用 --type=cli。Android 用 --platform=android --type=app。iOS 用 --platform=ios 或 ios-simulator，再加 --type=app。\n";
        exitCode = 1;
        return false;
    }
    if (ios && type != "app" && type != "obj") {
        std::cerr << "错误: iOS 没有命令行程序\n"
                  << "  处理: 用 --type=app 打 IPA，或用 --type=obj 只生成目标文件。\n";
        exitCode = 1;
        return false;
    }
    const char* suffix = "";
    if (checkOnly) {
        options.emit = backend::Emit::None;
    } else if (emitIR) {
        options.emit = backend::Emit::IRText;
        suffix = ".ll";
    } else if (type == "obj") {
        options.emit = backend::Emit::Object;
        suffix = ".o";
    } else if (type == "app") {
        options.emit = backend::Emit::Executable;
        if (android) {
            options.packageApk = true;
            suffix = ".apk";
        } else {
            options.packageIosApp = true;
            suffix = ".ipa";
        }
    } else {
        // 未指定 --type 时默认 cli；文本 IR 仅由 --emit-ir 产出。
        options.emit = backend::Emit::Executable;
    }
    if (!checkOnly && options.output.empty())
        options.output = defaultOutputName(files.front(), suffix);
    return true;
}

// 编译输入可能来自 CMD/PowerShell 的绝对 Windows 路径（反斜杠），而导入路径
// 在内部用 '/' 拼接。项目根解析必须同时识别两种分隔符，否则绝对入口会把
// 项目根误判成 "."，本地 import 全部变成 ./模块.c--。
static size_t lastPathSeparator(const std::string& path) {
    size_t slash = path.find_last_of('/');
#ifdef _WIN32
    size_t backslash = path.find_last_of('\\');
    if (backslash != std::string::npos && (slash == std::string::npos || backslash > slash))
        slash = backslash;
#endif
    return slash;
}

static std::string directoryOf(const std::string& file) {
    size_t slash = lastPathSeparator(file);
    return slash == std::string::npos ? "." : file.substr(0, slash);
}

static std::string canonical(const std::string& file) {
#ifndef _WIN32
    char* resolved = ::realpath(file.c_str(), nullptr);
    if (resolved) {
        std::string result = resolved;
        std::free(resolved);
        return result;
    }
#endif
    return file;
}

// 项目根是最近一层包含 config.json 的祖先目录；找不到时取入口文件所在目录。
static std::string findProjectRoot(const std::string& entry) {
    const std::string fallback = directoryOf(entry);
    std::string dir = directoryOf(canonical(entry));
    for (;;) {
        if (access((dir + "/config.json").c_str(), R_OK) == 0) return dir;
        size_t slash = lastPathSeparator(dir);
        if (slash == std::string::npos || dir.empty() || dir == "/") break;
        dir = slash == 0 ? "/" : dir.substr(0, slash);
    }
    return fallback;
}

int Helper::drive(std::string file) {
    if (compilePlatform.empty() || compileArch.empty()) {
        backend::Options fallback;
        setCompileContext(fallback);
    }
    // 同一个文件可能以相对路径、绝对路径或带 ./ 的写法出现，统一按规范路径去重，
    // 与 load() 使用同一套键；否则会解析出两个 Parser，导致符号重复。
    std::string key = canonical(file);
    if (Helper::pkg.find(key) != Helper::pkg.end()) return 0;
    if (Helper::projectRoot.empty()) Helper::projectRoot = findProjectRoot(file);
    if (Helper::entry.empty()) Helper::entry = key;
    // 键用规范路径，Lexer 保留命令行里的写法，报错时显示用户输入的文件名。
    // 只用 unique_ptr 临时持有：Parser 构造失败（语法错误）时 Lexer 随析构释放，
    // 表插入自身抛 bad_alloc 时也不会漏掉 Parser。
    std::unique_ptr<Parser> parser(new Parser(new Lexer(file)));
    Helper::pkg[key] = parser.get();
    parser.release();
    return 0;
}

Parser* Helper::load(const std::string& file, const std::string& module, bool isStd, const std::string& root,
                     const std::string& packageName) {
    static std::set<std::string> loading;
    std::string key = canonical(file);
    auto found = Helper::pkg.find(key);
    if (found != Helper::pkg.end() && found->second) return found->second;
    if (!loading.insert(key).second) return nullptr;   // 循环导入
    std::unique_ptr<Parser> parser;
    try {
        parser.reset(new Parser(new Lexer(key), module, isStd, root, packageName));
    } catch (...) {
        loading.erase(key);
        throw;
    }
    loading.erase(key);
    Helper::pkg[key] = parser.get();
    return parser.release();
}

void Helper::reset() {
    // Parser 之间通过 imports 相互引用（被导入者的指针），但所有权都在 pkg 里，
    // 每个 Parser 只 delete 自己的 Lexer —— 所以逐个 delete 不会重复释放。
    for (auto& entry : pkg) delete entry.second;
    pkg.clear();
    entry.clear();
    projectRoot.clear();
    packageRoots.clear();
    compilePlatform.clear();
    compileArch.clear();
    compileFeatures.clear();
    // stdRoot 由命令行入口设置，跨目标复用，这里不动。
}

Parser* Helper::contextParser() {
    if (Helper::pkg.empty()) return nullptr;
    if (!Helper::entry.empty()) {
        auto it = Helper::pkg.find(Helper::entry);
        if (it != Helper::pkg.end() && it->second) return it->second;
    }
    return Helper::pkg.begin()->second;
}

void Helper::semanticAnalysis(){
    std::map<std::string, FunctionDeclaration*> foreignSymbols;
    // 标准异常类不属于任何文件，但同样要校验（基类、字段类型）。
    // 每个 Parser 的 classTable 都注册了这些类，用入口模块做上下文即可。
    if (Parser* context = Helper::contextParser()) {
        for (ObjectDeclaration* cls : builtinClasses()) cls->semanticAnalysis(context, nullptr);
    }
    // 逐条顶层声明分析：单个声明出错不阻止后面继续检查，
    // 这样一次编译能给出尽可能多的独立问题，而不是每次只报第一个。
    // 顶层声明的错误在这里捕获，函数体/语句块里的错误在恢复点就地输出 ——
    // 两条路径都通过 sem::emitError，计数已经记在 Parser 上。
    // 所以这里不再自己 ++errors：那会与下面的 errorCount() 重复统计，
    // 同一个错误被算两次。判定「整体是否失败」只看 Parser 上的计数。
    for (const auto& entry : Helper::pkg) {
        Parser* parser = entry.second;
        if (!parser) continue;
        for (Node* node : parser->body) {
            try {
                if (auto* fn = as<FunctionDeclaration>(node)) {
                    if (fn->isExtern) {
                        auto key = fn->name().spell().str();
                        auto inserted = foreignSymbols.emplace(key, fn);
                        if (!inserted.second) {
                            auto* previous = inserted.first->second;
                            bool same = previous->resultType() == fn->resultType() && previous->nparams == fn->nparams;
                            for (size_t i = 0; same && i < fn->nparams; ++i)
                                same = previous->paramType(i) == fn->paramType(i);
                            if (!same) throw ParseException(parser->lexer, fn->name(), "跨模块 extern 符号签名冲突: " + key);
                        }
                    }
                }
                node->semanticAnalysis(parser, nullptr);
            } catch (const ParseException& e) {
                sem::emitError(parser, e);
            } catch (const LexerException& e) {
                sem::emitError(parser, e);
            }
        }
    }
    int errors = 0;
    for (const auto& entry : Helper::pkg) {
        if (!entry.second) continue;
        errors += entry.second->errorCount();
        if (entry.second->suppressed()) {
            // 输出被截断：告诉用户还有多少条没显示，避免误以为只有这些。
            const int hidden = entry.second->errorCount() - sem::kMaxReportedErrors;
            std::cerr << "错误过多，已省略 " << (hidden > 0 ? hidden : 1)
                      << " 条（只显示前 " << sem::kMaxReportedErrors << " 条）\n";
        }
    }
    if (errors) throw ReportedError();
}

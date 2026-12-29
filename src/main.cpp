#include "lexer/Token.h"
#include "lexer/Lexer.h"
#include "exception/Diagnostic.h"
#include "exception/ParseException.h"
#include "exception/LexerException.h"
#include "parse/Helper.h"
#include "parse/Sem.h"
#include "parse/CompileSession.h"
#include "backend/Driver.h"
#include "backend/Target/MobilePackage.h"
#include "build/Project.h"
#include <cstdlib>
#include <iostream>
#include <map>
#include <new>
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

// 前端诊断统一从这里打印：异常本身不再产生输出，方便在库模式下复用。
static int reportFrontendError(const ParseException& e) {
    diagnostic::emit(e.report(), diagnostic::colorSupported());
    return 1;
}

static int reportFrontendError(const LexerException& e) {
    diagnostic::emit(e.report(), diagnostic::colorSupported());
    return 1;
}

// 未预期的异常不能静默失败：区分「源码/环境问题」（std::runtime_error）、
// 内存不足、标准异常与非标准异常，让用户分得清「源码有错」和「编译器缺陷」。
// 本函数只在 catch 块里调用 —— 其中的 `throw;` 重新抛出当前正在处理的异常，
// 因此即使异常从没有专门 catch 的路径（例如 build 入口、参数准备）逃到这里，
// 也仍会走一遍针对性的报告。
static int reportUnexpectedException() {
    try {
        throw;
    } catch (const ParseException& e) {
        return reportFrontendError(e);
    } catch (const LexerException& e) {
        return reportFrontendError(e);
    } catch (const ReportedError&) {
        return 1;   // 诊断已在语义分析里逐条输出
    } catch (const std::bad_alloc&) {
        std::cerr << "错误: 内存不足，编译中止\n"
                  << "  原因: 源文件、函数体或同时加载的模块超出可用内存\n"
                  << "  处理: 拆分源文件/函数后重试，或增加可用内存\n";
    } catch (const std::runtime_error& e) {
        std::cerr << "错误: " << e.what() << "\n";
    } catch (const std::exception& e) {
        std::cerr << "错误: 编译器内部异常: " << e.what() << "\n"
                  << "  处理: 这通常是编译器缺陷，请附上源码与命令行报告该问题\n";
    } catch (...) {
        std::cerr << "错误: 编译器内部出现未知异常（非 std::exception）\n"
                  << "  处理: 这通常是编译器缺陷，请附上源码与命令行报告该问题\n";
    }
    return 1;
}

// 编译一组已经准备好的入口：先做前端检查，再交给后端。
static int compileEntry(const std::string& entry, const std::string& projectRoot,
                        const std::map<std::string, std::string>& packageRoots, const backend::Options& options,
                        const std::vector<std::string>& warningFlags = {}) {
    // 每个目标自己的警告策略：先复位成默认全开，再应用该目标的开关。
    {
        std::string err;
        if (!sem::warnings::apply(warningFlags, err)) {
            std::cerr << "错误: " << err << "\n";
            return 1;
        }
    }
    if (!projectRoot.empty()) Helper::projectRoot = projectRoot;
    Helper::packageRoots = packageRoots;

    // build 模式下 runBuild 会在同一个进程里编译多个目标（单目标走同进程
    // compileOne，多目标才 posix_spawn 子进程）。上一个目标的 Parser/Lexer/AST
    // 归 Helper::pkg 持有，不释放就会一路累积到进程退出。
    // 在**编译前**复位：一个目标都还没开始，清掉的一定是上一个目标的残留。
    Helper::reset();
    // reset() 会清掉这两个字段（它们随源码集合一起失效），重新装上本目标的值。
    if (!projectRoot.empty()) Helper::projectRoot = projectRoot;
    Helper::packageRoots = packageRoots;
    Helper::setCompileContext(options);

    try {
        if (options.packageApk || options.packageIosApp) {
            return backend::packageMobile(options, [&](backend::Options compileOpts) {
                Helper::reset();
                if (!projectRoot.empty()) Helper::projectRoot = projectRoot;
                Helper::packageRoots = packageRoots;
                Helper::setCompileContext(compileOpts);
                Helper::drive(entry);
                Helper::semanticAnalysis();
                return backend::compile(compileOpts);
            });
        }
        Helper::drive(entry);
        Helper::semanticAnalysis();
        return backend::compile(options);
    } catch (const ParseException& e) {
        return reportFrontendError(e);
    } catch (const LexerException& e) {
        return reportFrontendError(e);
    } catch (const ReportedError&) {
        return 1;   // 诊断已在语义分析里逐条输出
    } catch (const std::runtime_error& e) {
        std::cerr << "错误: " << e.what() << "\n";
        return 1;
    } catch (...) {
        return reportUnexpectedException();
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

static int runMain(int argc, char* argv[]){
    // 前端状态是进程级单例（见 CompileSession.h）。守卫保证同一进程内
    // 只有一个编译会话；并发/嵌套进入会在这里得到明确诊断而不是写坏共享表。
    CompileSession session;
    // 编译结束时主动释放 Parser/Lexer/AST。原来依靠进程退出时的静态析构，
    // 但静态析构顺序不受控（且泄漏检查工具常在它之前收尾），常驻进程里
    // 这些 AST 会一路累积。放在这里，释放时机与编译会话结束严格对齐。
    struct FrontendReset {
        ~FrontendReset() { Helper::reset(); }
    } frontendReset;

    Token::setBinOpPrecedence();

    backend::Options options;
    {
        // 先解析可执行文件本身（跟随 symlink），再取目录：
        // 否则 `build-test/c-- -> build-test-new/c--` 会错用旧目录里的 libcminus_rt.a。
        std::string self = argv[0];
#ifndef _WIN32
        char resolved[PATH_MAX];
        if (realpath(self.c_str(), resolved)) self = resolved;
#else
        char resolved[MAX_PATH];
        DWORD n = GetFullPathNameA(self.c_str(), MAX_PATH, resolved, nullptr);
        if (n > 0 && n < MAX_PATH) self = resolved;
#endif
        size_t slash = self.find_last_of("/\\");
        options.exeDir = slash == std::string::npos ? "." : self.substr(0, slash);
        Helper::stdRoot = findStdRoot(options.exeDir);
    }

    // `c-- build [目标名...] [--all]`：按项目配置构建。
    if (argc >= 2 && std::string(argv[1]) == "build") {
        std::vector<std::string> args(argv + 2, argv + argc);
        return build::runBuild(args, argv[0], options,
                               [](const build::CompileRequest& request) {
                                   return compileEntry(request.entry, request.projectRoot, request.packageRoots,
                                                       request.options, request.warningFlags);
                               });
    }

    std::vector<std::string> files;
    int exitCode = 0;
    if (!Helper::parseArguments(argc, argv, options, files, exitCode)) return exitCode;

    // 直接编译时，若入口属于某个项目目标，则准备该目标的依赖包。
    std::map<std::string, std::string> packageRoots;
    std::string projectRoot;
    try {
        for (const std::string& file : files) build::prepareDirectCompile(file, packageRoots, projectRoot, &options);
    } catch (const std::runtime_error& e) {
        std::cerr << "错误: " << e.what() << "\n";
        return 1;
    }

    try {
        auto compileOnce = [&](backend::Options compileOpts) {
            Helper::reset();
            if (!projectRoot.empty()) Helper::projectRoot = projectRoot;
            Helper::packageRoots = packageRoots;
            Helper::setCompileContext(compileOpts);
            for (const std::string& file : files) {
                if (!projectRoot.empty()) Helper::projectRoot = projectRoot;
                Helper::packageRoots = packageRoots;
                Helper::drive(file);
            }
            Helper::semanticAnalysis();
            return backend::compile(compileOpts);
        };
        if (options.packageApk || options.packageIosApp)
            return backend::packageMobile(options, compileOnce);
        return compileOnce(options);
    } catch (const ParseException& e) {
        return reportFrontendError(e);
    } catch (const LexerException& e) {
        return reportFrontendError(e);
    } catch (const ReportedError&) {
        return 1;   // 诊断已在语义分析里逐条输出
    } catch (const std::runtime_error& e) {
        std::cerr << "错误: " << e.what() << "\n";
        return 1;
    } catch (...) {
        // 其余编译期异常转成普通失败退出码，并给出可诊断的信息。
        return reportUnexpectedException();
    }
}

// 进程入口：runMain 之外（参数准备、build 入口、会话守卫等）抛出的异常
// 也在这里统一转成诊断。以前这些路径直接越过 main，bad_alloc 之类会让
// 进程 terminate（退出码 134/SIGABRT），看起来是编译器崩溃。
int main(int argc, char* argv[]) {
    try {
        return runMain(argc, argv);
    } catch (...) {
        return reportUnexpectedException();
    }
}

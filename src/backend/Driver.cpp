#include "Driver.h"
#include "AArch64/AArch64TargetMachine.h"

#include "../irgen/Generator.h"
#include "../ir/Module.h"
#include "Target/NativeABI.h"
#include "SelectionDAG/SelectionDAG.h"
#include "IRTranslator/IRTranslator.h"
#include "CodeGen/CodeGenPassPipeline.h"
#include "Passes/DeepOptimize.h"
#include "X86/X86InstrSelect.h"
#include "MC/MCObject.h"
#include "MC/MachOWriter.h"
#include "MC/ELFWriter.h"
#include "MC/COFFWriter.h"
#include "X86/X86TargetMachine.h"
#include "Target/Linker.h"
#include "Target/GlobalData.h"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>

#ifdef _WIN32
#include <direct.h>
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace backend {

namespace {

// Keep staging beside the destination so publication is a same-filesystem
// rename. Each invocation owns its directory, including during error cleanup.
class StagedOutput {
public:
    explicit StagedOutput(const std::string& destination) : destination_(destination) {
        static std::atomic<unsigned long> sequence{0};
#ifdef _WIN32
        const auto pid = GetCurrentProcessId();
        const auto separator = destination.find_last_of("/\\");
#else
        const auto pid = getpid();
        const auto separator = destination.find_last_of('/');
#endif
        const auto parent = separator == std::string::npos ? std::string() : destination.substr(0, separator + 1);
        // 暂存产物沿用目标文件名：Windows 上 MinGW 对无 .exe 的 -o 会擅自加后缀，
        // 固定写成 output 再 rename 会找不到文件（「无法发布输出」）。
        const std::string base = separator == std::string::npos
            ? destination : destination.substr(separator + 1);
        const std::string productName = base.empty() ? std::string("output") : base;
        for (unsigned attempt = 0; attempt < 128; ++attempt) {
            const std::string directory = parent + ".cminus-stage-" + std::to_string(pid) +
                                          "-" + std::to_string(sequence++);
#ifdef _WIN32
            const std::string object = directory + "\\input.o";
            const std::string product = directory + "\\" + productName;
            const int rc = _mkdir(directory.c_str());
#else
            const std::string object = directory + "/input.o";
            const std::string product = directory + "/" + productName;
            const int rc = mkdir(directory.c_str(), 0700);
#endif
            if (rc == 0) {
                directory_ = directory;
                object_ = object;
                product_ = product;
                return;
            }
            if (errno != EEXIST) break;
        }
        throw irgen::Error("", 0, 0, "无法建立输出暂存目录: " + destination);
    }

    StagedOutput(const StagedOutput&) = delete;
    StagedOutput& operator=(const StagedOutput&) = delete;

    ~StagedOutput() {
        std::remove(object_.c_str());
        std::remove(product_.c_str());
#ifdef _WIN32
        _rmdir(directory_.c_str());
#else
        rmdir(directory_.c_str());
#endif
    }

    const std::string& object() const { return object_; }
    const std::string& product() const { return product_; }

    bool publish() const {
#ifdef _WIN32
        if (MoveFileExA(product_.c_str(), destination_.c_str(), MOVEFILE_REPLACE_EXISTING)) return true;
#else
        if (std::rename(product_.c_str(), destination_.c_str()) == 0) return true;
#endif
        std::cerr << "无法发布输出: " << destination_ << "\n";
        return false;
    }

private:
    std::string destination_;
    std::string directory_;
    std::string object_;
    std::string product_;
};

enum class NativeFamily { Unsupported, MacOS, Linux, Windows };

#if defined(__aarch64__) || defined(_M_ARM64)
constexpr bool hostArm64 = true;
#else
constexpr bool hostArm64 = false;
#endif

bool useArm64(const std::string& target) {
    if (target.empty() || target.substr(target.find_last_of('-') + 1) == "host")
        return hostArm64;
    return target.substr(target.find_last_of('-') + 1) == "arm64";
}

NativeFamily nativeFamily(const std::string& target) {
    auto dash = target.find('-');
    const auto os = target.substr(0, dash);
    const auto cpu = target.empty() ? "host" : target.substr(dash + 1);
    if (cpu != "host" && cpu != "x86_64" && cpu != "x64" && cpu != "arm64")
        return NativeFamily::Unsupported;
    if (os == "macos") return NativeFamily::MacOS;
    if (os == "linux") return NativeFamily::Linux;
    if (os == "windows") return NativeFamily::Windows;
    if (!os.empty() && os != "host") return NativeFamily::Unsupported;
#if defined(__APPLE__)
    return NativeFamily::MacOS;
#elif defined(_WIN32)
    return NativeFamily::Windows;
#else
    return NativeFamily::Linux;
#endif
}

bool supportsNativeOutput(const std::string& target, bool objectOnly) {
    const auto family = nativeFamily(target);
    return family != NativeFamily::Unsupported &&
        (objectOnly || (family == nativeFamily("") && useArm64(target) == useArm64("")));
}

const char* codegenTriple(NativeFamily family) {
    switch (family) {
        case NativeFamily::Linux: return "x86_64-unknown-linux-gnu";
        case NativeFamily::Windows: return "x86_64-pc-windows-gnu";
        case NativeFamily::MacOS:
        default: return "x86_64-apple-macos";
    }
}

bool copyFile(const std::string& from, const std::string& to) {
    std::ifstream in(from, std::ios::binary);
    if (!in) return false;
    std::ofstream out(to, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    char buffer[64 * 1024];
    while (in) {
        in.read(buffer, sizeof buffer);
        const std::streamsize got = in.gcount();
        if (got > 0) out.write(buffer, got);
    }
    out.flush();
    return !in.bad() && static_cast<bool>(out);
}

// 缓存写入先落同目录唯一临时名再 rename：并发构建与中途失败都不会留下半截目标文件。
bool publishFile(const std::string& from, const std::string& to, std::string& error) {
    static std::atomic<unsigned long> sequence{0};
#ifdef _WIN32
    const auto pid = GetCurrentProcessId();
#else
    const auto pid = getpid();
#endif
    const std::string temp = to + ".tmp-" + std::to_string(pid) + "-" + std::to_string(sequence++);
    if (!copyFile(from, temp)) {
        std::remove(temp.c_str());
        error = "无法写入 " + to;
        return false;
    }
#ifdef _WIN32
    if (!MoveFileExA(temp.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING)) {
#else
    if (std::rename(temp.c_str(), to.c_str()) != 0) {
#endif
        std::remove(temp.c_str());
        error = "无法替换 " + to;
        return false;
    }
    return true;
}

} // namespace

bool composeTarget(const std::string& platform, const std::string& arch,
                   std::string& target, std::string& error) {
    target.clear();
    if (platform.empty() && arch.empty()) return true;
    if (platform == "android" || platform == "ios" || platform == "ipados") {
        error = "平台 " + platform + " 尚未实现";
        return false;
    }
    if (!platform.empty() && platform != "windows" && platform != "linux" && platform != "macos") {
        error = "未知平台: " + platform;
        return false;
    }
    if (arch == "riscv64") {
        // 与帮助文本一致：已预留但尚未实现，区别于拼写错误。
        error = "架构 riscv64 尚未实现";
        return false;
    }
    if (!arch.empty() && arch != "arm64" && arch != "aarch64" && arch != "x86_64" && arch != "x64" && arch != "x86" && arch != "i386") {
        error = "未知架构: " + arch;
        return false;
    }
    if (arch == "aarch64") target = (platform.empty() ? "host" : platform) + std::string("-arm64");
    else if (platform.empty()) target = "host-" + arch;
    else target = platform + "-" + (arch.empty() ? "host" : arch);
    return true;
}

bool isReservedOption(const std::string&) {
    return false;
}

int compile(const Options& options) {
    if (options.emit == Emit::None) return 0;

    std::string output = options.output.empty()
        ? (options.emit == Emit::Object ? "a.o" :
           options.emit == Emit::Executable ? "a.out" : "a.ll")
        : options.output;

    try {
        const char* check = std::getenv("CM_CODEGEN_CHECK");
        const bool codegenDiag = check && *check && std::string(check) != "0";
        // Emit::Auto 已不再由命令行设置；诊断环境变量在 cli/obj 路径上仍可用。
        const bool legacyCheck = options.emit == Emit::Auto && codegenDiag;
        const bool explicitNative = options.emit == Emit::Object || options.emit == Emit::Executable;
        if (explicitNative || legacyCheck) {
            const char* objectOverride = codegenDiag ? std::getenv("CM_CODEGEN_OBJ") : nullptr;
            const bool overrideObject = objectOverride && *objectOverride;
            const bool wantObject = options.emit == Emit::Object || overrideObject;
            const bool stopAtFrame = codegenDiag && std::getenv("CM_CODEGEN_STOP_AT_FRAME");
            if (wantObject && stopAtFrame) {
                std::cerr << "无法同时请求目标文件并在帧布局后停止\n";
                return 1;
            }
            const bool emitNative = !stopAtFrame;
            if (emitNative && !supportsNativeOutput(options.target, wantObject)) {
                std::cerr << "原生产物目前仅支持 macos/linux/windows 的 x86-64 和 arm64"
                          << (wantObject ? " 目标文件" : "（可执行文件需在对应系统和架构上链接）")
                          << "\n";
                return 1;
            }
            const NativeFamily family = nativeFamily(options.target);
#ifdef _WIN32
            // MinGW 为无扩展名的可执行文件补 .exe，暂存和发布必须使用同一路径。
            if (!wantObject) {
                const auto slash = output.find_last_of("/\\");
                if (output.find('.', slash == std::string::npos ? 0 : slash + 1) == std::string::npos)
                    output += ".exe";
            }
#endif
            std::unique_ptr<StagedOutput> staged;
            if (emitNative)
                staged.reset(new StagedOutput(overrideObject ? objectOverride : output));
            // 目标文件的真实落点只在这里算一次；Pass-only 路径没有暂存目录。
            const std::string objectPath = !emitNative
                ? std::string()
                : (wantObject ? staged->product() : staged->object());

            // 整程序对象缓存命中：直接复用目标文件，跳过 IR 生成、指令选择与编码。
            const bool fromCache = emitNative && options.objectCacheHit &&
                                   !options.objectCache.empty() &&
                                   copyFile(options.objectCache, objectPath);
            if (!fromCache) {
                irgen::LoopSafepoints loops;
                loops.enabled = options.loopSafepoints;
                loops.poll = options.pollSafepoints;
                irgen::generateModule([&](cminus::ir::Module& module) {
                    std::string error;
                    // mid-end deep：内联+化简；惯用法收指令在 SelectionDAG（setDeepOptimize）。
                    if (options.deepOptimize) runDeepOptimize(module);
                    const bool arm = useArm64(options.target);
                    if (emitNative && family == NativeFamily::Windows) {
                        for (const auto& function : module.functions())
                            if (function->name().rfind("cm_ffi_thunk_", 0) == 0)
                                throw std::runtime_error("用户 extern 当前仅支持 Linux/macOS，Windows C ABI 尚未验收");
                    }
                    if (emitNative && !checkNativeABI(module, error))
                        throw irgen::Error("", 0, 0, error);
                    std::string triple = codegenTriple(family);
                    if (arm) triple.replace(0, 6, "aarch64");
                    std::unique_ptr<TargetMachine> target(TargetRegistry::getTarget(triple));
                    if (!target)
                        throw irgen::Error("", 0, 0, "不支持的后端目标: " + triple);

                    std::vector<cminus::ir::Function*> functions;
                    for (const auto& function : module.functions())
                        if (!function->isDeclaration()) functions.push_back(function.get());

                    CodeGenPassPipeline codegenPipeline;
                    codegenPipeline.setTarget(*target);
                    codegenPipeline.setDeepOptimize(options.deepOptimize);
                    if (!emitNative) {
                        for (auto* function : functions) {
                            MachineFunction machineFunction(function->name());
                            if (!codegenPipeline.run(*function, machineFunction, error))
                                throw irgen::Error("", 0, 0, "后端 Pass 管线失败: " + error);
                        }
                        return;
                    }

                    // 指令选择：机器 IR -> MC 指令。任何未实现的形式都要报错，
                    // 不能静默产出语义不同的代码。
                    X86InstrSelect selector;
                    // 全局变量进数据段：初始化器在这里序列化成字节，
                    // 其中的符号地址变成目标文件重定位。
                    MCGlobal global;
                    MCObjectBuilder objectBuilder;
                    if (!objectBuilder.build(functions.size(),
                        [&](size_t index, MCFunction& mc, std::string& selectError) {
                            MachineFunction fn(functions[index]->name());
                            if (!codegenPipeline.run(*functions[index], fn, selectError)) {
                                selectError = "后端 Pass 管线失败: " + selectError;
                                return false;
                            }
                            if (arm ? aarch64::select(fn, mc, selectError) : selector.select(fn, mc, selectError)) return true;
                            selectError = "指令选择失败（" + fn.name() + "）: " + selectError;
                            return false;
                        }, module.globals().size(),
                        [&](size_t index, std::string& globalError) -> const MCGlobal* {
                            if (!serializeGlobalData(module, *module.globals()[index], global, globalError))
                                return nullptr;
                            return &global;
                        }, error))
                        throw irgen::Error("", 0, 0, "目标文件布局失败: " + error);

                    std::ofstream stream(objectPath, std::ios::binary | std::ios::trunc);
                    if (!stream) throw irgen::Error("", 0, 0, "无法打开目标文件: " + objectPath);
                    bool wrote = false;
                    if (family == NativeFamily::Linux) {
                        ELFWriter writer(arm);
                        wrote = writer.write(objectBuilder.sections(), objectBuilder.symbols(),
                                             stream, error);
                    } else if (family == NativeFamily::Windows) {
                        COFFWriter writer(arm);
                        wrote = writer.write(objectBuilder.sections(), objectBuilder.symbols(),
                                             stream, error);
                    } else {
                        MachOWriter writer(arm);
                        wrote = writer.write(objectBuilder.sections(), objectBuilder.symbols(),
                                             stream, error);
                    }
                    if (!wrote) throw irgen::Error("", 0, 0, error);
                    stream.close();
                    if (!stream) throw irgen::Error("", 0, 0, "无法关闭目标文件: " + objectPath);
                }, options.debugInfo, loops);

                // 只跑 Pass 管线（--check 的旧环境变量路径）时不产生任何产物。
                if (!emitNative) return 0;
                // 回填缓存；写缓存失败不影响本次编译结果。
                if (!options.objectCache.empty()) {
                    std::string cacheError;
                    if (!publishFile(objectPath, options.objectCache, cacheError))
                        std::cerr << "警告: 对象缓存写入失败: " << cacheError << "\n";
                }
            }

            if (wantObject) return staged->publish() ? 0 : 1;

            Linker::Input linkInput;
            linkInput.objectPath = staged->object();
            linkInput.runtimeLib = options.exeDir.empty()
                ? std::string("libcminus_rt.a")
                : options.exeDir + "/libcminus_rt.a";
            linkInput.outputPath = staged->product();
            linkInput.arch = useArm64(options.target) ? "arm64" : "x86_64";
            linkInput.extraObjects = options.links;

            Linker linker;
            int linkRc = linker.link(linkInput);

            if (linkRc != 0) return linkRc;
            return staged->publish() ? 0 : 1;
        }

        StagedOutput staged(output);
        std::ofstream os(staged.product(), std::ios::binary | std::ios::trunc);
        if (!os) {
            std::cerr << "无法写入 " << output << "\n";
            return 1;
        }
        irgen::LoopSafepoints loops;
        loops.enabled = options.loopSafepoints;
        loops.poll = options.pollSafepoints;
        irgen::generate(os, options.debugInfo, loops);
        os.close();
        if (!os) {
            std::cerr << "写入 " << output << " 失败\n";
            return 1;
        }
        return staged.publish() ? 0 : 1;
    } catch (const irgen::Error& e) {
        if (!e.file.empty())
            std::cerr << e.file << ":" << e.row << ":" << e.col << ": 错误: " << e.what() << "\n";
        else
            std::cerr << "错误: " << e.what() << "\n";
        return 1;
    } catch (const std::exception& e) {
        // 与其它失败路径共用退出码 1：脚本按「非零即失败」判定，
        // 返回 2 会让同一类失败在 CI 里看起来是另一种结果。
        std::cerr << "内部错误: " << e.what() << "\n";
        return 1;
    }
}

} // namespace backend

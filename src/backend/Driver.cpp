#include "Driver.h"
#include "AArch64/AArch64TargetMachine.h"

#include "../irgen/Generator.h"
#include "../ir/Module.h"
#include "../parse/Helper.h"
#include "Target/NativeABI.h"
#include "SelectionDAG/SelectionDAG.h"
#include "IRTranslator/IRTranslator.h"
#include "CodeGen/CodeGenPassPipeline.h"
#include "Passes/DeepOptimize.h"
#include "Passes/DefaultOptimize.h"
#include "X86/X86InstrSelect.h"
#include "MC/MCObject.h"
#include "MC/MachOWriter.h"
#include "MC/ELFWriter.h"
#include "MC/COFFWriter.h"
#include "X86/X86TargetMachine.h"
#include "Target/Linker.h"
#include "Target/GlobalData.h"
#include "PhaseTiming.h"

#include <atomic>
#include <cerrno>
#include <climits>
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
#include <sys/wait.h>
#include <spawn.h>
#include <unistd.h>
extern char** environ;
#endif

namespace backend {

namespace {

class PhaseTimingGuard {
public:
    explicit PhaseTimingGuard(bool enabled) : enabled_(enabled) {
        PhaseTiming::reset();
        PhaseTiming::setEnabled(enabled);
    }
    ~PhaseTimingGuard() {
        if (enabled_) PhaseTiming::report(std::cerr);
        PhaseTiming::setEnabled(false);
    }
    PhaseTimingGuard(const PhaseTimingGuard&) = delete;
    PhaseTimingGuard& operator=(const PhaseTimingGuard&) = delete;

private:
    bool enabled_;
};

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

enum class NativeFamily { Unsupported, MacOS, Linux, Windows, Android, IOS, IOSSimulator };

std::string targetOs(const std::string& target) {
    const auto dash = target.find_last_of('-');
    if (dash == std::string::npos) return target;
    return target.substr(0, dash);
}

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
    const auto os = target.empty() ? std::string("host") : targetOs(target);
    const auto cpu = target.empty() ? std::string("host") : target.substr(target.find_last_of('-') + 1);
    if (cpu != "host" && cpu != "x86_64" && cpu != "x64" && cpu != "arm64")
        return NativeFamily::Unsupported;
    if (os == "macos") return NativeFamily::MacOS;
    if (os == "linux") return NativeFamily::Linux;
    if (os == "windows") return NativeFamily::Windows;
    if (os == "android") return NativeFamily::Android;
    if (os == "ios") return NativeFamily::IOS;
    if (os == "ios-simulator") return NativeFamily::IOSSimulator;
    if (!os.empty() && os != "host") return NativeFamily::Unsupported;
#if defined(__APPLE__)
    return NativeFamily::MacOS;
#elif defined(_WIN32)
    return NativeFamily::Windows;
#else
    return NativeFamily::Linux;
#endif
}

// 运行时只在 x86-64 POSIX（macOS/Linux/iOS 模拟器）启用了信号异步抢占。
// 其余目标仍靠循环回边轮询维持 GC 与时间片进度，不能把生成代码里的轮询关掉。
bool asyncPreemptTarget(const std::string& target) {
    const NativeFamily family = nativeFamily(target);
    if (useArm64(target)) {
        // AArch64 POSIX 使用信号，Windows ARM64 使用 SuspendThread；落地区都用 x8 恢复块。
        return family == NativeFamily::Linux || family == NativeFamily::MacOS ||
               family == NativeFamily::Windows;
    }
    return family == NativeFamily::MacOS || family == NativeFamily::Linux ||
           family == NativeFamily::Android || family == NativeFamily::IOS ||
           family == NativeFamily::IOSSimulator || family == NativeFamily::Windows;
}

bool supportsNativeOutput(const std::string& target, bool objectOnly) {
    const auto family = nativeFamily(target);
    if (family == NativeFamily::Unsupported) return false;
    // Android / iOS 用 NDK 或 Xcode 交叉链接，不要求和编译器宿主是同一系统。
    if (family == NativeFamily::Android || family == NativeFamily::IOS ||
        family == NativeFamily::IOSSimulator)
        return true;
    return objectOnly || (family == nativeFamily("") && useArm64(target) == useArm64(""));
}

const char* codegenTriple(NativeFamily family) {
    switch (family) {
        case NativeFamily::Linux: return "x86_64-unknown-linux-gnu";
        case NativeFamily::Android: return "x86_64-linux-android";
        case NativeFamily::Windows: return "x86_64-pc-windows-gnu";
        case NativeFamily::IOS: return "aarch64-apple-ios";
        case NativeFamily::IOSSimulator: return "x86_64-apple-ios-simulator";
        case NativeFamily::MacOS:
        default: return "x86_64-apple-macos";
    }
}

std::string normalizeArch(std::string arch) {
    if (arch == "aarch64") return "arm64";
    if (arch == "x64") return "x86_64";
    return arch;
}

// 交叉目标的运行时不和宿主 libcminus_rt.a 混用。
std::string runtimeLibrary(const std::string& exeDir, NativeFamily family, bool arm) {
    const char* sub = nullptr;
    if (family == NativeFamily::Android) sub = arm ? "android-arm64" : "android-x86_64";
    else if (family == NativeFamily::IOS) sub = "ios-arm64";
    else if (family == NativeFamily::IOSSimulator)
        sub = arm ? "ios-simulator-arm64" : "ios-simulator-x86_64";
    if (!sub)
        return exeDir.empty() ? std::string("libcminus_rt.a") : exeDir + "/libcminus_rt.a";
    const std::string base = exeDir.empty() ? std::string(".") : exeDir;
    return base + "/rt/" + sub + "/libcminus_rt.a";
}

std::string bundleExecutableName(const std::string& bundlePath) {
    std::string name = bundlePath;
    auto slash = name.find_last_of("/\\");
    if (slash != std::string::npos) name = name.substr(slash + 1);
    if (name.size() > 4 && name.compare(name.size() - 4, 4, ".app") == 0)
        name.resize(name.size() - 4);
    if (name.empty()) name = "App";
    return name;
}

std::string bundleIdentifier(const std::string& name) {
    std::string id = "top.roc.cminus.";
    for (unsigned char c : name) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
            id.push_back(static_cast<char>(c));
        else
            id.push_back('-');
    }
    return id;
}

// 没有窗口的 .app：Info.plist 加可执行文件。签名用 ad-hoc，模拟器能装。
bool writeHeadlessIosApp(const std::string& executable, const std::string& bundlePath, bool simulator) {
#ifdef _WIN32
    (void)executable;
    (void)bundlePath;
    (void)simulator;
    std::cerr << "iOS 应用包需要在 macOS 上签名\n";
    return false;
#else
    if (mkdir(bundlePath.c_str(), 0755) != 0 && errno != EEXIST) {
        std::cerr << "无法建立 " << bundlePath << "\n";
        return false;
    }
    const std::string name = bundleExecutableName(bundlePath);
    const std::string dest = bundlePath + "/" + name;
    if (std::remove(dest.c_str()) != 0 && errno != ENOENT) {
        std::cerr << "无法替换 " << dest << "\n";
        return false;
    }
    if (std::rename(executable.c_str(), dest.c_str()) != 0) {
        std::cerr << "无法把可执行文件放进 " << bundlePath << "\n";
        return false;
    }
    std::ofstream plist(bundlePath + "/Info.plist");
    if (!plist) {
        std::cerr << "无法写入 Info.plist\n";
        return false;
    }
    plist << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
          << "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
          << "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
          << "<plist version=\"1.0\"><dict>\n"
          << "<key>CFBundlePackageType</key><string>APPL</string>\n"
          << "<key>CFBundleExecutable</key><string>" << name << "</string>\n"
          << "<key>CFBundleIdentifier</key><string>" << bundleIdentifier(name) << "</string>\n"
          << "<key>CFBundleName</key><string>" << name << "</string>\n"
          << "<key>CFBundleVersion</key><string>1</string>\n"
          << "<key>CFBundleShortVersionString</key><string>1.0</string>\n"
          << "<key>MinimumOSVersion</key><string>15.0</string>\n"
          << "<key>CFBundleSupportedPlatforms</key><array><string>"
          << (simulator ? "iPhoneSimulator" : "iPhoneOS") << "</string></array>\n"
          << "<key>LSRequiresIPhoneOS</key><true/>\n"
          << "<key>UIDeviceFamily</key><array><integer>1</integer><integer>2</integer></array>\n"
          << "</dict></plist>\n";
    plist.close();
    if (!plist) {
        std::cerr << "无法写完 Info.plist\n";
        return false;
    }
    const char* args[] = {"codesign", "--force", "--sign", "-", bundlePath.c_str(), nullptr};
    pid_t pid = 0;
    if (posix_spawn(&pid, "/usr/bin/codesign", nullptr, nullptr, const_cast<char**>(args), environ) != 0) {
        std::cerr << "无法运行 codesign\n";
        return false;
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        std::cerr << "codesign 失败: " << bundlePath << "\n"
                  << "  处理: 模拟器使用本机 ad-hoc 签名。真机还需要开发者证书。\n";
        return false;
    }
    return true;
#endif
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
    if (platform == "ipados") {
        error = "平台 " + platform + " 尚未实现";
        return false;
    }
    if (platform == "android" || platform == "ios" || platform == "ios-simulator") {
        if (arch.empty()) {
            error = "目标 " + platform + " 必须指定 --arch";
            return false;
        }
        const std::string cpu = normalizeArch(arch);
        if (cpu != "arm64" && cpu != "x86_64") {
            error = "未知架构: " + arch;
            return false;
        }
        if (platform == "ios" && cpu != "arm64") {
            error = "ios 真机只支持 arm64";
            return false;
        }
        target = platform + "-" + cpu;
        return true;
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

std::string canonicalOutputPath(const std::string& path) {
#ifdef _WIN32
    char resolved[MAX_PATH];
    const DWORD n = GetFullPathNameA(path.c_str(), MAX_PATH, resolved, nullptr);
    if (n > 0 && n < MAX_PATH) return std::string(resolved, n);
    return path;
#else
    char* resolved = ::realpath(path.c_str(), nullptr);
    if (resolved) {
        std::string result = resolved;
        std::free(resolved);
        return result;
    }
    if (!path.empty() && path[0] == '/') return path;
    char cwd[PATH_MAX];
    if (!::getcwd(cwd, sizeof cwd)) return path;
    return std::string(cwd) + "/" + path;
#endif
}

bool sameOutputPath(const std::string& a, const std::string& b) {
    if (canonicalOutputPath(a) == canonicalOutputPath(b)) return true;
#ifdef _WIN32
    struct _stat64 left, right;
    if (_stat64(a.c_str(), &left) == 0 && _stat64(b.c_str(), &right) == 0)
        return left.st_ino == right.st_ino && left.st_dev == right.st_dev && left.st_ino != 0;
#else
    struct stat left, right;
    if (::stat(a.c_str(), &left) == 0 && ::stat(b.c_str(), &right) == 0)
        return left.st_ino == right.st_ino && left.st_dev == right.st_dev;
#endif
    return false;
}

bool rejectProtectedOutput(const Options& options, const std::string& output) {
    const std::string out = canonicalOutputPath(output);
    const bool sourceSuffix = output.size() >= 4 && output.compare(output.size() - 4, 4, ".c--") == 0;
    bool protectedFile = sourceSuffix;
    if (!protectedFile) {
        for (const auto& item : Helper::pkg) {
            if (sameOutputPath(item.first, output) || canonicalOutputPath(item.first) == out) {
                protectedFile = true;
                break;
            }
        }
    }
    if (!protectedFile) {
        for (const std::string& link : options.links) {
            if (sameOutputPath(link, output) || canonicalOutputPath(link) == out) {
                protectedFile = true;
                break;
            }
        }
    }
    if (protectedFile) {
        std::cerr << "输出路径 " << output << " 会覆盖源文件或链接输入\n";
        return true;
    }
#ifdef _WIN32
    const DWORD attr = GetFileAttributesA(out.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
        std::cerr << "输出路径是一个目录: " << output << "\n";
        return true;
    }
#else
    struct stat info;
    if (::stat(out.c_str(), &info) == 0 && S_ISDIR(info.st_mode)) {
        std::cerr << "输出路径是一个目录: " << output << "\n";
        return true;
    }
#endif
    return false;
}

int compile(const Options& options) {
    PhaseTimingGuard timing(options.timePhases);
    if (options.emit == Emit::None) return 0;

    std::string output = options.output.empty()
        ? (options.emit == Emit::Object ? "a.o" :
           options.emit == Emit::Executable ? "a.out" : "a.ll")
        : options.output;
    if (rejectProtectedOutput(options, output)) return 1;

    try {
        const char* check = std::getenv("CM_CODEGEN_CHECK");
        const bool codegenDiag = check && *check && std::string(check) != "0";
        // Emit::Auto 已不再由命令行设置；诊断环境变量在 cli/obj 路径上仍可用。
        if (options.packageApk || options.packageIosApp) {
            std::cerr << "内部错误: 移动端打包应由 packageMobile 处理\n";
            return 1;
        }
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
                loops.backedgePoll = options.loopBackedgePoll &&
                                     !(asyncPreemptTarget(options.target) && !options.loopSafepoints);
                loops.asyncPreempt = asyncPreemptTarget(options.target);
                loops.allLoopPolls = !loops.asyncPreempt;
                irgen::generateModule([&](cminus::ir::Module& module) {
                    std::string error;
                    // 默认管线按 LLVM -O2 始终开启；--deep-optimize 再追加加重内联与位运算惯用法。
                    {
                        PhaseTiming::Scope optimize("mid-end");
                        runDefaultOptimize(module);
                        if (options.deepOptimize) runDeepOptimize(module);
                    }
                    const bool arm = useArm64(options.target);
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
                    const MCObjectFormat objectFormat =
                        (family == NativeFamily::Linux || family == NativeFamily::Android)
                            ? MCObjectFormat::ELF
                            : (family == NativeFamily::Windows ? MCObjectFormat::COFF
                                                                : MCObjectFormat::MachO);
                    MCObjectBuilder objectBuilder(
                        objectFormat,
                        arm ? MCArchitecture::AArch64 : MCArchitecture::X86_64);
                    if (!objectBuilder.build(functions.size(),
                        [&](size_t index, MCFunction& mc, std::string& selectError) {
                            MachineFunction fn(functions[index]->name());
                            if (!codegenPipeline.run(*functions[index], fn, selectError)) {
                                selectError = "后端 Pass 管线失败: " + selectError;
                                return false;
                            }
                            // IRTranslator 会重建 MachineFunction，目标级标志在管线之后再写入。
                            fn.setAsyncEntry(loops.asyncPreempt);
                            fn.setFastContext(codegenPipeline.fastContext());
                            fn.setWindowsArm64(family == NativeFamily::Windows && arm);
                            {
                                PhaseTiming::Scope selection("instruction-selection");
                                if (arm ? aarch64::select(fn, mc, selectError)
                                        : selector.select(fn, mc, selectError))
                                    return true;
                            }
                            selectError = "指令选择失败（" + fn.name() + "）: " + selectError;
                            return false;
                        }, module.globals().size(),
                        [&](size_t index, std::string& globalError) -> const MCGlobal* {
                            if (!serializeGlobalData(module, *module.globals()[index], global, globalError))
                                return nullptr;
                            return &global;
                        }, error))
                        throw irgen::Error("", 0, 0, "目标文件布局失败: " + error);

                    {
                        PhaseTiming::Scope writing("object-write");
                        std::ofstream stream(objectPath, std::ios::binary | std::ios::trunc);
                        if (!stream) throw irgen::Error("", 0, 0, "无法打开目标文件: " + objectPath);
                        bool wrote = false;
                        if (family == NativeFamily::Linux || family == NativeFamily::Android) {
                            ELFWriter writer(arm);
                            wrote = writer.write(objectBuilder.sections(), objectBuilder.symbols(),
                                                 stream, error);
                        } else if (family == NativeFamily::Windows) {
                            COFFWriter writer(arm);
                            wrote = writer.write(objectBuilder.sections(), objectBuilder.symbols(),
                                                 stream, error);
                        } else {
                            MachOPlatform machoPlatform = MachOPlatform::MacOS;
                            if (family == NativeFamily::IOS) machoPlatform = MachOPlatform::IOS;
                            else if (family == NativeFamily::IOSSimulator)
                                machoPlatform = MachOPlatform::IOSSimulator;
                            MachOWriter writer(arm, machoPlatform);
                            wrote = writer.write(objectBuilder.sections(), objectBuilder.symbols(),
                                                 stream, error);
                        }
                        if (!wrote) throw irgen::Error("", 0, 0, error);
                        stream.close();
                        if (!stream) throw irgen::Error("", 0, 0, "无法关闭目标文件: " + objectPath);
                    }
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

            const bool arm = useArm64(options.target);
            Linker::Input linkInput;
            linkInput.objectPath = staged->object();
            linkInput.runtimeLib = runtimeLibrary(options.exeDir, family, arm);
            linkInput.outputPath = staged->product();
            linkInput.arch = arm ? "arm64" : "x86_64";
            linkInput.extraObjects = options.links;
            if (family == NativeFamily::Android) linkInput.platform = "android";
            else if (family == NativeFamily::IOS) linkInput.platform = "ios";
            else if (family == NativeFamily::IOSSimulator) linkInput.platform = "ios-simulator";

#ifdef CMINUS_RUNTIME_SANITIZE
            // 只有与随编译器构建的宿主 libcminus_rt.a 对应的宿主链接使用
            // sanitizer；Android/iOS 交叉运行时是另外构建的，不带插桩。
            if (linkInput.platform.empty())
                linkInput.sanitize = CMINUS_RUNTIME_SANITIZE;
#endif

            if (!linkInput.platform.empty() && !std::ifstream(linkInput.runtimeLib).good()) {
                std::cerr << "找不到 " << linkInput.runtimeLib << "\n"
                          << "  原因: 这个目标的运行时还没编出来。\n"
                          << "  处理: 重新配置并编译 c--。Android 需要 ANDROID_NDK_HOME 或 "
                          << "~/Library/Android/sdk/ndk。iOS 需要 Xcode。\n";
                return 1;
            }

            Linker linker;
            int linkRc = linker.link(linkInput);

            if (linkRc != 0) return linkRc;
            if (options.bundleApp) {
                const bool simulator = family == NativeFamily::IOSSimulator;
                return writeHeadlessIosApp(staged->product(), output, simulator) ? 0 : 1;
            }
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
        loops.backedgePoll = options.loopBackedgePoll &&
                             !(asyncPreemptTarget(options.target) && !options.loopSafepoints);
        loops.asyncPreempt = asyncPreemptTarget(options.target);
        loops.allLoopPolls = !loops.asyncPreempt;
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

#ifndef cminus_backend_CodeGenPassPipeline_h
#define cminus_backend_CodeGenPassPipeline_h

#include "../Target/TargetMachine.h"
#include <string>
#include <vector>

namespace cminus { namespace ir { class Module; class Function; } }
namespace backend {
class MachineFunction;

class CodeGenPassPipeline {
public:
    void setTarget(const TargetMachine& target) {
        arm_ = target.name() == "AArch64";
        darwin_ = target.triple().find("apple") != std::string::npos;
        windowsX64_ = !arm_ && target.triple().find("windows") != std::string::npos;
        windowsArm64_ = arm_ && target.triple().find("windows") != std::string::npos;
        // AArch64 的 x28 快速上下文与运行时语言入口桥只安装在 macOS/Linux
        // （含 iOS 的既有 Darwin 行为）；Android 和 Windows 继续用普通入口。
        armFastContext_ = arm_ &&
            target.triple().find("windows") == std::string::npos &&
            target.triple().find("android") == std::string::npos;
        // 与 Driver::asyncPreemptTarget 一致：AArch64 在 Linux/macOS/Windows 走异步入口。
        armAsyncEntry_ = arm_ &&
            (target.triple().find("linux") != std::string::npos ||
             target.triple().find("apple") != std::string::npos ||
             target.triple().find("windows") != std::string::npos);
    }
    void setDeepOptimize(bool enabled) { deepOptimize_ = enabled; }
    bool fastContext() const { return armFastContext_; }

    bool run(cminus::ir::Function& irFunction, MachineFunction& function, std::string& error);
    bool run(cminus::ir::Module& irModule,
             std::vector<MachineFunction>& machineFunctions,
             std::string& error);

private:
    bool arm_ = false, darwin_ = false, windowsX64_ = false, armFastContext_ = false;
    bool windowsArm64_ = false, armAsyncEntry_ = false;
    bool deepOptimize_ = false;
};

} // namespace backend

#endif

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
    }
    void setDeepOptimize(bool enabled) { deepOptimize_ = enabled; }

    bool run(cminus::ir::Function& irFunction, MachineFunction& function, std::string& error);
    bool run(cminus::ir::Module& irModule,
             std::vector<MachineFunction>& machineFunctions,
             std::string& error);

private:
    bool arm_ = false, darwin_ = false, windowsX64_ = false;
    bool deepOptimize_ = false;
};

} // namespace backend

#endif

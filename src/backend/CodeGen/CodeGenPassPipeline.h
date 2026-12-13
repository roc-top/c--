#ifndef cminus_backend_CodeGenPassPipeline_h
#define cminus_backend_CodeGenPassPipeline_h

#include <string>
#include <vector>

namespace cminus { namespace ir { class Module; class Function; } }
namespace backend {
class MachineFunction;

class CodeGenPassPipeline {
public:
    void setDeepOptimize(bool enabled) { deepOptimize_ = enabled; }

    bool run(cminus::ir::Function& irFunction, MachineFunction& function, std::string& error);
    bool run(cminus::ir::Module& irModule,
             std::vector<MachineFunction>& machineFunctions,
             std::string& error);

private:
    bool deepOptimize_ = false;
};

} // namespace backend

#endif

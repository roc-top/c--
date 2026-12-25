#include "PassManager.h"
#include "../CodeGen/MachineFunction.h"
#include "../PhaseTiming.h"

#include <cstring>

namespace backend {

bool PassManager::runModule(cminus::ir::Module& module, std::string& error) {
    for (ModulePass* pass : modulePasses_) {
        if (!pass->run(module, error)) return false;
    }
    return true;
}

bool PassManager::runOnMachineFunction(MachineFunction& function, std::string& error) {
    PhaseTiming::Scope machinePasses("machine-passes");
    for (MachineFunctionPass* pass : machinePasses_) {
        const char* passName = pass->name();
        const bool registerAllocation =
            std::strcmp(passName, "greedy-register-allocation") == 0 ||
            std::strcmp(passName, "aarch64-linear-scan") == 0;
        if (registerAllocation) {
            PhaseTiming::Scope allocation("register-allocation");
            if (!pass->run(function, error)) return false;
        } else if (!pass->run(function, error)) {
            return false;
        }
        if (observer_) observer_(function, pass->name());
    }
    return true;
}

} // namespace backend

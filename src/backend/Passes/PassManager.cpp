#include "PassManager.h"
#include "../CodeGen/MachineFunction.h"

namespace backend {

bool PassManager::runModule(cminus::ir::Module& module, std::string& error) {
    for (ModulePass* pass : modulePasses_) {
        if (!pass->run(module, error)) return false;
    }
    return true;
}

bool PassManager::runOnMachineFunction(MachineFunction& function, std::string& error) {
    for (MachineFunctionPass* pass : machinePasses_) {
        if (!pass->run(function, error)) return false;
        if (observer_) observer_(function, pass->name());
    }
    return true;
}

} // namespace backend

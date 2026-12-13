#ifndef cminus_backend_PassManager_h
#define cminus_backend_PassManager_h

#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace cminus { namespace ir { class Module; } }
namespace backend { class MachineFunction; }

namespace backend {

class Pass {
public:
    virtual ~Pass() = default;
    virtual const char* name() const = 0;
};

class ModulePass : public Pass {
public:
    virtual bool run(cminus::ir::Module& module, std::string& error) = 0;
};

class MachineFunctionPass : public Pass {
public:
    virtual bool run(MachineFunction& function, std::string& error) = 0;
};

class PassManager {
public:
    // 每个 machine pass 运行后的回调。开发期用它打印机器 IR
    // （类似 LLVM 的 -print-after）。
    using Observer = std::function<void(const MachineFunction&, const char*)>;
    void setObserver(Observer observer) { observer_ = std::move(observer); }

    void addModulePass(ModulePass* pass) { modulePasses_.push_back(pass); }
    void addMachineFunctionPass(MachineFunctionPass* pass) { machinePasses_.push_back(pass); }

    bool runModule(cminus::ir::Module& module, std::string& error);
    bool runOnMachineFunction(MachineFunction& function, std::string& error);

private:
    std::vector<ModulePass*> modulePasses_;
    std::vector<MachineFunctionPass*> machinePasses_;
    Observer observer_;
};

} // namespace backend

#endif

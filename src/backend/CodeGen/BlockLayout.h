#ifndef cminus_backend_BlockLayout_h
#define cminus_backend_BlockLayout_h

#include "../Passes/PassManager.h"

namespace backend {

// 按 fallthrough 优先重排基本块：条件跳的假分支、无条件跳的目标尽量紧挨当前块，
// 让指令选择少发一条 jmp，并提高短跳命中率。
class BlockLayout : public MachineFunctionPass {
public:
    const char* name() const override { return "block-layout"; }
    bool run(MachineFunction& function, std::string& error) override;
};

} // namespace backend

#endif

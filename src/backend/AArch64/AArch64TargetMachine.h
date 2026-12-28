#pragma once
#include "../CodeGen/MachineOperand.h"
#include "../Passes/PassManager.h"
#include "../Target/TargetMachine.h"

namespace backend {
struct MCFunction;
namespace aarch64 {

class Target final : public TargetMachine {
    std::string triple_;
    TargetOptions options_;

  public:
    explicit Target(const std::string& triple) : triple_(triple) {
        options_.framePointer = true;
        options_.unwindTables = false;
    }
    std::string name() const override { return "AArch64"; }
    std::string triple() const override { return triple_; }
    const TargetOptions& options() const override { return options_; }
};

constexpr unsigned X = MachineOperand::kFirstPhysicalRegister + 256;
constexpr unsigned V = X + 32;
constexpr unsigned FP = X + 29, SP = X + 31;

class CallLowering final : public MachineFunctionPass {
    bool darwin_;
    bool fastContext_;

  public:
    CallLowering(bool darwin, bool fastContext)
        : darwin_(darwin), fastContext_(fastContext) {}
    const char* name() const override { return "aarch64-call-lowering"; }
    bool run(MachineFunction&, std::string&) override;
};
class RegisterAllocation final : public MachineFunctionPass {
    bool fastContext_;
  public:
    explicit RegisterAllocation(bool fastContext = false) : fastContext_(fastContext) {}
    const char* name() const override { return "aarch64-linear-scan"; }
    bool run(MachineFunction&, std::string&) override;
};
class FrameLowering final : public MachineFunctionPass {
  public:
    const char* name() const override { return "aarch64-frame-lowering"; }
    bool run(MachineFunction&, std::string&) override;
};
bool select(const MachineFunction&, MCFunction&, std::string&);
} // namespace aarch64
} // namespace backend

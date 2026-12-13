#ifndef cminus_backend_X86TargetMachine_h
#define cminus_backend_X86TargetMachine_h

#include "../Target/TargetMachine.h"

namespace backend {

class X86TargetMachine : public TargetMachine {
public:
    explicit X86TargetMachine(bool x86_64) : x86_64_(x86_64) {}
    std::string name() const override { return x86_64_ ? "X86-64" : "X86"; }
    std::string triple() const override;
    const TargetOptions& options() const override { return options_; }

private:
    bool x86_64_;
    TargetOptions options_;
};

} // namespace backend

#endif

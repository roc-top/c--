#ifndef cminus_backend_X86TargetMachine_h
#define cminus_backend_X86TargetMachine_h

#include "../Target/TargetMachine.h"

namespace backend {

class X86TargetMachine : public TargetMachine {
public:
    X86TargetMachine(bool x86_64, std::string triple)
        : x86_64_(x86_64), triple_(std::move(triple)) {}
    std::string name() const override { return x86_64_ ? "X86-64" : "X86"; }
    std::string triple() const override { return triple_; }
    const TargetOptions& options() const override { return options_; }

private:
    bool x86_64_;
    std::string triple_;
    TargetOptions options_;
};

} // namespace backend

#endif

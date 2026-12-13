#include "X86TargetMachine.h"

namespace backend {

std::string X86TargetMachine::triple() const {
    return x86_64_ ? "x86_64-unknown-unknown" : "i386-unknown-unknown";
}

TargetMachine* TargetRegistry::getTarget(const std::string& triple) {
    if (triple.find("x86_64") != std::string::npos || triple.find("amd64") != std::string::npos)
        return new X86TargetMachine(true);
    if (triple.find("x86") != std::string::npos || triple.find("i386") != std::string::npos)
        return new X86TargetMachine(false);
    return nullptr;
}

} // namespace backend

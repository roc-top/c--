#include "../X86/X86TargetMachine.h"
#include "../AArch64/AArch64TargetMachine.h"

namespace backend {
TargetMachine* TargetRegistry::getTarget(const std::string& triple) {
    if (triple.find("aarch64") == 0 || triple.find("arm64") == 0)
        return new aarch64::Target(triple);
    if (triple.find("x86_64") != std::string::npos || triple.find("amd64") != std::string::npos)
        return new X86TargetMachine(true, triple);
    if (triple.find("x86") != std::string::npos || triple.find("i386") != std::string::npos)
        return new X86TargetMachine(false, triple);
    return nullptr;
}

} // namespace backend

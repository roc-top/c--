#include "X86TargetMachine.h"

namespace backend {

std::string X86TargetMachine::triple() const {
    return x86_64_ ? "x86_64-unknown-unknown" : "i386-unknown-unknown";
}

} // namespace backend

#ifndef cminus_backend_TargetMachine_h
#define cminus_backend_TargetMachine_h

#include <string>
#include <vector>

namespace cminus { namespace ir { class Module; } }

namespace backend {

class CodeGenTarget;

class TargetOptions {
public:
    bool framePointer = false;
    bool unwindTables = true;
};

class TargetMachine {
public:
    virtual ~TargetMachine() = default;
    virtual std::string name() const = 0;
    virtual std::string triple() const = 0;
    virtual const TargetOptions& options() const = 0;
};

class TargetRegistry {
public:
    static TargetMachine* getTarget(const std::string& triple);
};

} // namespace backend

#endif

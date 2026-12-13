#ifndef cminus_backend_TargetLowering_h
#define cminus_backend_TargetLowering_h

#include <cstdint>

namespace backend {

class TargetLowering {
public:
    enum class AddrMode : uint8_t { Absolute, Base, BaseIndexScale, RIPRelative };
    virtual ~TargetLowering() = default;
};

} // namespace backend

#endif

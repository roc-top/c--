#ifndef CMINUS_RUNTIME_VAR_SLOT_H
#define CMINUS_RUNTIME_VAR_SLOT_H

#include "VarValue.h"
#include <atomic>
#include <array>

namespace runtime {
namespace value {

// Side locks keep the materialized value at exactly 16 bytes. These locks only
// cover copying the pair: never allocate, suspend, shade, or call user code here.
class SlotAccess {
    struct alignas(64) Stripe {
        std::atomic_flag held = ATOMIC_FLAG_INIT;
    };
    static Stripe& stripe(const void* address) {
        static std::array<Stripe, 256> stripes;
        uintptr_t x = reinterpret_cast<uintptr_t>(address) >> 4;
        return stripes[(x ^ (x >> 8)) & 255];
    }
    struct Guard {
        Stripe& stripe;
        explicit Guard(const void* p) : stripe(SlotAccess::stripe(p)) {
            while (stripe.held.test_and_set(std::memory_order_acquire))
                std::atomic_signal_fence(std::memory_order_seq_cst);
        }
        ~Guard() { stripe.held.clear(std::memory_order_release); }
    };
public:
    static Value load(const Value* slot) {
        Guard guard(slot);
        Value result; std::memcpy(&result,slot,sizeof(result)); return result;
    }
    static Value exchange(Value* slot, Value value) {
        Guard guard(slot);
        Value previous;
        std::memcpy(&previous,slot,sizeof(previous));
        std::memcpy(slot,&value,sizeof(value));
        return previous;
    }
    // GC admission and barriers are the caller's responsibility.
    static void publish(Value* slot, Value value) {
        Guard guard(slot);
        std::memcpy(slot,&value,sizeof(value));
    }
};

} // namespace value
} // namespace runtime
#endif

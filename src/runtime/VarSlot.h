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
    // 新旧值都不含 GC 引用时，16 字节槽的替换不需要堆锁和写屏障：
    // 条纹锁已保证与根扫描/其他槽读写的原子性。只要任一侧是引用就拒绝，
    // 让调用方回到带完整屏障和异常处理的慢路径。
    static bool exchangeIfNoReferences(Value* slot, Value value) {
        if (value.hasReference()) return false;
        Guard guard(slot);
        Value previous;
        std::memcpy(&previous,slot,sizeof(previous));
        if (previous.hasReference()) return false;
        std::memcpy(slot,&value,sizeof(value));
        return true;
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

#ifndef CMINUS_RUNTIME_VAR_VALUE_H
#define CMINUS_RUNTIME_VAR_VALUE_H

#include <cstdint>
#include <cstring>
#include <stdexcept>

namespace runtime {
namespace value {

// Stable language kinds; storage representation is deliberately separate.
enum class Kind : uint8_t {
    Null, Bool, Char, Wchar, I8, U8, I16, U16, I32, U32,
    I64, U64, F32, F64, String, Object, Array
};
enum class Representation : uint8_t { Immediate, ShortString, Reference };

struct alignas(8) Value {
    uint64_t meta = 0;
    uint64_t payload = 0;

    Kind kind() const { return static_cast<Kind>(meta & 0xff); }
    Representation representation() const { return static_cast<Representation>((meta >> 8) & 0xf); }
    bool hasReference() const { return representation() == Representation::Reference; }
    void* reference() const { return hasReference() ? reinterpret_cast<void*>(static_cast<uintptr_t>(payload)) : nullptr; }
    static Value scalar(Kind kind, uint64_t bits) {
        if (static_cast<uint8_t>(kind) > static_cast<uint8_t>(Kind::F64))
            throw std::invalid_argument("scalar representation requires a scalar kind");
        Value result;
        result.meta = static_cast<uint8_t>(kind);
        result.payload = kind == Kind::Null ? 0 : bits;
        return result;
    }
    static Value reference(Kind kind, void* ptr) {
        if (kind != Kind::String && kind != Kind::Object && kind != Kind::Array)
            throw std::invalid_argument("reference representation requires a reference kind");
        if (!ptr) {
            if (kind == Kind::String) throw std::invalid_argument("heap string requires a descriptor");
            return {};
        }
        Value result;
        result.meta = static_cast<uint8_t>(kind) | (uint64_t(Representation::Reference) << 8);
        result.payload = reinterpret_cast<uintptr_t>(ptr);
        return result;
    }
    static Value shortString(const void* bytes, size_t length) {
        if (length > 14) throw std::length_error("inline string exceeds 14 bytes");
        if (length && !bytes) throw std::invalid_argument("inline string requires bytes");
        Value result;
        result.meta = static_cast<uint8_t>(Kind::String) |
            (uint64_t(Representation::ShortString) << 8) | (uint64_t(length) << 12);
        // Encoding is independent of host byte order and includes embedded zero bytes.
        auto* input = static_cast<const unsigned char*>(bytes);
        for (size_t i = 0; i < length; ++i) {
            if (i < 6) result.meta |= uint64_t(input[i]) << (16 + 8 * i);
            else result.payload |= uint64_t(input[i]) << (8 * (i - 6));
        }
        return result;
    }
    size_t shortLength() const {
        if (kind() != Kind::String || representation() != Representation::ShortString)
            throw std::logic_error("value is not an inline string");
        return (meta >> 12) & 0xf;
    }
    size_t copyShortString(void* output) const {
        size_t length = shortLength();
        auto* bytes = static_cast<unsigned char*>(output);
        for (size_t i = 0; i < length; ++i)
            bytes[i] = static_cast<unsigned char>(i < 6 ? meta >> (16 + 8 * i) : payload >> (8 * (i - 6)));
        return length;
    }
};
static_assert(sizeof(Value) == 16, "dynamic values must occupy two words");
static_assert(alignof(Value) == 8, "dynamic values require word alignment");

} // namespace value
} // namespace runtime
#endif

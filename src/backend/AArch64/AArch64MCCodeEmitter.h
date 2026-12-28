#pragma once
#include "../MC/MCObject.h"
#include <stdexcept>

namespace backend {
namespace aarch64 {

// 寄存器字段使用架构编号。x16 为寻址临时值，x17 用于常量比较。
// 对象层按字序列统一输出小端字节，只有本函数内部的分支在这里回填。
class MCCodeEmitter {
    struct Branch {
        size_t word;
        std::string target;
        bool conditional = false;
    };
    std::vector<Branch> branches_;
    std::map<std::string, size_t> labels_;

  protected:
    MCFunction& mc;
    explicit MCCodeEmitter(MCFunction& fn) : mc(fn) {}
    void put(uint32_t word) { mc.words.push_back(word); }
    void op(uint32_t base, unsigned d, unsigned n, unsigned m = 0) { put(base | d | (n << 5) | (m << 16)); }
    void constant(unsigned d, uint64_t value) {
        // MOVZ 置低 16 位，MOVK 只补非零的高段。
        put(0xd2800000u | ((value & 65535) << 5) | d);
        for (unsigned pos = 1; pos < 4; ++pos) {
            uint32_t part = (value >> (16 * pos)) & 65535;
            if (part)
                put(0xf2800000u | (pos << 21) | (part << 5) | d);
        }
    }
    void copy(unsigned dst, unsigned src) {
        if (dst != src)
            op(0xaa000000, dst, 31, src);
    }
    void extend(unsigned d, unsigned n, unsigned width, bool sign = false) {
        if (!width || width == 64) {
            copy(d, n);
            return;
        }
        if (width > 64)
            throw std::runtime_error("整数扩展宽度超过 64 位");
        op((sign ? 0x93400000u : 0xd3400000u) | ((width - 1) << 10), d, n);
    }
    void address(unsigned d, unsigned base, int64_t displacement) {
        if (displacement >= 0 && displacement < 4096)
            op(0x91000000u | (uint32_t(displacement) << 10), d, base);
        else {
            constant(16, displacement);
            op(0x8b206000, d, base, 16); // ADD (extended register)，允许 SP
        }
    }
    void access(bool load, unsigned width, unsigned r, unsigned base, int64_t off) {
        // 与 x86 一致：不认识的位宽必须报错，不能静默退化成字节/64 位访问。
        if (width != 1 && width != 8 && width != 16 && width != 32 && width != 64)
            throw std::runtime_error("原生访存不支持位宽 " + std::to_string(width));
        const unsigned size = width <= 8 ? 0 : width == 16 ? 1 : width == 32 ? 2 : 3;
        if (off < 0 || (off & ((1 << size) - 1)) || (off >> size) >= 4096) {
            address(16, base, off);
            base = 16;
            off = 0;
        }
        op(0x39000000u | (size << 30) | (unsigned(load) << 22) | (uint32_t(off >> size) << 10), r, base);
    }
    void relocate(const std::string& name, unsigned type, bool relative) {
        MCRelocation r;
        r.symbol = name;
        r.type = type;
        r.pcRelative = relative;
        r.offset = static_cast<uint32_t>(mc.words.size() * 4);
        mc.relocations.push_back(std::move(r));
    }
    void call(const std::string& name) {
        relocate(name, 2, true);
        put(0x94000000); // BL
    }
    void symbol(unsigned dst, const std::string& name) {
        relocate(name, 3, true);
        put(0x90000000u | dst); // ADRP
        relocate(name, 4, false);
        op(0x91000000, dst, dst);
    }
    void label(const std::string& name) { labels_.emplace(name, mc.words.size()); }
    void jump(const std::string& target) {
        branches_.push_back({mc.words.size(), target});
        put(0x14000000);
    }
    void jumpIf(unsigned cond, const std::string& target) {
        branches_.push_back({mc.words.size(), target, true});
        put(0x54000000u | (cond & 0xf));
    }
    void jumpIfZero(unsigned reg, const std::string& target, bool wide = true) {
        branches_.push_back({mc.words.size(), target, true});
        put((wide ? 0xb4000000u : 0x34000000u) | (reg & 0x1f));
    }
    void jumpIfNotZero(unsigned reg, const std::string& target, bool wide = true) {
        branches_.push_back({mc.words.size(), target, true});
        put((wide ? 0xb5000000u : 0x35000000u) | (reg & 0x1f));
    }
    void finish() {
        for (auto& br : branches_) {
            const int64_t offset = int64_t(labels_.at(br.target)) - int64_t(br.word);
            if (br.conditional) {
                if (offset < -(1 << 18) || offset >= (1 << 18))
                    throw std::runtime_error("AArch64 条件分支距离超过 1 MiB");
                mc.words[br.word] |= (uint32_t(offset) & 0x7ffff) << 5;
                continue;
            }
            if (offset < -(1 << 25) || offset >= (1 << 25))
                throw std::runtime_error("AArch64 分支距离超过 128 MiB");
            mc.words[br.word] |= uint32_t(offset) & 0x03ffffff;
        }
    }
};
} // namespace aarch64
} // namespace backend

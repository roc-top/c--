#include "Asm.h"

#include <stdexcept>

namespace backend {
namespace x64 {

void Asm::alignTo(size_t alignment) {
    while (code.size() % alignment != 0) code.push_back(0xCC);   // int3 填充
}

void Asm::u32(uint32_t v) {
    for (int i = 0; i < 4; ++i) code.push_back(static_cast<uint8_t>(v >> (8 * i)));
}

void Asm::u64(uint64_t v) {
    for (int i = 0; i < 8; ++i) code.push_back(static_cast<uint8_t>(v >> (8 * i)));
}

int Asm::newLabel() {
    labels_.push_back(-1);
    return static_cast<int>(labels_.size()) - 1;
}

void Asm::bind(int label) {
    labels_[label] = static_cast<int64_t>(code.size());
}

void Asm::resolveLabels() {
    for (const Fixup& f : fixups_) {
        int64_t target = labels_[f.label];
        if (target < 0) throw std::logic_error("x64: 未绑定的标签");
        int64_t rel = target - (static_cast<int64_t>(f.pos) + 4);
        for (int i = 0; i < 4; ++i) code[f.pos + i] = static_cast<uint8_t>(static_cast<uint32_t>(rel) >> (8 * i));
    }
    fixups_.clear();
    labels_.clear();
}

void Asm::modrmMem(int reg, Mem m) {
    int base = m.base & 7;
    int mod;
    if (m.disp == 0 && base != 5) mod = 0;
    else if (m.disp >= -128 && m.disp <= 127) mod = 1;
    else mod = 2;
    bool sib = base == 4;
    u8(static_cast<uint8_t>((mod << 6) | ((reg & 7) << 3) | (sib ? 4 : base)));
    if (sib) u8(0x24);
    if (mod == 1) u8(static_cast<uint8_t>(m.disp));
    else if (mod == 2) u32(static_cast<uint32_t>(m.disp));
}

void Asm::opM(uint8_t prefix, bool w, std::initializer_list<uint8_t> opc, int reg, Mem m, bool byteReg) {
    if (prefix) u8(prefix);
    uint8_t rex = 0x40 | (w ? 8 : 0) | ((reg & 8) ? 4 : 0) | ((m.base & 8) ? 1 : 0);
    if (rex != 0x40 || (byteReg && reg >= 4)) u8(rex);
    for (uint8_t b : opc) u8(b);
    modrmMem(reg, m);
}

void Asm::opR(uint8_t prefix, bool w, std::initializer_list<uint8_t> opc, int reg, int rm, bool byteReg) {
    if (prefix) u8(prefix);
    uint8_t rex = 0x40 | (w ? 8 : 0) | ((reg & 8) ? 4 : 0) | ((rm & 8) ? 1 : 0);
    if (rex != 0x40 || byteReg) u8(rex);
    for (uint8_t b : opc) u8(b);
    u8(static_cast<uint8_t>(0xC0 | ((reg & 7) << 3) | (rm & 7)));
}

void Asm::opRip(uint8_t prefix, bool w, std::initializer_list<uint8_t> opc, int reg, const std::string& symbol) {
    if (prefix) u8(prefix);
    uint8_t rex = 0x40 | (w ? 8 : 0) | ((reg & 8) ? 4 : 0);
    if (rex != 0x40) u8(rex);
    for (uint8_t b : opc) u8(b);
    u8(static_cast<uint8_t>(((reg & 7) << 3) | 5));
    relocs.push_back({static_cast<uint32_t>(code.size()), symbol, obj::RelocKind::PcRel32, 0});
    u32(0);
}

void Asm::movRI(int reg, int64_t imm) {
    if (imm == 0) {
        xorRR32(reg, reg);
    } else if (imm > 0 && imm <= 0xFFFFFFFFLL) {
        if (reg & 8) u8(0x41);
        u8(static_cast<uint8_t>(0xB8 + (reg & 7)));
        u32(static_cast<uint32_t>(imm));
    } else if (imm >= INT32_MIN && imm <= INT32_MAX) {
        opR(0, true, {0xC7}, 0, reg);
        u32(static_cast<uint32_t>(imm));
    } else {
        u8(static_cast<uint8_t>(0x48 | ((reg & 8) ? 1 : 0)));
        u8(static_cast<uint8_t>(0xB8 + (reg & 7)));
        u64(static_cast<uint64_t>(imm));
    }
}

void Asm::movMI(Mem m, int32_t imm) {
    opM(0, true, {0xC7}, 0, m);
    u32(static_cast<uint32_t>(imm));
}

void Asm::push(int reg) {
    if (reg & 8) u8(0x41);
    u8(static_cast<uint8_t>(0x50 + (reg & 7)));
}

void Asm::pop(int reg) {
    if (reg & 8) u8(0x41);
    u8(static_cast<uint8_t>(0x58 + (reg & 7)));
}

void Asm::callSym(const std::string& symbol) {
    u8(0xE8);
    relocs.push_back({static_cast<uint32_t>(code.size()), symbol, obj::RelocKind::Branch32, 0});
    u32(0);
}

void Asm::jmp(int label) {
    u8(0xE9);
    fixups_.push_back({static_cast<uint32_t>(code.size()), label});
    u32(0);
}

void Asm::jcc(int cc, int label) {
    u8(0x0F);
    u8(static_cast<uint8_t>(0x80 + cc));
    fixups_.push_back({static_cast<uint32_t>(code.size()), label});
    u32(0);
}

} // 结束 x64 命名空间
} // 结束 backend 命名空间

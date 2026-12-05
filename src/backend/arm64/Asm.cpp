#include "Asm.h"

#include <stdexcept>

namespace backend {
namespace arm64 {

void Asm::emit(uint32_t w) {
    for (int i = 0; i < 4; ++i) code.push_back(static_cast<uint8_t>(w >> (8 * i)));
}

void Asm::alignTo(size_t alignment) {
    while (code.size() % alignment) emit(0xD503201F);   // 空操作，对应机器码 0xD503201F（nop）
}

int Asm::newLabel() {
    labels_.push_back(-1);
    return static_cast<int>(labels_.size()) - 1;
}

void Asm::bind(int label) { labels_[static_cast<size_t>(label)] = static_cast<int64_t>(code.size()); }

void Asm::resolveLabels() {
    for (const Fixup& f : fixups_) {
        int64_t target = labels_[static_cast<size_t>(f.label)];
        if (target < 0) throw std::logic_error("arm64: 未绑定的标签");
        int64_t words = (target - static_cast<int64_t>(f.pos)) / 4;
        uint32_t w = 0;
        for (int i = 0; i < 4; ++i) w |= static_cast<uint32_t>(code[f.pos + i]) << (8 * i);
        if (f.kind == FixKind::B26) {
            if (words < -(1 << 25) || words >= (1 << 25)) throw std::runtime_error("arm64: 分支距离超出范围");
            w |= static_cast<uint32_t>(words) & 0x03FFFFFF;
        } else {
            if (words < -(1 << 18) || words >= (1 << 18)) throw std::runtime_error("arm64: 函数过大，条件分支超出 ±1MiB");
            w |= (static_cast<uint32_t>(words) & 0x7FFFF) << 5;
        }
        for (int i = 0; i < 4; ++i) code[f.pos + i] = static_cast<uint8_t>(w >> (8 * i));
    }
    fixups_.clear();
    labels_.clear();
}

// ---- 整数 -------------------------------------------------------------------
void Asm::movz(int rd, uint16_t imm, int shift16) { emit(0xD2800000u | (static_cast<uint32_t>(shift16) << 21) | (static_cast<uint32_t>(imm) << 5) | rd); }
void Asm::movk(int rd, uint16_t imm, int shift16) { emit(0xF2800000u | (static_cast<uint32_t>(shift16) << 21) | (static_cast<uint32_t>(imm) << 5) | rd); }
void Asm::movn(int rd, uint16_t imm, int shift16) { emit(0x92800000u | (static_cast<uint32_t>(shift16) << 21) | (static_cast<uint32_t>(imm) << 5) | rd); }

void Asm::movImm(int rd, int64_t value) {
    uint64_t v = static_cast<uint64_t>(value);
    if (v == 0) { movz(rd, 0); return; }
    // 以全 1 为底更短时用 movn。
    int zeros = 0, ones = 0;
    for (int i = 0; i < 4; ++i) {
        uint16_t part = static_cast<uint16_t>(v >> (16 * i));
        if (part == 0) ++zeros;
        if (part == 0xFFFF) ++ones;
    }
    if (ones > zeros) {
        bool first = true;
        for (int i = 0; i < 4; ++i) {
            uint16_t part = static_cast<uint16_t>(v >> (16 * i));
            if (part == 0xFFFF) continue;
            if (first) { movn(rd, static_cast<uint16_t>(~part), i); first = false; }
            else movk(rd, part, i);
        }
        if (first) movn(rd, 0, 0);   // 全 1
        return;
    }
    bool first = true;
    for (int i = 0; i < 4; ++i) {
        uint16_t part = static_cast<uint16_t>(v >> (16 * i));
        if (part == 0) continue;
        if (first) { movz(rd, part, i); first = false; }
        else movk(rd, part, i);
    }
}

void Asm::movRR(int rd, int rm) { emit(0xAA0003E0u | (static_cast<uint32_t>(rm) << 16) | rd); }

void Asm::addImm(int rd, int rn, uint32_t imm12, bool shift12) {
    emit(0x91000000u | (shift12 ? (1u << 22) : 0) | (imm12 << 10) | (static_cast<uint32_t>(rn) << 5) | rd);
}
void Asm::subImm(int rd, int rn, uint32_t imm12, bool shift12) {
    emit(0xD1000000u | (shift12 ? (1u << 22) : 0) | (imm12 << 10) | (static_cast<uint32_t>(rn) << 5) | rd);
}

static uint32_t rrr(uint32_t op, int rd, int rn, int rm) {
    return op | (static_cast<uint32_t>(rm) << 16) | (static_cast<uint32_t>(rn) << 5) | static_cast<uint32_t>(rd);
}
void Asm::addRR(int rd, int rn, int rm)  { emit(rrr(0x8B000000u, rd, rn, rm)); }
void Asm::addExt(int rd, int rn, int rm) { emit(rrr(0x8B206000u, rd, rn, rm)); }
void Asm::subExt(int rd, int rn, int rm) { emit(rrr(0xCB206000u, rd, rn, rm)); }
void Asm::subRR(int rd, int rn, int rm)  { emit(rrr(0xCB000000u, rd, rn, rm)); }
void Asm::andRR(int rd, int rn, int rm)  { emit(rrr(0x8A000000u, rd, rn, rm)); }
void Asm::orrRR(int rd, int rn, int rm)  { emit(rrr(0xAA000000u, rd, rn, rm)); }
void Asm::eorRR(int rd, int rn, int rm)  { emit(rrr(0xCA000000u, rd, rn, rm)); }
void Asm::mulRR(int rd, int rn, int rm)  { emit(rrr(0x9B007C00u, rd, rn, rm)); }
void Asm::sdivRR(int rd, int rn, int rm) { emit(rrr(0x9AC00C00u, rd, rn, rm)); }
void Asm::udivRR(int rd, int rn, int rm) { emit(rrr(0x9AC00800u, rd, rn, rm)); }
void Asm::msubRRR(int rd, int rn, int rm, int ra) {
    emit(rrr(0x9B008000u, rd, rn, rm) | (static_cast<uint32_t>(ra) << 10));
}
void Asm::lslvRR(int rd, int rn, int rm) { emit(rrr(0x9AC02000u, rd, rn, rm)); }
void Asm::lsrvRR(int rd, int rn, int rm) { emit(rrr(0x9AC02400u, rd, rn, rm)); }
void Asm::asrvRR(int rd, int rn, int rm) { emit(rrr(0x9AC02800u, rd, rn, rm)); }
void Asm::negR(int rd, int rm) { emit(rrr(0xCB0003E0u, rd, 0, rm)); }
void Asm::mvnR(int rd, int rm) { emit(rrr(0xAA2003E0u, rd, 0, rm)); }
void Asm::cmpRR(int rn, int rm) { emit(rrr(0xEB00001Fu, 0, rn, rm)); }
void Asm::cmpImm(int rn, uint32_t imm12) { emit(0xF100001Fu | (imm12 << 10) | (static_cast<uint32_t>(rn) << 5)); }
void Asm::cset(int rd, int cond) {
    // 对应指令：csinc wd, wzr, wzr, invert(cond)
    emit(0x1A9F07E0u | (static_cast<uint32_t>(cond ^ 1) << 12) | rd);
}
void Asm::csel(int rd, int rn, int rm, int cond) {
    emit(0x9A800000u | (static_cast<uint32_t>(rm) << 16) | (static_cast<uint32_t>(cond) << 12) |
         (static_cast<uint32_t>(rn) << 5) | rd);
}

// ---- 访存 -------------------------------------------------------------------
// size: 访问宽度的 log2。scaledOp 是无符号偏移形式，unscaledOp 是 ldur/stur 形式。
void Asm::ldst(uint32_t scaledOp, uint32_t unscaledOp, int size, int rt, int base, int64_t offset, int scratch) {
    int64_t unit = int64_t(1) << size;
    if (offset >= 0 && offset % unit == 0 && offset / unit < 4096) {
        emit(scaledOp | (static_cast<uint32_t>(offset / unit) << 10) | (static_cast<uint32_t>(base) << 5) | rt);
        return;
    }
    if (offset >= -256 && offset <= 255) {
        emit(unscaledOp | ((static_cast<uint32_t>(offset) & 0x1FF) << 12) | (static_cast<uint32_t>(base) << 5) | rt);
        return;
    }
    // 偏移太大：先把地址算进 scratch。
    movImm(scratch, offset);
    addExt(scratch, base, scratch);
    emit(scaledOp | (static_cast<uint32_t>(scratch) << 5) | rt);
}

void Asm::loadAcquire(int rt, int base) { emit(0xC8DFFC00u | (uint32_t(base) << 5) | uint32_t(rt)); }

void Asm::load(MemKind k, int rt, int base, int64_t offset, int scratch) {
    switch (k) {
        case MemKind::X64:  ldst(0xF9400000u, 0xF8400000u, 3, rt, base, offset, scratch); break;
        case MemKind::W32:  ldst(0xB9400000u, 0xB8400000u, 2, rt, base, offset, scratch); break;
        case MemKind::B8:   ldst(0x39400000u, 0x38400000u, 0, rt, base, offset, scratch); break;
        case MemKind::H16:  ldst(0x79400000u, 0x78400000u, 1, rt, base, offset, scratch); break;
        case MemKind::SB8:  ldst(0x39800000u, 0x38800000u, 0, rt, base, offset, scratch); break;
        case MemKind::SH16: ldst(0x79800000u, 0x78800000u, 1, rt, base, offset, scratch); break;
        case MemKind::SW32: ldst(0xB9800000u, 0xB8800000u, 2, rt, base, offset, scratch); break;
    }
}

void Asm::store(MemKind k, int rt, int base, int64_t offset, int scratch) {
    switch (k) {
        case MemKind::X64:  ldst(0xF9000000u, 0xF8000000u, 3, rt, base, offset, scratch); break;
        case MemKind::W32:  ldst(0xB9000000u, 0xB8000000u, 2, rt, base, offset, scratch); break;
        case MemKind::B8:   ldst(0x39000000u, 0x38000000u, 0, rt, base, offset, scratch); break;
        case MemKind::H16:  ldst(0x79000000u, 0x78000000u, 1, rt, base, offset, scratch); break;
        default: throw std::logic_error("arm64: 存储不支持符号扩展形式");
    }
}

void Asm::loadF(bool dbl, int vt, int base, int64_t offset, int scratch) {
    if (dbl) ldst(0xFD400000u, 0xFC400000u, 3, vt, base, offset, scratch);
    else     ldst(0xBD400000u, 0xBC400000u, 2, vt, base, offset, scratch);
}
void Asm::storeF(bool dbl, int vt, int base, int64_t offset, int scratch) {
    if (dbl) ldst(0xFD000000u, 0xFC000000u, 3, vt, base, offset, scratch);
    else     ldst(0xBD000000u, 0xBC000000u, 2, vt, base, offset, scratch);
}

static uint32_t pair(uint32_t op, int rt1, int rt2, int base, int imm) {
    return op | ((static_cast<uint32_t>(imm / 8) & 0x7F) << 15) | (static_cast<uint32_t>(rt2) << 10) |
           (static_cast<uint32_t>(base) << 5) | static_cast<uint32_t>(rt1);
}
void Asm::stpPre(int rt1, int rt2, int base, int imm)  { emit(pair(0xA9800000u, rt1, rt2, base, imm)); }
void Asm::ldpPost(int rt1, int rt2, int base, int imm) { emit(pair(0xA8C00000u, rt1, rt2, base, imm)); }
void Asm::stpOff(int rt1, int rt2, int base, int imm)  { emit(pair(0xA9000000u, rt1, rt2, base, imm)); }
void Asm::ldpOff(int rt1, int rt2, int base, int imm)  { emit(pair(0xA9400000u, rt1, rt2, base, imm)); }
void Asm::stpPost(int rt1, int rt2, int base, int imm) { emit(pair(0xA8800000u, rt1, rt2, base, imm)); }

// ---- 浮点 -------------------------------------------------------------------
void Asm::fadd(bool d, int rd, int rn, int rm) { emit(rrr(d ? 0x1E602800u : 0x1E202800u, rd, rn, rm)); }
void Asm::fsub(bool d, int rd, int rn, int rm) { emit(rrr(d ? 0x1E603800u : 0x1E203800u, rd, rn, rm)); }
void Asm::fmul(bool d, int rd, int rn, int rm) { emit(rrr(d ? 0x1E600800u : 0x1E200800u, rd, rn, rm)); }
void Asm::fdiv(bool d, int rd, int rn, int rm) { emit(rrr(d ? 0x1E601800u : 0x1E201800u, rd, rn, rm)); }
void Asm::fneg(bool d, int rd, int rn) { emit(rrr(d ? 0x1E614000u : 0x1E214000u, rd, rn, 0)); }
void Asm::fcmp(bool d, int rn, int rm) { emit(rrr(d ? 0x1E602000u : 0x1E202000u, 0, rn, rm)); }
void Asm::fmovToGpr(bool d, int xd, int vn)   { emit(rrr(d ? 0x9E660000u : 0x1E260000u, xd, vn, 0)); }
void Asm::fmovFromGpr(bool d, int vd, int xn) { emit(rrr(d ? 0x9E670000u : 0x1E270000u, vd, xn, 0)); }
void Asm::scvtf(bool d, int vd, int xn) { emit(rrr(d ? 0x9E620000u : 0x9E220000u, vd, xn, 0)); }
void Asm::ucvtf(bool d, int vd, int xn) { emit(rrr(d ? 0x9E630000u : 0x9E230000u, vd, xn, 0)); }
void Asm::fcvtzs(bool srcD, int xd, int vn) { emit(rrr(srcD ? 0x9E780000u : 0x9E380000u, xd, vn, 0)); }
void Asm::fcvtF2F(bool srcD, int vd, int vn) { emit(rrr(srcD ? 0x1E624000u : 0x1E22C000u, vd, vn, 0)); }

// ---- 控制流 -----------------------------------------------------------------
void Asm::b(int label) {
    fixups_.push_back({static_cast<uint32_t>(code.size()), label, FixKind::B26});
    emit(0x14000000u);
}
void Asm::cbnz(int rt, int label) {
    fixups_.push_back({static_cast<uint32_t>(code.size()), label, FixKind::Cond19});
    emit(0xB5000000u | rt);
}
void Asm::cbz(int rt, int label) {
    fixups_.push_back({static_cast<uint32_t>(code.size()), label, FixKind::Cond19});
    emit(0xB4000000u | rt);
}
void Asm::bcond(int cond, int label) {
    fixups_.push_back({static_cast<uint32_t>(code.size()), label, FixKind::Cond19});
    emit(0x54000000u | cond);
}
void Asm::blSym(const std::string& symbol) {
    relocs.push_back({static_cast<uint32_t>(code.size()), symbol, obj::RelocKind::Arm26, 0});
    emit(0x94000000u);
}
void Asm::blr(int rn) { emit(0xD63F0000u | (static_cast<uint32_t>(rn) << 5)); }
void Asm::ret() { emit(0xD65F03C0u); }
void Asm::brk() { emit(0xD4200000u); }
void Asm::adrpAddSym(int rd, const std::string& symbol) {
    relocs.push_back({static_cast<uint32_t>(code.size()), symbol, obj::RelocKind::ArmPage21, 0});
    emit(0x90000000u | rd);
    relocs.push_back({static_cast<uint32_t>(code.size()), symbol, obj::RelocKind::ArmPageOff12, 0});
    emit(0x91000000u | (static_cast<uint32_t>(rd) << 5) | rd);
}

} // 结束 arm64 命名空间
} // 结束 backend 命名空间

#include "X86MCCodeEmitter.h"


namespace backend {

namespace {

bool fail(std::string& error, const std::string& message) {
    error = message;
    return false;
}

// ModRM 的 mod 字段。
constexpr unsigned kMod00 = 0;   // [rm]（带基址寄存器时就是 [base]）
constexpr unsigned kMod01 = 1;   // [base + disp8]
constexpr unsigned kMod10 = 2;   // [base + disp32]
constexpr unsigned kMod11 = 3;   // 寄存器直接寻址

} // namespace

void X86MCCodeEmitter::emitRex(MCEncodedInst& out, bool w, unsigned regField, unsigned rmField) {
    const uint8_t rex = static_cast<uint8_t>(0x40 | (w ? 8 : 0) |
                                             ((regField >> 3) ? 4 : 0) |
                                             ((rmField >> 3) ? 1 : 0));
    // 0x40 本身是「无操作」的 REX 前缀，没有 W/R/X/B 位时不必输出。
    if (rex != 0x40) out.bytes.push_back(rex);
}

void X86MCCodeEmitter::emitModRM(MCEncodedInst& out, unsigned mod, unsigned regField,
                                 unsigned rmField) {
    out.bytes.push_back(static_cast<uint8_t>(((mod & 3) << 6) | ((regField & 7) << 3) |
                                             (rmField & 7)));
}

void X86MCCodeEmitter::emitU32(MCEncodedInst& out, uint32_t v) {
    for (int i = 0; i < 4; ++i) out.bytes.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
}

void X86MCCodeEmitter::emitU64(MCEncodedInst& out, uint64_t v) {
    for (int i = 0; i < 8; ++i) out.bytes.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
}

// [base + disp]。disp8 能放下就用 1 字节，否则 4 字节。
void X86MCCodeEmitter::emitModRMSIB(MCEncodedInst& out, unsigned regField, X86Reg base,
                                    int32_t disp) {
    const unsigned baseField = x86RegisterEncoding(base);
    const unsigned baseLow = baseField & 7;
    // RSP/R12 作基址时必须额外输出一个 SIB 字节（index=100 表示无索引）。
    // 判断用低 3 位：R12 的编码是 12，只有低 3 位是 4，漏判会少一个字节，
    // 整个指令流从这条开始错位（解码器会把后面的字节当成立即数吃掉）。
    const bool needsSib = (baseLow == 4);
    unsigned mod;
    // RBP/R13 的 mod=00 不是「[base]」而是「无基址 / RIP 相对」，
    // 所以它们哪怕位移是 0 也至少要带一个 disp8。
    if (disp == 0 && baseLow != 5) mod = kMod00;
    else if (disp >= -128 && disp <= 127) mod = kMod01;
    else mod = kMod10;

    emitModRM(out, mod, regField, needsSib ? 4 : baseLow);
    if (needsSib) {
        // SIB 的 base 字段只有 3 位，高位属于 index（这里必须是 100=无索引），
        // 直接塞没掩码的 baseField 会把 r12 写成「index=rcx」。
        out.bytes.push_back(static_cast<uint8_t>((0 << 6) | (4 << 3) | baseLow));
    }
    if (mod == kMod01) out.bytes.push_back(static_cast<uint8_t>(disp & 0xFF));
    else if (mod == kMod10) emitU32(out, static_cast<uint32_t>(disp));
}

void X86MCCodeEmitter::emitRipRelative(MCEncodedInst& out, unsigned regField,
                                       const std::string& symbol) {
    // [rip + disp32] = ModRM: mod=00, rm=101。没有 SIB。
    emitModRM(out, kMod00, regField, 5);
    MCFixup fixup;
    fixup.kind = MCFixupKind::PCRel32Signed;
    fixup.offset = static_cast<uint32_t>(out.bytes.size());
    fixup.symbol = symbol;
    fixup.addend = -4;   // 相对 disp32 字段之后
    out.fixups.push_back(fixup);
    emitU32(out, 0);
}

bool X86MCCodeEmitter::encodeMov(X86Reg dst, const MCOperand& src, bool wide,
                                 MCEncodedInst& out, std::string& error) const {
    const unsigned dstField = x86RegisterEncoding(dst);

    if (src.isReg()) {
        // mov r, r：32 位用 89 /r；64 位加 REX.W。
        //
        // 89 的形式是 `MOV r/m32, r32`：ModRM 的 **reg 字段是源**、
        // **rm 字段是目的**。写成 reg=目的 会编码成 mov src, dst（反了）。
        if (wide != x86Is64BitRegister(src.regValue))
            return fail(error, "mov 两侧寄存器宽度不一致");
        const unsigned srcField = x86RegisterEncoding(src.regValue);
        emitRex(out, wide, srcField, dstField);
        out.bytes.push_back(0x89);
        emitModRM(out, kMod11, srcField, dstField);
        return true;
    }
    if (src.isImm()) {
        // mov r32, imm32：B8+rd id；mov r64, imm32（符号扩展）：REX.W C7 /0 id。
        if (!wide) {
            emitRex(out, false, 0, dstField);
            out.bytes.push_back(static_cast<uint8_t>(0xB8 + (dstField & 7)));
            emitU32(out, static_cast<uint32_t>(src.immValue));
            return true;
        }
        // 64 位：如果值能放进有符号 32 位，用 C7 /0；否则用 B8+rd 的 8 字节形式。
        if (src.immValue >= INT32_MIN && src.immValue <= INT32_MAX) {
            emitRex(out, true, 0, dstField);
            out.bytes.push_back(0xC7);
            emitModRM(out, kMod11, 0, dstField);
            emitU32(out, static_cast<uint32_t>(static_cast<int32_t>(src.immValue)));
            return true;
        }
        emitRex(out, true, 0, dstField);
        out.bytes.push_back(static_cast<uint8_t>(0xB8 + (dstField & 7)));
        emitU64(out, static_cast<uint64_t>(src.immValue));
        return true;
    }
    if (src.isMem()) {
        // mov r, [base+disp]：8B /r。
        if (src.mem.ripRelative) {
            emitRex(out, wide, dstField, 0);
            out.bytes.push_back(0x8B);
            emitRipRelative(out, dstField, src.mem.symbol);
            return true;
        }
        emitRex(out, wide, dstField, x86RegisterEncoding(src.mem.base));
        out.bytes.push_back(0x8B);
        emitModRMSIB(out, dstField, src.mem.base, src.mem.displacement);
        return true;
    }
    return fail(error, "mov 不支持这个源操作数");
}

bool X86MCCodeEmitter::encodeAlu(MCOpcode op, const MCOperand& dst, const MCOperand& src,
                                 bool wide, MCEncodedInst& out, std::string& error) const {
    // 操作码里的 /r 扩展：add=0，sub=5，cmp=7。
    unsigned ext;
    uint8_t rrOp;
    uint8_t riOp;
    switch (op) {
        case MCOpcode::ADD32rr: case MCOpcode::ADD32ri: case MCOpcode::ADD64rr:
            ext = 0; rrOp = 0x01; riOp = 0x81; break;
        case MCOpcode::SUB32rr: case MCOpcode::SUB32ri: case MCOpcode::SUB64rr:
        case MCOpcode::SUB64ri:
            ext = 5; rrOp = 0x29; riOp = 0x81; break;
        case MCOpcode::CMP32rr: case MCOpcode::CMP32ri: case MCOpcode::CMP64rr:
        case MCOpcode::CMP64ri:
            ext = 7; rrOp = 0x39; riOp = 0x81; break;
        default:
            return fail(error, "不支持的算术操作码");
    }

    if (!dst.isReg()) return fail(error, "算术指令的第一个操作数必须是寄存器");
    const unsigned dstField = x86RegisterEncoding(dst.regValue);

    if (src.isReg()) {
        if (wide != x86Is64BitRegister(dst.regValue) ||
            wide != x86Is64BitRegister(src.regValue))
            return fail(error, "算术指令两侧寄存器宽度不一致");
        // 01/29/39 的形式都是 `OP r/m, r`：reg 字段是源，rm 字段是目的。
        const unsigned srcField = x86RegisterEncoding(src.regValue);
        emitRex(out, wide, srcField, dstField);
        out.bytes.push_back(rrOp);
        emitModRM(out, kMod11, srcField, dstField);
        return true;
    }
    if (src.isImm()) {
        // 立即数形式：能放进有符号 8 位时用 83 /ext ib（省 3 字节），否则 81 /ext id。
        emitRex(out, wide, 0, dstField);
        if (src.immValue >= -128 && src.immValue <= 127) {
            out.bytes.push_back(0x83);
            emitModRM(out, kMod11, ext, dstField);
            out.bytes.push_back(static_cast<uint8_t>(src.immValue & 0xFF));
        } else {
            out.bytes.push_back(riOp);
            emitModRM(out, kMod11, ext, dstField);
            emitU32(out, static_cast<uint32_t>(src.immValue));
        }
        return true;
    }
    return fail(error, "算术指令不支持这个源操作数");
}

bool X86MCCodeEmitter::encode(const MCInst& inst, MCEncodedInst& out, std::string& error) const {
    out.bytes.clear();
    out.fixups.clear();
    error.clear();

    switch (inst.opcode) {
        case MCOpcode::MOV32toXMMrr:
        case MCOpcode::MOV64toXMMrr:
        case MCOpcode::MOV32fromXMMrr:
        case MCOpcode::MOV64fromXMMrr: {
            if (inst.operands.size() != 2 || !inst.operands[0].isReg() || !inst.operands[1].isReg())
                return fail(error, "XMM/GPR 位传输需要两个寄存器");
            const bool toXmm = inst.opcode == MCOpcode::MOV32toXMMrr || inst.opcode == MCOpcode::MOV64toXMMrr;
            const bool wide = inst.opcode == MCOpcode::MOV64toXMMrr || inst.opcode == MCOpcode::MOV64fromXMMrr;
            const X86Reg xmm = toXmm ? inst.operands[0].regValue : inst.operands[1].regValue;
            const X86Reg gpr = toXmm ? inst.operands[1].regValue : inst.operands[0].regValue;
            const unsigned xmmField = x86RegisterEncoding(xmm);
            const unsigned gprField = x86RegisterEncoding(gpr);
            out.bytes.push_back(0x66);
            // 0F 6E（GPR→XMM）与 0F 7E（XMM→GPR）的 ModRM 都是 reg=XMM、rm=GPR。
            emitRex(out, wide, xmmField, gprField);
            out.bytes.push_back(0x0F);
            out.bytes.push_back(toXmm ? 0x6E : 0x7E);
            emitModRM(out, kMod11, xmmField, gprField);
            return true;
        }

        case MCOpcode::MOV32rr:
        case MCOpcode::MOV32ri:
        case MCOpcode::MOV32rm:
            if (inst.operands.size() != 2 || !inst.operands[0].isReg())
                return fail(error, "mov 需要 (寄存器, 源)");
            return encodeMov(inst.operands[0].regValue, inst.operands[1], false, out, error);

        case MCOpcode::MOV64rr:
        case MCOpcode::MOV64rr_rsp_dst:
        case MCOpcode::MOV64ri:
        case MCOpcode::MOV64ri32:
        case MCOpcode::MOV64rm:
            if (inst.operands.size() != 2 || !inst.operands[0].isReg())
                return fail(error, "mov 需要 (寄存器, 源)");
            return encodeMov(inst.operands[0].regValue, inst.operands[1], true, out, error);

        case MCOpcode::MOVZX8rm:
        case MCOpcode::MOVZX16rm:
        case MCOpcode::MOV8mr:
        case MCOpcode::MOV16mr: {
            const bool load = inst.opcode == MCOpcode::MOVZX8rm ||
                              inst.opcode == MCOpcode::MOVZX16rm;
            const bool byte = inst.opcode == MCOpcode::MOVZX8rm ||
                              inst.opcode == MCOpcode::MOV8mr;
            if (inst.operands.size() != 2 || !inst.operands[load ? 0 : 1].isReg() ||
                !inst.operands[load ? 1 : 0].isMem())
                return fail(error, "窄整数访存需要寄存器和内存操作数");
            const MCOperand& mem = inst.operands[load ? 1 : 0];
            const unsigned reg = x86RegisterEncoding(inst.operands[load ? 0 : 1].regValue);
            if (!load && !byte) out.bytes.push_back(0x66);
            const unsigned base = mem.mem.ripRelative ? 0 : x86RegisterEncoding(mem.mem.base);
            const size_t prefix = out.bytes.size();
            emitRex(out, false, reg, base);
            // Without REX, byte register numbers 4–7 select AH–BH.
            if (!load && byte && reg >= 4 && out.bytes.size() == prefix)
                out.bytes.push_back(0x40);
            if (load) {
                out.bytes.push_back(0x0F);
                out.bytes.push_back(byte ? 0xB6 : 0xB7);
            } else {
                out.bytes.push_back(byte ? 0x88 : 0x89);
            }
            if (mem.mem.ripRelative)
                emitRipRelative(out, reg, mem.mem.symbol);
            else
                emitModRMSIB(out, reg, mem.mem.base, mem.mem.displacement);
            return true;
        }

        case MCOpcode::MOV32mr:
        case MCOpcode::MOV64mr: {
            // mov [base+disp], r：89 /r
            if (inst.operands.size() != 2 || !inst.operands[1].isReg() ||
                !inst.operands[0].isMem())
                return fail(error, "mov mr 需要 (内存, 寄存器)");
            const MCOperand& mem = inst.operands[0];
            const X86Reg src = inst.operands[1].regValue;
            const bool wide = inst.opcode == MCOpcode::MOV64mr;
            if (wide != x86Is64BitRegister(src))
                return fail(error, "mov mr 寄存器宽度与操作码不一致");
            if (mem.mem.ripRelative) {
                emitRex(out, wide, x86RegisterEncoding(src), 0);
                out.bytes.push_back(0x89);
                emitRipRelative(out, x86RegisterEncoding(src), mem.mem.symbol);
                return true;
            }
            emitRex(out, wide, x86RegisterEncoding(src), x86RegisterEncoding(mem.mem.base));
            out.bytes.push_back(0x89);
            emitModRMSIB(out, x86RegisterEncoding(src), mem.mem.base, mem.mem.displacement);
            return true;
        }

        case MCOpcode::MOVSSrr:
        case MCOpcode::MOVSDrr:
        case MCOpcode::ADDSSrr: case MCOpcode::ADDSDrr:
        case MCOpcode::SUBSSrr: case MCOpcode::SUBSDrr:
        case MCOpcode::MULSSrr: case MCOpcode::MULSDrr:
        case MCOpcode::DIVSSrr: case MCOpcode::DIVSDrr:
        case MCOpcode::UCOMISSrr: case MCOpcode::UCOMISDrr:
        case MCOpcode::CVTSS2SDrr: case MCOpcode::CVTSD2SSrr:
        case MCOpcode::XORPSrr: case MCOpcode::XORPDrr: {
            if (inst.operands.size() != 2 || !inst.operands[0].isReg() || !inst.operands[1].isReg())
                return fail(error, "SSE 寄存器指令需要两个 XMM 寄存器");
            const X86Reg dst = inst.operands[0].regValue;
            const X86Reg src = inst.operands[1].regValue;
            if (!x86IsXMMRegister(dst) || !x86IsXMMRegister(src))
                return fail(error, "SSE 指令操作数必须是 XMM 寄存器");
            unsigned d = x86RegisterEncoding(dst);
            unsigned s = x86RegisterEncoding(src);
            if (inst.opcode == MCOpcode::ADDSSrr || inst.opcode == MCOpcode::SUBSSrr ||
                inst.opcode == MCOpcode::MULSSrr || inst.opcode == MCOpcode::DIVSSrr ||
                inst.opcode == MCOpcode::MOVSSrr || inst.opcode == MCOpcode::CVTSS2SDrr)
                out.bytes.push_back(0xF3);
            else if (inst.opcode == MCOpcode::ADDSDrr || inst.opcode == MCOpcode::SUBSDrr ||
                     inst.opcode == MCOpcode::MULSDrr || inst.opcode == MCOpcode::DIVSDrr ||
                     inst.opcode == MCOpcode::MOVSDrr || inst.opcode == MCOpcode::CVTSD2SSrr)
                out.bytes.push_back(0xF2);
            else if (inst.opcode == MCOpcode::UCOMISDrr || inst.opcode == MCOpcode::XORPDrr)
                out.bytes.push_back(0x66);
            emitRex(out, false, d, s);
            out.bytes.push_back(0x0F);
            uint8_t op;
            switch (inst.opcode) {
                case MCOpcode::MOVSSrr: case MCOpcode::MOVSDrr: op = 0x10; break;
                case MCOpcode::ADDSSrr: case MCOpcode::ADDSDrr: op = 0x58; break;
                case MCOpcode::SUBSSrr: case MCOpcode::SUBSDrr: op = 0x5C; break;
                case MCOpcode::MULSSrr: case MCOpcode::MULSDrr: op = 0x59; break;
                case MCOpcode::DIVSSrr: case MCOpcode::DIVSDrr: op = 0x5E; break;
                case MCOpcode::UCOMISSrr: case MCOpcode::UCOMISDrr: op = 0x2E; break;
                case MCOpcode::CVTSS2SDrr: op = 0x5A; break;
                case MCOpcode::CVTSD2SSrr: op = 0x5A; break;
                case MCOpcode::XORPSrr: case MCOpcode::XORPDrr: op = 0x57; break;
                default: return fail(error, "未知 SSE 寄存器操作码");
            }
            out.bytes.push_back(op);
            emitModRM(out, kMod11, d, s);
            return true;
        }

        case MCOpcode::FNEG32:
        case MCOpcode::FNEG64: {
            if (inst.operands.size() != 2) return fail(error, "FNEG 需要目的和临时 XMM");
            const X86Reg dst = inst.operands[0].regValue;
            const X86Reg scratch = inst.operands[1].regValue;
            const unsigned d = x86RegisterEncoding(dst);
            const unsigned s = x86RegisterEncoding(scratch);
            // PCMPEQD xmmN,xmmN
            out.bytes.push_back(0x66); emitRex(out, false, s, s);
            out.bytes.push_back(0x0F); out.bytes.push_back(0x76);
            emitModRM(out, kMod11, s, s);
            // PSLLD/PSLLQ xmmN, imm
            out.bytes.push_back(0x66); emitRex(out, false, 0, s);
            out.bytes.push_back(0x0F);
            out.bytes.push_back(inst.opcode == MCOpcode::FNEG32 ? 0x72 : 0x73);
            emitModRM(out, kMod11, 6, s);
            out.bytes.push_back(inst.opcode == MCOpcode::FNEG32 ? 31 : 63);
            // XORPS/XORPD dst,scratch
            if (inst.opcode == MCOpcode::FNEG64) out.bytes.push_back(0x66);
            emitRex(out, false, d, s); out.bytes.push_back(0x0F); out.bytes.push_back(0x57);
            emitModRM(out, kMod11, d, s);
            return true;
        }

        case MCOpcode::SUBSSrm:
        case MCOpcode::SUBSDrm:
        case MCOpcode::DIVSSrm:
        case MCOpcode::DIVSDrm: {
            if (inst.operands.size() != 2 || !inst.operands[0].isReg() || !inst.operands[1].isMem())
                return fail(error, "SSE 内存算术需要 XMM 和内存操作数");
            const bool single = inst.opcode == MCOpcode::SUBSSrm || inst.opcode == MCOpcode::DIVSSrm;
            const bool divide = inst.opcode == MCOpcode::DIVSSrm || inst.opcode == MCOpcode::DIVSDrm;
            const unsigned xmm = x86RegisterEncoding(inst.operands[0].regValue);
            const MCOperand& mem = inst.operands[1];
            out.bytes.push_back(single ? 0xF3 : 0xF2);
            const unsigned base = mem.mem.ripRelative ? 0 : x86RegisterEncoding(mem.mem.base);
            emitRex(out, false, xmm, base);
            out.bytes.push_back(0x0F);
            out.bytes.push_back(divide ? 0x5E : 0x5C);
            if (mem.mem.ripRelative) emitRipRelative(out, xmm, mem.mem.symbol);
            else emitModRMSIB(out, xmm, mem.mem.base, mem.mem.displacement);
            return true;
        }

        case MCOpcode::MOVDQArr:
        case MCOpcode::PADDDrr:
        case MCOpcode::PSUBDrr:
        case MCOpcode::PANDrr:
        case MCOpcode::PORrr:
        case MCOpcode::PXORrr: {
            if (inst.operands.size() != 2 || !inst.operands[0].isReg() || !inst.operands[1].isReg())
                return fail(error, "整数 SIMD 寄存器指令需要两个 XMM 寄存器");
            const X86Reg dst = inst.operands[0].regValue;
            const X86Reg src = inst.operands[1].regValue;
            if (!x86IsXMMRegister(dst) || !x86IsXMMRegister(src))
                return fail(error, "整数 SIMD 指令操作数必须是 XMM 寄存器");
            const unsigned d = x86RegisterEncoding(dst);
            const unsigned s = x86RegisterEncoding(src);
            out.bytes.push_back(0x66);
            emitRex(out, false, d, s);
            out.bytes.push_back(0x0F);
            uint8_t op = 0x6F;
            switch (inst.opcode) {
                case MCOpcode::MOVDQArr: op = 0x6F; break;
                case MCOpcode::PADDDrr: op = 0xFE; break;
                case MCOpcode::PSUBDrr: op = 0xFA; break;
                case MCOpcode::PANDrr: op = 0xDB; break;
                case MCOpcode::PORrr: op = 0xEB; break;
                case MCOpcode::PXORrr: op = 0xEF; break;
                default: break;
            }
            out.bytes.push_back(op);
            emitModRM(out, kMod11, d, s);
            return true;
        }

        case MCOpcode::PSHUFDri: {
            if (inst.operands.size() != 3 || !inst.operands[0].isReg() ||
                !inst.operands[1].isReg() || !inst.operands[2].isImm())
                return fail(error, "pshufd 需要 (目的 XMM, 源 XMM, 立即数)");
            const X86Reg dst = inst.operands[0].regValue;
            const X86Reg src = inst.operands[1].regValue;
            if (!x86IsXMMRegister(dst) || !x86IsXMMRegister(src))
                return fail(error, "pshufd 操作数必须是 XMM 寄存器");
            const unsigned d = x86RegisterEncoding(dst);
            const unsigned s = x86RegisterEncoding(src);
            out.bytes.push_back(0x66);
            emitRex(out, false, d, s);
            out.bytes.push_back(0x0F);
            out.bytes.push_back(0x70);
            emitModRM(out, kMod11, d, s);
            out.bytes.push_back(static_cast<uint8_t>(inst.operands[2].immValue & 0xFF));
            return true;
        }

        case MCOpcode::MOVDQUrm:
        case MCOpcode::MOVDQUmr:
        case MCOpcode::MOVDQArm:
        case MCOpcode::MOVDQAmr: {
            const bool load = inst.opcode == MCOpcode::MOVDQUrm || inst.opcode == MCOpcode::MOVDQArm;
            const bool aligned = inst.opcode == MCOpcode::MOVDQArm || inst.opcode == MCOpcode::MOVDQAmr;
            if (inst.operands.size() != 2 || !inst.operands[load ? 0 : 1].isReg() ||
                !inst.operands[load ? 1 : 0].isMem())
                return fail(error, aligned ? "movdqa 需要 XMM 和内存操作数"
                                           : "movdqu 需要 XMM 和内存操作数");
            const MCOperand& xmmOp = inst.operands[load ? 0 : 1];
            const MCOperand& mem = inst.operands[load ? 1 : 0];
            if (!x86IsXMMRegister(xmmOp.regValue))
                return fail(error, aligned ? "movdqa 的寄存器必须是 XMM"
                                           : "movdqu 的寄存器必须是 XMM");
            const unsigned xmm = x86RegisterEncoding(xmmOp.regValue);
            out.bytes.push_back(aligned ? 0x66 : 0xF3);
            const unsigned base = mem.mem.ripRelative ? 0 : x86RegisterEncoding(mem.mem.base);
            emitRex(out, false, xmm, base);
            out.bytes.push_back(0x0F);
            out.bytes.push_back(load ? 0x6F : 0x7F);
            if (mem.mem.ripRelative) emitRipRelative(out, xmm, mem.mem.symbol);
            else emitModRMSIB(out, xmm, mem.mem.base, mem.mem.displacement);
            return true;
        }

        case MCOpcode::MOVSSrm:
        case MCOpcode::MOVSDrm:
        case MCOpcode::MOVSSmr:
        case MCOpcode::MOVSDmr: {
            const bool load = inst.opcode == MCOpcode::MOVSSrm || inst.opcode == MCOpcode::MOVSDrm;
            if (inst.operands.size() != 2 || !inst.operands[load ? 0 : 1].isReg() ||
                !inst.operands[load ? 1 : 0].isMem())
                return fail(error, "SSE 访存需要寄存器和内存操作数");
            const MCOperand& xmmOp = inst.operands[load ? 0 : 1];
            const MCOperand& mem = inst.operands[load ? 1 : 0];
            const bool single = inst.opcode == MCOpcode::MOVSSrm || inst.opcode == MCOpcode::MOVSSmr;
            const unsigned xmm = x86RegisterEncoding(xmmOp.regValue);
            out.bytes.push_back(single ? 0xF3 : 0xF2);
            const unsigned base = mem.mem.ripRelative ? 0 : x86RegisterEncoding(mem.mem.base);
            emitRex(out, false, xmm, base);
            out.bytes.push_back(0x0F); out.bytes.push_back(load ? 0x10 : 0x11);
            if (mem.mem.ripRelative) emitRipRelative(out, xmm, mem.mem.symbol);
            else emitModRMSIB(out, xmm, mem.mem.base, mem.mem.displacement);
            return true;
        }

        case MCOpcode::LEA64scaled:
        case MCOpcode::LEA32scaled: {
            if (inst.operands.size() != 4 || !inst.operands[0].isReg() ||
                !inst.operands[1].isReg() || !inst.operands[2].isReg() ||
                !inst.operands[3].isImm()) return fail(error, "无效的缩放地址");
            const unsigned dst = x86RegisterEncoding(inst.operands[0].regValue);
            const unsigned base = x86RegisterEncoding(inst.operands[1].regValue);
            const unsigned index = x86RegisterEncoding(inst.operands[2].regValue);
            const auto scale = inst.operands[3].immValue;
            if (index == 4 || (scale != 1 && scale != 2 && scale != 4 && scale != 8))
                return fail(error, "不支持的缩放索引寄存器或倍率");
            const unsigned ss = scale == 1 ? 0 : scale == 2 ? 1 : scale == 4 ? 2 : 3;
            const bool wideLea = inst.opcode == MCOpcode::LEA64scaled;
            if (wideLea) {
                out.bytes.push_back(static_cast<uint8_t>(0x48 | ((dst >> 3) << 2) |
                                                        ((index >> 3) << 1) | (base >> 3)));
            } else if ((dst >> 3) || (index >> 3) || (base >> 3)) {
                out.bytes.push_back(static_cast<uint8_t>(0x40 | ((dst >> 3) << 2) |
                                                        ((index >> 3) << 1) | (base >> 3)));
            }
            out.bytes.push_back(0x8D);
            const bool needsDisp = (base & 7) == 5;
            emitModRM(out, needsDisp ? kMod01 : kMod00, dst, 4);
            out.bytes.push_back(static_cast<uint8_t>((ss << 6) | ((index & 7) << 3) | (base & 7)));
            if (needsDisp) out.bytes.push_back(0);
            return true;
        }

        case MCOpcode::LEA64rm:
        case MCOpcode::LEA32rm: {
            // lea r64/r32, [base+disp]：8D /r
            if (inst.operands.size() != 2 || !inst.operands[0].isReg() ||
                !inst.operands[1].isMem())
                return fail(error, "lea 需要 (寄存器, 内存)");
            const MCOperand& mem = inst.operands[1];
            const unsigned dstField = x86RegisterEncoding(inst.operands[0].regValue);
            const bool wideLea = inst.opcode == MCOpcode::LEA64rm;
            if (mem.mem.ripRelative) {
                emitRex(out, wideLea, dstField, 0);
                out.bytes.push_back(0x8D);
                emitRipRelative(out, dstField, mem.mem.symbol);
                return true;
            }
            emitRex(out, wideLea, dstField, x86RegisterEncoding(mem.mem.base));
            out.bytes.push_back(0x8D);
            emitModRMSIB(out, dstField, mem.mem.base, mem.mem.displacement);
            return true;
        }

        case MCOpcode::CVTTSS2SI32rr: case MCOpcode::CVTTSS2SI64rr:
        case MCOpcode::CVTTSD2SI32rr: case MCOpcode::CVTTSD2SI64rr:
        case MCOpcode::CVTSI32toSSrr: case MCOpcode::CVTSI64toSSrr:
        case MCOpcode::CVTSI32toSDrr: case MCOpcode::CVTSI64toSDrr: {
            if (inst.operands.size() != 2 || !inst.operands[0].isReg() || !inst.operands[1].isReg())
                return fail(error, "浮点转换需要两个寄存器");
            const bool fromFpToInt = inst.opcode == MCOpcode::CVTTSS2SI32rr ||
                                     inst.opcode == MCOpcode::CVTTSS2SI64rr ||
                                     inst.opcode == MCOpcode::CVTTSD2SI32rr ||
                                     inst.opcode == MCOpcode::CVTTSD2SI64rr;
            const bool wide = inst.opcode == MCOpcode::CVTTSS2SI64rr ||
                              inst.opcode == MCOpcode::CVTTSD2SI64rr ||
                              inst.opcode == MCOpcode::CVTSI64toSSrr ||
                              inst.opcode == MCOpcode::CVTSI64toSDrr;
            const bool single = inst.opcode == MCOpcode::CVTTSS2SI32rr ||
                                inst.opcode == MCOpcode::CVTTSS2SI64rr ||
                                inst.opcode == MCOpcode::CVTSI32toSSrr ||
                                inst.opcode == MCOpcode::CVTSI64toSSrr;
            out.bytes.push_back(single ? 0xF3 : 0xF2);
            const X86Reg dst = inst.operands[0].regValue;
            const X86Reg src = inst.operands[1].regValue;
            const unsigned d = x86RegisterEncoding(dst);
            const unsigned s = x86RegisterEncoding(src);
            emitRex(out, wide, d, s);
            out.bytes.push_back(0x0F);
            out.bytes.push_back(fromFpToInt ? 0x2C : 0x2A);
            emitModRM(out, kMod11, d, s);
            return true;
        }

        case MCOpcode::SUB32rm:
        case MCOpcode::SUB64rm: {
            if (inst.operands.size() != 2 || !inst.operands[0].isReg() || !inst.operands[1].isMem())
                return fail(error, "sub rm 需要寄存器和内存操作数");
            const bool wide = inst.opcode == MCOpcode::SUB64rm;
            const X86Reg dst = inst.operands[0].regValue;
            const MCOperand& mem = inst.operands[1];
            if (wide != x86Is64BitRegister(dst))
                return fail(error, "sub rm 寄存器宽度与操作码不一致");
            const unsigned reg = x86RegisterEncoding(dst);
            const unsigned base = mem.mem.ripRelative ? 0 : x86RegisterEncoding(mem.mem.base);
            emitRex(out, wide, reg, base);
            out.bytes.push_back(0x2B);
            if (mem.mem.ripRelative) emitRipRelative(out, reg, mem.mem.symbol);
            else emitModRMSIB(out, reg, mem.mem.base, mem.mem.displacement);
            return true;
        }

        case MCOpcode::ADD32rr: case MCOpcode::ADD32ri: case MCOpcode::ADD64rr:
        case MCOpcode::SUB32rr: case MCOpcode::SUB32ri: case MCOpcode::SUB64rr:
        case MCOpcode::SUB64ri:
        case MCOpcode::CMP32rr: case MCOpcode::CMP32ri: case MCOpcode::CMP64rr:
        case MCOpcode::CMP64ri: {
            if (inst.operands.size() != 2)
                return fail(error, "算术指令需要两个操作数");
            const bool wide = (inst.opcode == MCOpcode::ADD64rr ||
                               inst.opcode == MCOpcode::SUB64rr ||
                               inst.opcode == MCOpcode::SUB64ri ||
                               inst.opcode == MCOpcode::CMP64rr ||
                               inst.opcode == MCOpcode::CMP64ri);
            return encodeAlu(inst.opcode, inst.operands[0], inst.operands[1], wide, out, error);
        }

        case MCOpcode::ANDrr: case MCOpcode::ORrr: case MCOpcode::XORrr:
        case MCOpcode::CMOVE: case MCOpcode::CMOVNE: {
            if (inst.operands.size() != 2 || !inst.operands[0].isReg() ||
                !inst.operands[1].isReg()) return fail(error, "需要两个寄存器");
            const X86Reg dst = inst.operands[0].regValue;
            const X86Reg src = inst.operands[1].regValue;
            const unsigned d = x86RegisterEncoding(dst);
            const unsigned s = x86RegisterEncoding(src);
            const bool wide = x86Is64BitRegister(dst);
            if (inst.opcode == MCOpcode::CMOVE || inst.opcode == MCOpcode::CMOVNE) {
                emitRex(out, wide, d, s);
                out.bytes.push_back(0x0F);
                out.bytes.push_back(inst.opcode == MCOpcode::CMOVE ? 0x44 : 0x45);
                emitModRM(out, kMod11, d, s);
            } else {
                emitRex(out, wide, s, d);
                out.bytes.push_back(inst.opcode == MCOpcode::ANDrr ? 0x21 :
                                    inst.opcode == MCOpcode::ORrr ? 0x09 : 0x31);
                emitModRM(out, kMod11, s, d);
            }
            return true;
        }

        case MCOpcode::STACK_PROBE: {
            if (inst.operands.size() != 1 || !inst.operands[0].isImm() ||
                inst.operands[0].immValue <= 0 || inst.operands[0].immValue > UINT32_MAX)
                return fail(error, "stack probe 需要正的页数");
            out.bytes.insert(out.bytes.end(), {0x41, 0xBB}); // mov r11d, pages
            emitU32(out, static_cast<uint32_t>(inst.operands[0].immValue));
            out.bytes.insert(out.bytes.end(), {
                0x48, 0x81, 0xEC, 0x00, 0x10, 0x00, 0x00, // sub rsp, 4096
                0xF6, 0x04, 0x24, 0x00,                   // test byte [rsp], 0
                0x41, 0xFF, 0xCB,                         // dec r11d
                0x75, 0xF0                                // jnz loop
            });
            return true;
        }
        case MCOpcode::SHLcl:
        case MCOpcode::SHRcl:
        case MCOpcode::SARcl:
        case MCOpcode::RORcl:
        case MCOpcode::ROLcl: {
            if (inst.operands.size() != 1 || !inst.operands[0].isReg())
                return fail(error, "CL 移位/旋转需要一个目标寄存器");
            const X86Reg dst = inst.operands[0].regValue;
            const unsigned ext = inst.opcode == MCOpcode::SHLcl ? 4 :
                                 inst.opcode == MCOpcode::SHRcl ? 5 :
                                 inst.opcode == MCOpcode::SARcl ? 7 :
                                 inst.opcode == MCOpcode::RORcl ? 1 : 0;
            const unsigned field = x86RegisterEncoding(dst);
            emitRex(out, x86Is64BitRegister(dst), ext, field);
            out.bytes.push_back(0xD3);
            emitModRM(out, kMod11, ext, field);
            return true;
        }
        case MCOpcode::CDQ:
        case MCOpcode::CQO:
            if (inst.opcode == MCOpcode::CQO) out.bytes.push_back(0x48);
            out.bytes.push_back(0x99);
            return true;
        case MCOpcode::DIV32: case MCOpcode::DIV64:
        case MCOpcode::IDIV32: case MCOpcode::IDIV64: {
            const bool wide = inst.opcode == MCOpcode::DIV64 ||
                              inst.opcode == MCOpcode::IDIV64;
            const bool sign = inst.opcode == MCOpcode::IDIV32 ||
                              inst.opcode == MCOpcode::IDIV64;
            const unsigned ext = sign ? 7 : 6;
            if (inst.operands.empty()) {
                if (wide) out.bytes.push_back(0x48);
                out.bytes.push_back(0xF7);
                emitModRMSIB(out, ext, X86Reg::RSP, 0);
            } else {
                if (inst.operands.size() != 1 || !inst.operands[0].isReg())
                    return fail(error, "除数必须是寄存器");
                const unsigned divisor = x86RegisterEncoding(inst.operands[0].regValue);
                emitRex(out, wide, ext, divisor);
                out.bytes.push_back(0xF7);
                emitModRM(out, kMod11, ext, divisor);
            }
            return true;
        }

        case MCOpcode::SHLri:
        case MCOpcode::SHRri:
        case MCOpcode::SARri:
        case MCOpcode::RORri:
        case MCOpcode::ROLri: {
            if (inst.operands.size() != 2 || !inst.operands[0].isReg() ||
                !inst.operands[1].isImm())
                return fail(error, "移位/旋转需要寄存器和立即数");
            const X86Reg reg = inst.operands[0].regValue;
            const bool wide = x86Is64BitRegister(reg);
            const auto count = inst.operands[1].immValue;
            if (count < 0 || count >= (wide ? 64 : 32))
                return fail(error, "移位立即数超出位宽");
            const unsigned field = x86RegisterEncoding(reg);
            // /4 SHL, /5 SHR, /7 SAR, /1 ROR, /0 ROL（Intel SDM）
            const unsigned ext = inst.opcode == MCOpcode::SHLri ? 4 :
                                 inst.opcode == MCOpcode::SHRri ? 5 :
                                 inst.opcode == MCOpcode::SARri ? 7 :
                                 inst.opcode == MCOpcode::RORri ? 1 : 0;
            emitRex(out, wide, ext, field);
            out.bytes.push_back(0xC1);
            emitModRM(out, kMod11, ext, field);
            out.bytes.push_back(static_cast<uint8_t>(count));
            return true;
        }

        case MCOpcode::IMUL64rr:
        case MCOpcode::IMUL32rr: {
            // imul r32, r32：0F AF /r。目的与源都是 32 位寄存器。
            if (inst.operands.size() != 2 || !inst.operands[0].isReg() ||
                !inst.operands[1].isReg())
                return fail(error, "imul 需要两个寄存器");
            const unsigned dstField = x86RegisterEncoding(inst.operands[0].regValue);
            emitRex(out, inst.opcode == MCOpcode::IMUL64rr, dstField,
                    x86RegisterEncoding(inst.operands[1].regValue));
            out.bytes.push_back(0x0F);
            out.bytes.push_back(0xAF);
            emitModRM(out, kMod11, dstField, x86RegisterEncoding(inst.operands[1].regValue));
            return true;
        }

        case MCOpcode::PUSH64r:
        case MCOpcode::POP64r: {
            if (inst.operands.size() != 1 || !inst.operands[0].isReg())
                return fail(error, "push/pop 需要一个寄存器");
            const unsigned field = x86RegisterEncoding(inst.operands[0].regValue);
            if (field >= 8) out.bytes.push_back(0x41);   // REX.B
            out.bytes.push_back(static_cast<uint8_t>(
                (inst.opcode == MCOpcode::PUSH64r ? 0x50 : 0x58) + (field & 7)));
            return true;
        }

        case MCOpcode::LEAVE: out.bytes.push_back(0xC9); return true;
        case MCOpcode::RET:   out.bytes.push_back(0xC3); return true;
        case MCOpcode::NOP:   out.bytes.push_back(0x90); return true;
        // 比较结果当值用：setcc 写低字节，再零扩展成 32 位。
        // 8 位寄存器的编码是陷阱：不带 REX 时 4..7 表示 ah/ch/dh/bh，
        // 要得到 spl/bpl/sil/dil 必须带上一个 REX 前缀。
        case MCOpcode::SETCC: {
            if (inst.operands.size() != 2 || !inst.operands[0].isReg() ||
                !inst.operands[1].isImm())
                return fail(error, "setcc 需要 (寄存器, 条件码)");
            const unsigned field = x86RegisterEncoding(inst.operands[0].regValue);
            if (field >= 8 || (field >= 4 && field <= 7))
                out.bytes.push_back(static_cast<uint8_t>(0x40 | ((field >> 3) & 1)));
            out.bytes.push_back(0x0F);
            out.bytes.push_back(
                static_cast<uint8_t>(0x90 | (inst.operands[1].immValue & 0x0F)));
            emitModRM(out, kMod11, 0, field & 7);
            return true;
        }

        case MCOpcode::MOVZX32rr: {
            if (inst.operands.size() != 2 || !inst.operands[0].isReg() ||
                !inst.operands[1].isReg())
                return fail(error, "movzx 需要两个寄存器");
            const unsigned dstField = x86RegisterEncoding(inst.operands[0].regValue);
            const unsigned srcField = x86RegisterEncoding(inst.operands[1].regValue);
            const uint8_t rex = static_cast<uint8_t>(0x40 | ((dstField >> 3) ? 4 : 0) |
                                                     ((srcField >> 3) ? 1 : 0));
            if (rex != 0x40 || (srcField >= 4 && srcField <= 7))
                out.bytes.push_back(rex);
            out.bytes.push_back(0x0F);
            out.bytes.push_back(0xB6);
            emitModRM(out, kMod11, dstField & 7, srcField & 7);
            return true;
        }

        // ud2 = 0F 0B。执行到它就是 UB，用非法指令让问题立刻暴露，
        // 而不是顺着下面的代码（或垃圾数据）继续跑。
        case MCOpcode::UD2:
            out.bytes.push_back(0x0F);
            out.bytes.push_back(0x0B);
            return true;

        case MCOpcode::CALL: {            // call rel32：E8 id，位移由上层按目标地址填（fixup）。
            if (inst.operands.size() == 1 && inst.operands[0].isReg()) {
                const auto reg = x86RegisterEncoding(inst.operands[0].regValue);
                emitRex(out, false, 2, reg);
                out.bytes.push_back(0xFF);
                emitModRM(out, kMod11, 2, reg);
                return true;
            }
            if (inst.operands.size() != 1 || !inst.operands[0].isSymbol())
                return fail(error, "call 需要一个符号操作数");
            out.bytes.push_back(0xE8);
            MCFixup fixup;
            fixup.kind = MCFixupKind::PCRel32;
            fixup.offset = 1;
            fixup.symbol = inst.operands[0].symbolName;
            fixup.addend = -4;   // rel32 相对「位移字段之后」的地址
            out.fixups.push_back(fixup);
            emitU32(out, 0);
            return true;
        }

        case MCOpcode::JMP: {
            if (inst.operands.size() != 1 || !inst.operands[0].isSymbol())
                return fail(error, "jmp 需要一个符号操作数");
            if (inst.shortBranch) {
                out.bytes.push_back(0xEB);
                MCFixup fixup;
                fixup.kind = MCFixupKind::LocalBranch8;
                fixup.offset = 1;
                fixup.symbol = inst.operands[0].symbolName;
                fixup.addend = -1;
                out.fixups.push_back(fixup);
                out.bytes.push_back(0);
                return true;
            }
            out.bytes.push_back(0xE9);
            MCFixup fixup;
            fixup.kind = MCFixupKind::LocalBranch32;
            fixup.offset = 1;
            fixup.symbol = inst.operands[0].symbolName;
            fixup.addend = -4;
            out.fixups.push_back(fixup);
            emitU32(out, 0);
            return true;
        }

        case MCOpcode::JCC_E: case MCOpcode::JCC_NE: case MCOpcode::JCC_L:
        case MCOpcode::JCC_LE: case MCOpcode::JCC_G: case MCOpcode::JCC_GE:
        case MCOpcode::JCC_B: case MCOpcode::JCC_BE: case MCOpcode::JCC_A:
        case MCOpcode::JCC_AE: case MCOpcode::JCC_P: case MCOpcode::JCC_NP: {
            if (inst.operands.size() != 1 || !inst.operands[0].isSymbol())
                return fail(error, "jcc 需要一个符号操作数");
            uint8_t cc;
            switch (inst.opcode) {
                case MCOpcode::JCC_E:  cc = 0x4; break;
                case MCOpcode::JCC_NE: cc = 0x5; break;
                case MCOpcode::JCC_L:  cc = 0xC; break;
                case MCOpcode::JCC_LE: cc = 0xE; break;
                case MCOpcode::JCC_G:  cc = 0xF; break;
                case MCOpcode::JCC_GE: cc = 0xD; break;
                case MCOpcode::JCC_B:  cc = 0x2; break;
                case MCOpcode::JCC_BE: cc = 0x6; break;
                case MCOpcode::JCC_A:  cc = 0x7; break;
                case MCOpcode::JCC_P:  cc = 0xA; break;
                case MCOpcode::JCC_NP: cc = 0xB; break;
                default:               cc = 0x3; break;   // AE
            }
            if (inst.shortBranch) {
                out.bytes.push_back(static_cast<uint8_t>(0x70 | cc));
                MCFixup fixup;
                fixup.kind = MCFixupKind::LocalBranch8;
                fixup.offset = 1;
                fixup.symbol = inst.operands[0].symbolName;
                fixup.addend = -1;
                out.fixups.push_back(fixup);
                out.bytes.push_back(0);
                return true;
            }
            out.bytes.push_back(0x0F);
            out.bytes.push_back(static_cast<uint8_t>(0x80 | cc));
            MCFixup fixup;
            fixup.kind = MCFixupKind::LocalBranch32;
            fixup.offset = 2;
            fixup.symbol = inst.operands[0].symbolName;
            fixup.addend = -4;
            out.fixups.push_back(fixup);
            emitU32(out, 0);
            return true;
        }

        default:
            return fail(error, "未实现的机器指令编码");
    }
}

} // namespace backend

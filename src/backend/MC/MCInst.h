#ifndef cminus_backend_MCInst_h
#define cminus_backend_MCInst_h

#include <cstdint>
#include <string>
#include <vector>

namespace backend {

// x86-64 物理寄存器编号。
//
// 编号顺序故意与编码时的 ModRM 编码不直接对应：编码器用一张表把编号映射到
// 「是否带 REX.B/R 位」和 3 位字段。这样寄存器编号与 ABI 语义（谁传参、
// 谁被调用者保存）保持一致，编码细节不外泄到上层。
enum class X86Reg : uint8_t {
    RAX = 0, RCX, RDX, RBX, RSP, RBP, RSI, RDI,
    R8, R9, R10, R11, R12, R13, R14, R15,
    // SSE/XMM 寄存器。编码字段为 0..15，与 GPR 编码使用相同的
    // REX.R/B 扩展位，但不使用 REX.W。
    XMM0 = 0x40, XMM1, XMM2, XMM3, XMM4, XMM5, XMM6, XMM7,
    XMM8, XMM9, XMM10, XMM11, XMM12, XMM13, XMM14, XMM15,
    // 32 位视图（低 32 位）。编码上与 64 位视图共用 ModRM，只是不带 REX.W。
    EAX = 0x20, ECX, EDX, EBX, ESP, EBP, ESI, EDI,
    R8D, R9D, R10D, R11D, R12D, R13D, R14D, R15D,
};

inline bool x86Is64BitRegister(X86Reg r) { return static_cast<unsigned>(r) < 0x20; }

// 取寄存器的「编号」部分（0..15），编码器用它填 ModRM 的 reg/rm 字段。
inline unsigned x86RegisterEncoding(X86Reg r) {
    unsigned v = static_cast<unsigned>(r);
    if (v >= 0x40) return v - 0x40;
    return v < 0x20 ? v : v - 0x20;
}

// 取寄存器对应的 64 位视图。
inline X86Reg x86As64(X86Reg r) {
    unsigned v = static_cast<unsigned>(r);
    if (v >= 0x40) return r;
    return v < 0x20 ? r : static_cast<X86Reg>(v - 0x20);
}

// 取寄存器对应的 32 位视图。
inline X86Reg x86As32(X86Reg r) {
    unsigned v = static_cast<unsigned>(r);
    if (v >= 0x40) return r;
    return v < 0x20 ? static_cast<X86Reg>(v + 0x20) : r;
}

inline bool x86IsXMMRegister(X86Reg r) {
    return static_cast<unsigned>(r) >= 0x40;
}

// 机器指令操作码。每一种「操作 + 操作数形式」一个值：
// 立即数的宽度、寄存器/内存的宽度都影响编码，不能合并。
enum class MCOpcode : uint16_t {
    Invalid = 0,

    // 传送
    MOVZX8rm, MOVZX16rm, MOV8mr, MOV16mr,
    MOV32rr,   // mov r32, r32
    MOV32ri,   // mov r32, imm32
    MOV32rm,   // mov r32, [mem]
    MOV32mr,   // mov [mem], r32
    MOV64rr,   // mov r64, r64
    MOV64ri,   // mov r64, imm64（符号扩展基址用 imm32 形式，见 MOV64ri32）
    MOV64ri32, // mov r64, imm32（符号扩展到 64 位）
    MOV64rm,   // mov r64, [mem]
    MOV64mr,   // mov [mem], r64
    MOV32toXMMrr, MOV64toXMMrr, MOV32fromXMMrr, MOV64fromXMMrr,
    MOVSSrr, MOVSDrr, MOVSSrm, MOVSDrm, MOVSSmr, MOVSDmr,
    ADDSSrr, ADDSDrr, SUBSSrr, SUBSDrr, MULSSrr, MULSDrr,
    DIVSSrr, DIVSDrr, SUBSSrm, SUBSDrm, DIVSSrm, DIVSDrm,
    XORPSrr, XORPDrr, FNEG32, FNEG64,
    MOVDQArr, MOVDQUrm, MOVDQUmr, MOVDQArm, MOVDQAmr,
    PADDDrr, PSUBDrr, PANDrr, PORrr, PXORrr,
    PSHUFDri,
    UCOMISSrr, UCOMISDrr,
    CVTSS2SDrr, CVTSD2SSrr,
    CVTTSS2SI32rr, CVTTSS2SI64rr, CVTTSD2SI32rr, CVTTSD2SI64rr,
    CVTSI32toSSrr, CVTSI64toSSrr, CVTSI32toSDrr, CVTSI64toSDrr,
    LEA64scaled,
    LEA64rm,   // lea r64, [mem]
    LEA32scaled,
    LEA32rm,   // lea r32, [mem]

    // 算术
    ADD32rr, ADD32ri, ADD64rr,
    SUB32rr, SUB32ri, SUB32rm, SUB64rr, SUB64rm,
    IMUL32rr, IMUL64rr, SHLri, SHRri, SARri, RORri, ROLri, SHLcl, SHRcl, SARcl, RORcl, ROLcl,
    ANDrr, ORrr, XORrr, CMOVE, CMOVNE,
    DIV32, DIV64, IDIV32, IDIV64, CDQ, CQO, STACK_PROBE,
    // 比较：两条形式对应两种操作数宽度，JCC 依据它设置的标志位。
    CMP32rr, CMP32ri, CMP64rr, CMP64ri,

    // 栈与帧
    PUSH64r, POP64r, LEAVE, RET, NOP,
    // ud2：`unreachable` 的落点。执行到它就是未定义行为，编码成一条
    // 明确的非法指令，而不是悄悄落进下一个基本块。
    UD2,
    // sub rsp, imm（立即数量为栈帧大小；imm8 形式见编码器的宽度分档）
    SUB64ri,
    // mov rsp, r64（序言建立帧指针用）
    MOV64rr_rsp_dst,

    // 控制流。立即数/符号在操作数里，编码器负责计算相对位移。
    JMP, JCC_E, JCC_NE, JCC_L, JCC_LE, JCC_G, JCC_GE,
    JCC_B, JCC_BE, JCC_A, JCC_AE, JCC_P, JCC_NP,
    CALL,
    // setcc r/m8：0F 90+cc /0。操作数是 [寄存器编号, 条件码]。
    // 比较结果当值用（赋给变量、传参、参与算术）时必须真的把 0/1 写进寄存器，
    // 只设标志位是错的。
    SETCC,
    // movzx r32, r/m8：0F B6 /r。把 setcc 写的字节零扩展成 32 位，
    // 这样同一寄存器的高位是确定的 0。
    MOVZX32rr,
};

// 内存操作数：[base + disp]，或 [rip + symbol]。
//
// RIP 相对形式用于全局变量：x86-64 上模块级数据必须经 RIP 相对寻址，
// 链接器按 PC 相对重定位修正 disp32。
struct MCMemoryOperand {
    X86Reg base = X86Reg::RBP;
    int32_t displacement = 0;
    // true 表示 [rip + symbol]，此时 base/displacement 不使用。
    bool ripRelative = false;
    std::string symbol;
};

struct MCOperand {
    enum class Kind : uint8_t { Invalid, Register, Immediate, Memory, Symbol };

    Kind kind = Kind::Invalid;
    X86Reg regValue = X86Reg::RAX;
    int64_t immValue = 0;
    MCMemoryOperand mem;
    // Symbol 用于分支目标：函数符号或基本块标签。编码器把它解析成相对位移。
    std::string symbolName;

    static MCOperand reg(X86Reg r) {
        MCOperand o;
        o.kind = Kind::Register;
        o.regValue = r;
        return o;
    }
    static MCOperand imm(int64_t v) {
        MCOperand o;
        o.kind = Kind::Immediate;
        o.immValue = v;
        return o;
    }
    static MCOperand memory(X86Reg base, int32_t disp = 0) {
        MCOperand o;
        o.kind = Kind::Memory;
        o.mem.base = base;
        o.mem.displacement = disp;
        return o;
    }
    // [rip + 符号]：符号地址由链接期重定位解析。
    static MCOperand ripSymbol(const std::string& s) {
        MCOperand o;
        o.kind = Kind::Memory;
        o.mem.ripRelative = true;
        o.mem.symbol = s;
        return o;
    }
    static MCOperand symbol(const std::string& s) {
        MCOperand o;
        o.kind = Kind::Symbol;
        o.symbolName = s;
        return o;
    }

    bool isReg() const { return kind == Kind::Register; }
    bool isImm() const { return kind == Kind::Immediate; }
    bool isMem() const { return kind == Kind::Memory; }
    bool isSymbol() const { return kind == Kind::Symbol; }
};

class MCInst {
public:
    MCOpcode opcode = MCOpcode::Invalid;
    std::vector<MCOperand> operands;
    // 局部分支用 rel8（EB/7x）而不是 rel32；由目标文件构建器在放松后置位。
    bool shortBranch = false;
};

} // namespace backend

#endif

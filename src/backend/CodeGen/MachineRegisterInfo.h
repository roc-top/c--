#ifndef cminus_backend_MachineRegisterInfo_h
#define cminus_backend_MachineRegisterInfo_h

#include <cstdint>
#include <vector>

namespace backend {

class TargetRegisterClass {
public:
    TargetRegisterClass(unsigned id, const char* name)
        : id_(id), name_(name) {}

    unsigned id() const { return id_; }
    const char* name() const { return name_; }
    void addRegister(unsigned r) { regs_.push_back(r); }
    const std::vector<unsigned>& registers() const { return regs_; }

private:
    unsigned id_;
    const char* name_;
    std::vector<unsigned> regs_;
};

class MachineRegisterInfo {
public:
    enum PhysicalRegister : unsigned {
        PHYS_RAX = 0x40000000u, PHYS_RCX, PHYS_RDX, PHYS_RBX,
        PHYS_RSP, PHYS_RBP, PHYS_RSI, PHYS_RDI,
        PHYS_R8, PHYS_R9, PHYS_R10, PHYS_R11,
        PHYS_R12, PHYS_R13, PHYS_R14, PHYS_R15,
        PHYS_XMM0 = 0x40000020u,
        PHYS_XMM1, PHYS_XMM2, PHYS_XMM3, PHYS_XMM4, PHYS_XMM5,
        PHYS_XMM6, PHYS_XMM7, PHYS_XMM8, PHYS_XMM9, PHYS_XMM10,
        PHYS_XMM11, PHYS_XMM12, PHYS_XMM13, PHYS_XMM14, PHYS_XMM15
    };

    // Reserved before allocation for spill reloads and late call copies.
    static constexpr unsigned kFirstReloadRegister = PHYS_R10;
    static constexpr unsigned kSecondReloadRegister = PHYS_R11;
    // 浮点溢出重载与指令展开用两个保留的 XMM 寄存器，避免与已分配值冲突。
    static constexpr unsigned kFloatFirstReloadRegister = PHYS_XMM14;
    static constexpr unsigned kFloatSecondReloadRegister = PHYS_XMM15;
    MachineRegisterInfo();

    const TargetRegisterClass& generalPurpose() const { return gpr_; }
    const TargetRegisterClass& xmm() const { return xmm_; }

    // x86-64 System V 的整数参数寄存器顺序：rdi rsi rdx rcx r8 r9。
    // 第 7 个及以后的参数由调用者放在栈上。
    static const unsigned kArgumentRegisters[6];
    static const unsigned kFloatArgumentRegisters[8];

    // x86-64 System V 的整数调用破坏寄存器：调用返回后内容不确定。
    // 跨调用存活的值不能放在这些寄存器里。
    static const unsigned kCallClobberedRegisters[9];
    static const unsigned kFloatCallClobberedRegisters[16];

private:
    TargetRegisterClass gpr_;
    TargetRegisterClass xmm_;
};

} // namespace backend

#endif

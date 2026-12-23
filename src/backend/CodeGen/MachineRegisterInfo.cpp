#include "MachineRegisterInfo.h"

namespace backend {

// x86-64 System V：前六个整数参数依次放这些寄存器。
const unsigned MachineRegisterInfo::kArgumentRegisters[6] = {
    PHYS_RDI, PHYS_RSI, PHYS_RDX, PHYS_RCX, PHYS_R8, PHYS_R9};

const unsigned MachineRegisterInfo::kFloatArgumentRegisters[8] = {
    PHYS_XMM0, PHYS_XMM1, PHYS_XMM2, PHYS_XMM3,
    PHYS_XMM4, PHYS_XMM5, PHYS_XMM6, PHYS_XMM7};

// caller-saved：rax rcx rdx rsi rdi r8 r9 r10 r11。
// 调用降级把这些写成调用指令上的隐式 def，寄存器分配据此保护跨调用值。
const unsigned MachineRegisterInfo::kCallClobberedRegisters[9] = {
    PHYS_RAX, PHYS_RCX, PHYS_RDX, PHYS_RSI, PHYS_RDI,
    PHYS_R8, PHYS_R9, PHYS_R10, PHYS_R11};

const unsigned MachineRegisterInfo::kFloatCallClobberedRegisters[16] = {
    PHYS_XMM0, PHYS_XMM1, PHYS_XMM2, PHYS_XMM3,
    PHYS_XMM4, PHYS_XMM5, PHYS_XMM6, PHYS_XMM7,
    PHYS_XMM8, PHYS_XMM9, PHYS_XMM10, PHYS_XMM11,
    PHYS_XMM12, PHYS_XMM13, PHYS_XMM14, PHYS_XMM15};

MachineRegisterInfo::MachineRegisterInfo()
    : gpr_(0, "GPR64"), xmm_(1, "XMM") {
    // 可分配集合必须排除专用寄存器：
    //   RSP —— 栈指针，分配出去会直接破坏栈（曾导致段错误）
    //   RBP —— 帧指针，所有局部访问都靠它，帧链与诊断也依赖它保持有效
    //   R15 —— 语言快速上下文寄存器（LanguageFastContext*），运行时的入口探针与
    //          调用点异常检查直接读它；生成代码不得把它分给普通值。
    // R10/R11 保留给溢出重载与调用参数的并行搬运。
    for (unsigned r = PHYS_RAX; r <= PHYS_R15; ++r) {
        if (r == PHYS_RSP || r == PHYS_RBP || r == PHYS_R15 ||
            r == kFirstReloadRegister || r == kSecondReloadRegister) continue;
        gpr_.addRegister(r);
    }
    for (unsigned r = PHYS_XMM0; r < PHYS_XMM0 + 16; ++r)
        if (r != kFloatFirstReloadRegister && r != kFloatSecondReloadRegister)
            xmm_.addRegister(r);
}

} // namespace backend

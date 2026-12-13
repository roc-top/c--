#ifndef cminus_backend_X86InstrSelect_h
#define cminus_backend_X86InstrSelect_h

#include "../CodeGen/MachineFunction.h"
#include "../MC/MCObject.h"

#include <string>

namespace backend {

// 机器 IR -> MC 指令序列（x86-64）。
//
// 这一步在寄存器分配与帧布局之后：所有虚拟寄存器已经变成物理寄存器，
// FrameIndex / OutgoingArg 已经变成 [rbp+offset]。调用 ABI 的位置
// （实参寄存器、返回值寄存器、破坏集合）由 X86CallLowering 在寄存器分配
// **之前**写好，所以这里只做「指令形态匹配」，不再判断调用约定：
//
//   MachineInstr::Opcode::Add   + (rax, rbx) -> ADD32rr rax, rbx
//   MachineInstr::Opcode::Load  + (rax, [rbp-8]) -> MOV32rm eax, [rbp-8]
//   MachineInstr::Opcode::Call  + FixedArg(0, rdi) -> mov rdi, <实参>
//   MachineInstr::Opcode::Ret   + FixedReturn(rax) -> RET
//
// 尚未实现的形式明确报错，不静默产出语义不同的指令。
class X86InstrSelect {
public:
    bool select(const MachineFunction& function, MCFunction& out, std::string& error) const;
};

} // namespace backend

#endif

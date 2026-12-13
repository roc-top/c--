#ifndef cminus_backend_MachineIRPrinter_h
#define cminus_backend_MachineIRPrinter_h

#include <string>

namespace backend {

class MachineFunction;

// 机器 IR 的文本形式，用于开发期核对：
//   - 寄存器分配前：能看到调用实参的固定位置（arg0:rdi）、返回位置
//     （ret:rax）、调用破坏集合（clobber(rax)）、栈上实参的抽象位置
//     （outgoing(0)）；
//   - 分配/帧布局后：虚拟寄存器全部变成物理寄存器，OutgoingArg 变成
//     [rbp+offset]。
std::string formatMachineFunction(const MachineFunction& function);

} // namespace backend

#endif

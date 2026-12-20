#ifndef cminus_backend_X86CallLowering_h
#define cminus_backend_X86CallLowering_h

#include "../Passes/PassManager.h"

namespace backend {

// x86-64 System V 的调用 ABI 降级。
//
// 这一步必须在**寄存器分配之前**运行（与 LLVM 的 LowerCall / LowerReturn
// 在 SelectionDAG 阶段完成 ABI 决策一致）：
//
//   - 每个寄存器实参在调用指令上留下 `FixedArg`（序号 -> 物理寄存器）；
//   - 返回值位置留下 `FixedReturn`（rax）；
//   - 栈上实参先 `Store value, OutgoingArg(k)`，具体地址由帧布局给出；
//   - 调用破坏寄存器以隐式 def 写在调用指令上，分配器据此保护跨调用值。
//
// 分配与帧布局之后，X86InstrSelect 只按这些已经确定的位置发指令，
// 不再自己判断调用约定。
//
// 尚未支持的形态（立即数/内存实参、非寄存器被调用者）明确报错。
class X86CallLowering : public MachineFunctionPass {
public:
    // windowsX64Extern：Windows x64 上，cm_ffi_thunk_* 里对用户 C 符号的调用
    // 使用 Win64（rcx/rdx/r8/r9、xmm0–3 按参数槽、32 字节 shadow）。
    // thunk 自己的入口和其余语言调用仍是 SysV，因为运行时边界是 sysv_abi。
    explicit X86CallLowering(bool windowsX64Extern = false)
        : windowsX64Extern_(windowsX64Extern) {}

    const char* name() const override { return "x86-call-lowering"; }
    bool run(MachineFunction& function, std::string& error) override;

private:
    bool windowsX64Extern_ = false;
};

} // namespace backend

#endif

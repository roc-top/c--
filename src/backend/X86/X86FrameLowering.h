#ifndef cminus_backend_X86FrameLowering_h
#define cminus_backend_X86FrameLowering_h

#include "../MC/MCInst.h"
#include "../Passes/PassManager.h"

#include <cstdint>
#include <string>
#include <vector>

namespace backend {

class MachineFunction;

// x86-64 帧布局。
//
// 目标形态（document/impl/frame-layout.md）：
//
//   [rbp + 8]   返回地址
//   [rbp + 0]   调用者的 rbp（帧链）
//   [rbp - 8]   被调用者保存区、溢出区、局部槽（向下增长）
//   [rsp]       本帧最低地址
//
// 所有局部访问都走 rbp 相对寻址。不能用 rsp：帧一旦分配，rsp 会随临时值进出而移动，
// 而且语言栈会向下扩大窗口，帧内偏移必须锚在帧基址上。
//
// 这一层做四件事：
//   1. 给每个栈槽分配 rbp 相对偏移（-8, -16, ...）；
//   2. 记录用到哪些被调用者保存寄存器，把它们也排进帧；
//   3. 在入口块插序言、在每个 ret 之前插尾声；
//   4. 把指令里的 FrameIndex 操作数改写成 [rbp + offset]。
class X86FrameLowering : public MachineFunctionPass {
public:
    const char* name() const override { return "x86-frame-lowering"; }
    bool run(MachineFunction& function, std::string& error) override;

    // 最近一次运行的布局结果，供测试与后续编码阶段查询。
    struct Layout {
        unsigned frameSize = 0;                 // sub rsp, frameSize 的值（已对齐）
        std::vector<X86Reg> calleeSaved;        // 需要保存的寄存器
        std::vector<int32_t> calleeSavedOffsets; // 各自的 rbp 相对偏移
        unsigned outgoingBytes = 0;             // 栈上实参预留的字节数
        int32_t outgoingArgBase = 0;            // 第一个栈上实参的 rbp 相对偏移
        std::vector<MCInst> prologue;
        std::vector<MCInst> epilogue;
    };
    const Layout& layout() const { return layout_; }

private:
    Layout layout_;
    // 本轮是否在 sub rsp 前插入了 cm_stack_check（大帧）。
    bool needPrologueStackCheck_ = false;
};

} // namespace backend

#endif

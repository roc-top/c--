#include "X86CallLowering.h"

#include "../CodeGen/MachineFunction.h"
#include "../../ir/Module.h"
#include "../CodeGen/MachineRegisterInfo.h"

#include <string>
#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace backend {

namespace {

bool alreadyLowered(const MachineInstr& inst) {
    for (const MachineOperand& op : inst.operands())
        if (op.isFixedArg() || op.isFixedReturn()) return true;
    return false;
}

// 聚合返回值由调用后的 Copy 从 rax/rdx 回收。寄存器分配目前没有把固定返回
// 寄存器当成跨多条 Copy 的物理活跃区间，若把紧随其后的异常检查也展开成
// 普通指令，可能把两个 Copy 的目标分到互相覆盖的寄存器上。检测到这种
// 回收 Copy 时先保留运行时检查；等 Copy 并行搬运修正后再放开。
bool hasFixedReturnCopy(const MachineFunction& function) {
    for (const MachineBasicBlock& block : function.blocks()) {
        for (const MachineInstr& inst : block.instrs()) {
            if (inst.opcode() != MachineInstr::Opcode::Copy || inst.operands().size() != 2)
                continue;
            const MachineOperand& src = inst.operands()[1];
            if (!src.isPhysicalReg()) continue;
            if (src.reg() == MachineRegisterInfo::PHYS_RAX ||
                src.reg() == MachineRegisterInfo::PHYS_RDX)
                return true;
        }
    }
    return false;
}

} // namespace

bool X86CallLowering::run(MachineFunction& function, std::string& error) {
    error.clear();
    // 只有用户 extern 的 thunk 对外发出 Win64 调用。thunk 入口仍是 SysV：
    // cm_ffi_call 以 sysv_abi 把 slots 指针放在 rdi。
    const bool win64Extern =
        windowsX64Extern_ && function.name().rfind("cm_ffi_thunk_", 0) == 0;
    const bool fixedReturnCopies = hasFixedReturnCopy(function);
    if (win64Extern) function.setWin64Shadow(32);
    static const unsigned kWin64Gpr[4] = {
        MachineRegisterInfo::PHYS_RCX, MachineRegisterInfo::PHYS_RDX,
        MachineRegisterInfo::PHYS_R8, MachineRegisterInfo::PHYS_R9};
    static const unsigned kWin64Xmm[4] = {
        MachineRegisterInfo::PHYS_XMM0, MachineRegisterInfo::PHYS_XMM1,
        MachineRegisterInfo::PHYS_XMM2, MachineRegisterInfo::PHYS_XMM3};

    for (MachineBasicBlock& block : function.blocks()) {
        std::vector<MachineInstr> rebuilt;
        rebuilt.reserve(block.instrs().size());

        for (const MachineInstr& original : block.instrs()) {
            // 返回值位置：标量在 rax/xmm0；整数类小聚合按字段依次 rax、rdx。
            if (original.opcode() == MachineInstr::Opcode::Ret) {
                if (original.operands().empty() || alreadyLowered(original)) {
                    rebuilt.push_back(original);
                    continue;
                }
                MachineInstr ret = original;
                std::vector<const MachineOperand*> values;
                for (const MachineOperand& op : original.operands()) {
                    if (op.isFixedReturn() || op.isImplicit()) continue;
                    if (op.kind() == MachineOperand::Kind::BlockAddress) continue;
                    values.push_back(&op);
                }
                if (values.size() <= 1) {
                    const bool floatReturn = !values.empty() && values[0]->isFloat();
                    ret.addOperand(MachineOperand::fixedReturn(
                        floatReturn ? MachineRegisterInfo::PHYS_XMM0
                                    : MachineRegisterInfo::PHYS_RAX));
                } else {
                    static const unsigned kIntReturns[2] = {
                        MachineRegisterInfo::PHYS_RAX,
                        MachineRegisterInfo::PHYS_RDX,
                    };
                    if (values.size() > 2) {
                        error = "调用降级: 返回值字段超过两个八字节";
                        return false;
                    }
                    for (size_t i = 0; i < values.size(); ++i) {
                        if (values[i]->isFloat()) {
                            error = "调用降级: 小聚合返回暂不支持浮点字段";
                            return false;
                        }
                        ret.addOperand(MachineOperand::fixedReturn(kIntReturns[i]));
                    }
                }
                rebuilt.push_back(ret);
                continue;
            }

            if (original.opcode() != MachineInstr::Opcode::Call) {
                rebuilt.push_back(original);
                continue;
            }

            // x86-64 的生成代码把语言快速上下文放在 R15，LanguageFastContext
            // 的首字段就是 pendingSlot。调用点异常检查只有两次装载；把它
            // 内联掉，既省掉 call/ret，也让寄存器分配不必再看到这个调用的
            // caller-saved clobber。AArch64 没有常驻上下文寄存器，继续调用
            // 运行时实现。
            if (original.operands().size() == 2 &&
                original.operands()[0].isDef() &&
                original.operands()[0].isVirtualReg() &&
                original.operands()[1].kind() ==
                    MachineOperand::Kind::FunctionAddress &&
                original.operands()[1].symbol() == "cm_exc_pending_fast" &&
                !fixedReturnCopies) {
                const MachineOperand result = original.operands()[0];
                // 中间值用独立虚拟寄存器，避免同一条寄存器既做地址又做
                // 目标时，活跃区间/溢出重载把它误当成读后写。
                const unsigned temp = function.allocateVirtualRegister();
                MachineInstr first(MachineInstr::Opcode::Load, 64);
                first.addOperand(MachineOperand::reg(temp).setDef().setValueWidth(64));
                first.addOperand(MachineOperand::reg(MachineRegisterInfo::PHYS_R15)
                                     .setValueWidth(64));
                MachineInstr second(MachineInstr::Opcode::Load, 64);
                second.addOperand(result);
                second.addOperand(MachineOperand::reg(temp).setValueWidth(64));
                rebuilt.push_back(first);
                rebuilt.push_back(second);
                continue;
            }

            // 幂等：已经降级过的调用原样保留。
            if (alreadyLowered(original)) {
                rebuilt.push_back(original);
                continue;
            }

            // 直接调用形态（操作数直接是符号）：当前 IRTranslator 不产生，
            // 保留给已存在的机器 IR。
            if (original.operands().size() == 1 &&
                original.operands()[0].kind() ==
                    MachineOperand::Kind::GlobalAddress) {
                rebuilt.push_back(original);
                continue;
            }

            // 机器形态：[返回目的(def), 被调用者, 实参...]。
            if (original.operands().size() < 2) {
                error = "调用降级: 调用缺少返回值目的地或被调用者";
                return false;
            }
            const auto& callee = original.operands()[1];
            if (!callee.isVirtualReg() && callee.kind() != MachineOperand::Kind::FunctionAddress) {
                error = "调用降级: 被调用者必须是函数符号或虚拟寄存器";
                return false;
            }

            MachineInstr call = original;
            std::vector<size_t> stackOperandIndices;
            unsigned gprIndex = 0;
            unsigned xmmIndex = 0;
            unsigned stackIndex = 0;
            unsigned slot = 0;
            // 运行时符号（cm_frame_push 等）即使出现在 thunk 里也仍是 SysV。
            const bool win64 = win64Extern &&
                !(callee.kind() == MachineOperand::Kind::FunctionAddress &&
                  callee.symbol().rfind("cm_", 0) == 0);
            for (size_t i = 2; i < original.operands().size(); ++i) {
                const MachineOperand& arg = original.operands()[i];
                if (!arg.isVirtualReg()) {
                    error = "调用降级: 实参必须是虚拟寄存器"
                            "（立即数/内存实参尚未支持）";
                    return false;
                }
                const unsigned width = arg.valueWidth();
                if (!width || width > 64) {
                    error = "调用降级: 缺少实参位宽或位宽超过 64 位";
                    return false;
                }
                // Win64：前四个参数槽共用。整数进 rcx/rdx/r8/r9，浮点进同槽的 xmm。
                // 第五个起每槽 8 字节，落在 32 字节 shadow 之后。
                if (win64) {
                    if (slot < 4) {
                        auto fixed = MachineOperand::fixedArg(
                            static_cast<unsigned>(i - 2),
                            arg.isFloat() ? kWin64Xmm[slot] : kWin64Gpr[slot]);
                        fixed.setValueWidth(width);
                        if (arg.isFloat()) fixed.setFloat();
                        call.addOperand(fixed);
                    } else {
                        MachineInstr store(MachineInstr::Opcode::Store, width);
                        store.addOperand(arg);
                        store.addOperand(MachineOperand::outgoingArg(static_cast<int64_t>(stackIndex++)));
                        rebuilt.push_back(store);
                        stackOperandIndices.push_back(i);
                    }
                    ++slot;
                    continue;
                }
                if (arg.isFloat()) {
                    if (xmmIndex < 8) {
                        call.addOperand(MachineOperand::fixedArg(
                            static_cast<unsigned>(i - 2),
                            MachineRegisterInfo::kFloatArgumentRegisters[xmmIndex])
                                .setValueWidth(width).setFloat());
                        ++xmmIndex;
                    } else {
                        MachineInstr store(MachineInstr::Opcode::Store, width);
                        store.addOperand(arg);
                        store.addOperand(MachineOperand::outgoingArg(static_cast<int64_t>(stackIndex++)));
                        rebuilt.push_back(store);
                        stackOperandIndices.push_back(i);
                    }
                } else {
                    if (gprIndex < 6) {
                        call.addOperand(MachineOperand::fixedArg(
                            static_cast<unsigned>(i - 2),
                            MachineRegisterInfo::kArgumentRegisters[gprIndex])
                                .setValueWidth(width));
                        ++gprIndex;
                    } else {
                        MachineInstr store(MachineInstr::Opcode::Store, width);
                        store.addOperand(arg);
                        store.addOperand(MachineOperand::outgoingArg(static_cast<int64_t>(stackIndex++)));
                        rebuilt.push_back(store);
                        stackOperandIndices.push_back(i);
                    }
                }
            }

            // Stack arguments now have their own stores. Remove them from
            // the call's register-input shape, preserving register arguments.
            if (!stackOperandIndices.empty()) {
                std::vector<MachineOperand> kept;
                kept.reserve(call.operands().size());
                for (size_t i = 0; i < call.operands().size(); ++i) {
                    if (i >= 2 && i < original.operands().size() &&
                        std::find(stackOperandIndices.begin(), stackOperandIndices.end(), i) != stackOperandIndices.end())
                        continue;
                    kept.push_back(call.operands()[i]);
                }
                call.operands() = std::move(kept);
            }

            // 返回值位置。
            if (!original.operands().empty() && original.operands()[0].isDef()) {
                const bool floatResult = original.operands()[0].isFloat();
                call.addOperand(MachineOperand::fixedReturn(
                    floatResult ? MachineRegisterInfo::PHYS_XMM0
                                : MachineRegisterInfo::PHYS_RAX));
            }

            // 调用破坏：隐式 def。寄存器分配读取它来保护跨调用存活的值。
            for (unsigned reg : MachineRegisterInfo::kCallClobberedRegisters) {
                MachineOperand def = MachineOperand::reg(reg);
                def.setDef();
                def.setImplicit();
                call.addOperand(def);
            }
            for (unsigned reg : MachineRegisterInfo::kFloatCallClobberedRegisters) {
                MachineOperand def = MachineOperand::reg(reg);
                def.setDef().setFloat();
                def.setImplicit();
                call.addOperand(def);
            }

            rebuilt.push_back(call);
        }

        block.instrs() = std::move(rebuilt);
    }

    // 直接调用改写后，函数地址材质化往往变成死代码。删掉它，避免分配器
    // 为一个没人读的值保留寄存器（指令选择也只认指令上的符号）。
    {
        std::unordered_set<unsigned> usedRegisters;
        for (const MachineBasicBlock& block : function.blocks())
            for (const MachineInstr& inst : block.instrs())
                for (const MachineOperand& op : inst.operands())
                    if (op.isVirtualReg() && !op.isDef()) usedRegisters.insert(op.reg());

        for (MachineBasicBlock& block : function.blocks()) {
            std::vector<MachineInstr> kept;
            kept.reserve(block.instrs().size());
            for (const MachineInstr& inst : block.instrs()) {
                const bool deadAddressCopy =
                    inst.opcode() == MachineInstr::Opcode::Copy &&
                    inst.operands().size() == 2 &&
                    inst.operands()[0].isVirtualReg() &&
                    inst.operands()[1].kind() ==
                        MachineOperand::Kind::FunctionAddress &&
                    usedRegisters.count(inst.operands()[0].reg()) == 0;
                if (!deadAddressCopy) kept.push_back(inst);
            }
            block.instrs() = std::move(kept);
        }
    }

    return true;
}

} // namespace backend

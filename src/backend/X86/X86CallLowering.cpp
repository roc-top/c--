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

} // namespace

// Native ABI: integer/pointer values use GPRs, 32/64-bit floats use XMMs.
// 小聚合（string 的 {ptr,i64} 等，最多两个整数类八字节）按字段拆进 GPR。
bool X86CallLowering::checkNativeABI(const cminus::ir::Module& module, std::string& error) {
    using namespace cminus::ir;
    auto isRegisterAggregate = [](const Type* type) {
        if (!type || !type->isStruct()) return false;
        const auto& fields = type->fields();
        if (fields.empty() || fields.size() > 2) return false;
        for (const Type* field : fields) {
            if (!field) return false;
            if (field->isPtr()) continue;
            if (field->isInt() && field->bits() <= 64) continue;
            return false;
        }
        return true;
    };
    auto isSupportedScalar = [&](const Type* type) {
        return type && (type->isPtr() || type->isVar() || isRegisterAggregate(type) ||
                        (type->isInt() && type->bits() <= 64) ||
                        (type->isFloat() && (type->bits() == 32 || type->bits() == 64)));
    };
    auto unsupportedMemoryType = [&](auto&& check, const Type* type) -> const Type* {
        if (type->isVar()) return nullptr;
        if (type->isArray()) return check(check, type->element());
        if (type->isStruct()) {
            for (const auto* field : type->fields())
                if (const auto* invalid = check(check, field)) return invalid;
            return nullptr;
        }
        if (type->isFloat())
            return (type->bits() == 32 || type->bits() == 64) ? nullptr : type;
        if (type->isInt()) {
            const unsigned width = type->bits();
            if (width != 1 && width != 8 && width != 16 && width != 32 && width != 64)
                return type;
        }
        return nullptr;
    };
    for (const auto& fn : module.functions()) {
        if (fn->isDeclaration()) continue;
        auto reject = [&] {
            error = "原生 ABI 暂不支持此函数或调用的值类型: " + fn->name();
            return false;
        };
        const auto* signature = fn->signature();
        if (!signature || (!signature->returnType()->isVoid() &&
                           !isSupportedScalar(signature->returnType()))) return reject();
        for (const auto* param : signature->params())
            if (!isSupportedScalar(param)) return reject();
        for (const auto* block : fn->blocks())
            for (const auto* inst : block->instructions()) {
                auto rejectInstruction = [&](const Type* type) {
                    error = "原生后端暂不支持 " + std::string(opcodeName(inst->opcode())) +
                            " 的类型 " + type->toString() + "（函数 " + fn->name();
                    if (inst->hasDebugLoc())
                        error += "，行 " + std::to_string(inst->debugLine()) +
                                 "，列 " + std::to_string(inst->debugCol());
                    error += "）";
                    return false;
                };
                auto unsupported = [](const Type* type) {
                    return (type->isFloat() && type->bits() != 32 && type->bits() != 64) ||
                           (type->isInt() && type->bits() > 64);
                };
                if (unsupported(inst->type())) return rejectInstruction(inst->type());
                for (unsigned i = 0; i < inst->numOperands(); ++i) {
                    const Type* type = inst->operand(i)->type();
                    if (unsupported(type)) return rejectInstruction(type);
                }
                const Type* memoryType = inst->opcode() == Opcode::Load ? inst->type() :
                    inst->opcode() == Opcode::Store ? inst->operand(0)->type() : nullptr;
                if (memoryType)
                    if (const auto* invalid = unsupportedMemoryType(unsupportedMemoryType, memoryType))
                        return rejectInstruction(invalid);
                if (inst->opcode() != Opcode::Call) continue;
                if (!inst->type()->isVoid() && !isSupportedScalar(inst->type())) return reject();
                for (unsigned i = 1; i < inst->numOperands(); ++i)
                    if (!isSupportedScalar(inst->operand(i)->type())) return reject();
            }
    }
    return true;
}

bool X86CallLowering::run(MachineFunction& function, std::string& error) {
    error.clear();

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

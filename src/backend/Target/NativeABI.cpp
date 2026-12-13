#include "NativeABI.h"
#include "../../ir/Module.h"

namespace backend {
// Native ABI: integer/pointer values use GPRs, 32/64-bit floats use FP registers.
// 小聚合（string 的 {ptr,i64} 等，最多两个整数类八字节）按字段拆进 GPR。
bool checkNativeABI(const cminus::ir::Module& module, std::string& error) {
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

} // namespace backend

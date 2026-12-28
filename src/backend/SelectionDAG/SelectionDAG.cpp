#include "SelectionDAG.h"

#include "../../ir/Instruction.h"
#include "../../ir/Module.h"
#include "../../ir/Value.h"
#include "../CodeGen/MachineRegisterInfo.h"

#include <algorithm>
#include <functional>
#include <limits>
#include <unordered_map>
#include <unordered_set>

namespace backend {
namespace sd {

unsigned SelectionDAG::add(const SDNode& node) {
    nodes_.push_back(node);
    return static_cast<unsigned>(nodes_.size() - 1);
}

SDBlock& SelectionDAG::addBlock(const std::string& label) {
    blocks_.push_back(SDBlock{label, {}});
    return blocks_.back();
}

namespace {

bool containsVarType(const cminus::ir::Type* type) {
    if (!type) return false;
    if (type->isVar()) return true;
    if (type->isStruct()) {
        for (const cminus::ir::Type* field : type->fields())
            if (containsVarType(field)) return true;
    }
    if ((type->isArray() || type->isVector()) &&
        containsVarType(type->element()))
        return true;
    return false;
}

NodeKind mapOpcode(cminus::ir::Opcode op) {
    using cminus::ir::Opcode;
    switch (op) {
        case Opcode::Ret: return NodeKind::Return;
        case Opcode::Br: return NodeKind::Branch;
        case Opcode::CondBr: return NodeKind::CondBranch;
        case Opcode::Switch: return NodeKind::Switch;
        case Opcode::Unreachable: return NodeKind::Trap;
        case Opcode::Add: return NodeKind::Add;
        case Opcode::Sub: return NodeKind::Sub;
        case Opcode::Mul: return NodeKind::Mul;
        case Opcode::UDiv: return NodeKind::UDiv;
        case Opcode::SDiv: return NodeKind::SDiv;
        case Opcode::URem: return NodeKind::URem;
        case Opcode::SRem: return NodeKind::SRem;
        case Opcode::Shl: return NodeKind::Shl;
        case Opcode::LShr: return NodeKind::LShr;
        case Opcode::AShr: return NodeKind::AShr;
        case Opcode::And: return NodeKind::And;
        case Opcode::Or: return NodeKind::Or;
        case Opcode::Xor: return NodeKind::Xor;
        case Opcode::FAdd: return NodeKind::FAdd;
        case Opcode::FSub: return NodeKind::FSub;
        case Opcode::FMul: return NodeKind::FMul;
        case Opcode::FDiv: return NodeKind::FDiv;
        case Opcode::FNeg: return NodeKind::FNeg;
        case Opcode::ICmp: return NodeKind::ICmp;
        case Opcode::FCmp: return NodeKind::FCmp;
        case Opcode::Alloca: return NodeKind::Alloca;
        case Opcode::Load: return NodeKind::Load;
        case Opcode::Store: return NodeKind::Store;
        case Opcode::GetElementPtr: return NodeKind::LEA;
        case Opcode::Trunc: return NodeKind::Trunc;
        case Opcode::ZExt: return NodeKind::ZExt;
        case Opcode::SExt: return NodeKind::SExt;
        case Opcode::FPTrunc: return NodeKind::FPTrunc;
        case Opcode::FPExt: return NodeKind::FPExt;
        case Opcode::FPToSI: return NodeKind::FPToSI;
        case Opcode::FPToUI: return NodeKind::FPToUI;
        case Opcode::SIToFP: return NodeKind::SIToFP;
        case Opcode::UIToFP: return NodeKind::UIToFP;
        case Opcode::PtrToInt: return NodeKind::PtrToInt;
        case Opcode::IntToPtr: return NodeKind::IntToPtr;
        case Opcode::BitCast: return NodeKind::BitCast;
        case Opcode::AddrSpaceCast: return NodeKind::AddrSpaceCast;
        case Opcode::Phi: return NodeKind::Phi;
        case Opcode::Select: return NodeKind::Select;
        case Opcode::Call: return NodeKind::Call;
        case Opcode::Freeze: return NodeKind::Copy;
        case Opcode::ExtractValue: return NodeKind::ExtractValue;
        case Opcode::InsertValue: return NodeKind::InsertValue;
        case Opcode::InsertElement: return NodeKind::InsertElement;
        case Opcode::ExtractElement: return NodeKind::ExtractElement;
        case Opcode::ShuffleVector: return NodeKind::ShuffleVector;
    }
    return NodeKind::Trap;
}

unsigned widthOf(const cminus::ir::Type* type) {
    if (!type) return 64;
    if (type->isVar() || type->isVector()) return 128;
    if (type->isInt() || type->isFloat()) return type->bits();
    return 64;
}

// 可按 SysV 整数类八字节拆进通用寄存器的小聚合（string={ptr,i64} 等）。
// 字段须为指针或 ≤64 位整数，最多两个八字节。
bool isRegisterAggregate(const cminus::ir::Type* type) {
    // var 在 IR 里是独立种类，但布局就是 {i64, i64}，和 string 一样走 rax/rdx。
    // 若当成一个 128 位值，调用方的 store 会留下位宽 0，指令选择直接失败。
    if (!type || !(type->isStruct() || type->isVar())) return false;
    const auto& fields = type->fields();
    if (fields.empty() || fields.size() > 2) return false;
    for (const cminus::ir::Type* field : fields) {
        if (!field) return false;
        if (field->isPtr()) continue;
        if (field->isInt() && field->bits() <= 64) continue;
        return false;
    }
    return true;
}

bool isTerminatorKind(NodeKind kind) {
    return kind == NodeKind::Return || kind == NodeKind::Branch ||
           kind == NodeKind::CondBranch || kind == NodeKind::Switch ||
           kind == NodeKind::Trap;
}

} // namespace

bool SelectionDAGBuilder::build(cminus::ir::Module& module,
                                std::vector<SelectionDAG>& dags,
                                std::string& error) {
    error.clear();
    dags.clear();

    for (const std::unique_ptr<cminus::ir::Function>& fn : module.functions()) {
        // 只有声明的函数（运行时/外部库）不产生代码，也不能在目标文件里
        // 定义同名符号，否则会和库里的定义撞成 duplicate symbol。
        if (fn->isDeclaration()) continue;

        SelectionDAG dag;
        if (!build(*fn, dag, error)) return false;
        dags.push_back(std::move(dag));
    }
    return true;
}

bool SelectionDAGBuilder::build(cminus::ir::Function& function, SelectionDAG& dag,
                                std::string& error) {
    error.clear();
    dag = SelectionDAG();
    auto* fn = &function;
    if (!fn->parent()) {
        error = "SelectionDAG: 函数缺少所属模块";
        return false;
    }
    const auto& layout = fn->parent()->layout();
    dag.setName(fn->name());
    auto isGcAggregateType = [](const cminus::ir::Type* type) {
        return type && (type->isVar() || type->isStruct() || type->isArray());
    };
    if (const cminus::ir::Type* signature = fn->signature()) {
        if (isGcAggregateType(signature->returnType()))
            dag.setHasGcAggregateValues();
        for (const cminus::ir::Type* param : signature->params()) {
            if (isGcAggregateType(param)) {
                dag.setHasGcAggregateValues();
                break;
            }
        }
    }

    // 基本块编号先建好：终结指令要用它记录后继。
    // DAG 块顺序与 IR 声明顺序一致；指令降级则按 RPO，保证跨块 SSA
    // 先遇到定义再遇到使用（range-for 上界、数组 for 的 length 常见）。
    std::unordered_map<const cminus::ir::BasicBlock*, unsigned> blockIndex;
    for (cminus::ir::BasicBlock* bb : fn->blocks()) {
        unsigned index = static_cast<unsigned>(dag.blocks().size());
        dag.addBlock(bb->label());
        blockIndex[bb] = index;
    }

    std::vector<cminus::ir::BasicBlock*> blockOrder;
    {
        const auto& blocks = fn->blocks();
        const size_t n = blocks.size();
        std::vector<bool> visited(n, false);
        std::vector<size_t> postOrder;
        struct Frame { size_t block; size_t next; };
        std::vector<Frame> stack;
        if (n != 0) {
            stack.push_back({0, 0});
            visited[0] = true;
            while (!stack.empty()) {
                Frame& frame = stack.back();
                cminus::ir::BasicBlock* bb = blocks[frame.block];
                const std::vector<cminus::ir::BasicBlock*>* succs = nullptr;
                for (cminus::ir::Instruction* inst : bb->instructions()) {
                    if (isTerminatorKind(mapOpcode(inst->opcode()))) {
                        succs = &inst->successors();
                        break;
                    }
                }
                const size_t succCount = succs ? succs->size() : 0;
                if (frame.next < succCount) {
                    cminus::ir::BasicBlock* succ = (*succs)[frame.next++];
                    const auto found = blockIndex.find(succ);
                    if (found != blockIndex.end() && !visited[found->second]) {
                        visited[found->second] = true;
                        stack.push_back({found->second, 0});
                    }
                    continue;
                }
                postOrder.push_back(frame.block);
                stack.pop_back();
            }
        }
        blockOrder.reserve(n);
        for (auto it = postOrder.rbegin(); it != postOrder.rend(); ++it)
            blockOrder.push_back(blocks[*it]);
        for (size_t i = 0; i < n; ++i)
            if (!visited[i]) blockOrder.push_back(blocks[i]);
    }

    std::unordered_map<cminus::ir::Value*, unsigned> values;
    using cminus::ir::Type;
    auto aggregate = [](const Type* type) {
        return type->isStruct() || type->isArray() || type->kind() == cminus::ir::TypeKind::Var;
    };
    auto isGcPointerType = [](const Type* type) {
        return type && type->isPtr() && type->addrSpace() == 1;
    };
    auto countFields = [](const Type* type) -> uint64_t {
        if (type->isArray()) return type->count();
        if (type->isStruct()) return type->fields().size();
        return 2; // var contains two i64 fields.
    };
    auto field = [&](const Type* type, uint64_t index) -> const Type* {
        if (type->isArray()) return type->element();
        if (type->isStruct()) return type->fields()[index];
        return fn->parent()->context().intTy(64);
    };
    auto fieldOffset = [&](const Type* type, uint64_t index) {
        if (type->isStruct()) return layout.fieldOffsetBytes(type, index);
        return index * layout.allocSizeBytes(field(type, index));
    };
    auto mapAggregate = [&](const Type* root, const std::function<int(const Type*, uint64_t)>& leaf) {
        unsigned budget = 4096;
        std::function<int(const Type*, uint64_t)> visit = [&](const Type* type, uint64_t offset) -> int {
            if (!budget) {
                error = "SelectionDAG: 聚合拆分超过支持的元素数量";
                return -1;
            }
            --budget;
            if (!aggregate(type)) return leaf(type, offset);
            if (layout.allocSizeBytes(type) == UINT64_MAX) {
                error = "SelectionDAG: 聚合布局超出地址范围";
                return -1;
            }
            SDNode result(NodeKind::ConstantAggregate);
            for (uint64_t i = 0; i < countFields(type); ++i) {
                const int child = visit(field(type, i), offset + fieldOffset(type, i));
                if (child < 0) return -1;
                result.operands.push_back(static_cast<unsigned>(child));
            }
            return static_cast<int>(dag.add(result));
        };
        return visit(root, 0);
    };

    // 形参：小聚合拆成按字段的 Argument，再包成 ConstantAggregate，
    // 这样后续 store/extract/call 展开都能复用聚合路径。
    for (unsigned i = 0; i < fn->argumentCount(); ++i) {
        cminus::ir::Argument* irArg = fn->argument(i);
        const Type* argType = irArg->type();
        if (isRegisterAggregate(argType)) {
            SDNode agg(NodeKind::ConstantAggregate);
            for (size_t f = 0; f < argType->fields().size(); ++f) {
                const Type* fieldType = argType->fields()[f];
                SDNode arg(NodeKind::Argument, widthOf(fieldType));
                arg.name = irArg->name() + "." + std::to_string(f);
                arg.isFloat = fieldType->isFloat();
                arg.isGcPointer = isGcPointerType(fieldType);
                agg.operands.push_back(dag.add(arg));
            }
            values[irArg] = dag.add(agg);
            continue;
        }
        SDNode arg(NodeKind::Argument, widthOf(argType));
        arg.name = irArg->name();
        arg.isFloat = argType->isFloat();
        arg.isVar = argType->isVar();
        arg.isGcPointer = isGcPointerType(argType);
        values[irArg] = dag.add(arg);
    }

    // 把一个 IR 值变成节点编号。已见过的值直接复用，
    // 常量/全局各自建节点，聚合常量递归展开成元素节点。
    std::function<int(cminus::ir::Value*)> materialize =
        [&](cminus::ir::Value* value) -> int {
        auto known = values.find(value);
        if (known != values.end()) return static_cast<int>(known->second);

        if (auto* constant = dynamic_cast<cminus::ir::ConstantInt*>(value)) {
            SDNode c(NodeKind::Constant, widthOf(constant->type()));
            c.imm = static_cast<int64_t>(constant->value());
            c.isGcPointer = isGcPointerType(constant->type());
            values[value] = dag.add(c);
            return static_cast<int>(values[value]);
        }
        if (auto* fp = dynamic_cast<cminus::ir::ConstantFP*>(value)) {
            // 浮点常量按位模式保存，width 记录类型位宽。
            SDNode c(NodeKind::Constant, widthOf(fp->type()));
            c.isFloat = true;
            c.imm = static_cast<int64_t>(fp->bits());
            values[value] = dag.add(c);
            return static_cast<int>(values[value]);
        }
        if (auto* agg = dynamic_cast<cminus::ir::ConstantAggregate*>(value)) {
            // 字符串字面量是 {ptr, i64} 这类聚合常量：元素各自成为节点，
            // 聚合节点只记录它们的编号，extractvalue 据此选中元素。
            SDNode node(NodeKind::ConstantAggregate);
            for (cminus::ir::Constant* elem : agg->elements()) {
                int id = materialize(elem);
                if (id < 0) return -1;
                node.operands.push_back(static_cast<unsigned>(id));
            }
            values[value] = dag.add(node);
            return static_cast<int>(values[value]);
        }
        if (auto* global = dynamic_cast<cminus::ir::GlobalValue*>(value)) {
            SDNode g(NodeKind::Global, widthOf(value->type()));
            g.name = global->name();
            g.isFloat = value->type()->isFloat();
            g.isFunction = dynamic_cast<cminus::ir::Function*>(global) != nullptr;
            g.isGcPointer = isGcPointerType(value->type());
            values[value] = dag.add(g);
            return static_cast<int>(values[value]);
        }
        if (dynamic_cast<cminus::ir::ConstantPointerNull*>(value) ||
            dynamic_cast<cminus::ir::ConstantAggregateZero*>(value) ||
            dynamic_cast<cminus::ir::UndefValue*>(value) ||
            dynamic_cast<cminus::ir::PoisonValue*>(value)) {
            // null / 全零 / undef / poison 统一按零值常量处理：
            // undef 与 poison 允许任意值，取 0 是合法选择。
            if (aggregate(value->type())) {
                const int id = mapAggregate(value->type(), [&](const Type* type, uint64_t) {
                    SDNode c(NodeKind::Constant, widthOf(type));
                    c.isFloat = type->isFloat();
                    c.isGcPointer = isGcPointerType(type);
                    return static_cast<int>(dag.add(c));
                });
                if (id >= 0) values[value] = static_cast<unsigned>(id);
                return id;
            }
            SDNode c(NodeKind::Constant, widthOf(value->type()));
            c.isFloat = value->type()->isFloat();
            c.isVector = value->type()->isVector();
            c.isGcPointer = isGcPointerType(value->type());
            c.imm = 0;
            values[value] = dag.add(c);
            return static_cast<int>(values[value]);
        }

        error = "SelectionDAG: 不支持的常量种类: " + value->print();
        return -1;
    };

    struct PendingPhi {
        unsigned node = 0;
        cminus::ir::Instruction* inst = nullptr;
        std::vector<unsigned> path;
    };
    std::vector<PendingPhi> pendingPhis;
    for (cminus::ir::BasicBlock* bb : blockOrder) {
        for (cminus::ir::Instruction* inst : bb->instructions()) {
            if (isGcAggregateType(inst->type())) dag.setHasGcAggregateValues();
            for (unsigned oi = 0; oi < inst->numOperands(); ++oi) {
                if (isGcAggregateType(inst->operand(oi)->type())) {
                    dag.setHasGcAggregateValues();
                    break;
                }
            }
            if (containsVarType(inst->sourceElementType()))
                dag.setHasGcAggregateValues();
            using cminus::ir::Opcode;
            auto& block = dag.block(blockIndex.at(bb));
            auto addressAt = [&](unsigned base, uint64_t offset) {
                if (!offset) return base;
                SDNode address(NodeKind::LEA, 64);
                address.operands = {base};
                address.addressOffset = offset;
                const unsigned id = dag.add(address);
                block.nodes.push_back(id);
                return id;
            };
            // 聚合 Phi 和 Load 一样拆成按字段的标量 Phi。整颗 var 留在
            // 128 位节点上时，后续 extractvalue 无法折到字段，指令选择会失败。
            if (inst->opcode() == Opcode::Phi && aggregate(inst->type())) {
                unsigned budget = 4096;
                std::function<int(const Type*, std::vector<unsigned>)> visit =
                    [&](const Type* type, std::vector<unsigned> path) -> int {
                        if (!budget) {
                            error = "SelectionDAG: 聚合拆分超过支持的元素数量";
                            return -1;
                        }
                        --budget;
                        if (!aggregate(type)) {
                            SDNode phi(NodeKind::Phi, widthOf(type));
                            phi.valueWidth = widthOf(type);
                            phi.isFloat = type->isFloat();
                            phi.isGcPointer = isGcPointerType(type);
                            const unsigned id = dag.add(phi);
                            block.nodes.push_back(id);
                            pendingPhis.push_back({id, inst, std::move(path)});
                            return static_cast<int>(id);
                        }
                        SDNode result(NodeKind::ConstantAggregate);
                        for (uint64_t i = 0; i < countFields(type); ++i) {
                            auto childPath = path;
                            childPath.push_back(static_cast<unsigned>(i));
                            const int child = visit(field(type, i), std::move(childPath));
                            if (child < 0) return -1;
                            result.operands.push_back(static_cast<unsigned>(child));
                        }
                        return static_cast<int>(dag.add(result));
                    };
                const int id = visit(inst->type(), {});
                if (id < 0) return false;
                values[inst] = static_cast<unsigned>(id);
                continue;
            }
            if (inst->opcode() == Opcode::Load && aggregate(inst->type())) {
                const int base = materialize(inst->operand(0));
                if (base < 0) return false;
                const int id = mapAggregate(inst->type(), [&](const Type* type, uint64_t offset) {
                    SDNode load(NodeKind::Load, widthOf(type));
                    load.isFloat = type->isFloat();
                    load.memAlign = inst->align();
                    load.operands = {addressAt(base, offset)};
                    const unsigned child = dag.add(load);
                    block.nodes.push_back(child);
                    return static_cast<int>(child);
                });
                if (id < 0) return false;
                values[inst] = static_cast<unsigned>(id);
                continue;
            }
            if (inst->opcode() == Opcode::Store && aggregate(inst->operand(0)->type())) {
                const int source = materialize(inst->operand(0));
                const int base = materialize(inst->operand(1));
                if (source < 0 || base < 0) return false;
                if (dag.nodes()[source].kind == NodeKind::ConstantAggregate) {
                    std::function<bool(unsigned, const Type*, uint64_t)> store =
                        [&](unsigned value, const Type* type, uint64_t offset) {
                            if (!aggregate(type)) {
                                SDNode node(NodeKind::Store, widthOf(type));
                                node.isFloat = type->isFloat();
                                node.memAlign = inst->align();
                                node.operands = {value, addressAt(base, offset)};
                                block.nodes.push_back(dag.add(node));
                                return true;
                            }
                            const auto& descriptor = dag.nodes()[value];
                            if (descriptor.kind != NodeKind::ConstantAggregate ||
                                descriptor.operands.size() != countFields(type)) {
                                error = "SelectionDAG: 聚合存储缺少可拆分的字段值";
                                return false;
                            }
                            const auto children = descriptor.operands;
                            for (size_t i = 0; i < children.size(); ++i)
                                if (!store(children[i], field(type, i), offset + fieldOffset(type, i)))
                                    return false;
                            return true;
                        };
                    if (!store(source, inst->operand(0)->type(), 0)) return false;
                    continue;
                }
            }
            if (inst->opcode() == Opcode::ExtractValue || inst->opcode() == Opcode::InsertValue) {
                const int source = materialize(inst->operand(0));
                if (source < 0) return false;
                const int64_t index = inst->imm();
                const auto& descriptor = dag.nodes()[source];
                if (descriptor.kind == NodeKind::ConstantAggregate && index >= 0 &&
                    static_cast<size_t>(index) < descriptor.operands.size()) {
                    if (inst->opcode() == Opcode::ExtractValue) {
                        values[inst] = descriptor.operands[index];
                    } else {
                        SDNode result = descriptor;
                        const int replacement = materialize(inst->operand(1));
                        if (replacement < 0) return false;
                        result.operands[index] = static_cast<unsigned>(replacement);
                        values[inst] = dag.add(result);
                    }
                    continue;
                }
            }

            // 小聚合按值：Call 实参拆字段；返回值经 rax/rdx 回收成聚合。
            if (inst->opcode() == Opcode::Call) {
                if (inst->numOperands() == 0) {
                    error = "SelectionDAG: Call 缺少被调用者";
                    return false;
                }
                const Type* retType = inst->type();
                const bool aggReturn = isRegisterAggregate(retType);
                SDNode call(NodeKind::Call, aggReturn ? 64 : widthOf(retType));
                call.valueWidth = aggReturn ? 64 : widthOf(retType);
                call.voidCall = retType->isVoid() || aggReturn;
                call.isFloat = !aggReturn && retType->isFloat();
                call.isVar = !aggReturn && retType->isVar();

                const int callee = materialize(inst->operand(0));
                if (callee < 0) return false;
                call.operands.push_back(static_cast<unsigned>(callee));

                for (unsigned i = 1; i < inst->numOperands(); ++i) {
                    cminus::ir::Value* arg = inst->operand(i);
                    const int id = materialize(arg);
                    if (id < 0) return false;
                    if (!isRegisterAggregate(arg->type())) {
                        call.operands.push_back(static_cast<unsigned>(id));
                        continue;
                    }
                    const auto& descriptor = dag.nodes()[id];
                    if (descriptor.kind != NodeKind::ConstantAggregate ||
                        descriptor.operands.size() != arg->type()->fields().size()) {
                        error = "SelectionDAG: 调用实参聚合无法按字段展开";
                        return false;
                    }
                    for (unsigned fieldId : descriptor.operands)
                        call.operands.push_back(fieldId);
                }

                const unsigned callId = dag.add(call);
                block.nodes.push_back(callId);
                if (aggReturn) {
                    // SysV：整数类小结构返回值在 rax、rdx。用无操作数 Copy + imm=物理寄存器
                    // 在调用后回收，再包成聚合供 store/extract 使用。
                    static const unsigned kReturnRegs[2] = {
                        MachineRegisterInfo::PHYS_RAX,
                        MachineRegisterInfo::PHYS_RDX,
                    };
                    SDNode agg(NodeKind::ConstantAggregate);
                    for (size_t f = 0; f < retType->fields().size(); ++f) {
                        SDNode copy(NodeKind::Copy, widthOf(retType->fields()[f]));
                        copy.isGcPointer = isGcPointerType(retType->fields()[f]);
                        copy.imm = returns_[f] ? returns_[f] : kReturnRegs[f];
                        const unsigned copyId = dag.add(copy);
                        block.nodes.push_back(copyId);
                        agg.operands.push_back(copyId);
                    }
                    values[inst] = dag.add(agg);
                } else if (cminus::ir::hasResultValue(*inst)) {
                    values[inst] = callId;
                }
                continue;
            }

            if (inst->opcode() == Opcode::Ret && inst->numOperands() > 0 &&
                isRegisterAggregate(inst->operand(0)->type())) {
                const int source = materialize(inst->operand(0));
                if (source < 0) return false;
                const auto& descriptor = dag.nodes()[source];
                if (descriptor.kind != NodeKind::ConstantAggregate ||
                    descriptor.operands.size() != inst->operand(0)->type()->fields().size()) {
                    error = "SelectionDAG: 返回聚合无法按字段展开";
                    return false;
                }
                SDNode node(NodeKind::Return, 64);
                node.valueWidth = 64;
                for (unsigned fieldId : descriptor.operands)
                    node.operands.push_back(fieldId);
                const unsigned id = dag.add(node);
                block.nodes.push_back(id);
                continue;
            }

            // These instructions use the input width for encoding, not the result type.
            cminus::ir::Type* nodeType = inst->type();
            if ((inst->opcode() == cminus::ir::Opcode::Ret ||
                 inst->opcode() == cminus::ir::Opcode::Store ||
                 inst->opcode() == cminus::ir::Opcode::ICmp ||
                 inst->opcode() == cminus::ir::Opcode::FCmp) &&
                inst->numOperands() > 0)
                nodeType = inst->operand(0)->type();
            // Coverage-only IR may retain aggregate ABI values. Width zero
            // prevents native selection from treating such a store as a scalar.
            const unsigned width = inst->opcode() == Opcode::Store && aggregate(nodeType)
                ? 0 : widthOf(nodeType);
            SDNode node(mapOpcode(inst->opcode()), width);
            node.valueWidth = widthOf(inst->type());
            node.isFloat = inst->type()->isFloat() ||
                inst->opcode() == Opcode::FAdd || inst->opcode() == Opcode::FSub ||
                inst->opcode() == Opcode::FMul || inst->opcode() == Opcode::FDiv ||
                inst->opcode() == Opcode::FNeg || inst->opcode() == Opcode::FPTrunc ||
                inst->opcode() == Opcode::FPExt || inst->opcode() == Opcode::SIToFP ||
                inst->opcode() == Opcode::UIToFP ||
                (inst->opcode() == Opcode::Ret && inst->numOperands() > 0 &&
                 inst->operand(0)->type()->isFloat()) ||
                (inst->opcode() == Opcode::Store && inst->numOperands() > 0 &&
                 inst->operand(0)->type()->isFloat());
            node.voidCall = node.kind == NodeKind::Call && inst->type()->isVoid();
            node.isVar = inst->type()->isVar() ||
                (inst->opcode() == cminus::ir::Opcode::Ret && inst->numOperands() > 0 &&
                 inst->operand(0)->type()->isVar());
            node.isVector = (inst->type() && inst->type()->isVector()) ||
                (inst->opcode() == Opcode::Store && inst->numOperands() > 0 &&
                 inst->operand(0)->type() && inst->operand(0)->type()->isVector());
            if (inst->opcode() == Opcode::Load || inst->opcode() == Opcode::Store)
                node.memAlign = inst->align();
            if (node.kind == NodeKind::ExtractElement)
                node.isVector = false;
            node.isGcPointer = isGcPointerType(inst->type());

            for (unsigned i = 0; node.kind != NodeKind::Phi && i < inst->numOperands(); ++i) {
                int id = materialize(inst->operand(i));
                if (id < 0) return false;
                node.operands.push_back(static_cast<unsigned>(id));
            }

            if (node.kind == NodeKind::Switch) {
                node.width = widthOf(inst->operand(0)->type());
                node.caseValues = inst->caseValues();
            }
            if (node.kind == NodeKind::LEA) {
                const auto* type = inst->sourceElementType();
                if (!type) {
                    error = "GEP: 缺少元素类型";
                    return false;
                }
                for (unsigned i = 1; i < inst->numOperands(); ++i) {
                    if (i > 1 && type->kind() == cminus::ir::TypeKind::Var) {
                        const auto* field = dynamic_cast<const cminus::ir::ConstantInt*>(inst->operand(i));
                        if (!field || field->value() > 1 || i + 1 != inst->numOperands()) {
                            error = "GEP: var 字段索引无效";
                            return false;
                        }
                        node.addressOffset += field->value() * 8;
                        node.indexScales.push_back(0);
                        continue;
                    }
                    if (i > 1 && type->isStruct()) {
                        const auto* field = dynamic_cast<const cminus::ir::ConstantInt*>(inst->operand(i));
                        if (!field || field->value() >= type->fields().size()) {
                            error = "GEP: 结构体字段索引无效";
                            return false;
                        }
                        node.addressOffset += layout.fieldOffsetBytes(type, field->value());
                        type = type->fields()[field->value()];
                        node.indexScales.push_back(0);
                        continue;
                    }
                    if (i > 1) {
                        if (!type->isArray()) {
                            error = "GEP: 无法索引非聚合元素";
                            return false;
                        }
                        type = type->element();
                    }
                    const uint64_t stride = layout.allocSizeBytes(type);
                    if (stride == UINT64_MAX) {
                        error = "GEP: 元素布局超出地址范围";
                        return false;
                    }
                    node.indexScales.push_back(stride);
                }
            }

            if (inst->opcode() == cminus::ir::Opcode::Alloca) {
                const auto* type = inst->sourceElementType();
                if (!type || inst->imm() <= 0) {
                    error = "SelectionDAG: 无效的 alloca 元素类型或数量";
                    return false;
                }
                const unsigned abiAlign = layout.abiAlign(type);
                const uint64_t stride = layout.allocSizeBytes(type);
                constexpr uint64_t maxFrame = std::numeric_limits<int32_t>::max() - 15;
                if (!abiAlign || stride > maxFrame) {
                    error = "SelectionDAG: 无效的 alloca 元素布局";
                    return false;
                }
                if (stride && static_cast<uint64_t>(inst->imm()) > maxFrame / stride) {
                    error = "SelectionDAG: alloca 超出栈帧范围";
                    return false;
                }
                node.stackBytes = static_cast<unsigned>(stride * inst->imm());
                node.stackAlign = std::max(abiAlign, inst->align());
                // 与堆对象 RefBitmap 一致：指针字进 ptr 位图，var meta 进 values 位图。
                // count>1 用于定长标量数组进帧；元素不含 AS1，只标首元素类型即可。
                std::function<void(const cminus::ir::Type*, uint64_t)> mark =
                    [&](const cminus::ir::Type* t, uint64_t byteOff) {
                        if (!t) return;
                        if (t->isVar()) {
                            const uint64_t word = byteOff / 8;
                            if (word < 64) node.gcVarWords |= (uint64_t{1} << word);
                            return;
                        }
                        // 只把托管堆指针（AS1）标进位图；AS0 是只读段/运行时内部，AS2 是帧地址。
                        if (t->isPtr() && t->addrSpace() == 1) {
                            const uint64_t word = byteOff / 8;
                            if (word < 64) node.gcPtrWords |= (uint64_t{1} << word);
                            return;
                        }
                        if (t->isPtr()) return;
                        if (t->isStruct()) {
                            for (size_t i = 0; i < t->fields().size(); ++i)
                                mark(t->fields()[i], byteOff + layout.fieldOffsetBytes(t, i));
                            return;
                        }
                        if (t->isArray()) {
                            const uint64_t elem = layout.allocSizeBytes(t->element());
                            for (uint64_t i = 0; i < t->count(); ++i)
                                mark(t->element(), byteOff + i * elem);
                        }
                    };
                mark(type, 0);
            }
            if (inst->opcode() == cminus::ir::Opcode::ICmp)
                node.predicate = static_cast<unsigned>(inst->ipred());
            if (inst->opcode() == cminus::ir::Opcode::FCmp)
                node.predicate = static_cast<unsigned>(inst->fpred());
            if (inst->opcode() == cminus::ir::Opcode::ExtractValue ||
                inst->opcode() == cminus::ir::Opcode::InsertValue)
                node.imm = inst->imm();
            if (node.kind == NodeKind::ShuffleVector && inst->numOperands() == 3) {
                if (auto* mask = dynamic_cast<cminus::ir::ConstantAggregate*>(inst->operand(2))) {
                    for (cminus::ir::Constant* elem : mask->elements()) {
                        auto* lane = dynamic_cast<cminus::ir::ConstantInt*>(elem);
                        node.caseValues.push_back(lane ? static_cast<int64_t>(lane->value()) : 0);
                    }
                } else if (dynamic_cast<cminus::ir::ConstantAggregateZero*>(inst->operand(2))) {
                    node.caseValues.assign(4, 0);
                }
            }
            if ((node.kind == NodeKind::InsertElement || node.kind == NodeKind::ExtractElement) &&
                inst->numOperands() >= 2) {
                cminus::ir::Value* index = inst->operand(inst->numOperands() - 1);
                if (auto* c = dynamic_cast<cminus::ir::ConstantInt*>(index))
                    node.imm = static_cast<int64_t>(c->value());
                else
                    node.imm = -1;
            }

            if (isTerminatorKind(node.kind)) {
                for (cminus::ir::BasicBlock* succ : inst->successors())
                    node.successors.push_back(blockIndex.at(succ));
            }

            unsigned id = dag.add(node);
            dag.block(blockIndex.at(bb)).nodes.push_back(id);
            if (node.kind == NodeKind::Phi) pendingPhis.push_back({id, inst, {}});
            if (cminus::ir::hasResultValue(*inst)) values[inst] = id;
        }
    }

    // Backedge definitions are available only after translating every block.
    for (const auto& pending : pendingPhis) {
        auto* phi = pending.inst;
        if (phi->numOperands() != phi->incomingBlocks().size()) {
            error = "SelectionDAG: Phi 入边数量不匹配";
            return false;
        }
        for (unsigned i = 0; i < phi->numOperands(); ++i) {
            int value = materialize(phi->operand(i));
            if (value < 0) return false;
            unsigned fieldValue = static_cast<unsigned>(value);
            for (unsigned index : pending.path) {
                const SDNode& agg = dag.nodes()[fieldValue];
                if (agg.kind != NodeKind::ConstantAggregate || index >= agg.operands.size()) {
                    error = "SelectionDAG: 聚合 Phi 入边缺少字段";
                    return false;
                }
                fieldValue = agg.operands[index];
            }
            // Materializing a constant can grow the DAG; acquire the node afterwards.
            dag.node(pending.node).operands.push_back(fieldValue);
            dag.node(pending.node).incomingBlocks.push_back(blockIndex.at(phi->incomingBlocks()[i]));
        }
    }

    combineBitIdioms(dag);
    return true;
}

void SelectionDAGBuilder::combineBitIdioms(SelectionDAG& dag) const {
    // 标量位运算惯用法（对齐 LLVM InstCombine / DAGCombiner 子集）：
    //   已落地：rotate → Rotr/Rotl
    //   后续：bswap、a&~b→andn（需 BMI/VEX）、位域 ubfx/bfi
    //   明确不做（见 optimize.md）：popcnt / ctlz / movbe 等，除非文档改口
    combineRotates(dag);
}

void SelectionDAGBuilder::combineRotates(SelectionDAG& dag) const {
    // (x >> n) | (x << (w-n)) → Rotr(x, n)
    // (x << n) | (x >> (w-n)) → Rotl(x, n)
    //
    // 只改写 Or 节点不够：Shl/LShr 仍留在 block.nodes 里会被 IRTranslator
    // 全量发射，出现「%cl 展开移位 + ror」双份代码。combine 后必须把
    // 已无引用的移位节点从各块列表摘掉。
    const unsigned original = static_cast<unsigned>(dag.nodes().size());
    std::unordered_set<unsigned> obsoleteShifts;
    for (unsigned id = 0; id < original; ++id) {
        if (dag.nodes()[id].kind != NodeKind::Or || dag.nodes()[id].operands.size() != 2)
            continue;
        const unsigned width = dag.nodes()[id].width;
        if (width != 32 && width != 64) continue;

        auto matchShift = [&](unsigned shiftId, NodeKind expect, unsigned& valueId,
                              uint64_t& amount, unsigned& amtNode) -> bool {
            const SDNode& shift = dag.nodes()[shiftId];
            if (shift.kind != expect || shift.operands.size() != 2 || shift.width != width)
                return false;
            valueId = shift.operands[0];
            amtNode = shift.operands[1];
            const SDNode& amt = dag.nodes()[amtNode];
            if (amt.kind != NodeKind::Constant) return false;
            amount = static_cast<uint64_t>(amt.imm) & (width - 1);
            return true;
        };
        auto complementary = [&](uint64_t a, uint64_t b) {
            return a + b == width;
        };

        const unsigned op0 = dag.nodes()[id].operands[0];
        const unsigned op1 = dag.nodes()[id].operands[1];
        unsigned shlVal = 0, shrVal = 0, shlAmtNode = 0, shrAmtNode = 0;
        uint64_t shlAmt = 0, shrAmt = 0;
        const bool shlLeft = matchShift(op0, NodeKind::Shl, shlVal, shlAmt, shlAmtNode) &&
                             matchShift(op1, NodeKind::LShr, shrVal, shrAmt, shrAmtNode);
        const bool shlRight = !shlLeft &&
                              matchShift(op1, NodeKind::Shl, shlVal, shlAmt, shlAmtNode) &&
                              matchShift(op0, NodeKind::LShr, shrVal, shrAmt, shrAmtNode);
        if (!(shlLeft || shlRight) || shlVal != shrVal || !complementary(shlAmt, shrAmt))
            continue;
        if (shlAmt == 0 || shrAmt == 0) continue;

        // 量较小的一侧决定方向：<<n 为主 → ROL；>>n 为主 → ROR。
        SDNode& node = dag.node(id);
        if (shlAmt <= shrAmt) {
            node.kind = NodeKind::Rotl;
            node.operands = {shlVal, shlAmtNode};
        } else {
            node.kind = NodeKind::Rotr;
            node.operands = {shrVal, shrAmtNode};
        }
        obsoleteShifts.insert(op0);
        obsoleteShifts.insert(op1);
    }

    if (obsoleteShifts.empty()) return;

    auto stillUsed = [&](unsigned nodeId) {
        for (const SDNode& n : dag.nodes()) {
            for (unsigned op : n.operands) {
                if (op == nodeId) return true;
            }
        }
        return false;
    };

    const unsigned blockCount = static_cast<unsigned>(dag.blocks().size());
    for (unsigned shiftId : obsoleteShifts) {
        if (stillUsed(shiftId)) continue;
        for (unsigned bi = 0; bi < blockCount; ++bi) {
            auto& nodes = dag.block(bi).nodes;
            nodes.erase(std::remove(nodes.begin(), nodes.end(), shiftId), nodes.end());
        }
    }
}

} // namespace sd
} // namespace backend

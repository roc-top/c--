#include "IRTranslator.h"
#include <map>
#include <unordered_set>

#include "../CodeGen/LoopInfo.h"
#include "../SelectionDAG/SelectionDAG.h"

#include <algorithm>
#include <cstdint>
#include <vector>

namespace backend {

namespace {

// 选择节点 -> 机器指令。返回 false 表示这个概念还没有机器级表示，
// 调用方必须报错，不能静默生成一条语义不同的指令。
bool toMachineOpcode(sd::NodeKind kind, MachineInstr::Opcode& out) {
    using M = MachineInstr::Opcode;
    switch (kind) {
        case sd::NodeKind::Add: out = M::Add; return true;
        case sd::NodeKind::Sub: out = M::Sub; return true;
        case sd::NodeKind::Mul: out = M::Mul; return true;
        case sd::NodeKind::UDiv: out = M::UDiv; return true;
        case sd::NodeKind::SDiv: out = M::SDiv; return true;
        case sd::NodeKind::URem: out = M::URem; return true;
        case sd::NodeKind::SRem: out = M::SRem; return true;
        case sd::NodeKind::And: out = M::And; return true;
        case sd::NodeKind::Or: out = M::Or; return true;
        case sd::NodeKind::Xor: out = M::Xor; return true;
        case sd::NodeKind::Shl: out = M::Shl; return true;
        case sd::NodeKind::LShr: out = M::LShr; return true;
        case sd::NodeKind::AShr: out = M::AShr; return true;
        case sd::NodeKind::Rotr: out = M::Rotr; return true;
        case sd::NodeKind::Rotl: out = M::Rotl; return true;
        case sd::NodeKind::FAdd: out = M::FAdd; return true;
        case sd::NodeKind::FSub: out = M::FSub; return true;
        case sd::NodeKind::FMul: out = M::FMul; return true;
        case sd::NodeKind::FDiv: out = M::FDiv; return true;
        case sd::NodeKind::FNeg: out = M::FNeg; return true;
        case sd::NodeKind::ICmp: out = M::ICmp; return true;
        case sd::NodeKind::FCmp: out = M::FCmp; return true;
        case sd::NodeKind::Load: out = M::Load; return true;
        case sd::NodeKind::Store: out = M::Store; return true;
        case sd::NodeKind::Alloca: out = M::Alloca; return true;
        case sd::NodeKind::LEA: out = M::LEA; return true;
        case sd::NodeKind::Trunc: out = M::Trunc; return true;
        case sd::NodeKind::ZExt: out = M::ZExt; return true;
        case sd::NodeKind::SExt: out = M::SExt; return true;
        case sd::NodeKind::FPTrunc: out = M::FPTrunc; return true;
        case sd::NodeKind::FPExt: out = M::FPExt; return true;
        case sd::NodeKind::FPToSI: out = M::FPToSI; return true;
        case sd::NodeKind::FPToUI: out = M::FPToUI; return true;
        case sd::NodeKind::SIToFP: out = M::SIToFP; return true;
        case sd::NodeKind::UIToFP: out = M::UIToFP; return true;
        case sd::NodeKind::PtrToInt: out = M::PtrToInt; return true;
        case sd::NodeKind::IntToPtr: out = M::IntToPtr; return true;
        case sd::NodeKind::BitCast: out = M::BitCast; return true;
        case sd::NodeKind::AddrSpaceCast: out = M::AddrSpaceCast; return true;
        case sd::NodeKind::Select: out = M::Select; return true;
        case sd::NodeKind::ExtractValue: out = M::ExtractValue; return true;
        case sd::NodeKind::InsertValue: out = M::InsertValue; return true;
        case sd::NodeKind::InsertElement: out = M::InsertElement; return true;
        case sd::NodeKind::ExtractElement: out = M::ExtractElement; return true;
        case sd::NodeKind::ShuffleVector: out = M::ShuffleVector; return true;
        case sd::NodeKind::Call: out = M::Call; return true;
        case sd::NodeKind::Copy: out = M::Copy; return true;
        case sd::NodeKind::Constant: out = M::Copy; return true;
        case sd::NodeKind::ConstantAggregate: out = M::Copy; return true;
        case sd::NodeKind::Global: out = M::Copy; return true;
        case sd::NodeKind::Branch: out = M::Jump; return true;
        case sd::NodeKind::CondBranch: out = M::CondJump; return true;
        case sd::NodeKind::Switch: out = M::Switch; return true;
        case sd::NodeKind::Return: out = M::Ret; return true;
        case sd::NodeKind::Trap: out = M::Trap; return true;
        default: return false;
    }
}

// 这个节点是否产生一个值（结果虚拟寄存器编号 = 节点编号 + 1）。
bool producesValue(sd::NodeKind kind) {
    switch (kind) {
        case sd::NodeKind::Branch:
        case sd::NodeKind::CondBranch:
        case sd::NodeKind::Switch:
        case sd::NodeKind::Return:
        case sd::NodeKind::Trap:
        case sd::NodeKind::Entry:
        case sd::NodeKind::ConstantAggregate:
        // Store 没有结果值。以前它也带一个 def 结果槽，那个槽会被寄存器
        // 分配当成「此处定义了一个新值」，从而让真正要存的值提前结束活跃，
        // 把同一个寄存器又分给后面的指令——存进去的就是错的。
        case sd::NodeKind::Store:
            return false;
        default:
            return true;
    }
}

} // namespace

bool IRTranslator::translate(const std::vector<sd::SelectionDAG>& dags,
                             std::vector<MachineFunction>& functions,
                             std::string& error) {
    error.clear();
    functions.clear();

    for (const sd::SelectionDAG& dag : dags) {
        MachineFunction mf(dag.name());
        if (!translate(dag, mf, error)) return false;
        functions.push_back(std::move(mf));
    }
    return true;
}

bool IRTranslator::translate(const sd::SelectionDAG& dag, MachineFunction& mf,
                             std::string& error) {
    error.clear();
    mf = MachineFunction(dag.name(), static_cast<unsigned>(dag.nodes().size()));
    if (dag.hasGcAggregateValues()) mf.setHasGcAggregateValues();
    for (unsigned i = 0; i < dag.nodes().size(); ++i)
        if (dag.nodes()[i].isGcPointer) mf.markGcPointer(i + 1);

    // 形参的虚拟寄存器按声明顺序登记：分配器溢出参数时要按这个顺序
    // 找到对应的 ABI 参数寄存器。
    for (unsigned i = 0; i < dag.nodes().size(); ++i)
        if (dag.nodes()[i].kind == sd::NodeKind::Argument) {
            const sd::SDNode& arg = dag.nodes()[i];
            mf.addArgumentRegister(i + 1, arg.isFloat, arg.isVar || arg.isVector ? 128u : arg.width);
        }

    // 每个 IR 基本块对应一个机器基本块，标签保持一致。
    for (const sd::SDBlock& block : dag.blocks()) mf.addBlock(block.label);

    // 常量节点只存在于 DAG 里，不属于任何基本块（它们是用到时才生成的）。
    // 必须为它们补一条定义指令，否则它们的虚拟寄存器「有使用、无定义」，
    // 分配时会和函数参数混在一起，最终产出读未初始化寄存器的代码。
    //
    // 定义插在**第一次使用之前**，而不是一律堆在入口块：堆在入口会让
    // 只在一个调用里用到的实参常量跨越中间的所有调用，分配器只能把它们
    // 放进被调用者保存寄存器；超过 5 个就溢出，而溢出装卸共用同一个
    // 中转寄存器，实参会互相覆盖（整组实参都变成最后一个值）。
    std::vector<MachineInstr> materialized;
    {
        std::vector<bool> inBlock(dag.nodes().size(), false);
        for (const sd::SDBlock& block : dag.blocks())
            for (unsigned id : block.nodes)
                if (id < inBlock.size()) inBlock[id] = true;

        for (size_t i = 0; i < dag.nodes().size(); ++i) {
            if (inBlock[i]) continue;
            const sd::SDNode& node = dag.nodes()[i];
            if (node.kind == sd::NodeKind::Entry || node.kind == sd::NodeKind::Argument)
                continue;
            // 常量与全局地址同样只存在于 DAG 里，都要补定义指令。
            if (node.kind != sd::NodeKind::Constant &&
                node.kind != sd::NodeKind::Global)
                continue;

            MachineInstr mi(MachineInstr::Opcode::Copy, node.width);
            MachineOperand dest = MachineOperand::reg(static_cast<unsigned>(i) + 1);
            dest.setDef().setValueWidth(node.isVar || node.isVector ? 128u : node.width)
                .setFloat(node.isFloat).setVector(node.isVector).setVar(node.isVar);
            mi.addOperand(dest);
            if (node.kind == sd::NodeKind::Global)
                mi.addOperand(node.isFunction
                    ? MachineOperand::functionAddress(node.name)
                    : MachineOperand::global(node.name));
            else
                mi.addOperand(MachineOperand::imm(node.imm));
            materialized.push_back(mi);
        }
    }

    for (size_t bi = 0; bi < dag.blocks().size(); ++bi) {
        const sd::SDBlock& block = dag.blocks()[bi];
        MachineBasicBlock& mbb = mf.blocks()[bi];

        for (unsigned nodeId : block.nodes) {
            const sd::SDNode& node = dag.nodes()[nodeId];

            if (node.kind == sd::NodeKind::Phi) continue;
            MachineInstr::Opcode op;
            if (!toMachineOpcode(node.kind, op)) {
                error = "指令选择: 节点没有机器级表示（kind=" +
                        std::to_string(static_cast<unsigned>(node.kind)) + "）";
                return false;
            }

            if (node.kind == sd::NodeKind::LEA) {
                auto emitAddressOp = [&](MachineInstr::Opcode opcode, unsigned dest,
                                         MachineOperand first, const MachineOperand* second) {
                    MachineInstr address(opcode, 64);
                    MachineOperand def = MachineOperand::reg(dest);
                    def.setDef();
                    address.addOperand(def);
                    address.addOperand(first);
                    if (second) address.addOperand(*second);
                    mbb.push(address);
                };
                auto constant = [&](uint64_t value) {
                    const unsigned reg = mf.allocateVirtualRegister();
                    emitAddressOp(MachineInstr::Opcode::Copy, reg,
                                  MachineOperand::imm(static_cast<int64_t>(value)), nullptr);
                    return MachineOperand::reg(reg);
                };
                unsigned base = node.operands.front() + 1;
                uint64_t offset = node.addressOffset;
                for (size_t i = 0; i < node.indexScales.size(); ++i) {
                    const uint64_t scale = node.indexScales[i];
                    if (!scale) continue;
                    const unsigned index = node.operands[i + 1];
                    const auto& indexNode = dag.nodes()[index];
                    const unsigned width = indexNode.valueWidth;
                    if (!width || width > 64) {
                        error = "GEP: 索引位宽不受支持";
                        return false;
                    }
                    if (indexNode.kind == sd::NodeKind::Constant) {
                        uint64_t bits = static_cast<uint64_t>(indexNode.imm);
                        if (width < 64) {
                            const uint64_t sign = uint64_t{1} << (width - 1);
                            bits = ((bits & (sign * 2 - 1)) ^ sign) - sign;
                        }
                        offset += bits * scale;
                        continue;
                    }
                    unsigned reg = index + 1;
                    if (width < 64) {
                        reg = mf.allocateVirtualRegister();
                        emitAddressOp(MachineInstr::Opcode::SExt, reg,
                                      MachineOperand::reg(index + 1).setValueWidth(width), nullptr);
                    }
                    if (scale == 1 || scale == 2 || scale == 4 || scale == 8) {
                        const unsigned adjusted = mf.allocateVirtualRegister();
                        MachineInstr address(MachineInstr::Opcode::LEA, 64);
                        MachineOperand def = MachineOperand::reg(adjusted);
                        def.setDef();
                        address.addOperand(def);
                        address.addOperand(MachineOperand::reg(base));
                        address.addOperand(MachineOperand::reg(reg));
                        address.addOperand(MachineOperand::imm(scale));
                        mbb.push(address);
                        base = adjusted;
                        continue;
                    }
                    if (scale != 1) {
                        const auto multiplier = constant(scale);
                        const unsigned scaled = mf.allocateVirtualRegister();
                        emitAddressOp(MachineInstr::Opcode::Mul, scaled, MachineOperand::reg(reg),
                                      &multiplier);
                        reg = scaled;
                    }
                    const auto displacement = MachineOperand::reg(reg);
                    const unsigned adjusted = mf.allocateVirtualRegister();
                    emitAddressOp(MachineInstr::Opcode::Add, adjusted, MachineOperand::reg(base),
                                  &displacement);
                    base = adjusted;
                }
                if (offset) {
                    const int64_t signedOffset = static_cast<int64_t>(offset);
                    const bool fits = signedOffset >= INT32_MIN && signedOffset <= INT32_MAX;
                    const auto displacement = fits ? MachineOperand::imm(signedOffset) : constant(offset);
                    emitAddressOp(fits ? MachineInstr::Opcode::LEA : MachineInstr::Opcode::Add,
                                  nodeId + 1, MachineOperand::reg(base), &displacement);
                } else {
                    emitAddressOp(MachineInstr::Opcode::Copy, nodeId + 1, MachineOperand::reg(base),
                                  nullptr);
                }
                continue;
            }

            MachineInstr mi(op, node.width);
            mi.setPredicate(node.predicate);
            mi.setAlign(node.memAlign);

            if (node.voidCall) {
                mi.addOperand(MachineOperand::noCallResult());
            } else if (producesValue(node.kind)) {
                MachineOperand dest = MachineOperand::reg(nodeId + 1);
                dest.setDef().setValueWidth(node.isVar || node.isVector ? 128u : node.width)
                    .setFloat(node.isFloat).setVector(node.isVector).setVar(node.isVar);
                mi.addOperand(dest);
            }

            switch (node.kind) {
                case sd::NodeKind::ConstantAggregate:
                    // 聚合常量不单独占机器指令：它在机器级只是若干元素。
                    // 下游 extractvalue 会直接选中对应元素节点。
                    continue;
                case sd::NodeKind::ExtractValue:
                    // extractvalue 聚合常量 -> 取对应元素节点的寄存器值。
                    if (!node.operands.empty()) {
                        const sd::SDNode& agg = dag.nodes()[node.operands[0]];
                        if (agg.kind == sd::NodeKind::ConstantAggregate &&
                            node.imm >= 0 &&
                            static_cast<size_t>(node.imm) < agg.operands.size()) {
                            mi.addOperand(MachineOperand::reg(
                                agg.operands[static_cast<size_t>(node.imm)] + 1));
                            break;
                        }
                    }
                    mi.addOperand(MachineOperand::imm(node.imm));
                    break;
                case sd::NodeKind::Constant:
                    mi.addOperand(MachineOperand::imm(node.imm));
                    break;
                case sd::NodeKind::Copy:
                    // 无操作数且 imm 落在物理寄存器区间：从固定物理寄存器回收
                    // （小聚合按值返回的 rax/rdx）。
                    if (node.operands.empty() &&
                        MachineOperand::isPhysicalRegister(
                            static_cast<unsigned>(node.imm))) {
                        mi.addOperand(MachineOperand::reg(
                            static_cast<unsigned>(node.imm)).setValueWidth(node.width));
                        break;
                    }
                    for (unsigned operand : node.operands) {
                        const sd::SDNode& input = dag.nodes()[operand];
                        mi.addOperand(MachineOperand::reg(operand + 1)
                                          .setValueWidth(input.isVar || input.isVector ? 128u : input.valueWidth)
                                          .setFloat(input.isFloat).setVector(input.isVector).setVar(input.isVar));
                    }
                    break;
                case sd::NodeKind::Global:
                    mi.addOperand(node.isFunction
                        ? MachineOperand::functionAddress(node.name)
                        : MachineOperand::global(node.name));
                    break;
                case sd::NodeKind::Alloca: {
                    const unsigned slot = mf.allocateStackSlot(
                        node.stackBytes, node.stackAlign, node.gcPtrWords, node.gcVarWords);
                    mi.addOperand(MachineOperand::frameIndex(static_cast<int64_t>(slot)));
                    break;
                }
                case sd::NodeKind::Switch: {
                    unsigned reg = node.operands.front() + 1;
                    if (node.width < 32) {
                        const unsigned normalized = mf.allocateVirtualRegister();
                        MachineInstr extend(MachineInstr::Opcode::ZExt, 32);
                        MachineOperand def = MachineOperand::reg(normalized);
                        def.setDef();
                        extend.addOperand(def);
                        extend.addOperand(MachineOperand::reg(reg).setValueWidth(node.width));
                        mbb.push(extend);
                        reg = normalized;
                    }
                    mi.addOperand(MachineOperand::reg(reg));
                    for (int64_t value : node.caseValues) {
                        if (node.width < 32)
                            value = static_cast<uint64_t>(value) & ((uint64_t{1} << node.width) - 1);
                        mi.addOperand(MachineOperand::imm(value));
                    }
                    break;
                }
                case sd::NodeKind::Call:
                    for (size_t i = 0; i < node.operands.size(); ++i) {
                        const unsigned operand = node.operands[i];
                        const auto& input = dag.nodes()[operand];
                        if (i == 0 && input.kind == sd::NodeKind::Global && input.isFunction)
                            mi.addOperand(MachineOperand::functionAddress(input.name));
                        else
                            mi.addOperand(MachineOperand::reg(operand + 1)
                                                .setValueWidth(input.isVar || input.isVector ? 128u : input.valueWidth)
                                                .setFloat(input.isFloat).setVector(input.isVector).setVar(input.isVar));
                    }
                    break;
                case sd::NodeKind::Trunc:
                case sd::NodeKind::SExt:
                case sd::NodeKind::ZExt:
                    for (unsigned operand : node.operands) {
                        const sd::SDNode& input = dag.nodes()[operand];
                        mi.addOperand(MachineOperand::reg(operand + 1)
                                          .setValueWidth(input.valueWidth)
                                          .setFloat(input.isFloat));
                    }
                    break;
                case sd::NodeKind::ExtractElement:
                case sd::NodeKind::InsertElement: {
                    if (node.operands.size() < 2) {
                        error = "向量元素访问缺少操作数";
                        return false;
                    }
                    const unsigned vectorId = node.operands[0];
                    const sd::SDNode& vector = dag.nodes()[vectorId];
                    mi.addOperand(MachineOperand::reg(vectorId + 1)
                                      .setValueWidth(128).setVector().setFloat(false));
                    if (node.kind == sd::NodeKind::InsertElement) {
                        if (node.operands.size() < 3) {
                            error = "insertelement 缺少元素";
                            return false;
                        }
                        const sd::SDNode& scalar = dag.nodes()[node.operands[1]];
                        mi.addOperand(MachineOperand::reg(node.operands[1] + 1)
                                          .setValueWidth(scalar.valueWidth));
                    }
                    if (node.imm >= 0)
                        mi.addOperand(MachineOperand::imm(node.imm));
                    else {
                        const unsigned indexId = node.operands.back();
                        mi.addOperand(MachineOperand::reg(indexId + 1)
                                          .setValueWidth(dag.nodes()[indexId].valueWidth));
                    }
                    (void)vector;
                    break;
                }
                case sd::NodeKind::ShuffleVector: {
                    if (node.operands.size() < 2) {
                        error = "shufflevector 缺少向量操作数";
                        return false;
                    }
                    for (unsigned i = 0; i < 2; ++i) {
                        mi.addOperand(MachineOperand::reg(node.operands[i] + 1)
                                          .setValueWidth(128).setVector());
                    }
                    break;
                }
                case sd::NodeKind::Shl:
                case sd::NodeKind::LShr:
                case sd::NodeKind::AShr:
                case sd::NodeKind::Rotr:
                case sd::NodeKind::Rotl: {
                    if (node.operands.size() != 2) {
                        error = "移位/旋转需要值和位移量";
                        return false;
                    }
                    const sd::SDNode& value = dag.nodes()[node.operands[0]];
                    mi.addOperand(MachineOperand::reg(node.operands[0] + 1)
                                      .setValueWidth(value.isVar || value.isVector ? 128u : value.valueWidth)
                                      .setFloat(value.isFloat).setVector(value.isVector).setVar(value.isVar));
                    const sd::SDNode& amount = dag.nodes()[node.operands[1]];
                    if (amount.kind == sd::NodeKind::Constant)
                        mi.addOperand(MachineOperand::imm(amount.imm));
                    else
                        mi.addOperand(MachineOperand::reg(node.operands[1] + 1)
                                          .setValueWidth(amount.valueWidth));
                    break;
                }
                case sd::NodeKind::Load:
                case sd::NodeKind::Store: {
                    for (unsigned operand : node.operands) {
                        const sd::SDNode& input = dag.nodes()[operand];
                        mi.addOperand(MachineOperand::reg(operand + 1)
                                          .setValueWidth(input.isVar || input.isVector ? 128u : input.valueWidth)
                                          .setFloat(input.isFloat).setVector(input.isVector).setVar(input.isVar));
                    }
                    break;
                }
                default:
                    for (unsigned operand : node.operands) {
                        const sd::SDNode& input = dag.nodes()[operand];
                        mi.addOperand(MachineOperand::reg(operand + 1)
                                          .setValueWidth(input.isVar || input.isVector ? 128u : input.valueWidth)
                                          .setFloat(input.isFloat).setVector(input.isVector).setVar(input.isVar));
                    }
                    break;
            }

            // 终结指令的后继块作为操作数附在最后，指令选择据此发射跳转。
            for (unsigned succ : node.successors)
                mi.addOperand(MachineOperand::block(dag.blocks()[succ].label));

            mbb.push(mi);
        }
    }

    // Deconstruct SSA before allocation. Split only edges whose copies
    // cannot safely execute in the predecessor.
    struct PhiCopy {
        unsigned dest, source, width;
        bool isFloat;
        bool isVector;
        bool isGcPointer;
    };
    std::map<std::pair<unsigned, unsigned>, std::vector<PhiCopy>> edgeCopies;
    for (unsigned bi = 0; bi < dag.blocks().size(); ++bi) {
        for (unsigned id : dag.blocks()[bi].nodes) {
            const auto& phi = dag.nodes()[id];
            if (phi.kind != sd::NodeKind::Phi) continue;
            if (phi.operands.size() != phi.incomingBlocks.size()) {
                error = "Phi 消除: 入边数量不匹配";
                return false;
            }
            std::unordered_set<unsigned> seen;
            for (size_t i = 0; i < phi.operands.size(); ++i)
                if (seen.insert(phi.incomingBlocks[i]).second)
                    edgeCopies[{phi.incomingBlocks[i], bi}].push_back(
                        {id + 1, phi.operands[i] + 1, phi.width, phi.isFloat,
                         phi.isVector, phi.isGcPointer});
        }
    }

    std::map<std::pair<unsigned, unsigned>, size_t> splitEdges;
    std::unordered_set<std::string> labels;
    for (const auto& block : mf.blocks()) labels.insert(block.name());
    unsigned edgeNumber = 0;
    for (const auto& item : edgeCopies) {
        const auto pred = item.first.first;
        const auto succ = item.first.second;
        const std::string target = mf.blocks()[succ].name();
        auto& predInstructions = mf.blocks()[pred].instrs();
        if (predInstructions.empty()) {
            error = "Phi 消除: 前驱缺少终结指令";
            return false;
        }
        const auto& predecessor = dag.blocks()[pred];
        const auto& successors = dag.nodes()[predecessor.nodes.back()].successors;
        const bool needsSplit = successors.size() != 1 || successors[0] != succ;

        std::vector<MachineInstr> copies;
        auto copyReg = [&](unsigned dest, unsigned src, unsigned width, bool isFloat,
                           bool isVector, bool isGcPointer) {
            if (dest == src) return;
            if (isGcPointer) mf.markGcPointer(dest);
            MachineInstr copy(MachineInstr::Opcode::Copy, width);
            copy.addOperand(MachineOperand::reg(dest).setDef().setValueWidth(isVector ? 128u : width)
                                .setFloat(isFloat).setVector(isVector));
            copy.addOperand(MachineOperand::reg(src).setValueWidth(isVector ? 128u : width)
                                .setFloat(isFloat).setVector(isVector));
            copies.push_back(std::move(copy));
        };
        // Snapshot sources that an earlier copy might overwrite.
        std::unordered_set<unsigned> destinations;
        for (const auto& copy : item.second)
            if (copy.dest != copy.source) destinations.insert(copy.dest);
        std::vector<unsigned> sources;
        for (const auto& copy : item.second) {
            unsigned source = copy.source;
            if (copy.dest != source && destinations.count(source)) {
                source = mf.allocateVirtualRegister();
                copyReg(source, copy.source, copy.width, copy.isFloat, copy.isVector,
                        copy.isGcPointer);
            }
            sources.push_back(source);
        }
        for (size_t i = 0; i < item.second.size(); ++i)
            copyReg(item.second[i].dest, sources[i], item.second[i].width,
                    item.second[i].isFloat, item.second[i].isVector,
                    item.second[i].isGcPointer);

        if (!needsSplit) {
            predInstructions.insert(predInstructions.end() - 1, copies.begin(), copies.end());
            continue;
        }

        std::string label;
        do { label = "phi.edge." + std::to_string(edgeNumber++); }
        while (!labels.insert(label).second);
        bool redirected = false;
        for (auto& op : predInstructions.back().operands()) {
            if (op.kind() != MachineOperand::Kind::BlockAddress || op.symbol() != target)
                continue;
            op = MachineOperand::block(label);
            redirected = true;
        }
        if (!redirected) {
            error = "Phi 消除: 找不到对应的前驱跳转";
            return false;
        }
        const size_t split = mf.blocks().size();
        splitEdges[item.first] = split;
        auto& edge = mf.addBlock(label);
        edge.instrs() = std::move(copies);
        MachineInstr jump(MachineInstr::Opcode::Jump);
        jump.addOperand(MachineOperand::block(target));
        edge.push(jump);
        edge.addSuccessor(succ);
        mf.blocks()[succ].addPredecessor(split);
    }

    for (unsigned bi = 0; bi < dag.blocks().size(); ++bi) {
        for (unsigned nodeId : dag.blocks()[bi].nodes) {
            for (unsigned succ : dag.nodes()[nodeId].successors) {
                const auto split = splitEdges.find({bi, succ});
                const size_t next = split == splitEdges.end() ? succ : split->second;
                mf.blocks()[bi].addSuccessor(next);
                mf.blocks()[next].addPredecessor(bi);
            }
        }
    }

    // 常量/全局地址的定义：同块插在第一次使用之前，跨块使用时放入口块。
    // 只在循环里用到的常量放到该循环的前置块，避免定义落在环内每轮重做，
    // 也避免放在入口后跨越环前的调用、迫使浮点常量溢出。
    if (!materialized.empty() && !mf.blocks().empty()) {
        struct UseSite {
            size_t block = 0;
            size_t inst = 0;
            bool used = false;
            bool multipleBlocks = false;
            std::vector<size_t> blocks;
        };
        const size_t count = materialized.size();
        std::vector<size_t> indexByReg(dag.nodes().size() + 1, count);
        std::vector<UseSite> sites(count);
        for (size_t i = 0; i < count; ++i)
            indexByReg[materialized[i].operands()[0].reg()] = i;

        for (size_t bi = 0; bi < mf.blocks().size(); ++bi) {
            const auto& instrs = mf.blocks()[bi].instrs();
            for (size_t ii = 0; ii < instrs.size(); ++ii) {
                for (const auto& op : instrs[ii].operands()) {
                    if (!op.isVirtualReg() || op.isDef() || op.reg() >= indexByReg.size()) continue;
                    const size_t index = indexByReg[op.reg()];
                    if (index == count) continue;
                    auto& site = sites[index];
                    if (!site.used) site = {bi, ii, true, false, {bi}};
                    else if (site.block != bi) {
                        site.multipleBlocks = true;
                        if (site.blocks.empty() || site.blocks.back() != bi)
                            site.blocks.push_back(bi);
                    }
                }
            }
        }

        LoopInfo loops;
        loops.run(mf);
        const size_t nBlocks = mf.blocks().size();
        auto firstUseInBlock = [&](size_t constant, size_t block) -> size_t {
            const unsigned reg = materialized[constant].operands()[0].reg();
            const auto& instrs = mf.blocks()[block].instrs();
            for (size_t ii = 0; ii < instrs.size(); ++ii) {
                for (const auto& op : instrs[ii].operands()) {
                    if (op.isVirtualReg() && !op.isDef() && op.reg() == reg) return ii;
                }
            }
            return instrs.empty() ? 0 : instrs.size() - 1;
        };
        auto commonDominator = [&](const std::vector<size_t>& useBlocks) -> size_t {
            if (useBlocks.empty()) return 0;
            size_t dom = useBlocks.front();
            for (size_t block : useBlocks) {
                if (block >= nBlocks) return 0;
                while (dom < nBlocks && !loops.dominates(dom, block)) {
                    const size_t next = loops.immediateDominator(dom);
                    if (next >= nBlocks || next == dom) return 0;
                    dom = next;
                }
            }
            return dom;
        };
        auto placeLoopConstant = [&](const std::vector<size_t>& useBlocks) -> size_t {
            bool inLoop = false;
            for (size_t block : useBlocks)
                if (loops.depth(block)) inLoop = true;
            if (!inLoop) return nBlocks;
            size_t place = commonDominator(useBlocks);
            while (place < nBlocks && loops.depth(place)) {
                const size_t header = loops.headerAtDepth(place, loops.depth(place));
                if (header >= nBlocks) break;
                size_t preheader = nBlocks;
                for (size_t pred : mf.blocks()[header].predecessors()) {
                    if (loops.depth(pred) >= loops.depth(header)) continue;
                    if (preheader != nBlocks) {
                        preheader = nBlocks;
                        break;
                    }
                    preheader = pred;
                }
                if (preheader >= nBlocks) break;
                bool covers = true;
                for (size_t block : useBlocks)
                    if (block >= nBlocks || !loops.dominates(preheader, block)) covers = false;
                if (!covers) break;
                place = preheader;
            }
            return place;
        };

        std::vector<std::vector<size_t>> insertions(mf.blocks().size());
        for (size_t i = 0; i < count; ++i) {
            auto& site = sites[i];
            if (!site.used) continue;
            const size_t placed = placeLoopConstant(site.blocks);
            if (placed < mf.blocks().size()) {
                site.block = placed;
                site.inst = firstUseInBlock(i, placed);
            } else if (site.multipleBlocks || loops.depth(site.block)) {
                site.block = site.inst = 0;
            }
            insertions[site.block].push_back(i);
        }
        for (size_t bi = 0; bi < insertions.size(); ++bi) {
            auto& loads = insertions[bi];
            if (loads.empty()) continue;
            std::stable_sort(loads.begin(), loads.end(), [&](size_t a, size_t b) {
                return sites[a].inst < sites[b].inst;
            });
            auto& instructions = mf.blocks()[bi].instrs();
            std::vector<MachineInstr> rebuilt;
            rebuilt.reserve(instructions.size() + loads.size());
            size_t next = 0;
            for (size_t ii = 0; ii < instructions.size(); ++ii) {
                while (next < loads.size() && sites[loads[next]].inst == ii)
                    rebuilt.push_back(std::move(materialized[loads[next++]]));
                rebuilt.push_back(std::move(instructions[ii]));
            }
            while (next < loads.size())
                rebuilt.push_back(std::move(materialized[loads[next++]]));
            instructions = std::move(rebuilt);
        }

    }

    return true;
}

} // namespace backend

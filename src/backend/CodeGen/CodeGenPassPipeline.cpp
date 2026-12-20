#include "CodeGenPassPipeline.h"

#include "../SelectionDAG/SelectionDAG.h"
#include "../IRTranslator/IRTranslator.h"
#include "../Passes/PassManager.h"
#include "BlockLayout.h"
#include "RegAllocGreedy.h"
#include "../X86/X86CallLowering.h"
#include "../AArch64/AArch64TargetMachine.h"
#include "../X86/X86FrameLowering.h"
#include "MachineFunction.h"
#include "MachineIRPrinter.h"
#include "../../ir/Module.h"

#include <cstdio>
#include <cstdlib>
#include <unordered_map>
#include <unordered_set>

namespace backend {

namespace {

// 开发期核对：CM_CODEGEN_DUMP=1 时在每个 machine pass 之后打印机器 IR。
// 第一份就是寄存器分配之前的形态：实参位置、返回位置、调用破坏集合都
// 已经写在指令上。
void attachDumpObserver(PassManager& passManager) {
    if (!std::getenv("CM_CODEGEN_DUMP")) return;
    passManager.setObserver([](const MachineFunction& function, const char* pass) {
        const std::string text = formatMachineFunction(function);
        std::fprintf(stderr, "== pass %s 之后: %s ==\n%s", pass,
                     function.name().c_str(), text.c_str());
    });
}

// Expose x86 two-address constraints before building live intervals.
class X86TwoAddressLowering : public MachineFunctionPass {
public:
    const char* name() const override { return "x86-two-address-lowering"; }
    bool run(MachineFunction& function, std::string& error) override {
        using Op = MachineInstr::Opcode;
        for (auto& block : function.blocks()) {
            std::vector<MachineInstr> lowered;
            lowered.reserve(block.instrs().size());
            for (auto& inst : block.instrs()) {
                if (inst.opcode() == Op::Add || inst.opcode() == Op::Sub || inst.opcode() == Op::Mul) {
                    auto& ops = inst.operands();
                    if (ops.size() != 3 || !ops[0].isVirtualReg() || !ops[0].isDef() ||
                        !ops[1].isVirtualReg()) {
                        error = "x86 双地址降级: 无效的算术操作数";
                        return false;
                    }
                    if (ops[0].reg() != ops[1].reg()) {
                        MachineInstr copy(Op::Copy, inst.width());
                        copy.addOperand(ops[0]);
                        copy.addOperand(ops[1]);
                        lowered.push_back(std::move(copy));
                        ops[1] = MachineOperand::reg(ops[0].reg());
                    }
                }
                lowered.push_back(std::move(inst));
            }
            block.instrs() = std::move(lowered);
        }
        return true;
    }
};

// 把 alloca 的地址变成「用完即弃」的值。
//
// alloca 的结果是局部变量在语言栈上的地址。语言栈可以搬迁（扩容时整块复制到
// 更大的块），搬迁只会修正栈指针链，不会去猜「哪个寄存器/栈槽里放着栈地址」。
// 因此生成代码必须保证：任何持有栈地址的机器寄存器都活不过一条指令。
//
// 这里把每个使用点就地消解：Load/Store 的地址位直接折成帧槽（帧布局之后就是
// [rbp+off]），其余使用点（实参、指针运算、把地址存进内存）在紧邻处重新物化
// 一条 lea。折叠之后不再有跨调用的栈地址，顺带还少了一批 lea。
class AllocaAddressFold : public MachineFunctionPass {
public:
    const char* name() const override { return "alloca-address-fold"; }
    bool run(MachineFunction& function, std::string& error) override {
        using Op = MachineInstr::Opcode;
        std::unordered_map<unsigned, int64_t> slots;
        for (const auto& block : function.blocks()) {
            for (const auto& inst : block.instrs()) {
                if (inst.opcode() != Op::Alloca) continue;
                const auto& operands = inst.operands();
                if (operands.size() != 2 || !operands[0].isVirtualReg() ||
                    !operands[1].isFrameIndex()) {
                    error = "alloca 折叠: alloca 指令形态无效";
                    return false;
                }
                slots.emplace(operands[0].reg(), operands[1].frameIndex());
            }
        }
        if (slots.empty()) return true;

        for (auto& block : function.blocks()) {
            std::vector<MachineInstr> folded;
            folded.reserve(block.instrs().size() + 4);
            std::unordered_map<int64_t, unsigned> floatForward;
            for (auto& inst : block.instrs()) {
                if (inst.opcode() == Op::Alloca) continue;  // 结果已就地消解

                if (inst.operands().size() == 2 &&
                    (inst.opcode() == Op::Load || inst.opcode() == Op::Store)) {
                    const auto& addr = inst.operands()[1];
                    if (addr.isVirtualReg()) {
                        auto found = slots.find(addr.reg());
                        if (found != slots.end()) {
                            const int64_t slot = found->second;
                            if (inst.opcode() == Op::Store) {
                                const auto& src = inst.operands()[0];
                                if (src.isVirtualReg() && src.isFloat())
                                    floatForward[slot] = src.reg();
                            } else {
                                const auto& dst = inst.operands()[0];
                                auto forwarded = floatForward.find(slot);
                                if (dst.isVirtualReg() && dst.isFloat() && forwarded != floatForward.end()) {
                                    MachineInstr copy(Op::Copy, inst.width());
                                    copy.addOperand(dst);
                                    copy.addOperand(MachineOperand::reg(forwarded->second)
                                                         .setValueWidth(inst.width()).setFloat());
                                    folded.push_back(std::move(copy));
                                    continue;
                                }
                            }
                        }
                    }
                }

                std::vector<MachineInstr> materialized;
                auto& operands = inst.operands();
                for (size_t i = 0; i < operands.size(); ++i) {
                    if (!operands[i].isVirtualReg() || operands[i].isDef()) continue;
                    auto found = slots.find(operands[i].reg());
                    if (found == slots.end()) continue;
                    const bool address =
                        (inst.opcode() == Op::Load || inst.opcode() == Op::Store) && i == 1;
                    if (address) {
                        operands[i] = MachineOperand::frameIndex(found->second);
                        continue;
                    }
                    const unsigned scratch = function.allocateVirtualRegister();
                    MachineInstr lea(Op::Alloca, 64);
                    MachineOperand def = MachineOperand::reg(scratch);
                    def.setDef();
                    lea.addOperand(def);
                    lea.addOperand(MachineOperand::frameIndex(found->second));
                    materialized.push_back(std::move(lea));
                    operands[i].setReg(scratch);
                }
                for (auto& lea : materialized) folded.push_back(std::move(lea));
                folded.push_back(std::move(inst));
            }
            block.instrs() = std::move(folded);
        }
        return verifyNoStackAddressCallArgument(function, slots, error);
    }

private:
    // 折叠之后，栈地址只能出现在「紧邻的使用点」里。唯一会把它交给别人的形状是
    // 「先搬进实参寄存器、紧接着调用 f」：此时 f 若是普通（会做栈检查并可能搬迁
    // 语言栈的）函数，地址就会在 f 的入口变成悬空值。运行时入口都是 cm_*，它们
    // 不做搬迁，所以只允许这一类。
    static bool verifyNoStackAddressCallArgument(MachineFunction& function,
                                                 const std::unordered_map<unsigned, int64_t>& slots,
                                                 std::string& error) {
        using Op = MachineInstr::Opcode;
        std::unordered_set<unsigned> stackAddressRegs;
        for (const auto& block : function.blocks()) {
            const auto& instrs = block.instrs();
            for (size_t i = 0; i < instrs.size(); ++i) {
                const MachineInstr& inst = instrs[i];
                if (inst.opcode() == Op::Alloca) {
                    if (!inst.operands().empty() && inst.operands()[0].isVirtualReg())
                        stackAddressRegs.insert(inst.operands()[0].reg());
                    continue;
                }
                // 形如 Copy <物理实参寄存器>, <栈地址>：找到紧随其后的调用看目标。
                const auto& operands = inst.operands();
                if (inst.opcode() != Op::Copy || operands.size() != 2) continue;
                if (!operands[0].isPhysicalReg() || !operands[1].isVirtualReg()) continue;
                if (!stackAddressRegs.count(operands[1].reg())) continue;
                const unsigned physical = operands[0].reg();
                for (size_t j = i + 1; j < instrs.size() && j <= i + 4; ++j) {
                    const MachineInstr& next = instrs[j];
                    if (next.opcode() != Op::Call) continue;
                    bool passed = false;
                    const std::string* symbol = nullptr;
                    for (const MachineOperand& op : next.operands()) {
                        if (op.kind() == MachineOperand::Kind::FunctionAddress) symbol = &op.symbol();
                        if (op.isReg() && !op.isDef() && op.reg() == physical) passed = true;
                    }
                    if (!passed || !symbol || symbol->rfind("cm_", 0) == 0) break;
                    error = "寄存器分配前检查: 栈地址不能作为普通函数调用的实参（" + *symbol + "）";
                    return false;
                }
            }
        }
        (void)slots;
        return true;
    }
};

bool verifyMachineCFG(const MachineFunction& function, std::string& error) {
    using Op = MachineInstr::Opcode;
    const auto& blocks = function.blocks();
    std::unordered_map<std::string, size_t> labels;
    for (size_t i = 0; i < blocks.size(); ++i) {
        if (!labels.emplace(blocks[i].name(), i).second) {
            error = "机器 CFG 包含重复标签: " + blocks[i].name();
            return false;
        }
    }
    auto terminal = [](Op opcode) {
        return opcode == Op::Jump || opcode == Op::CondJump || opcode == Op::Switch ||
               opcode == Op::Ret || opcode == Op::Trap;
    };
    std::vector<std::unordered_set<size_t>> incoming(blocks.size());
    for (size_t i = 0; i < blocks.size(); ++i) {
        const auto& block = blocks[i];
        std::unordered_set<size_t> targets;
        for (size_t j = 0; j < block.instrs().size(); ++j) {
            const auto& inst = block.instrs()[j];
            if (terminal(inst.opcode()) != (j + 1 == block.instrs().size())) {
                error = "机器 CFG 的终结指令位置无效: " + block.name();
                return false;
            }
            for (const auto& op : inst.operands()) {
                if (op.kind() != MachineOperand::Kind::BlockAddress) continue;
                auto target = labels.find(op.symbol());
                if (!terminal(inst.opcode()) || target == labels.end()) {
                    error = "机器 CFG 的跳转目标无效: " + op.symbol();
                    return false;
                }
                targets.insert(target->second);
            }
        }
        if (block.instrs().empty() ||
            targets != std::unordered_set<size_t>(block.successors().begin(), block.successors().end())) {
            error = "机器 CFG 的后继与终结指令不一致: " + block.name();
            return false;
        }
        for (size_t target : targets) incoming[target].insert(i);
    }
    for (size_t i = 0; i < blocks.size(); ++i) {
        const auto& predecessors = blocks[i].predecessors();
        if (incoming[i] != std::unordered_set<size_t>(predecessors.begin(), predecessors.end())) {
            error = "机器 CFG 的前驱与后继关系不一致: " + blocks[i].name();
            return false;
        }
    }
    return true;
}

// Check the representation before handing it to a stage that cannot
// resolve virtual registers or choose stack addresses.
class CheckMachineOperands : public MachineFunctionPass {
public:
    explicit CheckMachineOperands(bool afterFrame) : afterFrame_(afterFrame) {}
    const char* name() const override {
        return afterFrame_ ? "verify-frame-layout" : "verify-register-allocation";
    }
    bool run(MachineFunction& function, std::string& error) override {
        for (const auto& block : function.blocks()) {
            for (const auto& inst : block.instrs()) {
                const auto& operands = inst.operands();
                for (size_t i = 0; i < operands.size(); ++i) {
                    const auto& op = operands[i];
                    if ((op.kind() == MachineOperand::Kind::Invalid &&
                         (inst.opcode() != MachineInstr::Opcode::Call || i != 0)) ||
                        (op.isMemory() && !MachineOperand::isPhysicalRegister(op.memoryBase()))) {
                        error = std::string(name()) + ": " + block.name() +
                                " 包含无效的机器操作数";
                        return false;
                    }
                    if (op.isVirtualReg() ||
                        (afterFrame_ && (op.isFrameIndex() || op.isOutgoingArg()))) {
                        error = std::string(name()) + ": " + block.name() +
                                " 包含未解析的机器操作数";
                        return false;
                    }
                }
            }
        }
        return true;
    }
private:
    bool afterFrame_;
};

void markBranchOnlyCompares(MachineFunction& function) {
    using Op = MachineInstr::Opcode;
    std::unordered_map<unsigned, unsigned> uses;
    for (const auto& block : function.blocks())
        for (const auto& inst : block.instrs())
            for (const auto& operand : inst.operands())
                if (operand.isVirtualReg() && !operand.isDef()) ++uses[operand.reg()];

    for (auto& block : function.blocks()) {
        auto& instructions = block.instrs();
        for (size_t i = 1; i < instructions.size(); ++i) {
            auto& compare = instructions[i - 1];
            const auto& branch = instructions[i];
            if (compare.opcode() != Op::ICmp || compare.operands().empty() ||
                branch.opcode() != Op::CondJump || branch.operands().empty()) continue;
            const auto& result = compare.operands().front();
            const auto& condition = branch.operands().front();
            if (result.isVirtualReg() && condition.isVirtualReg() &&
                result.reg() == condition.reg() && uses[result.reg()] == 1)
                compare.setBranchOnlyCompare();
        }
    }
}

} // namespace

bool CodeGenPassPipeline::run(cminus::ir::Module& irModule,
                              std::vector<MachineFunction>& machineFunctions,
                              std::string& error) {
    machineFunctions.clear();
    for (const auto& irFunction : irModule.functions()) {
        if (irFunction->isDeclaration()) continue;
        MachineFunction function(irFunction->name());
        if (!run(*irFunction, function, error)) return false;
        machineFunctions.push_back(std::move(function));
    }
    return true;
}

bool CodeGenPassPipeline::run(cminus::ir::Function& irFunction,
                              MachineFunction& function, std::string& error) {
    {
        sd::SelectionDAG dag;
        sd::SelectionDAGBuilder dagBuilder;
        if (arm_) dagBuilder.setIntegerReturns(aarch64::X, aarch64::X + 1);
        dagBuilder.setDeepOptimize(deepOptimize_);
        IRTranslator translator;
        if (!dagBuilder.build(irFunction, dag, error) ||
            !translator.translate(dag, function, error)) return false;
    }
    if (!verifyMachineCFG(function, error)) return false;
    markBranchOnlyCompares(function);
    PassManager passManager;
    attachDumpObserver(passManager);

    // 顺序与 LLVM 一致：
    //   机器 IR 翻译及 Phi 消除 -> 调用 ABI 降级 -> 寄存器分配 -> 帧布局
    //
    // 调用降级必须在分配之前：分配器要看到实参/返回值的固定寄存器位置
    // 和调用破坏集合，否则跨调用值和实参搬移都只能靠事后猜测。
    // 帧布局要等分配完，才知道用到哪些被调用者保存寄存器、有多少栈槽，
    // 以及出参区要预留多少字节。
    X86CallLowering callLowering(windowsX64_);
    X86TwoAddressLowering twoAddressLowering;
    AllocaAddressFold allocaFold;
    RAGreedy registerAllocation;
    X86FrameLowering frameLowering;
    BlockLayout blockLayout;
    CheckMachineOperands checkAllocation(false);
    CheckMachineOperands checkFrame(true);
    aarch64::CallLowering armCalls(darwin_);
    aarch64::RegisterAllocation armRegisters;
    aarch64::FrameLowering armFrames;
    if (arm_) passManager.addMachineFunctionPass(&armCalls);
    else {
        passManager.addMachineFunctionPass(&callLowering);
        passManager.addMachineFunctionPass(&twoAddressLowering);
    }
    // 必须在寄存器分配之前：分配器要看到的是「栈地址只有一条指令的活跃区间」，
    // 否则它会把栈地址放进被调用者保存寄存器或溢出槽，跨调用存活。
    passManager.addMachineFunctionPass(&allocaFold);
    if (arm_) passManager.addMachineFunctionPass(&armRegisters);
    else passManager.addMachineFunctionPass(&registerAllocation);
    passManager.addMachineFunctionPass(&checkAllocation);
    if (arm_) passManager.addMachineFunctionPass(&armFrames);
    else passManager.addMachineFunctionPass(&frameLowering);
    passManager.addMachineFunctionPass(&checkFrame);
    // 帧布局之后、指令选择之前：按 fallthrough 重排块，消冗余 jmp。
    passManager.addMachineFunctionPass(&blockLayout);
    if (!passManager.runOnMachineFunction(function, error)) {
        error = "函数 " + function.name() + ": " + error;
        return false;
    }

    return true;
}

} // namespace backend

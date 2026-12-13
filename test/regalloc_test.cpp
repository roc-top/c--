// 寄存器分配与活跃区间的地基回归。
//
// 这里锁住三条不变量，任何一条破了后续的机器码生成都会产错：
//   1. 活跃区间必须跨分支合并（CFG 感知），否则不同分支上同时活跃的值
//      会被分到同一个寄存器；
//   2. 分配结束后不得残留虚拟寄存器；
//   3. 溢出的值必须在定义处有 Store、在使用处有 Load —— 直接把操作数
//      换成栈槽会产出 `add <栈槽>, <栈槽>` 这种非法指令。
#include "backend/CodeGen/CodeGenPassPipeline.h"
#include "backend/CodeGen/MachineFunction.h"
#include "backend/CodeGen/RegAllocGreedy.h"
#include "backend/CodeGen/MachineRegisterInfo.h"
#include "backend/IRTranslator/IRTranslator.h"
#include "backend/SelectionDAG/SelectionDAG.h"
#include "ir/Instruction.h"
#include "ir/Module.h"
#include "ir/Type.h"
#include "ir/Value.h"

#include <cstdio>
#include <unordered_set>

static int failures = 0;

#define CHECK(cond)                                                           \
    do {                                                                      \
        if (!(cond)) {                                                        \
            std::fprintf(stderr, "%s:%d: 断言失败: %s\n", __FILE__, __LINE__,  \
                         #cond);                                              \
            ++failures;                                                       \
        }                                                                     \
    } while (0)

namespace {

cminus::ir::Instruction* bin(cminus::ir::Context& ctx, cminus::ir::Opcode op,
                             cminus::ir::Value* a, cminus::ir::Value* b) {
    auto* inst = new cminus::ir::Instruction(op, ctx.intTy(32), 2);
    inst->setOperand(0, a);
    inst->setOperand(1, b);
    return inst;
}

// 菱形控制流：entry -> (then | else) -> join。
// then 与 else 各自产生一个值，两者在 join 处同时活跃（phi 的两个入边）。
// 用线性编号的活跃区间会把它们判成不重叠，从而错误地共用寄存器。
void buildDiamond(cminus::ir::Context& ctx, cminus::ir::Module& module) {
    cminus::ir::Type* i32 = ctx.intTy(32);
    cminus::ir::Function* fn = module.addFunction(ctx.fnTy(i32, {i32}), "diamond");
    cminus::ir::Argument* arg = fn->addArgument(i32);
    cminus::ir::BasicBlock* entry = fn->addBlock("entry");
    cminus::ir::BasicBlock* thenBb = fn->addBlock("then");
    cminus::ir::BasicBlock* elseBb = fn->addBlock("else");
    cminus::ir::BasicBlock* join = fn->addBlock("join");

    auto* cmp = new cminus::ir::Instruction(cminus::ir::Opcode::ICmp, ctx.intTy(1), 2);
    cmp->setIpred(cminus::ir::IPred::SGT);
    cmp->setOperand(0, arg);
    cmp->setOperand(1, ctx.getInt(i32, 0));
    entry->append(cmp);
    auto* br = new cminus::ir::Instruction(cminus::ir::Opcode::CondBr, ctx.voidTy(), 1);
    br->setOperand(0, cmp);
    br->addSuccessor(thenBb);
    br->addSuccessor(elseBb);
    entry->append(br);

    auto* t = bin(ctx, cminus::ir::Opcode::Add, arg, ctx.getInt(i32, 1));
    thenBb->append(t);
    auto* tj = new cminus::ir::Instruction(cminus::ir::Opcode::Br, ctx.voidTy(), 0);
    tj->addSuccessor(join);
    thenBb->append(tj);

    auto* e = bin(ctx, cminus::ir::Opcode::Sub, arg, ctx.getInt(i32, 1));
    elseBb->append(e);
    auto* ej = new cminus::ir::Instruction(cminus::ir::Opcode::Br, ctx.voidTy(), 0);
    ej->addSuccessor(join);
    elseBb->append(ej);

    auto* phi = new cminus::ir::Instruction(cminus::ir::Opcode::Phi, i32, 2);
    phi->setOperand(0, t);
    phi->setOperand(1, e);
    phi->addIncoming(thenBb);
    phi->addIncoming(elseBb);
    join->append(phi);
    auto* ret = new cminus::ir::Instruction(cminus::ir::Opcode::Ret, i32, 1);
    ret->setOperand(0, phi);
    join->append(ret);
}

// CFG 必须真的建出来，活跃区间才能合并分支。
void testCfgIsBuilt() {
    cminus::ir::Context ctx;
    cminus::ir::Module module(ctx, cminus::ir::DataLayout::x86_64(), "cfg");
    buildDiamond(ctx, module);

    std::vector<backend::sd::SelectionDAG> dags;
    backend::sd::SelectionDAGBuilder builder;
    std::string error;
    CHECK(builder.build(module, dags, error));
    CHECK(dags.size() == 1);

    std::vector<backend::MachineFunction> functions;
    backend::IRTranslator translator;
    CHECK(translator.translate(dags, functions, error));
    CHECK(functions.size() == 1);

    const backend::MachineFunction& fn = functions[0];
    CHECK(fn.blocks().size() == 4);
    if (fn.blocks().size() == 4) {
        CHECK(fn.blocks()[0].successors().size() == 2);   // entry 两路
        CHECK(fn.blocks()[1].successors().size() == 1);   // then -> join
        CHECK(fn.blocks()[2].successors().size() == 1);   // else -> join
        CHECK(fn.blocks()[3].successors().empty());       // join 终止
        CHECK(fn.blocks()[3].predecessors().size() == 2); // join 两个前驱
    }
}

// 两个分支各自产生的值在 join 处同时活跃，必须拿到不同的寄存器。
void testBranchValuesGetDistinctRegisters() {
    cminus::ir::Context ctx;
    cminus::ir::Module module(ctx, cminus::ir::DataLayout::x86_64(), "branch");
    buildDiamond(ctx, module);

    std::vector<backend::MachineFunction> functions;
    backend::CodeGenPassPipeline pipeline;
    std::string error;
    CHECK(pipeline.run(module, functions, error));
    CHECK(functions.size() == 1);
    if (functions.empty()) return;

    // then/else 各自产生一个值，join 处 phi 同时读它们。
    // 两个值都落到物理寄存器，且不能相同。
    const backend::MachineFunction& fn = functions[0];
    std::unordered_set<unsigned> phiInputs;
    for (const backend::MachineBasicBlock& block : fn.blocks()) {
        for (const backend::MachineInstr& inst : block.instrs()) {
            if (inst.opcode() != backend::MachineInstr::Opcode::Copy) continue;  // phi 映射为 Copy
            for (const backend::MachineOperand& op : inst.operands()) {
                if (op.isPhysicalReg() && !op.isDef()) phiInputs.insert(op.reg());
            }
        }
    }
    // then 与 else 的结果寄存器必须不同：它们同时活跃。
    CHECK(phiInputs.size() >= 2);
}

// 分配结束后不得残留虚拟寄存器。
void testNoVirtualRegistersRemain() {
    cminus::ir::Context ctx;
    cminus::ir::Module module(ctx, cminus::ir::DataLayout::x86_64(), "novirt");
    buildDiamond(ctx, module);

    std::vector<backend::MachineFunction> functions;
    backend::CodeGenPassPipeline pipeline;
    std::string error;
    CHECK(pipeline.run(module, functions, error));

    unsigned leftover = 0;
    for (const backend::MachineFunction& fn : functions)
        for (const backend::MachineBasicBlock& block : fn.blocks())
            for (const backend::MachineInstr& inst : block.instrs())
                for (const backend::MachineOperand& op : inst.operands())
                    if (op.isVirtualReg()) ++leftover;
    CHECK(leftover == 0);
}

// 溢出必须变成真实的 Store/Load，而不是把操作数换成栈槽。
// 这里构造一个寄存器压力极大的函数，强制产生溢出。
void testSpillInsertsMemoryOps() {
    cminus::ir::Context ctx;
    cminus::ir::Module module(ctx, cminus::ir::DataLayout::x86_64(), "spill");
    cminus::ir::Type* i32 = ctx.intTy(32);
    // 故意不带参数：参数溢出需要调用约定信息（尚未接入），
    // 那里会明确报错。这里只测「指令定义的值」溢出。
    cminus::ir::Function* fn = module.addFunction(ctx.fnTy(i32, {}), "heavy");
    cminus::ir::BasicBlock* entry = fn->addBlock("entry");

    // 32 个互相独立、全部跨到末尾才使用的值：同时活跃，必然溢出。
    std::vector<cminus::ir::Value*> vals;
    for (int i = 0; i < 32; ++i) {
        cminus::ir::Instruction* v = bin(ctx, cminus::ir::Opcode::Add,
                                          ctx.getInt(i32, i), ctx.getInt(i32, i + 1));
        entry->append(v);
        vals.push_back(v);
    }
    cminus::ir::Instruction* acc = dynamic_cast<cminus::ir::Instruction*>(vals[0]);
    for (size_t i = 1; i < vals.size(); ++i) {
        acc = bin(ctx, cminus::ir::Opcode::Add, acc, vals[i]);
        entry->append(acc);
    }
    auto* ret = new cminus::ir::Instruction(cminus::ir::Opcode::Ret, i32, 1);
    ret->setOperand(0, acc);
    entry->append(ret);

    std::vector<backend::sd::SelectionDAG> dags;
    backend::sd::SelectionDAGBuilder builder;
    std::string error;
    CHECK(builder.build(module, dags, error));

    std::vector<backend::MachineFunction> machineFunctions;
    backend::IRTranslator translator;
    CHECK(translator.translate(dags, machineFunctions, error));
    CHECK(machineFunctions.size() == 1);
    if (machineFunctions.empty()) return;

    backend::RAGreedy ra;
    bool allocated = ra.run(machineFunctions[0], error);
    if (!allocated) std::fprintf(stderr, "分配失败: %s\n", error.c_str());
    CHECK(allocated);

    const backend::AllocationResult& result = ra.result();
    // 32 个值 + 32 次累加，GPR 只有 16 个，必然有溢出。
    CHECK(!result.spilled.empty());
    // 有溢出就必须有对应的访存指令。
    //
    // 注意：不是每个溢出值都需要 Store —— 函数参数由 ABI 直接放进寄存器，
    // 在机器 IR 里没有定义指令。这里只要求「使用」都被 Load 覆盖。
    CHECK(result.spillLoads > 0);
    CHECK(result.spillStores > 0);

    // 不得残留虚拟寄存器。
    unsigned leftover = 0;
    for (const backend::MachineBasicBlock& block : machineFunctions[0].blocks())
        for (const backend::MachineInstr& inst : block.instrs())
            for (const backend::MachineOperand& op : inst.operands())
                if (op.isVirtualReg()) ++leftover;
    CHECK(leftover == 0);

    // 每条指令的操作数不能直接是栈槽（那就说明溢出没变成访存）。
    for (const backend::MachineBasicBlock& block : machineFunctions[0].blocks()) {
        for (const backend::MachineInstr& inst : block.instrs()) {
            if (inst.opcode() == backend::MachineInstr::Opcode::Load ||
                inst.opcode() == backend::MachineInstr::Opcode::Store ||
                inst.opcode() == backend::MachineInstr::Opcode::Alloca) continue;
            for (const backend::MachineOperand& op : inst.operands())
                CHECK(op.kind() != backend::MachineOperand::Kind::FrameIndex);
        }
    }
}

} // namespace

int main() {
    testCfgIsBuilt();
    testBranchValuesGetDistinctRegisters();
    testNoVirtualRegistersRemain();
    testSpillInsertsMemoryOps();
    if (failures) {
        std::fprintf(stderr, "%d 项断言失败\n", failures);
        return 1;
    }
    std::printf("regalloc_test passed\n");
    return 0;
}

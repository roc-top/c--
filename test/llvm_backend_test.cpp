// LLVM 风格后端骨架的结构回归。
//
// 这些断言的意义在于挡住「静默产出错误结构」：
//   - 常量曾经会把指令的 opcode 整个顶替掉（add %x, 5 变成 Constant），
//     后端因此丢掉加法；
//   - FNeg 曾经被映射成 Copy，取负变成复制；
//   - 整个函数曾经被拍平成单基本块，CFG 与后继信息永久丢失。
#include "backend/CodeGen/CodeGenPassPipeline.h"
#include "backend/CodeGen/MachineFunction.h"
#include "backend/IRTranslator/IRTranslator.h"
#include "backend/SelectionDAG/SelectionDAG.h"
#include "backend/Target/TargetMachine.h"
#include "backend/X86/X86TargetMachine.h"
#include "ir/Instruction.h"
#include "ir/Module.h"
#include "ir/Type.h"
#include "ir/Value.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

static int failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "%s:%d: 断言失败: %s\n", __FILE__, __LINE__, \
                         #cond);                                             \
            ++failures;                                                      \
        }                                                                    \
    } while (0)

namespace {

cminus::ir::Instruction* bin(cminus::ir::Context& ctx, cminus::ir::Opcode op,
                             cminus::ir::Value* a, cminus::ir::Value* b) {
    auto* inst = new cminus::ir::Instruction(op, ctx.intTy(32), 2);
    inst->setOperand(0, a);
    inst->setOperand(1, b);
    return inst;
}

cminus::ir::Instruction* retOf(cminus::ir::Context& ctx, cminus::ir::Value* v) {
    auto* inst = new cminus::ir::Instruction(cminus::ir::Opcode::Ret, ctx.intTy(32), 1);
    inst->setOperand(0, v);
    return inst;
}

// 常量操作数不能顶替操作码，且必须成为单独的节点。
void testConstantOperandsKeepOpcode() {
    cminus::ir::Context ctx;
    cminus::ir::Module module(ctx, cminus::ir::DataLayout::x86_64(), "const_operand");
    cminus::ir::Type* i32 = ctx.intTy(32);
    cminus::ir::Function* fn = module.addFunction(ctx.fnTy(i32, {i32}), "f");
    cminus::ir::Argument* arg = fn->addArgument(i32);
    cminus::ir::BasicBlock* entry = fn->addBlock("entry");

    auto* add = bin(ctx, cminus::ir::Opcode::Add, arg, ctx.getInt(i32, 5));
    entry->append(add);
    entry->append(retOf(ctx, add));

    std::vector<backend::sd::SelectionDAG> dags;
    backend::sd::SelectionDAGBuilder builder;
    std::string error;
    CHECK(builder.build(module, dags, error));
    CHECK(dags.size() == 1);

    const backend::sd::SelectionDAG& dag = dags[0];
    bool sawAdd = false;
    for (const backend::sd::SDNode& node : dag.nodes()) {
        if (node.kind != backend::sd::NodeKind::Add) continue;
        sawAdd = true;
        // 两个操作数：形参节点 + 常量节点。
        CHECK(node.operands.size() == 2);
        CHECK(node.imm == 0);   // 不能把常量值写进 add 自己
        if (node.operands.size() == 2) {
            const backend::sd::SDNode& second = dag.nodes()[node.operands[1]];
            CHECK(second.kind == backend::sd::NodeKind::Constant);
            CHECK(second.imm == 5);
        }
    }
    CHECK(sawAdd);
}

// 基本块划分与 CFG 后继必须保留。
void testBlocksAndSuccessors() {
    cminus::ir::Context ctx;
    cminus::ir::Module module(ctx, cminus::ir::DataLayout::x86_64(), "blocks");
    cminus::ir::Type* i32 = ctx.intTy(32);
    cminus::ir::Function* fn = module.addFunction(ctx.fnTy(i32, {i32}), "g");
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
    join->append(retOf(ctx, phi));

    std::vector<backend::sd::SelectionDAG> dags;
    backend::sd::SelectionDAGBuilder builder;
    std::string error;
    CHECK(builder.build(module, dags, error));
    CHECK(dags.size() == 1);
    const backend::sd::SelectionDAG& dag = dags[0];
    CHECK(dag.blocks().size() == 4);
    CHECK(dag.blocks()[0].label == "entry");
    CHECK(dag.blocks()[2].label == "else");

    // 条件分支必须记下两个后继块下标。
    bool sawCondBr = false;
    for (const backend::sd::SDNode& node : dag.nodes()) {
        if (node.kind != backend::sd::NodeKind::CondBranch) continue;
        sawCondBr = true;
        CHECK(node.successors.size() == 2);
        if (node.successors.size() == 2) {
            CHECK(node.successors[0] == 1);
            CHECK(node.successors[1] == 2);
        }
    }
    CHECK(sawCondBr);

    std::vector<backend::MachineFunction> functions;
    backend::IRTranslator translator;
    CHECK(translator.translate(dags, functions, error));
    CHECK(functions.size() == 1);
    CHECK(functions[0].blocks().size() == 4);
    CHECK(functions[0].blocks()[0].name() == "entry");
}

// FNeg 必须映射成真实指令，不能退化成 Copy。
void testFNegNotCopy() {
    cminus::ir::Context ctx;
    cminus::ir::Module module(ctx, cminus::ir::DataLayout::x86_64(), "fneg");
    cminus::ir::Type* f64 = ctx.floatTy(64);
    cminus::ir::Type* i32 = ctx.intTy(32);
    cminus::ir::Function* fn = module.addFunction(ctx.fnTy(i32, {f64}), "h");
    cminus::ir::Argument* arg = fn->addArgument(f64);
    cminus::ir::BasicBlock* entry = fn->addBlock("entry");

    auto* neg = new cminus::ir::Instruction(cminus::ir::Opcode::FNeg, f64, 1);
    neg->setOperand(0, arg);
    entry->append(neg);
    entry->append(retOf(ctx, ctx.getInt(i32, 0)));

    std::vector<backend::sd::SelectionDAG> dags;
    backend::sd::SelectionDAGBuilder builder;
    std::string error;
    CHECK(builder.build(module, dags, error));

    std::vector<backend::MachineFunction> functions;
    backend::IRTranslator translator;
    CHECK(translator.translate(dags, functions, error));
    CHECK(functions.size() == 1);

    bool sawFNeg = false;
    for (const backend::MachineBasicBlock& block : functions[0].blocks()) {
        for (const backend::MachineInstr& inst : block.instrs()) {
            if (inst.opcode() == backend::MachineInstr::Opcode::FNeg) sawFNeg = true;
        }
    }
    CHECK(sawFNeg);
}

// 结果操作数必须显式标为 def，否则活跃区间会把定义点当使用点。
void testDefFlags() {
    cminus::ir::Context ctx;
    cminus::ir::Module module(ctx, cminus::ir::DataLayout::x86_64(), "defs");
    cminus::ir::Type* i32 = ctx.intTy(32);
    cminus::ir::Function* fn = module.addFunction(ctx.fnTy(i32, {i32}), "k");
    cminus::ir::Argument* arg = fn->addArgument(i32);
    cminus::ir::BasicBlock* entry = fn->addBlock("entry");

    auto* add = bin(ctx, cminus::ir::Opcode::Add, arg, ctx.getInt(i32, 1));
    entry->append(add);
    entry->append(retOf(ctx, add));

    std::vector<backend::MachineFunction> functions;
    backend::CodeGenPassPipeline pipeline;
    std::string error;
    CHECK(pipeline.run(module, functions, error));

    int defs = 0;
    int uses = 0;
    for (const backend::MachineBasicBlock& block : functions[0].blocks()) {
        for (const backend::MachineInstr& inst : block.instrs()) {
            for (const backend::MachineOperand& op : inst.operands()) {
                if (!op.isReg()) continue;
                if (op.isDef()) ++defs;
                else ++uses;
            }
        }
    }
    CHECK(defs > 0);
    CHECK(uses > 0);
}

// 浮点常量按位模式建模；聚合常量（字符串字面量）展开成元素节点。
void testFloatAndAggregateConstants() {
    cminus::ir::Context ctx;
    cminus::ir::Module module(ctx, cminus::ir::DataLayout::x86_64(), "fpagg");
    cminus::ir::Type* f64 = ctx.floatTy(64);
    cminus::ir::Type* i32 = ctx.intTy(32);
    cminus::ir::Function* fn = module.addFunction(ctx.fnTy(i32, {f64}), "m");
    cminus::ir::Argument* arg = fn->addArgument(f64);
    cminus::ir::BasicBlock* entry = fn->addBlock("entry");

    auto* add = new cminus::ir::Instruction(cminus::ir::Opcode::FAdd, f64, 2);
    add->setOperand(0, arg);
    add->setOperand(1, ctx.getFpBits(f64, 0x4000000000000000ull));   // 2.0
    entry->append(add);

    // 字符串字面量的类型：{ptr, i64}
    cminus::ir::Type* strTy = ctx.structTy({ctx.ptrTy(), ctx.intTy(64)});
    cminus::ir::Constant* lit = ctx.getAggregate(
        strTy, {ctx.getNull(ctx.ptrTy()), ctx.getInt(ctx.intTy(64), 5)});
    auto* ext = new cminus::ir::Instruction(cminus::ir::Opcode::ExtractValue,
                                            ctx.intTy(64), 1);
    ext->setOperand(0, lit);
    ext->setImm(1);
    entry->append(ext);
    entry->append(retOf(ctx, ctx.getInt(i32, 0)));

    std::vector<backend::sd::SelectionDAG> dags;
    backend::sd::SelectionDAGBuilder builder;
    std::string error;
    CHECK(builder.build(module, dags, error));
    CHECK(error.empty());
    CHECK(dags.size() == 1);

    bool sawAggregate = false;
    bool sawFpConstant = false;
    for (const backend::sd::SDNode& node : dags[0].nodes()) {
        if (node.kind == backend::sd::NodeKind::ConstantAggregate) {
            sawAggregate = true;
            CHECK(node.operands.size() == 2);
        }
        // 2.0 的位模式
        if (node.kind == backend::sd::NodeKind::Constant &&
            node.width == 64 &&
            node.imm == 0x4000000000000000ll) {
            sawFpConstant = true;
        }
    }
    CHECK(sawAggregate);
    CHECK(sawFpConstant);
}

} // namespace

int main() {
    backend::TargetMachine* target = backend::TargetRegistry::getTarget("x86_64-linux");
    CHECK(target != nullptr);
    if (target) CHECK(target->name() == "X86-64");
    delete target;

    testConstantOperandsKeepOpcode();
    testBlocksAndSuccessors();
    testFNegNotCopy();
    testDefFlags();
    testFloatAndAggregateConstants();

    if (failures) {
        std::fprintf(stderr, "%d 项断言失败\n", failures);
        return 1;
    }
    std::printf("llvm_backend_test passed\n");
    return 0;
}

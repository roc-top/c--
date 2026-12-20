// 调用 ABI 降级的阶段回归。
//
// 锁住四件事：
//   1. 寄存器分配**之前**的机器 IR 就能看到实参位置、返回位置、调用破坏
//      集合和栈上实参的抽象位置；
//   2. 调用之后仍要读取的形参不会被分到调用破坏的寄存器（活跃区间从
//      函数入口开始，而不是从第一次使用开始）；
//   3. 帧布局把出参区放在整帧底部，栈上实参落在 [rsp + 8*k]；
//   4. 尚未支持的实参形态（立即数）仍然明确报错。
#include "backend/CodeGen/CodeGenPassPipeline.h"
#include "backend/CodeGen/MachineFunction.h"
#include "backend/CodeGen/MachineIRPrinter.h"
#include "backend/CodeGen/MachineRegisterInfo.h"
#include "backend/CodeGen/RegAllocGreedy.h"
#include "backend/IRTranslator/IRTranslator.h"
#include "backend/SelectionDAG/SelectionDAG.h"
#include "backend/X86/X86CallLowering.h"
#include "backend/X86/X86FrameLowering.h"
#include "ir/Instruction.h"
#include "ir/Module.h"
#include "ir/Type.h"
#include "ir/Value.h"

#include <cstdio>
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

// int callee(int, int, int, int, int, int, int);   // 声明
// int caller(int x) { return x + callee(1, 2, 3, 4, 5, 6, 7); }
//
// x 在调用之后才被使用：它的活跃区间必须从函数入口开始，否则分配器
// 会把它放在调用破坏的寄存器里，调用返回后读到垃圾。
void buildModule(cminus::ir::Context& ctx, cminus::ir::Module& module) {
    cminus::ir::Type* i32 = ctx.intTy(32);
    cminus::ir::Function* callee = module.addFunction(
        ctx.fnTy(i32, {i32, i32, i32, i32, i32, i32, i32}),
        "callee", /*isDeclaration=*/true);

    cminus::ir::Function* caller =
        module.addFunction(ctx.fnTy(i32, {i32}), "caller");
    cminus::ir::Argument* x = caller->addArgument(i32);
    cminus::ir::BasicBlock* entry = caller->addBlock("entry");

    auto* call = new cminus::ir::Instruction(
        cminus::ir::Opcode::Call, i32, 8);   // 被调用者 + 7 个实参
    call->setOperand(0, callee);
    for (unsigned i = 0; i < 7; ++i)
        call->setOperand(i + 1, ctx.getInt(i32, static_cast<int64_t>(i + 1)));
    entry->append(call);

    auto* add = new cminus::ir::Instruction(cminus::ir::Opcode::Add, i32, 2);
    add->setOperand(0, x);
    add->setOperand(1, call);
    entry->append(add);

    auto* ret = new cminus::ir::Instruction(cminus::ir::Opcode::Ret, i32, 1);
    ret->setOperand(0, add);
    entry->append(ret);
}

// 只做到 IRTranslator，返回调用者的机器函数。
backend::MachineFunction buildMachineFunction(cminus::ir::Context& ctx) {
    cminus::ir::Module module(ctx, cminus::ir::DataLayout::x86_64(), "abi");
    buildModule(ctx, module);

    std::vector<backend::sd::SelectionDAG> dags;
    backend::sd::SelectionDAGBuilder builder;
    std::string error;
    CHECK(builder.build(module, dags, error));
    CHECK(dags.size() == 1);

    std::vector<backend::MachineFunction> functions;
    backend::IRTranslator translator;
    CHECK(translator.translate(dags, functions, error));
    CHECK(functions.size() == 1);
    if (functions.empty()) return backend::MachineFunction("empty");
    return functions.front();
}

const backend::MachineInstr* findCall(const backend::MachineFunction& fn) {
    for (const backend::MachineBasicBlock& block : fn.blocks())
        for (const backend::MachineInstr& inst : block.instrs())
            if (inst.opcode() == backend::MachineInstr::Opcode::Call) return &inst;
    return nullptr;
}

void testPreRegallocCallIR() {
    cminus::ir::Context ctx;
    backend::MachineFunction fn = buildMachineFunction(ctx);

    backend::X86CallLowering lowering;
    std::string error;
    CHECK(lowering.run(fn, error));
    if (!error.empty()) std::fprintf(stderr, "降级失败: %s\n", error.c_str());

    // 验收 1：把分配前的机器 IR 打出来，运行时能直接看到 ABI 位置。
    const std::string dump = backend::formatMachineFunction(fn);
    std::printf("%s", dump.c_str());

    CHECK(dump.find("arg0:rdi") != std::string::npos);
    CHECK(dump.find("arg1:rsi") != std::string::npos);
    CHECK(dump.find("arg2:rdx") != std::string::npos);
    CHECK(dump.find("arg3:rcx") != std::string::npos);
    CHECK(dump.find("arg4:r8") != std::string::npos);
    CHECK(dump.find("arg5:r9") != std::string::npos);
    CHECK(dump.find("ret:rax") != std::string::npos);
    CHECK(dump.find("clobber(rax)") != std::string::npos);
    CHECK(dump.find("clobber(r11)") != std::string::npos);
    // 第 7 个实参走栈：抽象位置 outgoing(0)。
    CHECK(dump.find("outgoing(0)") != std::string::npos);

    const backend::MachineInstr* call = findCall(fn);
    CHECK(call != nullptr);
    if (!call) return;

    unsigned fixedArgs = 0;
    unsigned fixedReturns = 0;
    unsigned clobbers = 0;
    for (const backend::MachineOperand& op : call->operands()) {
        if (op.isFixedArg()) ++fixedArgs;
        if (op.isFixedReturn()) ++fixedReturns;
        if (op.isPhysicalReg() && op.isDef() && op.isImplicit() &&
            op.reg() >= backend::MachineRegisterInfo::PHYS_RAX &&
            op.reg() <= backend::MachineRegisterInfo::PHYS_R15)
            ++clobbers;
    }
    CHECK(fixedArgs == 6);
    CHECK(fixedReturns == 1);
    CHECK(clobbers == 9);

    // 栈上实参在调用之前先落进抽象出参区。
    bool sawStoreToOutgoing = false;
    for (const backend::MachineBasicBlock& block : fn.blocks()) {
        for (const backend::MachineInstr& inst : block.instrs()) {
            if (inst.opcode() != backend::MachineInstr::Opcode::Store) continue;
            for (const backend::MachineOperand& op : inst.operands())
                if (op.isOutgoingArg()) sawStoreToOutgoing = true;
        }
    }
    CHECK(sawStoreToOutgoing);
}

void testArgumentLiveAcrossCall() {
    cminus::ir::Context ctx;
    backend::MachineFunction fn = buildMachineFunction(ctx);
    CHECK(fn.argumentRegisters().size() == 1);

    backend::X86CallLowering lowering;
    std::string error;
    CHECK(lowering.run(fn, error));

    backend::RAGreedy allocation;
    CHECK(allocation.run(fn, error));
    if (fn.argumentRegisters().empty()) return;

    const unsigned argReg = fn.argumentRegisters().front();
    auto assigned = allocation.result().assigned.find(argReg);
    CHECK(assigned != allocation.result().assigned.end());
    if (assigned == allocation.result().assigned.end()) return;

    // 调用之后仍要用的形参不能落在调用破坏的寄存器里。
    bool clobbered = false;
    for (unsigned r : backend::MachineRegisterInfo::kCallClobberedRegisters)
        if (assigned->second == r) clobbered = true;
    CHECK(!clobbered);
}

void testFrameOutgoingArea() {
    cminus::ir::Context ctx;
    cminus::ir::Module module(ctx, cminus::ir::DataLayout::x86_64(), "abi");
    buildModule(ctx, module);

    std::vector<backend::MachineFunction> functions;
    backend::CodeGenPassPipeline pipeline;
    std::string error;
    CHECK(pipeline.run(module, functions, error));
    CHECK(functions.size() == 1);
    if (functions.empty()) return;

    const backend::MachineFunction& fn = functions.front();
    CHECK(fn.frameSize() % 16 == 0);
    CHECK(fn.hasOutgoingArgBase());
    // 出参区紧贴 rsp：第一个栈上实参就在 rbp - frameSize。
    CHECK(fn.outgoingArgOffset(0) == -static_cast<int32_t>(fn.frameSize()));

    unsigned leftoverVregs = 0;
    unsigned leftoverOutgoing = 0;
    unsigned leftoverFrameIndex = 0;
    for (const backend::MachineBasicBlock& block : fn.blocks())
        for (const backend::MachineInstr& inst : block.instrs())
            for (const backend::MachineOperand& op : inst.operands()) {
                if (op.isVirtualReg()) ++leftoverVregs;
                if (op.isOutgoingArg()) ++leftoverOutgoing;
                if (op.isFrameIndex()) ++leftoverFrameIndex;
            }
    CHECK(leftoverVregs == 0);
    CHECK(leftoverOutgoing == 0);
    CHECK(leftoverFrameIndex == 0);
}

void testWin64ExternThunk() {
    backend::MachineFunction fn("cm_ffi_thunk_0");
    backend::MachineBasicBlock& block = fn.addBlock("entry");
    backend::MachineInstr call(backend::MachineInstr::Opcode::Call, 64);
    backend::MachineOperand dest = backend::MachineOperand::reg(1);
    dest.setDef();
    call.addOperand(dest);
    call.addOperand(backend::MachineOperand::functionAddress("ffi_mixed"));
    // int, double, int, float, int64, int64：前四槽寄存器，后两个在 shadow 之后。
    for (unsigned i = 0; i < 6; ++i) {
        backend::MachineOperand arg = backend::MachineOperand::reg(10 + i);
        const bool floating = i == 1 || i == 3;
        arg.setValueWidth(i == 3 ? 32 : 64);
        if (floating) arg.setFloat();
        call.addOperand(arg);
    }
    block.push(call);

    backend::X86CallLowering lowering(true);
    std::string error;
    CHECK(lowering.run(fn, error));
    CHECK(error.empty());
    CHECK(fn.win64Shadow() == 32);

    const std::string dump = backend::formatMachineFunction(fn);
    CHECK(dump.find("arg0:rcx") != std::string::npos);
    CHECK(dump.find("arg2:r8") != std::string::npos);
    CHECK(dump.find("arg4:r9") == std::string::npos);
    CHECK(dump.find("outgoing(0)") != std::string::npos);
    CHECK(dump.find("outgoing(1)") != std::string::npos);

    const backend::MachineInstr* lowered = findCall(fn);
    CHECK(lowered != nullptr);
    if (!lowered) return;
    unsigned xmm1 = 0, xmm3 = 0, stack = 0;
    for (const backend::MachineOperand& op : lowered->operands()) {
        if (!op.isFixedArg()) continue;
        if (op.fixedArgIndex() == 1 && op.reg() == backend::MachineRegisterInfo::PHYS_XMM1) ++xmm1;
        if (op.fixedArgIndex() == 3 && op.reg() == backend::MachineRegisterInfo::PHYS_XMM3) ++xmm3;
    }
    CHECK(xmm1 == 1);
    CHECK(xmm3 == 1);
    for (const backend::MachineBasicBlock& b : fn.blocks())
        for (const backend::MachineInstr& inst : b.instrs())
            for (const backend::MachineOperand& op : inst.operands())
                if (op.isOutgoingArg()) ++stack;
    CHECK(stack == 2);

    backend::X86FrameLowering frames;
    CHECK(frames.run(fn, error));
    CHECK(error.empty());
    CHECK(fn.frameSize() % 16 == 0);
    CHECK(fn.frameSize() >= 48);
    CHECK(fn.outgoingArgOffset(0) == -static_cast<int32_t>(fn.frameSize()) + 32);
    CHECK(fn.outgoingArgOffset(1) == -static_cast<int32_t>(fn.frameSize()) + 40);

    // 同目标上的普通函数仍走 SysV，不预留 shadow。
    cminus::ir::Context ctx;
    backend::MachineFunction plain = buildMachineFunction(ctx);
    backend::X86CallLowering sysv(true);
    CHECK(sysv.run(plain, error));
    CHECK(plain.win64Shadow() == 0);
    CHECK(backend::formatMachineFunction(plain).find("arg0:rdi") != std::string::npos);
}

void testUnsupportedArgumentKeepsDiagnostic() {
    backend::MachineFunction fn("bad");
    backend::MachineBasicBlock& block = fn.addBlock("entry");
    backend::MachineInstr call(backend::MachineInstr::Opcode::Call, 32);
    backend::MachineOperand dest = backend::MachineOperand::reg(1);
    dest.setDef();
    call.addOperand(dest);
    call.addOperand(backend::MachineOperand::reg(2));       // 被调用者
    call.addOperand(backend::MachineOperand::imm(7));       // 立即数实参
    block.push(call);

    backend::X86CallLowering lowering;
    std::string error;
    CHECK(!lowering.run(fn, error));
    CHECK(error.find("实参必须是虚拟寄存器") != std::string::npos);
}

// 虚拟寄存器编号可以超过 63。以前物理寄存器从 64 开始，函数超过 63 个
// DAG 节点时虚拟寄存器会撞进物理区间，被当成 rax/rcx 之类，分配器直接
// 跳过它们，产物是错的（或指令选择报「实参不是寄存器」）。
void testLargeFunctionKeepsVirtualSpace() {
    CHECK(backend::MachineOperand::isVirtualRegister(64));
    CHECK(backend::MachineOperand::isVirtualRegister(200));
    CHECK(!backend::MachineOperand::isVirtualRegister(
        backend::MachineRegisterInfo::PHYS_RAX));
    CHECK(backend::MachineOperand::isPhysicalRegister(
        backend::MachineRegisterInfo::PHYS_RAX));

    cminus::ir::Context ctx;
    cminus::ir::Module module(ctx, cminus::ir::DataLayout::x86_64(), "large");
    cminus::ir::Type* i32 = ctx.intTy(32);
    cminus::ir::Function* fn = module.addFunction(ctx.fnTy(i32, {}), "large");
    cminus::ir::BasicBlock* entry = fn->addBlock("entry");

    std::vector<cminus::ir::Instruction*> values;
    for (int i = 0; i < 80; ++i) {
        auto* add = new cminus::ir::Instruction(cminus::ir::Opcode::Add, i32, 2);
        add->setOperand(0, ctx.getInt(i32, i));
        add->setOperand(1, ctx.getInt(i32, i + 1));
        entry->append(add);
        values.push_back(add);
    }
    cminus::ir::Value* acc = values.front();
    for (size_t i = 1; i < values.size(); ++i) {
        auto* add = new cminus::ir::Instruction(cminus::ir::Opcode::Add, i32, 2);
        add->setOperand(0, acc);
        add->setOperand(1, values[i]);
        entry->append(add);
        acc = add;
    }
    auto* ret = new cminus::ir::Instruction(cminus::ir::Opcode::Ret, i32, 1);
    ret->setOperand(0, acc);
    entry->append(ret);

    std::vector<backend::MachineFunction> functions;
    backend::CodeGenPassPipeline pipeline;
    std::string error;
    CHECK(pipeline.run(module, functions, error));
    CHECK(functions.size() == 1);
    if (functions.empty()) return;

    unsigned leftoverVregs = 0;
    unsigned bogusPhysical = 0;
    for (const backend::MachineBasicBlock& block : functions.front().blocks())
        for (const backend::MachineInstr& inst : block.instrs())
            for (const backend::MachineOperand& op : inst.operands()) {
                if (!op.isReg()) continue;
                if (op.isVirtualReg()) {
                    ++leftoverVregs;
                } else if (op.reg() < backend::MachineRegisterInfo::PHYS_RAX ||
                           op.reg() > backend::MachineRegisterInfo::PHYS_R15) {
                    ++bogusPhysical;
                }
            }
    CHECK(leftoverVregs == 0);
    CHECK(bogusPhysical == 0);
}

} // namespace

int main() {
    testPreRegallocCallIR();
    testArgumentLiveAcrossCall();
    testFrameOutgoingArea();
    testWin64ExternThunk();
    testUnsupportedArgumentKeepsDiagnostic();
    testLargeFunctionKeepsVirtualSpace();

    if (failures) {
        std::fprintf(stderr, "%d 项断言失败\n", failures);
        return 1;
    }
    std::printf("abi_lowering_test passed\n");
    return 0;
}

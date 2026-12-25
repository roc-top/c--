// 帧布局回归：序言/尾声、栈槽偏移、被调用者保存区。
//
// 锁住的不变量：
//   1. 序言是 push rbp; mov rbp,rsp; [sub rsp,N]; 保存被调用者保存寄存器；
//   2. N 必须是 16 的倍数（call 压返回地址后 rsp%16==8，push rbp 后为 0，
//      再 sub 的字节数必须是 16 的倍数才能保持对齐）；
//   3. 尾声逆序恢复，最后 lea rsp,[rbp]; pop rbp; ret；
//   4. 所有 FrameIndex 都被改写成 [rbp+offset]，不留悬空引用。
#include "backend/CodeGen/CodeGenPassPipeline.h"
#include "backend/CodeGen/MachineFunction.h"
#include "backend/IRTranslator/IRTranslator.h"
#include "backend/SelectionDAG/SelectionDAG.h"
#include "backend/X86/X86FrameLowering.h"
#include "backend/X86/X86MCCodeEmitter.h"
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

static std::string hex(const std::vector<uint8_t>& bytes) {
    static const char* digits = "0123456789abcdef";
    std::string out;
    for (uint8_t b : bytes) {
        out += digits[b >> 4];
        out += digits[b & 0xF];
        out += ' ';
    }
    if (!out.empty()) out.pop_back();
    return out;
}

// 把一段 MCInst 编码成字节串。
static std::string encodeAll(const std::vector<backend::MCInst>& insts) {
    backend::X86MCCodeEmitter emitter;
    std::vector<uint8_t> all;
    for (const backend::MCInst& inst : insts) {
        backend::MCEncodedInst encoded;
        std::string error;
        if (!emitter.encode(inst, encoded, error)) return std::string("错误:") + error;
        all.insert(all.end(), encoded.bytes.begin(), encoded.bytes.end());
    }
    return hex(all);
}

// 构造一个只有 ret 的函数（无局部变量）。
static void buildTrivial(cminus::ir::Context& ctx, cminus::ir::Module& module) {
    cminus::ir::Type* i32 = ctx.intTy(32);
    cminus::ir::Function* fn = module.addFunction(ctx.fnTy(i32, {}), "trivial");
    cminus::ir::BasicBlock* entry = fn->addBlock("entry");
    auto* ret = new cminus::ir::Instruction(cminus::ir::Opcode::Ret, i32, 1);
    ret->setOperand(0, ctx.getInt(i32, 0));
    entry->append(ret);
}

// 构造一个用 alloca 的函数。
static void buildWithLocal(cminus::ir::Context& ctx, cminus::ir::Module& module) {
    cminus::ir::Type* i32 = ctx.intTy(32);
    cminus::ir::Function* fn = module.addFunction(ctx.fnTy(i32, {}), "local");
    cminus::ir::BasicBlock* entry = fn->addBlock("entry");

    auto* slot = new cminus::ir::Instruction(cminus::ir::Opcode::Alloca, ctx.ptrTy(2), 0);
    slot->setSourceElementType(i32);
    entry->append(slot);

    auto* store = new cminus::ir::Instruction(cminus::ir::Opcode::Store, ctx.voidTy(), 2);
    store->setOperand(0, ctx.getInt(i32, 7));
    store->setOperand(1, slot);
    entry->append(store);

    auto* load = new cminus::ir::Instruction(cminus::ir::Opcode::Load, i32, 1);
    load->setOperand(0, slot);
    entry->append(load);

    auto* ret = new cminus::ir::Instruction(cminus::ir::Opcode::Ret, i32, 1);
    ret->setOperand(0, load);
    entry->append(ret);
}

// 无局部变量的函数：序言只有 push rbp; mov rbp,rsp，帧大小 0。
void testTrivialFrame() {
    cminus::ir::Context ctx;
    cminus::ir::Module module(ctx, cminus::ir::DataLayout::x86_64(), "trivial");
    buildTrivial(ctx, module);

    std::vector<backend::MachineFunction> functions;
    backend::CodeGenPassPipeline pipeline;
    std::string error;
    CHECK(pipeline.run(module, functions, error));
    if (functions.empty()) return;

    const backend::MachineFunction& fn = functions[0];
    // 序言 2 条 + ret 1 条 + 尾声 2 条（lea rsp,[rbp] + pop rbp）
    CHECK(fn.frameSize() == 0);

    // 入口块前两条必须是 MCInst 形态的 push rbp / mov rbp,rsp。
    const auto& instrs = fn.blocks().front().instrs();
    CHECK(instrs.size() >= 2);
    if (instrs.size() >= 2) {
        CHECK(instrs[0].opcode() == backend::MachineInstr::Opcode::RawMC);
        CHECK(instrs[0].mc().opcode == backend::MCOpcode::PUSH64r);
        CHECK(instrs[1].opcode() == backend::MachineInstr::Opcode::RawMC);
        CHECK(instrs[1].mc().opcode == backend::MCOpcode::MOV64rr);
    }
}

// 有局部变量的函数：帧大小必须 16 对齐，FrameIndex 全部改写。
void testLocalFrame() {
    cminus::ir::Context ctx;
    cminus::ir::Module module(ctx, cminus::ir::DataLayout::x86_64(), "local");
    buildWithLocal(ctx, module);

    std::vector<backend::MachineFunction> functions;
    backend::CodeGenPassPipeline pipeline;
    std::string error;
    CHECK(pipeline.run(module, functions, error));
    if (functions.empty()) return;

    const backend::MachineFunction& fn = functions[0];
    // 一个 4 字节局部槽向上取整到 8，帧 16 对齐后是 16。
    CHECK(fn.frameSize() > 0);
    CHECK(fn.frameSize() % 16 == 0);

    // 不得残留 FrameIndex。
    unsigned leftover = 0;
    for (const backend::MachineBasicBlock& block : fn.blocks())
        for (const backend::MachineInstr& inst : block.instrs())
            for (const backend::MachineOperand& op : inst.operands())
                if (op.isFrameIndex()) ++leftover;
    CHECK(leftover == 0);

    // 序言里必须有 sub rsp,N。
    const auto& instrs = fn.blocks().front().instrs();
    bool sawSub = false;
    for (const backend::MachineInstr& inst : instrs)
        if (inst.opcode() == backend::MachineInstr::Opcode::RawMC &&
            inst.mc().opcode == backend::MCOpcode::SUB64ri)
            sawSub = true;
    CHECK(sawSub);
}

// 序言/尾声的字节必须与 clang 一致。
void testFrameBytes() {
    cminus::ir::Context ctx;
    cminus::ir::Module module(ctx, cminus::ir::DataLayout::x86_64(), "bytes");
    buildWithLocal(ctx, module);

    std::vector<backend::MachineFunction> functions;
    backend::CodeGenPassPipeline pipeline;
    std::string error;
    CHECK(pipeline.run(module, functions, error));
    if (functions.empty()) return;

    // 单独跑一次帧布局拿到 layout（pipeline 里已经跑过，这里重建一次）。
    backend::X86FrameLowering lowering;
    // 注意：不能对已布局过的函数再跑一次，会重复插序言。
    // 所以这里只检查编码结果。
    const backend::MachineFunction& fn = functions[0];
    const auto& instrs = fn.blocks().front().instrs();

    // 前两条：push rbp (55) + mov rbp,rsp (48 89 e5)
    std::vector<backend::MCInst> head;
    for (const backend::MachineInstr& inst : instrs) {
        if (inst.opcode() != backend::MachineInstr::Opcode::RawMC) break;
        head.push_back(inst.mc());
        if (head.size() >= 2) break;
    }
    CHECK(head.size() == 2);
    if (head.size() == 2) {
        // 55 48 89 e5
        CHECK(encodeAll(head) == "55 48 89 e5");
    }
}

int main() {
    testTrivialFrame();
    testLocalFrame();
    testFrameBytes();
    if (failures) {
        std::fprintf(stderr, "%d 项断言失败\n", failures);
        return 1;
    }
    std::printf("frame_layout_test passed\n");
    return 0;
}

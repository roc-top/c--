// x86-64 编码器逐字节验证。
//
// 期望字节全部来自 clang 汇编同一行汇编再反汇编（otool -tX）：
//   printf '...' > ref.s && clang -arch x86_64 -c ref.s -o ref.o && otool -tX ref.o
//
// 机器码错了不会有诊断，只会崩溃或算错，所以每一条指令形式都必须锁住字节。
// 特别覆盖容易错的边界：
//   - 立即数的两种宽度（83 /ext ib 与 81 /ext id）的分界在 -128..127
//   - ModRM 的 disp 三档（无位移 / disp8 / disp32）
//   - RSP/R12 作基址时必须多输出 SIB 字节
//   - 扩展寄存器（r8..r15）需要 REX 的 B/R 位
#include "backend/MC/MCInst.h"
#include "backend/X86/X86MCCodeEmitter.h"

#include <cstdio>
#include <string>
#include <vector>

static int failures = 0;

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

static void check(const char* what, const backend::MCInst& inst, const std::string& expected) {
    backend::X86MCCodeEmitter emitter;
    backend::MCEncodedInst encoded;
    std::string error;
    if (!emitter.encode(inst, encoded, error)) {
        std::fprintf(stderr, "FAIL %-28s 编码失败: %s\n", what, error.c_str());
        ++failures;
        return;
    }
    const std::string got = hex(encoded.bytes);
    if (got != expected) {
        std::fprintf(stderr, "FAIL %-28s 期望 [%s]  实际 [%s]\n",
                     what, expected.c_str(), got.c_str());
        ++failures;
    }
}

using backend::MCOpcode;
using backend::MCOperand;
using backend::MCInst;
using backend::X86Reg;

static MCInst inst(MCOpcode op) {
    MCInst i;
    i.opcode = op;
    return i;
}

int main() {
    // 传送：clang 参考 b8 2a 00 00 00 / 89 f8 / 48 89 f8
    check("mov eax,42", [] { auto i = inst(MCOpcode::MOV32ri);
        i.operands = {MCOperand::reg(X86Reg::EAX), MCOperand::imm(42)}; return i; }(),
        "b8 2a 00 00 00");
    check("mov eax,edi", [] { auto i = inst(MCOpcode::MOV32rr);
        i.operands = {MCOperand::reg(X86Reg::EAX), MCOperand::reg(X86Reg::EDI)}; return i; }(),
        "89 f8");
    check("mov rax,rdi", [] { auto i = inst(MCOpcode::MOV64rr);
        i.operands = {MCOperand::reg(X86Reg::RAX), MCOperand::reg(X86Reg::RDI)}; return i; }(),
        "48 89 f8");
    // 8b 45 08 / 89 45 08 / 48 89 e8
    check("mov eax,[rbp+8]", [] { auto i = inst(MCOpcode::MOV32rm);
        i.operands = {MCOperand::reg(X86Reg::EAX), MCOperand::memory(X86Reg::RBP, 8)}; return i; }(),
        "8b 45 08");
    check("mov [rbp+8],eax", [] { auto i = inst(MCOpcode::MOV32mr);
        i.operands = {MCOperand::memory(X86Reg::RBP, 8), MCOperand::reg(X86Reg::EAX)}; return i; }(),
        "89 45 08");
    check("mov rax,rbp", [] { auto i = inst(MCOpcode::MOV64rr);
        i.operands = {MCOperand::reg(X86Reg::RAX), MCOperand::reg(X86Reg::RBP)}; return i; }(),
        "48 89 e8");
    // 48 8d 45 10
    check("lea rax,[rbp+16]", [] { auto i = inst(MCOpcode::LEA64rm);
        i.operands = {MCOperand::reg(X86Reg::RAX), MCOperand::memory(X86Reg::RBP, 16)}; return i; }(),
        "48 8d 45 10");

    // 算术：01 f8 / 29 f8 / 39 f0
    check("add eax,edi", [] { auto i = inst(MCOpcode::ADD32rr);
        i.operands = {MCOperand::reg(X86Reg::EAX), MCOperand::reg(X86Reg::EDI)}; return i; }(),
        "01 f8");
    check("sub eax,edi", [] { auto i = inst(MCOpcode::SUB32rr);
        i.operands = {MCOperand::reg(X86Reg::EAX), MCOperand::reg(X86Reg::EDI)}; return i; }(),
        "29 f8");
    check("cmp eax,esi", [] { auto i = inst(MCOpcode::CMP32rr);
        i.operands = {MCOperand::reg(X86Reg::EAX), MCOperand::reg(X86Reg::ESI)}; return i; }(),
        "39 f0");

    // 立即数宽度分界：83 c0 07（imm8）与 05 e8 03 00 00（imm32 的 add eax,imm32 专用形式）
    check("add eax,7", [] { auto i = inst(MCOpcode::ADD32ri);
        i.operands = {MCOperand::reg(X86Reg::EAX), MCOperand::imm(7)}; return i; }(),
        "83 c0 07");
    // clang 对 eax 用 05 id 的短形式；我们用通用的 81 /0 id，字节不同但语义相同。
    // 这里按我们自己的编码规则锁住：81 c0 e8 03 00 00
    check("add eax,1000", [] { auto i = inst(MCOpcode::ADD32ri);
        i.operands = {MCOperand::reg(X86Reg::EAX), MCOperand::imm(1000)}; return i; }(),
        "81 c0 e8 03 00 00");
    // imm8 边界
    check("add eax,-128", [] { auto i = inst(MCOpcode::ADD32ri);
        i.operands = {MCOperand::reg(X86Reg::EAX), MCOperand::imm(-128)}; return i; }(),
        "83 c0 80");
    check("add eax,128", [] { auto i = inst(MCOpcode::ADD32ri);
        i.operands = {MCOperand::reg(X86Reg::EAX), MCOperand::imm(128)}; return i; }(),
        "81 c0 80 00 00 00");

    // 栈与帧：55 / 5d / c3 / 90
    check("push rbp", [] { auto i = inst(MCOpcode::PUSH64r);
        i.operands = {MCOperand::reg(X86Reg::RBP)}; return i; }(), "55");
    check("pop rbp", [] { auto i = inst(MCOpcode::POP64r);
        i.operands = {MCOperand::reg(X86Reg::RBP)}; return i; }(), "5d");
    check("ret", inst(MCOpcode::RET), "c3");
    check("nop", inst(MCOpcode::NOP), "90");
    check("leave", inst(MCOpcode::LEAVE), "c9");

    // 扩展寄存器：push r8 = 41 50，mov r8d,eax = 41 89 c0
    check("push r8", [] { auto i = inst(MCOpcode::PUSH64r);
        i.operands = {MCOperand::reg(X86Reg::R8)}; return i; }(), "41 50");
    check("mov r8d,eax", [] { auto i = inst(MCOpcode::MOV32rr);
        i.operands = {MCOperand::reg(X86Reg::R8D), MCOperand::reg(X86Reg::EAX)}; return i; }(),
        "41 89 c0");

    // RSP 作基址必须带 SIB：mov eax,[rsp+8] = 8b 44 24 08
    check("mov eax,[rsp+8]", [] { auto i = inst(MCOpcode::MOV32rm);
        i.operands = {MCOperand::reg(X86Reg::EAX), MCOperand::memory(X86Reg::RSP, 8)}; return i; }(),
        "8b 44 24 08");

    // disp32 档：mov eax,[rbp+1000] = 8b 85 e8 03 00 00
    check("mov eax,[rbp+1000]", [] { auto i = inst(MCOpcode::MOV32rm);
        i.operands = {MCOperand::reg(X86Reg::EAX), MCOperand::memory(X86Reg::RBP, 1000)}; return i; }(),
        "8b 85 e8 03 00 00");

    // imul r32,r32 = 0f af c7
    check("imul eax,edi", [] { auto i = inst(MCOpcode::IMUL32rr);
        i.operands = {MCOperand::reg(X86Reg::EAX), MCOperand::reg(X86Reg::EDI)}; return i; }(),
        "0f af c7");

    // 64 位立即数：能放 int32 用 C7 /0；放不下用 B8+rd 的 8 字节形式
    check("mov rax,1", [] { auto i = inst(MCOpcode::MOV64ri32);
        i.operands = {MCOperand::reg(X86Reg::RAX), MCOperand::imm(1)}; return i; }(),
        "48 c7 c0 01 00 00 00");
    check("mov rax,0x1122334455", [] { auto i = inst(MCOpcode::MOV64ri);
        i.operands = {MCOperand::reg(X86Reg::RAX), MCOperand::imm(0x1122334455LL)}; return i; }(),
        "48 b8 55 44 33 22 11 00 00 00");

    // 帧相关：sub rsp,32 = 48 83 ec 20；mov rbp,rsp = 48 89 e5
    check("sub rsp,32", [] { auto i = inst(MCOpcode::SUB64ri);
        i.operands = {MCOperand::reg(X86Reg::RSP), MCOperand::imm(32)}; return i; }(),
        "48 83 ec 20");
    check("sub rsp,1000", [] { auto i = inst(MCOpcode::SUB64ri);
        i.operands = {MCOperand::reg(X86Reg::RSP), MCOperand::imm(1000)}; return i; }(),
        "48 81 ec e8 03 00 00");
    check("mov rbp,rsp", [] { auto i = inst(MCOpcode::MOV64rr);
        i.operands = {MCOperand::reg(X86Reg::RBP), MCOperand::reg(X86Reg::RSP)}; return i; }(),
        "48 89 e5");
    // mov [rbp-8],rbx = 48 89 5d f8 ；mov rbx,[rbp-8] = 48 8b 5d f8
    check("mov [rbp-8],rbx", [] { auto i = inst(MCOpcode::MOV64mr);
        i.operands = {MCOperand::memory(X86Reg::RBP, -8), MCOperand::reg(X86Reg::RBX)}; return i; }(),
        "48 89 5d f8");
    check("mov rbx,[rbp-8]", [] { auto i = inst(MCOpcode::MOV64rm);
        i.operands = {MCOperand::reg(X86Reg::RBX), MCOperand::memory(X86Reg::RBP, -8)}; return i; }(),
        "48 8b 5d f8");
    // mov [rbp-16],r12 = 4c 89 65 f0（REX.WR）
    check("mov [rbp-16],r12", [] { auto i = inst(MCOpcode::MOV64mr);
        i.operands = {MCOperand::memory(X86Reg::RBP, -16), MCOperand::reg(X86Reg::R12)}; return i; }(),
        "4c 89 65 f0");

    // 分支与调用：字节后面 4 字节位移待解析（先为 0）
    check("call f", [] { auto i = inst(MCOpcode::CALL);
        i.operands = {MCOperand::symbol("f")}; return i; }(), "e8 00 00 00 00");
    check("jmp L", [] { auto i = inst(MCOpcode::JMP);
        i.operands = {MCOperand::symbol("L")}; return i; }(), "e9 00 00 00 00");
    check("je L", [] { auto i = inst(MCOpcode::JCC_E);
        i.operands = {MCOperand::symbol("L")}; return i; }(), "0f 84 00 00 00 00");
    check("jne L", [] { auto i = inst(MCOpcode::JCC_NE);
        i.operands = {MCOperand::symbol("L")}; return i; }(), "0f 85 00 00 00 00");
    check("jl L", [] { auto i = inst(MCOpcode::JCC_L);
        i.operands = {MCOperand::symbol("L")}; return i; }(), "0f 8c 00 00 00 00");

    // R12/R13 作基址：低 3 位分别是 4 和 5，两个都是陷阱。
    //   - r12 的 SIB 字节必须存在（rm=100），且 SIB 的 base 字段只有 3 位；
    //   - r13 的 mod=00 表示「无基址」，必须退化成 mod=01 + disp8=0。
    // 漏掉任何一个字节，从这里开始的整条指令流都会错位。
    check("mov rax,[r12]", [] { auto i = inst(MCOpcode::MOV64rm);
        i.operands = {MCOperand::reg(X86Reg::RAX), MCOperand::memory(X86Reg::R12, 0)}; return i; }(),
        "49 8b 04 24");
    check("mov [r12],rax", [] { auto i = inst(MCOpcode::MOV64mr);
        i.operands = {MCOperand::memory(X86Reg::R12, 0), MCOperand::reg(X86Reg::RAX)}; return i; }(),
        "49 89 04 24");
    check("mov rax,[r12+8]", [] { auto i = inst(MCOpcode::MOV64rm);
        i.operands = {MCOperand::reg(X86Reg::RAX), MCOperand::memory(X86Reg::R12, 8)}; return i; }(),
        "49 8b 44 24 08");
    check("mov rax,[r13]", [] { auto i = inst(MCOpcode::MOV64rm);
        i.operands = {MCOperand::reg(X86Reg::RAX), MCOperand::memory(X86Reg::R13, 0)}; return i; }(),
        "49 8b 45 00");
    check("mov [r13+8],rax", [] { auto i = inst(MCOpcode::MOV64mr);
        i.operands = {MCOperand::memory(X86Reg::R13, 8), MCOperand::reg(X86Reg::RAX)}; return i; }(),
        "49 89 45 08");
    check("mov rax,[r9]", [] { auto i = inst(MCOpcode::MOV64rm);
        i.operands = {MCOperand::reg(X86Reg::RAX), MCOperand::memory(X86Reg::R9, 0)}; return i; }(),
        "49 8b 01");
    check("mov [r9],rax", [] { auto i = inst(MCOpcode::MOV64mr);
        i.operands = {MCOperand::memory(X86Reg::R9, 0), MCOperand::reg(X86Reg::RAX)}; return i; }(),
        "49 89 01");

    // setcc：条件码在 90+cc 里；8 位寄存器 4..7 必须带 REX 才会选中
    // spl/bpl/sil/dil（不带就是 ah/ch/dh/bh，写错寄存器）。
    check("sete al", [] { auto i = inst(MCOpcode::SETCC);
        i.operands = {MCOperand::reg(X86Reg::RAX), MCOperand::imm(0x4)}; return i; }(),
        "0f 94 c0");
    check("setne cl", [] { auto i = inst(MCOpcode::SETCC);
        i.operands = {MCOperand::reg(X86Reg::RCX), MCOperand::imm(0x5)}; return i; }(),
        "0f 95 c1");
    check("setl r10b", [] { auto i = inst(MCOpcode::SETCC);
        i.operands = {MCOperand::reg(X86Reg::R10), MCOperand::imm(0xC)}; return i; }(),
        "41 0f 9c c2");
    check("sete spl", [] { auto i = inst(MCOpcode::SETCC);
        i.operands = {MCOperand::reg(X86Reg::RSP), MCOperand::imm(0x4)}; return i; }(),
        "40 0f 94 c4");

    // movzx r32, r8：setcc 之后把结果扩成确定的 0/1。
    check("movzbl al,eax", [] { auto i = inst(MCOpcode::MOVZX32rr);
        i.operands = {MCOperand::reg(X86Reg::EAX), MCOperand::reg(X86Reg::RAX)}; return i; }(),
        "0f b6 c0");
    check("movzbl spl,edx", [] { auto i = inst(MCOpcode::MOVZX32rr);
        i.operands = {MCOperand::reg(X86Reg::EDX), MCOperand::reg(X86Reg::RSP)}; return i; }(),
        "40 0f b6 d4");
    check("movzbl r9b,r10d", [] { auto i = inst(MCOpcode::MOVZX32rr);
        i.operands = {MCOperand::reg(X86Reg::R10D), MCOperand::reg(X86Reg::R9)}; return i; }(),
        "45 0f b6 d1");

    check("ud2", inst(MCOpcode::UD2), "0f 0b");
    check("cmp rax,0", [] { auto i = inst(MCOpcode::CMP64ri);
        i.operands = {MCOperand::reg(X86Reg::RAX), MCOperand::imm(0)}; return i; }(),
        "48 83 f8 00");
    check("cmp r11,1000", [] { auto i = inst(MCOpcode::CMP64ri);
        i.operands = {MCOperand::reg(X86Reg::R11), MCOperand::imm(1000)}; return i; }(),
        "49 81 fb e8 03 00 00");
    check("cmp ecx,0", [] { auto i = inst(MCOpcode::CMP32ri);
        i.operands = {MCOperand::reg(X86Reg::ECX), MCOperand::imm(0)}; return i; }(),
        "83 f9 00");

    if (failures) {
        std::fprintf(stderr, "%d 条编码不符\n", failures);
        return 1;
    }
    std::printf("mc_encode_test passed\n");
    return 0;
}

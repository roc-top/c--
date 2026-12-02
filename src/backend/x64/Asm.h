// Asm.h：x86-64 指令编码器的声明
// x86-64 机器码汇编器：只含代码生成器用到的指令子集。
#ifndef backend_x64_Asm_h
#define backend_x64_Asm_h

#include <cstdint>
#include <initializer_list>
#include <string>
#include <vector>

#include "../obj/Object.h"

namespace backend {
namespace x64 {

enum GPR : int {
    RAX = 0, RCX, RDX, RBX, RSP, RBP, RSI, RDI,
    R8, R9, R10, R11, R12, R13, R14, R15
};

// 内存操作数形式：[base + disp]
struct Mem {
    int base = RBP;
    int32_t disp = 0;
};

inline Mem mem(int base, int32_t disp) { Mem m; m.base = base; m.disp = disp; return m; }

// setcc / jcc 的条件码（低四位）
enum CC : int {
    CC_O = 0, CC_NO = 1, CC_B = 2, CC_AE = 3, CC_E = 4, CC_NE = 5, CC_BE = 6, CC_A = 7,
    CC_S = 8, CC_NS = 9, CC_P = 10, CC_NP = 11, CC_L = 12, CC_GE = 13, CC_LE = 14, CC_G = 15
};

class Asm {
public:
    struct SymReloc {
        uint32_t offset;
        std::string symbol;
        obj::RelocKind kind;
        int64_t addend;
    };

    std::vector<uint8_t> code;
    std::vector<SymReloc> relocs;

    size_t size() const { return code.size(); }
    void alignTo(size_t alignment);

    // 标签：函数内有效，resolveLabels() 之后清空。
    int newLabel();
    void bind(int label);
    void resolveLabels();

    // 原始字节
    void u8(uint8_t v) { code.push_back(v); }
    void u32(uint32_t v);
    void u64(uint64_t v);

    // 通用编码：[前缀] [REX] 操作码 ModRM...
    void opM(uint8_t prefix, bool w, std::initializer_list<uint8_t> opc, int reg, Mem m, bool byteReg = false);
    void opR(uint8_t prefix, bool w, std::initializer_list<uint8_t> opc, int reg, int rm, bool byteReg = false);
    void opRip(uint8_t prefix, bool w, std::initializer_list<uint8_t> opc, int reg, const std::string& symbol);

    // 整数传送
    void movRM(int reg, Mem m)        { opM(0, true, {0x8B}, reg, m); }
    void movMR(Mem m, int reg)        { opM(0, true, {0x89}, reg, m); }
    void movRR(int dst, int src)      { opR(0, true, {0x89}, src, dst); }
    void movRI(int reg, int64_t imm);
    void movMI(Mem m, int32_t imm);   // qword [m] = 符号扩展的 imm32
    void leaRM(int reg, Mem m)        { opM(0, true, {0x8D}, reg, m); }
    void leaRip(int reg, const std::string& symbol) { opRip(0, true, {0x8D}, reg, symbol); }

    // 窄装载（扩展到 64 位）
    void loadS8(int reg, Mem m)  { opM(0, true, {0x0F, 0xBE}, reg, m); }
    void loadS16(int reg, Mem m) { opM(0, true, {0x0F, 0xBF}, reg, m); }
    void loadS32(int reg, Mem m) { opM(0, true, {0x63}, reg, m); }
    void loadZ8(int reg, Mem m)  { opM(0, false, {0x0F, 0xB6}, reg, m); }
    void loadZ16(int reg, Mem m) { opM(0, false, {0x0F, 0xB7}, reg, m); }
    void loadZ32(int reg, Mem m) { opM(0, false, {0x8B}, reg, m); }

    // 窄存储
    void store8(Mem m, int reg)  { opM(0, false, {0x88}, reg, m, true); }
    void store16(Mem m, int reg) { opM(0x66, false, {0x89}, reg, m); }
    void store32(Mem m, int reg) { opM(0, false, {0x89}, reg, m); }

    // 算术：reg = reg op [m]
    void addRM(int reg, Mem m) { opM(0, true, {0x03}, reg, m); }
    void subRM(int reg, Mem m) { opM(0, true, {0x2B}, reg, m); }
    void andRM(int reg, Mem m) { opM(0, true, {0x23}, reg, m); }
    void orRM(int reg, Mem m)  { opM(0, true, {0x0B}, reg, m); }
    void xorRM(int reg, Mem m) { opM(0, true, {0x33}, reg, m); }
    void cmpRM(int reg, Mem m) { opM(0, true, {0x3B}, reg, m); }
    void imulRM(int reg, Mem m) { opM(0, true, {0x0F, 0xAF}, reg, m); }

    void addRR(int dst, int src) { opR(0, true, {0x01}, src, dst); }
    void orRR(int dst, int src)  { opR(0, true, {0x09}, src, dst); }
    void andRR(int dst, int src) { opR(0, true, {0x21}, src, dst); }
    void xorRR32(int dst, int src) { opR(0, false, {0x31}, src, dst); }
    void testRR(int a, int b)    { opR(0, true, {0x85}, b, a); }
    void cmpRI8(int reg, int8_t imm) { opR(0, true, {0x83}, 7, reg); u8(static_cast<uint8_t>(imm)); }
    void addRI32(int reg, int32_t imm) { opR(0, true, {0x81}, 0, reg); u32(static_cast<uint32_t>(imm)); }
    void subRI32(int reg, int32_t imm) { opR(0, true, {0x81}, 5, reg); u32(static_cast<uint32_t>(imm)); }
    void andRI32(int reg, int32_t imm) { opR(0, false, {0x81}, 4, reg); u32(static_cast<uint32_t>(imm)); }
    void xorRI32(int reg, int32_t imm) { opR(0, false, {0x81}, 6, reg); u32(static_cast<uint32_t>(imm)); }

    void negR(int reg)  { opR(0, true, {0xF7}, 3, reg); }
    void notR(int reg)  { opR(0, true, {0xF7}, 2, reg); }
    void idivR(int reg) { opR(0, true, {0xF7}, 7, reg); }
    void divR(int reg)  { opR(0, true, {0xF7}, 6, reg); }
    void cqo()          { u8(0x48); u8(0x99); }
    void shlCl(int reg) { opR(0, true, {0xD3}, 4, reg); }
    void shrCl(int reg) { opR(0, true, {0xD3}, 5, reg); }
    void sarCl(int reg) { opR(0, true, {0xD3}, 7, reg); }
    void shrRI(int reg, uint8_t n) { opR(0, true, {0xC1}, 5, reg); u8(n); }
    void btcRI(int reg, uint8_t n) { opR(0, true, {0x0F, 0xBA}, 7, reg); u8(n); }

    void setcc(int cc, int reg) { opR(0, false, {0x0F, static_cast<uint8_t>(0x90 + cc)}, 0, reg, true); }
    void movzxR8(int dst, int src) { opR(0, false, {0x0F, 0xB6}, dst, src, true); }

    // 栈与控制流
    void push(int reg);
    void pop(int reg);
    void pushM(Mem m) { opM(0, false, {0xFF}, 6, m); }
    void leave() { u8(0xC9); }
    void ret()   { u8(0xC3); }
    void ud2()   { u8(0x0F); u8(0x0B); }
    void callSym(const std::string& symbol);
    void callR(int reg) { opR(0, false, {0xFF}, 2, reg); }
    void jmp(int label);
    void jcc(int cc, int label);

    // SSE 标量。prefix: 0xF2 = double, 0xF3 = float
    void sseLoad(uint8_t prefix, int xmm, Mem m)  { opM(prefix, false, {0x0F, 0x10}, xmm, m); }
    void sseStore(uint8_t prefix, Mem m, int xmm) { opM(prefix, false, {0x0F, 0x11}, xmm, m); }
    void sseArith(uint8_t prefix, uint8_t opcode, int xmm, Mem m) { opM(prefix, false, {0x0F, opcode}, xmm, m); }
    void sseArithRR(uint8_t prefix, uint8_t opcode, int dst, int src) { opR(prefix, false, {0x0F, opcode}, dst, src); }
    void ucomis(bool isDouble, int xmm, Mem m)    { opM(isDouble ? 0x66 : 0, false, {0x0F, 0x2E}, xmm, m); }
    void cvtsi2fRM(uint8_t prefix, int xmm, Mem m) { opM(prefix, true, {0x0F, 0x2A}, xmm, m); }
    void cvtsi2fRR(uint8_t prefix, int xmm, int r) { opR(prefix, true, {0x0F, 0x2A}, xmm, r); }
    void cvttf2siRM(uint8_t prefix, int reg, Mem m) { opM(prefix, true, {0x0F, 0x2C}, reg, m); }
    void cvtF2F(uint8_t prefix, int xmm, Mem m)    { opM(prefix, false, {0x0F, 0x5A}, xmm, m); }
    void movdRX(int reg, int xmm) { opR(0x66, false, {0x0F, 0x7E}, xmm, reg); }   // 对应指令：movd r32, xmm
    void xorps(int dst, int src)  { opR(0, false, {0x0F, 0x57}, dst, src); }
    void movupsStore(Mem m, int xmm) { opM(0, false, {0x0F, 0x11}, xmm, m); }

private:
    struct Fixup { uint32_t pos; int label; };
    std::vector<int64_t> labels_;
    std::vector<Fixup> fixups_;

    void modrmMem(int reg, Mem m);
};

} // 结束 x64 命名空间
} // 结束 backend 命名空间

#endif // 结束条件编译：backend_x64_Asm_h。

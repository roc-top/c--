// Asm.h：arm64 指令编码器的声明
// AArch64 机器码汇编器：只含代码生成器用到的指令子集。
// 每条指令 4 字节，小端；寄存器编号 0..30，31 在不同指令里表示 sp 或 xzr。
#ifndef backend_arm64_Asm_h
#define backend_arm64_Asm_h

#include <cstdint>
#include <string>
#include <vector>

#include "../obj/Object.h"

namespace backend {
namespace arm64 {

const int SP = 31;     // 作为基址 / add-sub 立即数操作数时是 sp
const int XZR = 31;    // 作为数据寄存器时是零寄存器
const int FP = 29;
const int LR = 30;

// 条件码(与 B.cond 的 cond 字段一致)
enum Cond : int {
    EQ = 0, NE = 1, HS = 2, LO = 3, MI = 4, PL = 5, VS = 6, VC = 7,
    HI = 8, LS = 9, GE = 10, LT = 11, GT = 12, LE = 13
};

// 访存宽度/种类
enum class MemKind { X64, W32, B8, H16, SB8, SH16, SW32 };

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
    void alignTo(size_t alignment);   // 用 nop 填充

    int newLabel();
    void bind(int label);
    void resolveLabels();

    void emit(uint32_t word);

    // 整数
    void movz(int rd, uint16_t imm, int shift16 = 0);
    void movk(int rd, uint16_t imm, int shift16);
    void movn(int rd, uint16_t imm, int shift16 = 0);
    void movImm(int rd, int64_t value);                 // 用 movz/movn/movk 拼出任意常量
    void movRR(int rd, int rm);                          // 含 sp 的拷贝用 addImm
    void addImm(int rd, int rn, uint32_t imm12, bool shift12 = false);   // rd/rn 可为 sp
    void subImm(int rd, int rn, uint32_t imm12, bool shift12 = false);
    void addRR(int rd, int rn, int rm);
    void addExt(int rd, int rn, int rm);                 // 64 位扩展寄存器形式，rd/rn 可为 sp
    void subExt(int rd, int rn, int rm);
    void subRR(int rd, int rn, int rm);
    void andRR(int rd, int rn, int rm);
    void orrRR(int rd, int rn, int rm);
    void eorRR(int rd, int rn, int rm);
    void mulRR(int rd, int rn, int rm);
    void sdivRR(int rd, int rn, int rm);
    void udivRR(int rd, int rn, int rm);
    void msubRRR(int rd, int rn, int rm, int ra);       // 含义：rd = ra - rn*rm
    void lslvRR(int rd, int rn, int rm);
    void lsrvRR(int rd, int rn, int rm);
    void asrvRR(int rd, int rn, int rm);
    void negR(int rd, int rm);
    void mvnR(int rd, int rm);
    void cmpRR(int rn, int rm);
    void cmpImm(int rn, uint32_t imm12);
    void cset(int rd, int cond);                         // rd(32 位写，高位清零) = cond ? 1 : 0
    void csel(int rd, int rn, int rm, int cond);

    // 访存。offset 可为任意值，必要时借 scratch 寄存器生成地址。
    void loadAcquire(int rt, int base); // LDAR Xt, [Xn]
    void load(MemKind k, int rt, int base, int64_t offset, int scratch);
    void store(MemKind k, int rt, int base, int64_t offset, int scratch);
    void loadF(bool isDouble, int vt, int base, int64_t offset, int scratch);
    void storeF(bool isDouble, int vt, int base, int64_t offset, int scratch);
    void stpPre(int rt1, int rt2, int base, int imm);    // 对应指令：stp rt1, rt2, [base, #imm]!（前变基存一对寄存器）
    void ldpPost(int rt1, int rt2, int base, int imm);   // 对应指令：ldp rt1, rt2, [base], #imm（后变基取一对寄存器）
    void stpOff(int rt1, int rt2, int base, int imm);    // 对应指令：stp rt1, rt2, [base, #imm]（偏移存一对寄存器）
    void ldpOff(int rt1, int rt2, int base, int imm);
    void stpPost(int rt1, int rt2, int base, int imm);   // 对应指令：stp rt1, rt2, [base], #imm（后变基存一对寄存器）

    // 浮点(vN 的 d 或 s 视图)
    void fadd(bool dbl, int rd, int rn, int rm);
    void fsub(bool dbl, int rd, int rn, int rm);
    void fmul(bool dbl, int rd, int rn, int rm);
    void fdiv(bool dbl, int rd, int rn, int rm);
    void fneg(bool dbl, int rd, int rn);
    void fcmp(bool dbl, int rn, int rm);
    void fmovToGpr(bool dbl, int xd, int vn);            // fmov w/x, s/d  (w 形式清高 32 位)
    void fmovFromGpr(bool dbl, int vd, int xn);
    void scvtf(bool dbl, int vd, int xn);
    void ucvtf(bool dbl, int vd, int xn);
    void fcvtzs(bool srcDouble, int xd, int vn);
    void fcvtF2F(bool srcDouble, int vd, int vn);        // srcDouble: d->s，否则 s->d

    // 控制流
    void b(int label);
    void cbnz(int rt, int label);
    void cbz(int rt, int label);
    void bcond(int cond, int label);
    void blSym(const std::string& symbol);
    void blr(int rn);
    void ret();
    void brk();
    void adrpAddSym(int rd, const std::string& symbol);  // adrp + add，带两条重定位

private:
    enum class FixKind { B26, Cond19 };
    struct Fixup { uint32_t pos; int label; FixKind kind; };
    std::vector<int64_t> labels_;
    std::vector<Fixup> fixups_;

    void ldst(uint32_t scaledOp, uint32_t unscaledOp, int size, int rt, int base, int64_t offset, int scratch);
};

} // 结束 arm64 命名空间
} // 结束 backend 命名空间

#endif // 结束条件编译：backend_arm64_Asm_h。

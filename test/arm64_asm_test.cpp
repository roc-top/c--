// 把 AArch64 编码器的输出与 clang 汇编器的结果逐字比较。
// 期望值来自 test/arm64_asm_ref.s(用 clang --target=arm64-apple-macos 汇编后取 __text)，
// 两个文件里的指令顺序一致。
#include <cstdio>
#include <cstdint>
#include <vector>

#include "../src/backend/arm64/Asm.h"

using namespace backend::arm64;

static const uint32_t kExpected[] = {
    0xD2824683, 0xD2C24683, 0xF2B7DDE3, 0x92E00204, 0xAA0603E5, 0x910043E0,
    0x913FFFFF, 0xD10023FF, 0x91400C41, 0xD1400C41, 0x8B090107, 0x8B2963E7,
    0xCB3063FF, 0xCB090107, 0x8A090107, 0xAA090107, 0xCA090107, 0x9B097D07,
    0x9AC90D07, 0x9AC90907, 0x9B09A907, 0x9AC92107, 0x9AC92507, 0x9AC92907,
    0xCB0903E7, 0xAA2903E7, 0xEB09011F, 0xF100011F, 0x1A9F17E9, 0x1A9F37E9,
    0x1A9F57E9, 0x1A9F87E9, 0x1A9FD7E9, 0x1A9FB7E9, 0x1A9FA7E9, 0x1A9FC7E9,
    0x1A9F27E9, 0x1A9F97E9, 0x1A9F07E9, 0x9A8B03EB, 0xF94017E9, 0xF85F8149,
    0xB94007E9, 0x39400549, 0x79400549, 0x39800549, 0x79800549, 0xB9800549,
    0xF85F8149, 0xB85FD149, 0x385FF149, 0x785FE149, 0x389FF149, 0x789FE149,
    0xB89FC149, 0xF90017E9, 0xB90007E9, 0x39000549, 0x79000549, 0xF81F8149,
    0xB81FC149, 0x381FF149, 0x781FE149, 0xFD4007E0, 0xBD4007E0, 0xFD0007E1,
    0xBD0007E1, 0xFC5F8120, 0xBC5FC120, 0xFC1F8120, 0xBC1FC120, 0xA9BF7BFD,
    0xA8C17BFD, 0xA90107E0, 0xA9420FE2, 0xA8817D3F, 0x1E612800, 0x1E212800,
    0x1E613800, 0x1E213800, 0x1E610800, 0x1E210800, 0x1E611800, 0x1E211800,
    0x1E614000, 0x1E214000, 0x1E612000, 0x1E212000, 0x1E260009, 0x9E660009,
    0x1E270120, 0x9E670120, 0x9E620120, 0x9E220120, 0x9E630120, 0x9E230120,
    0x9E780009, 0x9E380009, 0x1E624000, 0x1E22C000, 0xD65F03C0, 0xD4200000,
    0xD63F0200, 0xD503201F,
};

int main() {
    Asm acquire;
    acquire.loadAcquire(9, 10); // clang: ldar x9, [x10]
    const std::vector<uint8_t> ldar = {0x49, 0xfd, 0xdf, 0xc8};
    if (acquire.code != ldar) return 1;
    Asm a;
    a.movz(3, 0x1234);
    a.movz(3, 0x1234, 2);
    a.movk(3, 0xbeef, 1);
    a.movn(4, 0x10, 3);
    a.movRR(5, 6);
    a.addImm(0, SP, 16);
    a.addImm(SP, SP, 4095);
    a.subImm(SP, SP, 8);
    a.addImm(1, 2, 3, true);
    a.subImm(1, 2, 3, true);
    a.addRR(7, 8, 9);
    a.addExt(7, SP, 9);
    a.subExt(SP, SP, 16);
    a.subRR(7, 8, 9);
    a.andRR(7, 8, 9);
    a.orrRR(7, 8, 9);
    a.eorRR(7, 8, 9);
    a.mulRR(7, 8, 9);
    a.sdivRR(7, 8, 9);
    a.udivRR(7, 8, 9);
    a.msubRRR(7, 8, 9, 10);
    a.lslvRR(7, 8, 9);
    a.lsrvRR(7, 8, 9);
    a.asrvRR(7, 8, 9);
    a.negR(7, 9);
    a.mvnR(7, 9);
    a.cmpRR(8, 9);
    a.cmpImm(8, 0);
    a.cset(9, EQ);
    a.cset(9, HS);
    a.cset(9, MI);
    a.cset(9, LS);
    a.cset(9, GT);
    a.cset(9, GE);
    a.cset(9, LT);
    a.cset(9, LE);
    a.cset(9, LO);
    a.cset(9, HI);
    a.cset(9, NE);
    a.csel(11, XZR, 11, EQ);
    a.load(MemKind::X64, 9, SP, 0x28, 16);
    a.load(MemKind::X64, 9, 10, -8, 16);          // 负偏移走 ldur
    a.load(MemKind::W32, 9, SP, 4, 16);
    a.load(MemKind::B8, 9, 10, 1, 16);
    a.load(MemKind::H16, 9, 10, 2, 16);
    a.load(MemKind::SB8, 9, 10, 1, 16);
    a.load(MemKind::SH16, 9, 10, 2, 16);
    a.load(MemKind::SW32, 9, 10, 4, 16);
    a.load(MemKind::X64, 9, 10, -8, 16);
    a.load(MemKind::W32, 9, 10, -3, 16);
    a.load(MemKind::B8, 9, 10, -1, 16);
    a.load(MemKind::H16, 9, 10, -2, 16);
    a.load(MemKind::SB8, 9, 10, -1, 16);
    a.load(MemKind::SH16, 9, 10, -2, 16);
    a.load(MemKind::SW32, 9, 10, -4, 16);
    a.store(MemKind::X64, 9, SP, 0x28, 16);
    a.store(MemKind::W32, 9, SP, 4, 16);
    a.store(MemKind::B8, 9, 10, 1, 16);
    a.store(MemKind::H16, 9, 10, 2, 16);
    a.store(MemKind::X64, 9, 10, -8, 16);
    a.store(MemKind::W32, 9, 10, -4, 16);
    a.store(MemKind::B8, 9, 10, -1, 16);
    a.store(MemKind::H16, 9, 10, -2, 16);
    a.loadF(true, 0, SP, 8, 16);
    a.loadF(false, 0, SP, 4, 16);
    a.storeF(true, 1, SP, 8, 16);
    a.storeF(false, 1, SP, 4, 16);
    a.loadF(true, 0, 9, -8, 16);
    a.loadF(false, 0, 9, -4, 16);
    a.storeF(true, 0, 9, -8, 16);
    a.storeF(false, 0, 9, -4, 16);
    a.stpPre(29, 30, SP, -16);
    a.ldpPost(29, 30, SP, 16);
    a.stpOff(0, 1, SP, 16);
    a.ldpOff(2, 3, SP, 32);
    a.stpPost(XZR, XZR, 9, 16);
    a.fadd(true, 0, 0, 1);
    a.fadd(false, 0, 0, 1);
    a.fsub(true, 0, 0, 1);
    a.fsub(false, 0, 0, 1);
    a.fmul(true, 0, 0, 1);
    a.fmul(false, 0, 0, 1);
    a.fdiv(true, 0, 0, 1);
    a.fdiv(false, 0, 0, 1);
    a.fneg(true, 0, 0);
    a.fneg(false, 0, 0);
    a.fcmp(true, 0, 1);
    a.fcmp(false, 0, 1);
    a.fmovToGpr(false, 9, 0);
    a.fmovToGpr(true, 9, 0);
    a.fmovFromGpr(false, 0, 9);
    a.fmovFromGpr(true, 0, 9);
    a.scvtf(true, 0, 9);
    a.scvtf(false, 0, 9);
    a.ucvtf(true, 0, 9);
    a.ucvtf(false, 0, 9);
    a.fcvtzs(true, 9, 0);
    a.fcvtzs(false, 9, 0);
    a.fcvtF2F(true, 0, 0);      // d -> s
    a.fcvtF2F(false, 0, 0);     // s -> d
    a.ret();
    a.brk();
    a.blr(16);
    a.alignTo(8);               // 前面 103 条，补一条 nop 对齐，对应 ref 的最后一条 nop

    const size_t n = sizeof(kExpected) / sizeof(kExpected[0]);
    if (a.code.size() != n * 4) {
        std::fprintf(stderr, "指令数不一致：生成 %zu 条，期望 %zu 条\n", a.code.size() / 4, n);
        return 1;
    }
    int bad = 0;
    for (size_t i = 0; i < n; ++i) {
        uint32_t got = 0;
        for (int k = 0; k < 4; ++k) got |= static_cast<uint32_t>(a.code[i * 4 + k]) << (8 * k);
        if (got != kExpected[i]) {
            std::fprintf(stderr, "第 %zu 条: 生成 %08X 期望 %08X\n", i, got, kExpected[i]);
            ++bad;
        }
    }
    if (bad) return 1;
    std::printf("arm64 asm ok (%zu instructions)\n", n);
    return 0;
}

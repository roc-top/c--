#ifndef cminus_backend_X86MCCodeEmitter_h
#define cminus_backend_X86MCCodeEmitter_h

#include "../MC/MCInst.h"

#include <cstdint>
#include <string>
#include <vector>

namespace backend {

// 需要链接器或汇编阶段填的修正项。
//
// 第一版只处理「同一函数内的相对跳转」，它在发射时就能算出最终字节，
// 不产生重定位。跨函数调用与全局地址需要重定位，这里先留出位置。
enum class MCFixupKind : uint8_t {
    None,
    // 32 位相对位移：目标 = 当前位置 + 4 + 修正值处的值。
    // 用于 call rel32 与 jcc rel32。
    PCRel32,
    LocalBranch32,
    // 8 位相对位移：目标 = 当前位置 + 1 + 修正值处的值（短跳）。
    LocalBranch8,
    // 数据访问的 32 位相对位移（[rip + symbol]）。
    // Mach-O 里对应 R_X86_64_RELOC_SIGNED；和 BRANCH 分开，否则链接器会把
    // 数据访问当成跳转做分支优化。
    PCRel32Signed,
};

struct MCFixup {
    MCFixupKind kind = MCFixupKind::None;
    uint32_t offset = 0;      // 在所属指令编码结果中的偏移
    std::string symbol;       // 目标符号
    int64_t addend = 0;
};

struct MCEncodedInst {
    std::vector<uint8_t> bytes;
    std::vector<MCFixup> fixups;
};

// x86-64 指令编码器。
//
// 只负责「一条 MCInst -> 字节」，不解析符号、不做布局。符号解析由上层
// （汇编流/目标文件写入器）在已知指令地址之后完成。
class X86MCCodeEmitter {
public:
    // 编码成功返回 true。失败时 error 给出原因。
    bool encode(const MCInst& inst, MCEncodedInst& out, std::string& error) const;

private:
    bool encodeMov(X86Reg dst, const MCOperand& src, bool wide,
                   MCEncodedInst& out, std::string& error) const;
    bool encodeAlu(MCOpcode op, const MCOperand& dst, const MCOperand& src, bool wide,
                   MCEncodedInst& out, std::string& error) const;

    static void emitRex(MCEncodedInst& out, bool w, unsigned regField, unsigned rmField);
    static void emitModRM(MCEncodedInst& out, unsigned mod, unsigned regField, unsigned rmField);
    static void emitModRMSIB(MCEncodedInst& out, unsigned regField, X86Reg base, int32_t disp);
    // 输出 [rip + symbol] 的 ModRM(mod=00, rm=101) 与 disp32 修正项。
    // 调用方负责先写 REX 与操作码。
    static void emitRipRelative(MCEncodedInst& out, unsigned regField, const std::string& symbol);
    static void emitU32(MCEncodedInst& out, uint32_t v);
    static void emitU64(MCEncodedInst& out, uint64_t v);
};

} // namespace backend

#endif

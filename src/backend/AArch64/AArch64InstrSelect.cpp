#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <vector>

#include "../../ir/Instruction.h"
#include "../CodeGen/MachineFunction.h"
#include "AArch64MCCodeEmitter.h"
#include "AArch64TargetMachine.h"

namespace backend {
namespace aarch64 {
namespace {
using MO = MachineOperand;
using Op = MachineInstr::Opcode;

struct WinUnwindCode {
    uint8_t bytes[4] = {};
    uint8_t length = 0;
};

WinUnwindCode winOne(uint8_t a) {
    WinUnwindCode code;
    code.bytes[0] = a;
    code.length = 1;
    return code;
}

WinUnwindCode winTwo(uint8_t a, uint8_t b) {
    WinUnwindCode code;
    code.bytes[0] = a;
    code.bytes[1] = b;
    code.length = 2;
    return code;
}

WinUnwindCode winFour(uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
    WinUnwindCode code;
    code.bytes[0] = a;
    code.bytes[1] = b;
    code.bytes[2] = c;
    code.bytes[3] = d;
    code.length = 4;
    return code;
}

WinUnwindCode winThree(uint8_t a, uint8_t b, uint8_t c) {
    WinUnwindCode code;
    code.bytes[0] = a;
    code.bytes[1] = b;
    code.bytes[2] = c;
    code.length = 3;
    return code;
}

WinUnwindCode winNop() { return winOne(0xE3); }
WinUnwindCode winEnd() { return winOne(0xE4); }
WinUnwindCode winSetFp() { return winOne(0xE1); }

WinUnwindCode winSaveFplrX(uint64_t bytes) {
    return winOne(static_cast<uint8_t>(0x80 | (((bytes >> 3) - 1) & 0x3F)));
}

WinUnwindCode winAlloc(uint64_t bytes) {
    if (bytes <= 496)
        return winOne(static_cast<uint8_t>((bytes >> 4) & 0x1F));
    if (bytes < 32768) {
        const uint16_t field = static_cast<uint16_t>((bytes >> 4) & 0x7FF);
        return winTwo(static_cast<uint8_t>(0xC0 | (field >> 8)),
                      static_cast<uint8_t>(field & 0xFF));
    }
    const uint32_t field = static_cast<uint32_t>((bytes >> 4) & 0xFFFFFF);
    return winFour(0xE0, static_cast<uint8_t>((field >> 16) & 0xFF),
                   static_cast<uint8_t>((field >> 8) & 0xFF),
                   static_cast<uint8_t>(field & 0xFF));
}

WinUnwindCode winSaveGpr(unsigned reg, uint32_t offset) {
    if (reg < 19 || reg > 28 || (offset & 7) || offset > 504)
        throw std::runtime_error("Windows ARM64 通用寄存器保存码超出范围");
    const unsigned r = reg - 19;
    return winTwo(static_cast<uint8_t>(0xD0 | ((r & 0xC) >> 2)),
                  static_cast<uint8_t>(((r & 0x3) << 6) | (offset >> 3)));
}

WinUnwindCode winSaveQreg(unsigned reg, uint32_t offset) {
    if (reg < 8 || reg > 15 || (offset & 15) || offset > 1008)
        throw std::runtime_error("Windows ARM64 向量寄存器保存码超出范围");
    // save_any_qreg（Windows 11+）：Q 寄存器的偏移编码单位是 16 字节。
    return winThree(0xE7, static_cast<uint8_t>(reg),
                    static_cast<uint8_t>(0x80 | (offset >> 4)));
}

std::vector<uint64_t> winChunks(uint64_t bytes) {
    std::vector<uint64_t> chunks;
    const uint64_t maxShifted = uint64_t{4095} << 12;
    while (bytes) {
        if (bytes <= 4095) {
            chunks.push_back(bytes);
            break;
        }
        const uint64_t high = bytes & ~uint64_t{0xFFF};
        const uint64_t chunk = std::min(high, maxShifted);
        chunks.push_back(chunk);
        bytes -= chunk;
    }
    return chunks;
}

void winAppendCode(std::vector<uint8_t>& out, const WinUnwindCode& code) {
    out.insert(out.end(), code.bytes, code.bytes + code.length);
}

unsigned reg(const MO& o) {
    if (!o.isPhysicalReg() || o.reg() < X || o.reg() >= V)
        throw std::runtime_error("需要已分配的通用寄存器");
    return o.reg() - X;
}
bool vectorReg(const MO& o) {
    return o.isPhysicalReg() && o.reg() >= V;
}

class Selector final : private MCCodeEmitter {
    const MachineFunction& fn;
    unsigned convSeq_ = 0;
    unsigned entrySeq_ = 0;
    bool mergeCancel_ = false;
    size_t cancelAt_ = 0;
    size_t cancelEnd_ = 0;
    std::vector<WinUnwindCode> winPrologue_;
    std::vector<uint8_t> winEpilogue_;
    std::vector<uint32_t> winEpilogueOffsets_;
    bool winEpilogueRecorded_ = false;
    uint64_t winS0_ = 0;
    uint64_t winB_ = 0;
    void mem(bool load, unsigned width, unsigned r, const MO& addr) {
        if (addr.isMemory())
            access(load, width, r, addr.memoryBase() - X, addr.memoryDisp());
        else
            access(load, width, r, reg(addr), 0);
    }
    unsigned vreg(const MO& o) {
        if (!o.isPhysicalReg() || o.reg() < V)
            throw std::runtime_error("需要已分配的向量寄存器");
        return o.reg() - V;
    }
    void vectorAccess(bool load, unsigned r, unsigned base, int64_t off) {
        if (off < 0 || (off & 15) || (off >> 4) >= 4096) {
            address(16, base, off);
            base = 16;
            off = 0;
        }
        op((load ? 0x3dc00000u : 0x3d800000u) | (uint32_t(off >> 4) << 10), r, base);
    }
    void vectorMem(bool load, unsigned r, const MO& addr) {
        if (addr.isMemory())
            vectorAccess(load, r, addr.memoryBase() - X, addr.memoryDisp());
        else
            vectorAccess(load, r, reg(addr), 0);
    }
    void vectorCopy(unsigned dst, unsigned src) {
        if (dst != src)
            op(0x4ea01c00, dst, src, src); // orr vd.16b, vn.16b, vn.16b
    }
    void toFloat(unsigned v, unsigned x, unsigned bits) { op(bits == 64 ? 0x9e670000 : 0x1e270000, v, x); }
    void fromFloat(unsigned x, unsigned v, unsigned bits) {
        op(bits == 64 ? 0x9e660000 : 0x1e260000, x, v);
    }
    void transfer(const MO& dst, const MO& src, unsigned width) {
        if (dst.isMemory()) {
            mem(false, width, reg(src), dst);
            return;
        }
        if (vectorReg(dst)) {
            toFloat(dst.reg() - V, reg(src), width);
            return;
        }
        unsigned d = reg(dst);
        if (src.isMemory())
            mem(true, width, d, src);
        else if (vectorReg(src))
            fromFloat(d, src.reg() - V, width);
        else if (src.isReg()) {
            if (width == 32)
                op(0x2a0003e0, d, 31, reg(src)); // mov wd, wm：写 W 即零扩展
            else
                copy(d, reg(src));
        } else if (src.kind() == MO::Kind::Immediate)
            constant(d, src.imm());
        else if (src.kind() == MO::Kind::GlobalAddress || src.kind() == MO::Kind::FunctionAddress)
            symbol(d, src.symbol());
        else
            throw std::runtime_error("不支持的复制源");
        if (width != 32)
            extend(d, d, width);
    }

    void winRecordNops(size_t before) {
        for (size_t i = before; i < mc.words.size(); ++i)
            winPrologue_.push_back(winNop());
    }

    void winEmitSubSp(uint64_t bytes, std::vector<WinUnwindCode>& codes) {
        for (uint64_t chunk : winChunks(bytes)) {
            if (chunk >= 4096)
                op(0xd1000000u | (1u << 22) | (uint32_t(chunk >> 12) << 10), 31, 31);
            else
                op(0xd1000000u | (uint32_t(chunk) << 10), 31, 31);
            codes.push_back(winAlloc(chunk));
        }
    }

    void winEmitAddSp(uint64_t bytes, std::vector<uint8_t>& codes) {
        const std::vector<uint64_t> chunks = winChunks(bytes);
        for (auto it = chunks.rbegin(); it != chunks.rend(); ++it) {
            const uint64_t chunk = *it;
            if (chunk >= 4096)
                op(0x91000000u | (1u << 22) | (uint32_t(chunk >> 12) << 10), 31, 31);
            else
                op(0x91000000u | (uint32_t(chunk) << 10), 31, 31);
            winAppendCode(codes, winAlloc(chunk));
        }
    }

    void prologueWindows() {
        unsigned ng = 0, nf = 0;
        for (size_t i = 0; i < fn.argumentRegisters().size(); ++i) {
            auto& count = fn.argumentIsFloat(i) ? nf : ng;
            if (count < 8) ++count;
        }
        const unsigned argBytes = ((ng + nf) * 8u + 15u) & ~15u;
        if (fn.argSaveBytes() != argBytes)
            throw std::runtime_error("Windows ARM64 参数保存区与帧布局不一致");
        unsigned savedBytes = 0;
        for (auto saved : fn.ehFrameSavedRegs())
            savedBytes += saved >= 32 ? 16u : 8u;
        const uint64_t savedAligned = (savedBytes + 15u) & ~uint64_t{15};
        winS0_ = savedAligned + argBytes;
        if (winS0_ > fn.frameSize())
            throw std::runtime_error("Windows ARM64 帧大小小于保存区");
        winB_ = fn.frameSize() - winS0_;
        if (winB_ & 15)
            throw std::runtime_error("Windows ARM64 主体帧大小未对齐");

        if (winS0_)
            winEmitSubSp(winS0_, winPrologue_);
        uint64_t gprBytes = 0, vectorBytes = 0;
        for (auto saved : fn.ehFrameSavedRegs()) {
            if (saved >= 32) vectorBytes += 16;
            else gprBytes += 8;
        }
        uint64_t cursor = 0;
        for (auto saved : fn.ehFrameSavedRegs()) {
            if (saved >= 32) continue;
            cursor += 8;
            const uint32_t offset = static_cast<uint32_t>(winS0_ - cursor);
            access(false, 64, saved, 31, offset);
            winPrologue_.push_back(winSaveGpr(saved, offset));
        }
        // save_any_qreg 的偏移单位是 16 字节。整数保存槽保持在原来的 fp-8…
        // 位置，向量槽按需要在中间跳过 8 字节填充，保持 GPR 位置与 GC/异步
        // 扫描约定不变。
        const uint64_t padding = vectorBytes ? (16u - (gprBytes % 16u)) % 16u : 0u;
        cursor += padding;
        for (auto saved : fn.ehFrameSavedRegs()) {
            if (saved < 32) continue;
            cursor += 16;
            const uint32_t offset = static_cast<uint32_t>(winS0_ - cursor);
            vectorAccess(false, saved - 32, 31, offset);
            winPrologue_.push_back(winSaveQreg(saved - 32, offset));
        }

        size_t before = mc.words.size();
        for (unsigned i = 0; i < ng; ++i)
            access(false, 64, i, 31, 8u * i);
        for (unsigned i = 0; i < nf; ++i)
            op(0xfd000000u | ((ng + i) << 10), i, 31);
        winRecordNops(before);

        before = mc.words.size();
        constant(0, winB_);
        call("cm_stack_check");
        winRecordNops(before);

        before = mc.words.size();
        for (unsigned i = 0; i < nf; ++i)
            op(0xfd400000u | ((ng + i) << 10), i, 31);
        for (unsigned i = 0; i < ng; ++i)
            access(true, 64, i, 31, 8u * i);
        winRecordNops(before);

        if (winB_)
            winEmitSubSp(winB_, winPrologue_);

        // 主体清零发生在最后一条栈修改之后，按展开模型属于函数体；
        // 这些指令不进入序言展开码。
        if (winB_)
            zeroGcRootSlots();
    }

    void zeroGcRootSlots() {
        // 与 x86 相同：只清 GC 根槽。无根函数的帧只保存 callee-saved，
        // 整帧清零会白白打在每次调用的热路径上。
        if (!fn.hasFrameGcBitmap())
            return;
        for (const auto& slot : fn.stackSlots()) {
            const unsigned s = slot.first;
            if (!fn.hasStackSlotOffset(s))
                continue;
            const int32_t off = fn.stackSlotOffset(s);
            const uint64_t ptrMask = fn.stackSlotGcPtrWords(s);
            const uint64_t varMask = fn.stackSlotGcVarWords(s);
            if (!ptrMask && !varMask)
                continue;
            const unsigned words = (fn.stackSlotBytes(s) + 7u) / 8u;
            for (unsigned w = 0; w < words; ++w) {
                if (!((ptrMask | varMask) & (uint64_t{1} << w)))
                    continue;
                access(false, 64, 31, 31, off + static_cast<int32_t>(w * 8));
                if (varMask & (uint64_t{1} << w))
                    access(false, 64, 31, 31, off + static_cast<int32_t>((w + 1) * 8));
            }
        }
    }

    void epilogueWindows(const std::vector<MO>& ops) {
        const size_t n = ops.size() / 2;
        for (size_t i = 0; i < n; ++i)
            transfer(MO::reg(ops[n + i].reg()), ops[i], ops[i].valueWidth());
        winEpilogueOffsets_.push_back(static_cast<uint32_t>(mc.words.size() * 4));

        std::vector<uint8_t> codes;
        if (winB_)
            winEmitAddSp(winB_, codes);

        uint64_t gprBytes = 0, vectorBytes = 0;
        for (auto saved : fn.ehFrameSavedRegs()) {
            if (saved >= 32) vectorBytes += 16;
            else gprBytes += 8;
        }
        unsigned gprIndex = 0;
        for (auto saved : fn.ehFrameSavedRegs()) {
            if (saved >= 32) continue;
            ++gprIndex;
            const uint32_t offset = static_cast<uint32_t>(winS0_ - gprIndex * 8);
            access(true, 64, saved, 31, offset);
            winAppendCode(codes, winSaveGpr(saved, offset));
        }
        const uint64_t padding = vectorBytes ? (16u - (gprBytes % 16u)) % 16u : 0u;
        uint64_t cursor = gprBytes + padding;
        for (auto saved : fn.ehFrameSavedRegs()) {
            if (saved < 32) continue;
            cursor += 16;
            const uint32_t offset = static_cast<uint32_t>(winS0_ - cursor);
            vectorAccess(true, saved - 32, 31, offset);
            winAppendCode(codes, winSaveQreg(saved - 32, offset));
        }

        if (winS0_)
            winEmitAddSp(winS0_, codes);
        put(0xa8c17bfd); // ldp x29,x30,[sp],#16
        winAppendCode(codes, winSaveFplrX(16));
        put(0xd65f03c0);
        winAppendCode(codes, winEnd());

        if (!winEpilogueRecorded_) {
            winEpilogue_ = codes;
            winEpilogueRecorded_ = true;
        } else if (winEpilogue_ != codes) {
            throw std::runtime_error("Windows ARM64 多个尾声的展开码不一致");
        }
    }

    void finalizeWindowsUnwind() {
        if (!fn.windowsArm64()) return;
        mc.winArm64Prologue.clear();
        for (auto it = winPrologue_.rbegin(); it != winPrologue_.rend(); ++it)
            winAppendCode(mc.winArm64Prologue, *it);
        winAppendCode(mc.winArm64Prologue, winEnd());
        mc.winArm64Epilogue = winEpilogue_;
        mc.winArm64EpilogueOffsets = winEpilogueOffsets_;
        std::sort(mc.winArm64EpilogueOffsets.begin(),
                  mc.winArm64EpilogueOffsets.end());
        mc.winArm64EpilogueOffsets.erase(
            std::unique(mc.winArm64EpilogueOffsets.begin(),
                        mc.winArm64EpilogueOffsets.end()),
            mc.winArm64EpilogueOffsets.end());
    }

    void prologue() {
        put(0xa9bf7bfd); // stp x29,x30,[sp,#-16]!
        put(0x910003fd); // mov x29,sp
        if (fn.windowsArm64()) {
            winPrologue_.push_back(winSaveFplrX(16));
            winPrologue_.push_back(winSetFp());
            prologueWindows();
            return;
        }
        // 仅保存已分配形参的寄存器。栈检查可能迁移 FP 链，栈上形参随后从新 FP 读。
        unsigned ng = 0, nf = 0;
        for (size_t i = 0; i < fn.argumentRegisters().size(); ++i) {
            auto& n = fn.argumentIsFloat(i) ? nf : ng;
            if (n < 8)
                ++n;
        }
        unsigned bytes = ((ng + nf) * 8 + 15) & ~15u;
        auto saveArgs = [&] {
            if (bytes)
                op(0xd1000000u | (bytes << 10), 31, 31);
            for (unsigned i = 0; i < ng; ++i)
                access(false, 64, i, 31, 8 * i);
            for (unsigned i = 0; i < nf; ++i)
                op(0xfd000000u | ((ng + i) << 10), i, 31);
        };
        auto restoreArgs = [&] {
            for (unsigned i = 0; i < nf; ++i)
                op(0xfd400000u | ((ng + i) << 10), i, 31);
            for (unsigned i = 0; i < ng; ++i)
                access(true, 64, i, 31, 8 * i);
            if (bytes)
                op(0x91000000u | (bytes << 10), 31, 31);
        };
        // 异步目标在入口直接读 x28 的 LanguageFastContext.entryLimit；只有
        // 上下文缺失、取消哨兵生效或余量不足时才调用 cm_stack_check 慢路径。
        // 快路径不分配参数保存区，也不保存/恢复形参。
        if (fn.fastContext() && fn.asyncEntry()) {
            const std::string prefix = entryPrefix();
            const std::string slow = prefix + ".stack.slow";
            const std::string done = prefix + ".stack.done";
            if (fn.frameSize())
                constant(9, fn.frameSize());
            jumpIfZero(28, slow);
            access(true, 64, 10, 28, 48); // ldr x10, [x28, #48]
            if (mergeCancel_) {
                // 取消把 entryLimit 写成 UINTPTR_MAX；与栈检查共用同一次装载。
                op(0xb1000000u | (1u << 10), 31, 10, 0); // cmn x10, #1
                jumpIf(0, slow);
            }
            op(0x91000000u, 16, 31, 0); // mov x16, sp
            op(0xeb000000, 16, 16, 10); // subs x16, x16, x10
            jumpIf(3, slow); // b.lo：sp < entryLimit
            if (fn.frameSize()) {
                op(0xeb000000, 16, 16, 9); // subs x16, x16, frameSize
                jumpIf(3, slow); // b.lo：room < frameSize
            }
            if (mergeCancel_)
                constant(16, 1); // 快路径已确认未取消，体首可跳过 cancel
            jump(done);
            label(slow);
            saveArgs();
            if (fn.frameSize())
                copy(0, 9);
            else
                copy(0, 31);
            call("cm_stack_check");
            restoreArgs();
            if (mergeCancel_)
                copy(16, 31); // 慢路径仍要在帧建好后做 cancel
            label(done);
        } else {
            saveArgs();
            constant(0, fn.frameSize());
            call("cm_stack_check");
            restoreArgs();
        }
        if (fn.frameSize()) {
            constant(9, fn.frameSize());
            op(0xcb206000, 31, 29, 9); // sub sp,x29,x9,uxtx
            zeroGcRootSlots();
        }
        int pos = fn.frameSize();
        for (auto saved : fn.ehFrameSavedRegs()) {
            if (saved >= 32) {
                pos -= 16;
                vectorAccess(false, saved - 32, 31, pos);
            } else {
                pos -= 8;
                access(false, 64, saved, 31, pos);
            }
        }
        (void)pos;
    }

    void publish() {
        if (!fn.hasFrameGcBitmap())
            return;
        mc.frameGcBitsName = fn.frameGcBitsName();
        mc.frameGcBits = fn.frameGcBits();
        mc.frameGcValuesName = fn.frameGcValuesName();
        mc.frameGcValues = fn.frameGcValues();
        mc.frameSize = fn.frameSize();
        // 位图留在只读段。回收时按返回地址查表，入口不再调用 cm_frame_push。
    }

    void epilogue(const std::vector<MO>& ops) {
        if (fn.windowsArm64()) {
            epilogueWindows(ops);
            return;
        }
        const size_t n = ops.size() / 2;
        for (size_t i = 0; i < n; ++i)
            transfer(MO::reg(ops[n + i].reg()), ops[i], ops[i].valueWidth());
        int pos = fn.frameSize();
        for (auto saved : fn.ehFrameSavedRegs()) {
            if (saved >= 32) {
                pos -= 16;
                vectorAccess(true, saved - 32, 31, pos);
            } else {
                pos -= 8;
                access(true, 64, saved, 31, pos);
            }
        }
        put(0x910003bf); // mov sp,x29
        put(0xa8c17bfd); // ldp x29,x30,[sp],#16
        put(0xd65f03c0);
    }

    void cset(unsigned dst, unsigned cond) { put(0x1a9f07e0u | ((cond ^ 1) << 12) | dst); }
    // ADD/SUB/CMP 的 12 位立即数；负数改写成相反操作。装不下时返回 false。
    bool addSubImmediate(bool sub, bool setFlags, unsigned width, unsigned d, unsigned n,
                         int64_t imm) {
        if (width != 32 && width != 64)
            return false;
        const bool wide = width == 64;
        uint64_t value = 0;
        if (width == 32) {
            const int32_t narrow = static_cast<int32_t>(imm);
            if (narrow < 0) {
                sub = !sub;
                value = static_cast<uint32_t>(-static_cast<int64_t>(narrow));
            } else {
                value = static_cast<uint32_t>(narrow);
            }
        } else if (imm < 0) {
            if (imm == static_cast<int64_t>(1ull << 63))
                return false;
            sub = !sub;
            value = static_cast<uint64_t>(-imm);
        } else {
            value = static_cast<uint64_t>(imm);
        }
        bool shift12 = false;
        if (value > 4095) {
            if ((value & 0xfffu) != 0 || (value >> 12) > 4095)
                return false;
            value >>= 12;
            shift12 = true;
        }
        uint32_t base;
        if (!sub && !setFlags)
            base = wide ? 0x91000000u : 0x11000000u;
        else if (!sub && setFlags)
            base = wide ? 0xb1000000u : 0x31000000u;
        else if (sub && !setFlags)
            base = wide ? 0xd1000000u : 0x51000000u;
        else
            base = wide ? 0xf1000000u : 0x71000000u;
        put(base | (shift12 ? (1u << 22) : 0) | (static_cast<uint32_t>(value) << 10) | (n << 5) | d);
        return true;
    }
    std::string convLabel() { return "$fcv" + std::to_string(convSeq_++); }
    std::string entryPrefix() { return "$entry" + std::to_string(entrySeq_++); }
    // 浮点值已在 D16，按 x86 CVTT 的可观察语义转有符号整数：
    // 正溢出或 NaN 得到 indefinite（最小有符号数），负溢出靠饱和自然一致。
    void signedFloatToInt(unsigned d, unsigned width, unsigned bits) {
        const uint32_t precision = bits == 64 ? 1u << 22 : 0;
        const bool wide = width == 64;
        const uint64_t limit = bits == 64
            ? (wide ? 0x43e0000000000000ull : 0x41e0000000000000ull)
            : (wide ? 0x5f000000ull : 0x4f000000ull);
        const std::string fix = convLabel(), done = convLabel();
        constant(17, limit);
        toFloat(17, 17, bits);
        op(0x1e202000 | precision, 0, 16, 17);
        jumpIf(10, fix); // 有序且不小于上界：正溢出
        op(0x1e202000 | precision, 0, 16, 16);
        jumpIf(6, fix); // NaN
        op((wide ? 0x9e380000u : 0x1e380000u) | precision, 9, 16);
        jump(done);
        label(fix);
        constant(9, wide ? 0x8000000000000000ull : 0x80000000ull);
        label(done);
        copy(d, 9);
        if (!wide)
            extend(d, d, width);
    }
    // x86 的 FPToUI 高位分段对 ≥2^(width-1) 的值只留下符号位
    // （.expect 按该行为生成），AArch64 必须复刻而不是给出饱和值。
    void unsignedFloatToInt(unsigned d, unsigned width, unsigned bits) {
        if (width <= 16) {
            // 语言层已保证 0 <= v < 2^width，32 位截断的低位即目标值。
            signedFloatToInt(d, width, bits);
            return;
        }
        const uint32_t precision = bits == 64 ? 1u << 22 : 0;
        const bool wide = width == 64;
        const uint64_t limit = bits == 64
            ? (wide ? 0x43e0000000000000ull : 0x41e0000000000000ull)
            : (wide ? 0x5f000000ull : 0x4f000000ull);
        const std::string high = convLabel(), done = convLabel();
        constant(17, limit);
        toFloat(17, 17, bits);
        op(0x1e202000 | precision, 0, 16, 17);
        jumpIf(10, high);
        signedFloatToInt(d, width, bits);
        jump(done);
        label(high);
        constant(9, wide ? 0x8000000000000000ull : 0x80000000ull);
        copy(d, 9);
        if (!wide)
            extend(d, d, width);
        label(done);
    }
    void floatOp(const MachineInstr& i, unsigned d, unsigned n, unsigned m) {
        using cminus::ir::FPred;
        const unsigned bits = i.operands()[1].valueWidth();
        const unsigned rhsBits = i.opcode() == Op::FCmp ? i.operands()[2].valueWidth() : bits;
        auto width = i.width();
        const uint32_t precision = bits == 64 ? 1u << 22 : 0;
        const uint32_t result = width == 64 ? 1u << 22 : 0;
        toFloat(16, n, bits);
        toFloat(17, m, rhsBits);
        switch (i.opcode()) {
        case Op::FAdd:
            op(0x1e202800 | precision, 16, 16, 17);
            break;
        case Op::FSub:
            op(0x1e203800 | precision, 16, 16, 17);
            break;
        case Op::FMul:
            op(0x1e200800 | precision, 16, 16, 17);
            break;
        case Op::FDiv:
            op(0x1e201800 | precision, 16, 16, 17);
            break;
        case Op::FNeg:
            op(0x1e214000 | precision, 16, 16);
            break;
        case Op::FPTrunc:
            op(0x1e624000, 16, 16);
            break;
        case Op::FPExt:
            op(0x1e22c000, 16, 16);
            break;
        case Op::SIToFP:
            extend(9, n, bits, true);
            op(0x9e220000 | result, 16, 9);
            break;
        case Op::UIToFP:
            op(0x9e230000 | result, 16, n);
            break;
        case Op::FPToSI:
            signedFloatToInt(d, width, bits);
            return;
        case Op::FPToUI:
            unsignedFloatToInt(d, width, bits);
            return;
        case Op::FCmp: {
            uint32_t cmpPrecision = precision;
            if (rhsBits != bits) {
                // FCMP 两端精度必须一致；把窄的那端做数值扩展（fcvt d,s）。
                const unsigned narrow = rhsBits == 32 ? 17 : 16;
                op(0x1e22c000, narrow, narrow);
                cmpPrecision = 1u << 22;
            }
            op(0x1e202000 | cmpPrecision, 0, 16, 17);
            // FCMP 遇 NaN 时 NZCV=0011；有序不等与无序相等需组合两个条件。
            auto pred = static_cast<FPred>(i.predicate());
            if (pred == FPred::True || pred == FPred::False)
                constant(d, pred == FPred::True);
            else if (pred == FPred::ONE || pred == FPred::UEQ) {
                bool ordered = pred == FPred::ONE;
                cset(9, ordered ? 1 : 0);
                cset(10, ordered ? 7 : 6);
                op(ordered ? 0x8a000000 : 0xaa000000, d, 9, 10);
            } else {
                constexpr unsigned conditions[] = {0, 0, 12, 10, 4, 9, 0, 7, 6, 0, 8, 2, 11, 13, 1, 0};
                cset(d, conditions[i.predicate()]);
            }
            return;
        }
        default:
            throw std::runtime_error("未支持的机器指令");
        }
        fromFloat(d, 16, width);
    }

    // ICmp 只被紧随其后的 CondJump 使用：合并成 SUBS + B.cond，
    // 省掉 cset 与 cbz。条件码表与 ICmp 的 cset 路径一致。
    void fusedBranch(const MachineInstr& cmpInstr, const MachineInstr& branch,
                     const std::string& nextBlock = {}) {
        const auto& o = cmpInstr.operands();
        const unsigned width = cmpInstr.width();
        unsigned n = reg(o.at(1)), m = n;
        const unsigned pred = cmpInstr.predicate();
        const std::string& yes = branch.operands().at(1).symbol();
        const std::string& no = branch.operands().at(2).symbol();
        auto emitTaken = [&](bool zeroMeansYes) {
            const bool wide = width == 64;
            if (!nextBlock.empty() && no == nextBlock) {
                if (zeroMeansYes)
                    jumpIfZero(n, yes, wide);
                else
                    jumpIfNotZero(n, yes, wide);
                return;
            }
            if (!nextBlock.empty() && yes == nextBlock) {
                if (zeroMeansYes)
                    jumpIfNotZero(n, no, wide);
                else
                    jumpIfZero(n, no, wide);
                return;
            }
            if (zeroMeansYes)
                jumpIfZero(n, yes, wide);
            else
                jumpIfNotZero(n, yes, wide);
            jump(no);
        };
        if (o.size() > 2 && !o[2].isReg() && o[2].imm() == 0 && (pred == 0 || pred == 1) &&
            (width == 32 || width == 64)) {
            emitTaken(pred == 0);
            return;
        }
        bool compared = false;
        if (o.size() > 2) {
            if (o[2].isReg())
                m = reg(o[2]);
            else if ((width == 32 || width == 64) &&
                     addSubImmediate(true, true, width, 31, n, o[2].imm()))
                compared = true;
            else {
                constant(17, o[2].imm());
                m = 17;
            }
        }
        if (!compared) {
            if (pred >= 6 && width != 32) {
                extend(9, n, width, true);
                extend(10, m, width, true);
                n = 9;
                m = 10;
            }
            op(width == 32 ? 0x6b000000 : 0xeb000000, 31, n, m);
        }
        constexpr unsigned cond[] = {0, 1, 8, 2, 3, 9, 12, 10, 11, 13};
        const unsigned cc = cond[pred];
        if (!nextBlock.empty() && no == nextBlock) {
            jumpIf(cc, yes);
            return;
        }
        if (!nextBlock.empty() && yes == nextBlock) {
            jumpIf(cc ^ 1u, no);
            return;
        }
        jumpIf(cc, yes);
        jump(no);
    }

    void emitCondJump(const MachineInstr& branch, const std::string& nextBlock) {
        const unsigned r = reg(branch.operands().at(0));
        const std::string& yes = branch.operands().at(1).symbol();
        const std::string& no = branch.operands().at(2).symbol();
        if (!nextBlock.empty() && no == nextBlock) {
            jumpIfNotZero(r, yes);
            return;
        }
        if (!nextBlock.empty() && yes == nextBlock) {
            jumpIfZero(r, no);
            return;
        }
        // 反向短跳跨过 B，远目标统一使用 imm26。
        put(0xb4000040u | r); // cbz xN,.+8
        jump(yes);
        jump(no);
    }

    void emit(const MachineInstr& i) {
        const auto& o = i.operands();
        unsigned width = i.width();
        switch (i.opcode()) {
        case Op::Copy:
        case Op::CopyFromReg:
        case Op::CopyToReg:
            if (o.at(0).isVector() || o.at(1).isVector()) {
                if (o.at(1).kind() == MO::Kind::Immediate) {
                    if (o.at(1).imm() != 0)
                        throw std::runtime_error("向量立即数目前只支持全零");
                    op(0x4f000400, vreg(o.at(0)), 0, 0); // movi vd.4s, #0
                    return;
                }
                vectorCopy(vreg(o.at(0)), vreg(o.at(1)));
                return;
            }
            transfer(o.at(0), o.at(1), width);
            return;
        case Op::Load:
        case Op::Store:
            if (o.at(0).isVector()) {
                vectorMem(i.opcode() == Op::Load, vreg(o.at(0)), o.at(1));
                return;
            }
            mem(i.opcode() == Op::Load, width, reg(o.at(0)), o.at(1));
            return;
        case Op::InsertElement: {
            const unsigned dst = vreg(o.at(0));
            const unsigned src = vreg(o.at(1));
            vectorCopy(dst, src);
            if (o.at(3).kind() != MO::Kind::Immediate || o.at(3).imm() < 0 || o.at(3).imm() > 3)
                throw std::runtime_error("insertelement 目前只支持常量下标 0..3");
            const unsigned lane = static_cast<unsigned>(o.at(3).imm());
            // INS vd.s[lane], wn
            put(0x4e041c00u | (lane << 19) | (reg(o.at(2)) << 5) | dst);
            return;
        }
        case Op::ExtractElement: {
            if (o.at(2).kind() != MO::Kind::Immediate || o.at(2).imm() < 0 || o.at(2).imm() > 3)
                throw std::runtime_error("extractelement 目前只支持常量下标 0..3");
            const unsigned lane = static_cast<unsigned>(o.at(2).imm());
            // UMOV wd, vn.s[lane]
            put(0x0e043c00u | (lane << 19) | (vreg(o.at(1)) << 5) | reg(o.at(0)));
            return;
        }
        case Op::ShuffleVector:
            // 当前只生成 splat：dup vd.4s, vn.s[0]
            put(0x4e040400u | (vreg(o.at(1)) << 5) | vreg(o.at(0)));
            return;
        case Op::Alloca:
            address(reg(o.at(0)), o.at(1).memoryBase() - X, o.at(1).memoryDisp());
            return;
        case Op::LEA:
            if (o.size() == 4) {
                // 数组下标缩放寻址：dest = base + index << log2(scale)。
                // ADD (移位寄存器)；丢掉 index 会永远访问元素 0。
                const unsigned scale = static_cast<unsigned>(o.at(3).imm());
                const unsigned shift = scale == 8 ? 3u : scale == 4 ? 2u : scale == 2 ? 1u : 0u;
                op(0x8b000000u | (shift << 10), reg(o.at(0)), reg(o.at(1)), reg(o.at(2)));
            } else
                address(reg(o.at(0)), reg(o.at(1)), o.at(2).imm());
            return;
        case Op::Trap:
            put(0xd4200000);
            return;
        case Op::Ret:
            epilogue(o);
            return;
        case Op::Call:
            if (fn.fastContext() && fn.asyncEntry() && !o.at(1).isReg() &&
                o.at(1).kind() == MO::Kind::FunctionAddress &&
                o.at(1).symbol() == "cm_cancel_enter") {
                // 异步入口的取消检查：正常时只读 entryLimit 并返回 0；
                // 取消哨兵（UINTPTR_MAX）或上下文缺失才调用 cm_cancel_enter。
                const std::string prefix = entryPrefix();
                const std::string slow = prefix + ".cancel.slow";
                const std::string done = prefix + ".cancel.done";
                jumpIfZero(28, slow);
                access(true, 64, 16, 28, 48); // ldr x16, [x28, #48]
                op(0xb1000000u | (1u << 10), 31, 16, 0); // cmn x16, #1
                jumpIf(0, slow);
                copy(0, 31); // mov x0, xzr
                jump(done);
                label(slow);
                // 寄存器分配不再把这次取消调用当成 clobber，慢路径要自己保住 x1-x7。
                op(0xd1000000u | (64u << 10), 31, 31); // sub sp, sp, #64
                put(0xa9000000u | (2u << 10) | (31u << 5) | 1u);  // stp x1, x2, [sp]
                put(0xa9000000u | (2u << 15) | (4u << 10) | (31u << 5) | 3u);  // stp x3, x4, [sp, #16]
                put(0xa9000000u | (4u << 15) | (6u << 10) | (31u << 5) | 5u);  // stp x5, x6, [sp, #32]
                access(false, 64, 7, 31, 48);
                call("cm_cancel_enter");
                access(true, 64, 7, 31, 48);
                put(0xa9400000u | (4u << 15) | (6u << 10) | (31u << 5) | 5u);  // ldp x5, x6, [sp, #32]
                put(0xa9400000u | (2u << 15) | (4u << 10) | (31u << 5) | 3u);  // ldp x3, x4, [sp, #16]
                put(0xa9400000u | (2u << 10) | (31u << 5) | 1u);  // ldp x1, x2, [sp]
                op(0x91000000u | (64u << 10), 31, 31); // add sp, sp, #64
                label(done);
                return;
            }
            if (o.at(1).isReg())
                op(0xd63f0000, 0, reg(o[1]));
            else
                call(o.at(1).symbol());
            return;
        case Op::Jump:
            jump(o.at(0).symbol());
            return;
        case Op::CondJump:
            emitCondJump(i, {});
            return;
        case Op::Switch: {
            size_t count = (o.size() - 2) / 2;
            for (size_t j = 0; j < count; ++j) {
                constant(17, o[j + 1].imm());
                op(width > 32 ? 0xeb000000 : 0x6b000000, 31, reg(o[0]), 17);
                put(0x54000041); // b.ne .+8
                jump(o[j + count + 1].symbol());
            }
            jump(o.back().symbol());
            return;
        }
        default:
            break;
        }
        if (o.at(0).isVector()) {
            const unsigned d = vreg(o.at(0)), n = vreg(o.at(1)), m = vreg(o.at(2));
            switch (i.opcode()) {
            case Op::Add: op(0x4ea08400, d, n, m); return; // add vd.4s, vn.4s, vm.4s
            case Op::Sub: op(0x6ea08400, d, n, m); return;
            case Op::And: op(0x4e201c00, d, n, m); return;
            case Op::Or:  op(0x4ea01c00, d, n, m); return;
            case Op::Xor: op(0x6e201c00, d, n, m); return;
            default:
                throw std::runtime_error("尚未实现的向量机器指令");
            }
        }
        unsigned d = reg(o.at(0)), n = reg(o.at(1)), m = 0;
        const bool rhsImm = o.size() > 2 && !o[2].isReg();
        if (o.size() > 2) {
            if (o[2].isReg())
                m = reg(o[2]);
            else if (!(rhsImm && (width == 32 || width == 64) &&
                       (i.opcode() == Op::Add || i.opcode() == Op::Sub || i.opcode() == Op::ICmp))) {
                constant(17, o[2].imm());
                m = 17;
            }
        }
        auto materializeRhs = [&] {
            if (rhsImm && m == 0) {
                constant(17, o[2].imm());
                m = 17;
            }
        };
        auto signedInputs = [&] {
            extend(9, n, width, true);
            extend(10, m, width, true);
            n = 9;
            m = 10;
        };
        const bool narrow = width == 32;
        switch (i.opcode()) {
        case Op::Add:
            if (rhsImm && addSubImmediate(false, false, width, d, n, o[2].imm()))
                break;
            materializeRhs();
            op(narrow ? 0x0b000000 : 0x8b000000, d, n, m);
            break;
        case Op::Sub:
            if (rhsImm && addSubImmediate(true, false, width, d, n, o[2].imm()))
                break;
            materializeRhs();
            op(narrow ? 0x4b000000 : 0xcb000000, d, n, m);
            break;
        case Op::Mul:
            op(narrow ? 0x1b007c00 : 0x9b007c00, d, n, m);
            break;
        case Op::And:
            op(narrow ? 0x0a000000 : 0x8a000000, d, n, m);
            break;
        case Op::Or:
            op(narrow ? 0x2a000000 : 0xaa000000, d, n, m);
            break;
        case Op::Xor:
            op(narrow ? 0x4a000000 : 0xca000000, d, n, m);
            break;
        case Op::Shl:
        case Op::LShr:
        case Op::AShr: {
            if (o[2].kind() == MO::Kind::Immediate) {
                const unsigned bits = width > 32 ? 64u : 32u;
                unsigned amount = static_cast<unsigned>(o[2].imm()) & (bits - 1u);
                const bool wideShift = bits == 64;
                if (i.opcode() == Op::Shl) {
                    const unsigned immr = (bits - amount) & (bits - 1u);
                    const unsigned imms = bits - 1u - amount;
                    put((wideShift ? 0xd3400000u : 0x53000000u) |
                        (immr << 16) | (imms << 10) | (n << 5) | d);
                } else if (i.opcode() == Op::LShr) {
                    put((wideShift ? 0xd3400000u : 0x53000000u) |
                        (amount << 16) | ((bits - 1u) << 10) | (n << 5) | d);
                } else {
                    put((wideShift ? 0x93400000u : 0x13000000u) |
                        (amount << 16) | ((bits - 1u) << 10) | (n << 5) | d);
                }
                break;
            }
            if (i.opcode() == Op::Shl) op(narrow ? 0x1ac02000 : 0x9ac02000, d, n, m);
            else if (i.opcode() == Op::LShr) op(narrow ? 0x1ac02400 : 0x9ac02400, d, n, m);
            else {
                extend(9, n, width, true);
                op(0x9ac02800, d, 9, m);
            }
            break;
        }
        case Op::Rotl:
        case Op::Rotr:
            if (o[2].kind() == MO::Kind::Immediate) {
                const unsigned bits = width > 32 ? 64u : 32u;
                unsigned amount = static_cast<unsigned>(o[2].imm()) & (bits - 1u);
                if (i.opcode() == Op::Rotl) amount = (bits - amount) & (bits - 1u);
                const bool wideRot = bits == 64;
                put((wideRot ? 0x93c00000u : 0x13800000u) |
                    (n << 16) | (amount << 10) | (n << 5) | d);
                break;
            }
            if (i.opcode() == Op::Rotl) {
                op(0xcb000000, 9, 31, m);
                m = 9;
            }
            op(width == 32 ? 0x1ac02c00 : 0x9ac02c00, d, n, m);
            break;
        case Op::SDiv:
        case Op::UDiv:
        case Op::SRem:
        case Op::URem: {
            bool sign = i.opcode() == Op::SDiv || i.opcode() == Op::SRem;
            if (sign)
                signedInputs();
            op(sign ? 0x9ac00c00 : 0x9ac00800, 11, n, m);
            if (i.opcode() == Op::SRem || i.opcode() == Op::URem)
                op(0x9b008000u | (n << 10), d, 11, m);
            else
                copy(d, 11);
            break;
        }
        case Op::ICmp: {
            constexpr unsigned cond[] = {0, 1, 8, 2, 3, 9, 12, 10, 11, 13};
            if (!(rhsImm && (width == 32 || width == 64) &&
                  addSubImmediate(true, true, width, 31, n, o[2].imm()))) {
                materializeRhs();
                if (i.predicate() >= 6 && width != 32)
                    signedInputs();
                op(width == 32 ? 0x6b000000 : 0xeb000000, 31, n, m);
            }
            cset(d, cond[i.predicate()]);
            return;
        }
        case Op::Select: {
            unsigned alt;
            if (o.at(3).isReg())
                alt = reg(o.at(3));
            else if (o.at(3).kind() == MO::Kind::Immediate) {
                constant(16, o.at(3).imm());
                alt = 16;
            } else
                throw std::runtime_error("不支持的 Select 备选值");
            op(0xf1000000, 31, n);
            op(0x9a801000, d, m, alt);
            break;
        }
        case Op::SExt:
            extend(d, n, o[1].valueWidth(), true);
            break;
        case Op::ZExt:
            extend(d, n, o[1].valueWidth());
            break;
        case Op::Trunc:
        case Op::IntToPtr:
        case Op::PtrToInt:
        case Op::BitCast:
        case Op::AddrSpaceCast:
            copy(d, n);
            break;
        default:
            floatOp(i, d, n, m);
            return;
        }
        const bool narrowAlu = width == 32 &&
            (i.opcode() == Op::Add || i.opcode() == Op::Sub || i.opcode() == Op::Mul ||
             i.opcode() == Op::And || i.opcode() == Op::Or || i.opcode() == Op::Xor ||
             i.opcode() == Op::Shl || i.opcode() == Op::LShr ||
             i.opcode() == Op::Rotl || i.opcode() == Op::Rotr);
        if (!narrowAlu)
            extend(d, d, width);
    }

  public:
    Selector(const MachineFunction& f, MCFunction& out) : MCCodeEmitter(out), fn(f) {}
    void findCancelMerge() {
        mergeCancel_ = false;
        if (!fn.fastContext() || !fn.asyncEntry() || fn.windowsArm64() || fn.blocks().empty())
            return;
        const auto& instrs = fn.blocks().front().instrs();
        for (size_t k = 0; k < instrs.size(); ++k) {
            const auto& call = instrs[k];
            if (call.opcode() != Op::Call || call.operands().size() < 2)
                continue;
            const auto& callee = call.operands()[1];
            if (callee.kind() != MO::Kind::FunctionAddress || callee.symbol() != "cm_cancel_enter")
                continue;
            if (k + 3 >= instrs.size())
                return;
            const auto& copyRet = instrs[k + 1];
            if (copyRet.opcode() != Op::Copy || copyRet.operands().size() < 2 ||
                !copyRet.operands()[1].isPhysicalReg() || copyRet.operands()[1].reg() != X)
                return;
            size_t cmpAt = k + 2;
            if (cmpAt + 1 < instrs.size() && instrs[cmpAt].opcode() == Op::Copy &&
                instrs[cmpAt].operands().size() >= 2 &&
                instrs[cmpAt].operands()[1].kind() == MO::Kind::Immediate &&
                instrs[cmpAt].operands()[1].imm() == 0)
                ++cmpAt;
            if (cmpAt + 1 >= instrs.size())
                return;
            const auto& cmp = instrs[cmpAt];
            const auto& branch = instrs[cmpAt + 1];
            if (cmp.opcode() != Op::ICmp || cmp.operands().size() < 3 ||
                branch.opcode() != Op::CondJump)
                return;
            const auto& rhs = cmp.operands()[2];
            const bool zeroImm = rhs.kind() == MO::Kind::Immediate && rhs.imm() == 0;
            const bool zeroReg = rhs.isPhysicalReg() && cmpAt == k + 3 &&
                instrs[k + 2].operands()[0].isPhysicalReg() &&
                rhs.reg() == instrs[k + 2].operands()[0].reg();
            if (!zeroImm && !zeroReg)
                return;
            mergeCancel_ = true;
            cancelAt_ = k;
            cancelEnd_ = cmpAt + 1;
            return;
        }
    }
    void run() {
        mc.name = fn.name();
        findCancelMerge();
        // 帧布局记录的 callee-saved 集合（GPR 19..、向量 32+reg）必须交给
        // 对象层生成 FDE；否则 CFI 只描述 x29/x30，展开会读不到调用者的
        // x19..x28/v8..v15。
        mc.ehFrameSavedRegs = fn.ehFrameSavedRegs();
        prologue();
        bool published = false;
        const auto& blocks = fn.blocks();
        for (size_t bi = 0; bi < blocks.size(); ++bi) {
            const auto& b = blocks[bi];
            const std::string nextBlock =
                bi + 1 < blocks.size() ? blocks[bi + 1].name() : std::string();
            label(b.name());
            const auto& instrs = b.instrs();
            for (size_t k = 0; k < instrs.size(); ++k) {
                const MachineInstr& i = instrs[k];
                // 先把所有入参（含溢出）移出易失寄存器，才能调用帧发布入口。
                if (!published && i.opcode() != Op::CopyFromReg && i.opcode() != Op::Store) {
                    publish();
                    published = true;
                }
                if (mergeCancel_ && bi == 0 && k == cancelAt_)
                    jumpIfNotZero(16, instrs[cancelEnd_].operands().at(2).symbol());
                if (i.opcode() == Op::ICmp && i.branchOnlyCompare() && i.operands().size() >= 3 &&
                    i.operands()[0].isPhysicalReg()) {
                    auto touchesCompareReg = [&](const MachineInstr& instr) {
                        for (const auto& op : instr.operands()) {
                            if (!op.isPhysicalReg()) continue;
                            for (const auto& cmpOp : i.operands()) {
                                if (cmpOp.isPhysicalReg() && cmpOp.reg() == op.reg())
                                    return true;
                            }
                        }
                        return false;
                    };
                    size_t branchAt = k + 1;
                    bool resultClobbered = false;
                    while (branchAt < instrs.size()) {
                        const auto op = instrs[branchAt].opcode();
                        const bool flagSafe = op == Op::Copy || op == Op::Load ||
                                              op == Op::Store || op == Op::LEA;
                        if (!flagSafe) break;
                        // Delaying the compare past these instructions is only
                        // safe if they do not read or write any register used by
                        // the compare. Otherwise the fused branch observes a
                        // different source value (or a clobbered result).
                        if (touchesCompareReg(instrs[branchAt])) {
                            resultClobbered = true;
                            break;
                        }
                        ++branchAt;
                    }
                    if (!resultClobbered && branchAt < instrs.size()) {
                        const MachineInstr& next = instrs[branchAt];
                        if (next.opcode() == Op::CondJump && next.operands().size() >= 3 &&
                            next.operands()[0].isPhysicalReg() &&
                            i.operands()[0].reg() == next.operands()[0].reg()) {
                            for (size_t copyAt = k + 1; copyAt < branchAt; ++copyAt) emit(instrs[copyAt]);
                            fusedBranch(i, next, branchAt + 1 == instrs.size() ? nextBlock : std::string());
                            k = branchAt;
                            continue;
                        }
                    }
                }
                if (i.opcode() == Op::CondJump && k + 1 == instrs.size()) {
                    emitCondJump(i, nextBlock);
                    continue;
                }
                if (i.opcode() == Op::Jump && k + 1 == instrs.size() &&
                    !nextBlock.empty() && i.operands().at(0).symbol() == nextBlock)
                    continue;
                emit(i);
            }
        }
        finish();
        finalizeWindowsUnwind();
    }
};
} // namespace

bool select(const MachineFunction& fn, MCFunction& out, std::string& error) {
    try {
        Selector(fn, out).run();
        return true;
    } catch (const std::exception& e) {
        error = std::string("AArch64: ") + e.what();
        return false;
    }
}
} // namespace aarch64
} // namespace backend

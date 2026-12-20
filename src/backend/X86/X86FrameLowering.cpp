#include "X86FrameLowering.h"

#include "../CodeGen/MachineFunction.h"

#include <algorithm>
#include <limits>
#include <unordered_set>

namespace backend {

namespace {

// 被调用者保存的整数寄存器（x86-64 System V）。rbp/rsp 单独处理。
const X86Reg kCalleeSaved[] = {
    X86Reg::RBX, X86Reg::R12, X86Reg::R13, X86Reg::R14, X86Reg::R15};

// 序言里 cm_frame_push 会破坏调用者保存寄存器；形参仍在这些寄存器里，
// 必须先压栈再恢复（见 test/e2e/frame_bound.c-- / virtual_methods.c--）。
const X86Reg kArgSave[] = {
    X86Reg::RDI, X86Reg::RSI, X86Reg::RDX, X86Reg::RCX, X86Reg::R8, X86Reg::R9};
// System V 浮点/向量实参在 xmm0..xmm7；同样会被 C 调用打掉。
const X86Reg kXmmArgSave[] = {
    X86Reg::XMM0, X86Reg::XMM1, X86Reg::XMM2, X86Reg::XMM3,
    X86Reg::XMM4, X86Reg::XMM5, X86Reg::XMM6, X86Reg::XMM7};

void setBit(std::vector<uint8_t>& bits, uint32_t word) {
    const size_t i = static_cast<size_t>(word >> 3);
    if (bits.size() <= i) bits.resize(i + 1, 0);
    bits[i] = static_cast<uint8_t>(bits[i] | (1u << (word & 7)));
}

} // namespace

bool X86FrameLowering::run(MachineFunction& function, std::string& error) {
    error.clear();
    layout_ = Layout();
    needPrologueStackCheck_ = false;

    if (function.blocks().empty()) return true;

    // ---- 1. 收集用到的被调用者保存寄存器 ----
    //
    // 只看「被定义或被使用」的物理寄存器里属于被调用者保存的那几个。
    // 按固定顺序保存，保证同一函数的产物可复现。
    std::unordered_set<unsigned> used;
    for (const MachineBasicBlock& block : function.blocks())
        for (const MachineInstr& inst : block.instrs())
            for (const MachineOperand& op : inst.operands()) {
                if (!op.isPhysicalReg()) continue;
                // 只看 GPR：XMM 的物理编号减去 PHYS_RAX 会落到 EAX.. 区间，
                // 再取 encoding 会把 xmm3 误判成 rbx，从而多保存一串 callee-saved。
                if (op.reg() < MachineRegisterInfo::PHYS_RAX ||
                    op.reg() > MachineRegisterInfo::PHYS_R15)
                    continue;
                used.insert(x86RegisterEncoding(
                    static_cast<X86Reg>(op.reg() - MachineRegisterInfo::PHYS_RAX)));
            }

    for (X86Reg reg : kCalleeSaved)
        if (used.count(x86RegisterEncoding(reg))) layout_.calleeSaved.push_back(reg);

    // DWARF 寄存器编号与 X86Reg 枚举顺序不同（见 document/impl/eh-frame.md）。
    auto dwarfReg = [](X86Reg reg) -> uint8_t {
        switch (reg) {
            case X86Reg::RAX: return 0;
            case X86Reg::RDX: return 1;
            case X86Reg::RCX: return 2;
            case X86Reg::RBX: return 3;
            case X86Reg::RSI: return 4;
            case X86Reg::RDI: return 5;
            case X86Reg::RBP: return 6;
            case X86Reg::RSP: return 7;
            case X86Reg::R8: return 8;
            case X86Reg::R9: return 9;
            case X86Reg::R10: return 10;
            case X86Reg::R11: return 11;
            case X86Reg::R12: return 12;
            case X86Reg::R13: return 13;
            case X86Reg::R14: return 14;
            case X86Reg::R15: return 15;
            default: return 0;
        }
    };
    std::vector<uint8_t> ehRegs;
    ehRegs.reserve(layout_.calleeSaved.size());
    for (X86Reg reg : layout_.calleeSaved) ehRegs.push_back(dwarfReg(reg));
    function.setEhFrameSavedRegs(std::move(ehRegs));

    // ---- 1b. 含引用槽时预留帧句柄槽（非根）----
    bool needsFramePush = false;
    for (const auto& entry : function.stackSlots()) {
        if (function.stackSlotGcPtrWords(entry.first) ||
            function.stackSlotGcVarWords(entry.first)) {
            needsFramePush = true;
            break;
        }
    }
    unsigned handleSlot = 0;
    unsigned retSaveSlot = 0;
    unsigned retSaveSlotRdx = 0;
    unsigned argHomeSlot[sizeof(kArgSave) / sizeof(kArgSave[0])] = {};
    constexpr unsigned kArgHomeCount = sizeof(kArgSave) / sizeof(kArgSave[0]);
    unsigned xmmHomeSlot[sizeof(kXmmArgSave) / sizeof(kXmmArgSave[0])] = {};
    constexpr unsigned kXmmHomeCount = sizeof(kXmmArgSave) / sizeof(kXmmArgSave[0]);
    unsigned retSaveXmmSlot = 0;
    bool hasHandleSlot = false;
    if (needsFramePush) {
        handleSlot = function.allocateStackSlot(8);
        // string/var 双字返回在 rax:rdx；cm_frame_pop 是 C 调用，会破坏两者。
        retSaveSlot = function.allocateStackSlot(8);
        retSaveSlotRdx = function.allocateStackSlot(8);
        // 浮点返回在 xmm0；同样要跨 frame_pop 保活。
        retSaveXmmSlot = function.allocateStackSlot(8);
        // 实参必须在 cm_frame_push 之前落入帧内根槽：push 时若 stackScan
        // 已请求，只活在 rdi..r9 里的引用会被误回收。
        for (unsigned i = 0; i < kArgHomeCount; ++i)
            argHomeSlot[i] = function.allocateStackSlot(8);
        for (unsigned i = 0; i < kXmmHomeCount; ++i)
            xmmHomeSlot[i] = function.allocateStackSlot(8);
        hasHandleSlot = true;
    }

    // ---- 2. 分配偏移 ----
    //
    // 布局顺序（向下增长）：
    //   [rbp-8]  被调用者保存区（每个 8 字节）
    //   然后    各个栈槽（溢出槽、alloca）
    //
    uint64_t usedBytes = 0;
    constexpr uint64_t frameLimit = std::numeric_limits<int32_t>::max() - 15;

    for (size_t i = 0; i < layout_.calleeSaved.size(); ++i) {
        usedBytes += 8;
        layout_.calleeSavedOffsets.push_back(-static_cast<int32_t>(usedBytes));
    }

    std::vector<unsigned> slots;
    for (const auto& entry : function.stackSlots()) slots.push_back(entry.first);
    std::sort(slots.begin(), slots.end());
    for (unsigned slot : slots) {
        const unsigned align = function.stackSlotAlign(slot);
        // RBP is guaranteed to be 16-byte aligned by this prologue.
        if (!align || (align & (align - 1)) || align > 16) {
            error = "帧布局: 不支持的栈槽对齐 " + std::to_string(align);
            return false;
        }
        // Scalar accesses may use a full word for narrow values on this backend.
        // Keep the existing minimum slot padding while respecting larger objects.
        const auto storage = (uint64_t(function.stackSlotBytes(slot)) + 7) & ~uint64_t(7);
        usedBytes = (usedBytes + storage + align - 1) & ~uint64_t(align - 1);
        if (usedBytes > frameLimit) {
            error = "帧布局: 栈帧超出 x86 位移范围";
            return false;
        }
        function.setStackSlotOffset(slot, -static_cast<int32_t>(usedBytes));
    }

    // ---- 2b. 出参区 ----
    //
    // 栈上实参必须落在调用时的 [rsp+0], [rsp+8]......。整帧底部留出
    // 8 * (最大栈上实参个数) 字节，帧对齐后第一个栈上实参的地址正好是
    // rbp - frameSize = rsp。对齐产生的填充落在局部槽与出参区之间。
    // Win64 用户 extern 额外在最底部留 32 字节 shadow，栈上实参从 [rsp+32] 起。
    unsigned outgoingCount = 0;
    for (const MachineBasicBlock& block : function.blocks())
        for (const MachineInstr& inst : block.instrs())
            for (const MachineOperand& op : inst.operands())
                if (op.isOutgoingArg()) {
                    const unsigned index = static_cast<unsigned>(op.imm());
                    if (index + 1 > outgoingCount) outgoingCount = index + 1;
                }
    const unsigned shadow = function.win64Shadow();
    if (usedBytes + uint64_t(outgoingCount) * 8 + shadow > frameLimit) {
        error = "帧布局: 出参区超出 x86 位移范围";
        return false;
    }
    layout_.outgoingBytes = outgoingCount * 8 + shadow;

    // 序言里 sub rsp,N 之后 rsp 必须 16 字节对齐：
    //   进入函数时 rsp % 16 == 8（call 压了返回地址）
    //   push rbp 后 rsp % 16 == 0，所以 N 必须是 16 的倍数。
    unsigned frameSize = static_cast<unsigned>((usedBytes + layout_.outgoingBytes + 15u) & ~uint64_t(15));
    layout_.frameSize = frameSize;
    function.setFrameSize(frameSize);
    if (outgoingCount) {
        layout_.outgoingArgBase = -static_cast<int32_t>(frameSize);
        function.setOutgoingArgBase(layout_.outgoingArgBase);
    }

    // ---- 2c. 静态 GC 位图 ----
    //
    // base = 发布时的 rsp = rbp - frameSize；第 i 位对应 base + 8*i。
    // 槽偏移是 rbp 相对负数，故 wordIndex = (frameSize + rbpOffset) / 8。
    std::string bitsName;
    std::string valuesName;
    uint32_t nbits = 0;
    bool hasValueBits = false;
    int32_t handleOffset = 0;
    int32_t retSaveOffset = 0;
    int32_t retSaveOffsetRdx = 0;
    int32_t retSaveOffsetXmm = 0;
    int32_t argHomeOffset[kArgHomeCount] = {};
    int32_t xmmHomeOffset[kXmmHomeCount] = {};
    if (needsFramePush) {
        nbits = frameSize / 8;
        std::vector<uint8_t> bits((nbits + 7) / 8, 0);
        std::vector<uint8_t> values((nbits + 7) / 8, 0);
        for (unsigned slot : slots) {
            const uint64_t ptrMask = function.stackSlotGcPtrWords(slot);
            const uint64_t varMask = function.stackSlotGcVarWords(slot);
            if (!ptrMask && !varMask) continue;
            const int32_t off = function.stackSlotOffset(slot);
            const int64_t baseIndex = (static_cast<int64_t>(frameSize) + off) / 8;
            if (baseIndex < 0) {
                error = "帧布局: GC 根槽偏移非法";
                return false;
            }
            for (unsigned w = 0; w < 64; ++w) {
                if (ptrMask & (uint64_t{1} << w)) {
                    const uint32_t idx = static_cast<uint32_t>(baseIndex) + w;
                    if (idx >= nbits) {
                        error = "帧布局: GC 根字超出帧范围";
                        return false;
                    }
                    setBit(bits, idx);
                }
                if (varMask & (uint64_t{1} << w)) {
                    // values 位标在 meta 字；payload 在下一字（与堆 visitWords 一致）。
                    const uint32_t meta = static_cast<uint32_t>(baseIndex) + w;
                    if (meta + 1 >= nbits) {
                        error = "帧布局: var 根字超出帧范围";
                        return false;
                    }
                    setBit(values, meta);
                    hasValueBits = true;
                }
            }
        }
        // 保守：整帧凡未标 values 的字都当可能的指针。规则 3（引用不得只
        // 活在 callee-saved / 溢出槽）尚未强制时，精确位图不够；headerOf
        // 会丢掉非堆位型。句柄槽（native StackFrame*）除外，避免把任务对象
        // 内联帧误当成堆根放大保留集。
        uint32_t handleIdx = ~0u;
        if (hasHandleSlot) {
            const int64_t idx =
                (static_cast<int64_t>(frameSize) + handleOffset) / 8;
            if (idx >= 0 && static_cast<uint32_t>(idx) < nbits)
                handleIdx = static_cast<uint32_t>(idx);
        }
        for (uint32_t i = 0; i < nbits; ++i) {
            if (i == handleIdx) continue;
            const size_t bi = i >> 3;
            const uint8_t mask = static_cast<uint8_t>(1u << (i & 7));
            if (bi < values.size() && (values[bi] & mask)) continue;
            setBit(bits, i);
        }
        bitsName = "cm$fb$" + function.name();
        if (hasValueBits) {
            valuesName = "cm$fv$" + function.name();
            function.setFrameGcBitmap(bitsName, std::move(bits), valuesName, std::move(values));
        } else {
            function.setFrameGcBitmap(bitsName, std::move(bits));
        }
        handleOffset = function.stackSlotOffset(handleSlot);
        retSaveOffset = function.stackSlotOffset(retSaveSlot);
        retSaveOffsetRdx = function.stackSlotOffset(retSaveSlotRdx);
        retSaveOffsetXmm = function.stackSlotOffset(retSaveXmmSlot);
        for (unsigned i = 0; i < kArgHomeCount; ++i)
            argHomeOffset[i] = function.stackSlotOffset(argHomeSlot[i]);
        for (unsigned i = 0; i < kXmmHomeCount; ++i)
            xmmHomeOffset[i] = function.stackSlotOffset(xmmHomeSlot[i]);
    }

    // ---- 3. 序言 ----
    //
    // 约定见 document/impl/frame-layout.md：
    //   push rbp; mov rbp, rsp;
    //   [大帧] 保存实参 → cm_stack_check(frameSize) → 恢复实参；
    //   sub rsp / STACK_PROBE；
    //   再保存 callee-saved；含根时清零 → cm_frame_push。
    // 必须先扩逻辑窗口再 probe：否则 SP 先越出 [lo,hi)，growAtEntry 直接失败。
    {
        MCInst push;
        push.opcode = MCOpcode::PUSH64r;
        push.operands = {MCOperand::reg(X86Reg::RBP)};
        layout_.prologue.push_back(push);

        MCInst mov;
        mov.opcode = MCOpcode::MOV64rr;
        mov.operands = {MCOperand::reg(X86Reg::RBP), MCOperand::reg(X86Reg::RSP)};
        layout_.prologue.push_back(mov);

        // 与文档一致：非叶或帧 > 256 时在 sub rsp 前检查。这里用帧大小判定
        // （叶/非叶在 MIR 阶段不易可靠区分）；小帧仍靠体首 cm_function_enter。
        constexpr unsigned kStackCheckThreshold = 256;
        constexpr unsigned probeStride = 4096;
        const unsigned pages = frameSize / probeStride;
        // 供步骤 6：序言已扩栈时，体首 cm_function_enter 改为 cancel（避免占帧后再按整帧 need）。
        needPrologueStackCheck_ = frameSize > kStackCheckThreshold;
        if (needPrologueStackCheck_) {
            // 检查会按 C ABI 破坏调用者保存寄存器；形参仍在这些寄存器里。
            for (X86Reg reg : kArgSave) {
                MCInst p;
                p.opcode = MCOpcode::PUSH64r;
                p.operands = {MCOperand::reg(reg)};
                layout_.prologue.push_back(p);
            }
            {
                MCInst movImm;
                movImm.opcode = MCOpcode::MOV64ri;
                movImm.operands = {MCOperand::reg(X86Reg::RDI),
                                   MCOperand::imm(static_cast<int64_t>(frameSize))};
                layout_.prologue.push_back(movImm);
            }
            {
                MCInst call;
                call.opcode = MCOpcode::CALL;
                call.operands = {MCOperand::symbol("cm_stack_check")};
                layout_.prologue.push_back(call);
            }
            for (size_t i = sizeof(kArgSave) / sizeof(kArgSave[0]); i > 0; --i) {
                MCInst p;
                p.opcode = MCOpcode::POP64r;
                p.operands = {MCOperand::reg(kArgSave[i - 1])};
                layout_.prologue.push_back(p);
            }
        }

        if (pages) {
            MCInst probe;
            probe.opcode = MCOpcode::STACK_PROBE;
            probe.operands = {MCOperand::imm(pages)};
            layout_.prologue.push_back(probe);
        }
        const unsigned remainder = frameSize % probeStride;
        if (remainder > 0) {
            MCInst sub;
            sub.opcode = MCOpcode::SUB64ri;
            sub.operands = {MCOperand::reg(X86Reg::RSP),
                            MCOperand::imm(static_cast<int64_t>(remainder))};
            layout_.prologue.push_back(sub);
        }

        for (size_t i = 0; i < layout_.calleeSaved.size(); ++i) {
            MCInst save;
            save.opcode = MCOpcode::MOV64mr;
            save.operands = {MCOperand::memory(X86Reg::RBP, layout_.calleeSavedOffsets[i]),
                             MCOperand::reg(layout_.calleeSaved[i])};
            layout_.prologue.push_back(save);
        }

        if (needsFramePush) {
            // 根槽必须在发布前为 0，否则扫描会把垃圾当指针。
            {
                MCInst xorZ;
                xorZ.opcode = MCOpcode::XORrr;
                xorZ.operands = {MCOperand::reg(X86Reg::EAX), MCOperand::reg(X86Reg::EAX)};
                layout_.prologue.push_back(xorZ);
            }
            for (unsigned slot : slots) {
                const uint64_t ptrMask = function.stackSlotGcPtrWords(slot);
                const uint64_t varMask = function.stackSlotGcVarWords(slot);
                if (!ptrMask && !varMask) continue;
                const int32_t off = function.stackSlotOffset(slot);
                const unsigned words =
                    (function.stackSlotBytes(slot) + 7u) / 8u;
                for (unsigned w = 0; w < words; ++w) {
                    if (!((ptrMask | varMask) & (uint64_t{1} << w))) continue;
                    MCInst store;
                    store.opcode = MCOpcode::MOV64mr;
                    store.operands = {
                        MCOperand::memory(X86Reg::RBP, off + static_cast<int32_t>(w * 8)),
                        MCOperand::reg(X86Reg::RAX)};
                    layout_.prologue.push_back(store);
                    if (varMask & (uint64_t{1} << w)) {
                        MCInst storePayload;
                        storePayload.opcode = MCOpcode::MOV64mr;
                        storePayload.operands = {
                            MCOperand::memory(X86Reg::RBP, off + static_cast<int32_t>((w + 1) * 8)),
                            MCOperand::reg(X86Reg::RAX)};
                        layout_.prologue.push_back(storePayload);
                    }
                }
            }
            {
                MCInst storeHandle;
                storeHandle.opcode = MCOpcode::MOV64mr;
                storeHandle.operands = {MCOperand::memory(X86Reg::RBP, handleOffset),
                                       MCOperand::reg(X86Reg::RAX)};
                layout_.prologue.push_back(storeHandle);
                MCInst storeRet;
                storeRet.opcode = MCOpcode::MOV64mr;
                storeRet.operands = {MCOperand::memory(X86Reg::RBP, retSaveOffset),
                                     MCOperand::reg(X86Reg::RAX)};
                layout_.prologue.push_back(storeRet);
                MCInst storeRetRdx;
                storeRetRdx.opcode = MCOpcode::MOV64mr;
                storeRetRdx.operands = {MCOperand::memory(X86Reg::RBP, retSaveOffsetRdx),
                                        MCOperand::reg(X86Reg::RAX)};
                layout_.prologue.push_back(storeRetRdx);
            }

            // 实参落入帧内根槽（保守位图会扫到），再组装 frame_push 的 C 实参。
            for (unsigned i = 0; i < kArgHomeCount; ++i) {
                MCInst st;
                st.opcode = MCOpcode::MOV64mr;
                st.operands = {MCOperand::memory(X86Reg::RBP, argHomeOffset[i]),
                               MCOperand::reg(kArgSave[i])};
                layout_.prologue.push_back(st);
            }
            for (unsigned i = 0; i < kXmmHomeCount; ++i) {
                MCInst st;
                st.opcode = MCOpcode::MOVSDmr;
                st.operands = {MCOperand::memory(X86Reg::RBP, xmmHomeOffset[i]),
                               MCOperand::reg(kXmmArgSave[i])};
                layout_.prologue.push_back(st);
            }

            {
                MCInst lea;
                lea.opcode = MCOpcode::LEA64rm;
                lea.operands = {MCOperand::reg(X86Reg::RDI),
                                MCOperand::memory(X86Reg::RBP, -static_cast<int32_t>(frameSize))};
                layout_.prologue.push_back(lea);
            }
            {
                MCInst movN;
                movN.opcode = MCOpcode::MOV32ri;
                movN.operands = {MCOperand::reg(X86Reg::ESI),
                                 MCOperand::imm(static_cast<int64_t>(nbits))};
                layout_.prologue.push_back(movN);
            }
            {
                MCInst leaBits;
                leaBits.opcode = MCOpcode::LEA64rm;
                leaBits.operands = {MCOperand::reg(X86Reg::RDX), MCOperand::ripSymbol(bitsName)};
                layout_.prologue.push_back(leaBits);
            }
            if (hasValueBits) {
                MCInst leaVals;
                leaVals.opcode = MCOpcode::LEA64rm;
                leaVals.operands = {MCOperand::reg(X86Reg::RCX), MCOperand::ripSymbol(valuesName)};
                layout_.prologue.push_back(leaVals);
                MCInst call;
                call.opcode = MCOpcode::CALL;
                call.operands = {MCOperand::symbol("cm_frame_push_values")};
                layout_.prologue.push_back(call);
            } else {
                MCInst call;
                call.opcode = MCOpcode::CALL;
                call.operands = {MCOperand::symbol("cm_frame_push")};
                layout_.prologue.push_back(call);
            }
            {
                MCInst store;
                store.opcode = MCOpcode::MOV64mr;
                store.operands = {MCOperand::memory(X86Reg::RBP, handleOffset),
                                  MCOperand::reg(X86Reg::RAX)};
                layout_.prologue.push_back(store);
            }

            for (unsigned i = 0; i < kArgHomeCount; ++i) {
                MCInst ld;
                ld.opcode = MCOpcode::MOV64rm;
                ld.operands = {MCOperand::reg(kArgSave[i]),
                               MCOperand::memory(X86Reg::RBP, argHomeOffset[i])};
                layout_.prologue.push_back(ld);
            }
            for (unsigned i = 0; i < kXmmHomeCount; ++i) {
                MCInst ld;
                ld.opcode = MCOpcode::MOVSDrm;
                ld.operands = {MCOperand::reg(kXmmArgSave[i]),
                               MCOperand::memory(X86Reg::RBP, xmmHomeOffset[i])};
                layout_.prologue.push_back(ld);
            }
        }
    }

    // ---- 4. 尾声 ----
    //
    // 先 cm_frame_pop（保留 rax/xmm0 返回值），再恢复被调用者保存寄存器，然后 leave。
    {
        if (needsFramePush) {
            // cm_frame_pop 按 C ABI 可破坏所有调用者保存寄存器；双字返回先入栈。
            MCInst saveRet;
            saveRet.opcode = MCOpcode::MOV64mr;
            saveRet.operands = {MCOperand::memory(X86Reg::RBP, retSaveOffset),
                                MCOperand::reg(X86Reg::RAX)};
            layout_.epilogue.push_back(saveRet);
            MCInst saveRetRdx;
            saveRetRdx.opcode = MCOpcode::MOV64mr;
            saveRetRdx.operands = {MCOperand::memory(X86Reg::RBP, retSaveOffsetRdx),
                                   MCOperand::reg(X86Reg::RDX)};
            layout_.epilogue.push_back(saveRetRdx);
            MCInst saveRetXmm;
            saveRetXmm.opcode = MCOpcode::MOVSDmr;
            saveRetXmm.operands = {MCOperand::memory(X86Reg::RBP, retSaveOffsetXmm),
                                   MCOperand::reg(X86Reg::XMM0)};
            layout_.epilogue.push_back(saveRetXmm);

            MCInst loadHandle;
            loadHandle.opcode = MCOpcode::MOV64rm;
            loadHandle.operands = {MCOperand::reg(X86Reg::RDI),
                                   MCOperand::memory(X86Reg::RBP, handleOffset)};
            layout_.epilogue.push_back(loadHandle);

            MCInst call;
            call.opcode = MCOpcode::CALL;
            call.operands = {MCOperand::symbol("cm_frame_pop")};
            layout_.epilogue.push_back(call);

            MCInst restoreRet;
            restoreRet.opcode = MCOpcode::MOV64rm;
            restoreRet.operands = {MCOperand::reg(X86Reg::RAX),
                                   MCOperand::memory(X86Reg::RBP, retSaveOffset)};
            layout_.epilogue.push_back(restoreRet);
            MCInst restoreRetRdx;
            restoreRetRdx.opcode = MCOpcode::MOV64rm;
            restoreRetRdx.operands = {MCOperand::reg(X86Reg::RDX),
                                      MCOperand::memory(X86Reg::RBP, retSaveOffsetRdx)};
            layout_.epilogue.push_back(restoreRetRdx);
            MCInst restoreRetXmm;
            restoreRetXmm.opcode = MCOpcode::MOVSDrm;
            restoreRetXmm.operands = {MCOperand::reg(X86Reg::XMM0),
                                      MCOperand::memory(X86Reg::RBP, retSaveOffsetXmm)};
            layout_.epilogue.push_back(restoreRetXmm);
        }

        for (size_t i = layout_.calleeSaved.size(); i-- > 0;) {
            MCInst restore;
            restore.opcode = MCOpcode::MOV64rm;
            restore.operands = {MCOperand::reg(layout_.calleeSaved[i]),
                                MCOperand::memory(X86Reg::RBP, layout_.calleeSavedOffsets[i])};
            layout_.epilogue.push_back(restore);
        }

        MCInst leave;
        leave.opcode = MCOpcode::LEAVE;
        layout_.epilogue.push_back(leave);
    }

    // ---- 5. 改写 FrameIndex 与栈传入参 ----
    //
    // 溢出槽与 alloca 在机器 IR 里是 FrameIndex，编码器只认 [base+disp]。
    // 这里统一换成 [rbp + offset]。
    // 第 7 个及以后的形参由调用者压在栈上，地址是 rbp+16+8*(i-6)，
    // 同样在这里落成确定的内存操作数。
    for (MachineBasicBlock& block : function.blocks()) {
        for (MachineInstr& inst : block.instrs()) {
            for (MachineOperand& op : inst.operands()) {
                if (op.isOutgoingArg()) {
                    if (!function.hasOutgoingArgBase()) {
                        error = "帧布局: 出参区没有分配地址";
                        return false;
                    }
                    const unsigned index = static_cast<unsigned>(op.imm());
                    const bool def = op.isDef();
                    op = MachineOperand::memory(MachineRegisterInfo::PHYS_RBP,
                                                function.outgoingArgOffset(index));
                    op.setDef(def);
                    continue;
                }
                if (op.kind() == MachineOperand::Kind::IncomingStackArg) {
                    const bool def = op.isDef();
                    op = MachineOperand::memory(MachineRegisterInfo::PHYS_RBP,
                                                static_cast<int32_t>(op.imm()));
                    op.setDef(def);
                    continue;
                }
                if (!op.isFrameIndex()) continue;
                const unsigned slot = static_cast<unsigned>(op.frameIndex());
                if (!function.hasStackSlotOffset(slot)) {
                    error = "帧布局: 栈槽 " + std::to_string(slot) + " 没有分配偏移";
                    return false;
                }
                const int32_t offset = function.stackSlotOffset(slot);
                const bool def = op.isDef();
                op = MachineOperand::memory(MachineRegisterInfo::PHYS_RBP, offset);
                op.setDef(def);
            }
        }
    }

    // ---- 6. 插入序言与尾声 ----
    //
    // 序言放在入口块最前；每个 Ret 之前插尾声。
    // Ret 是终结指令，不能删掉（块必须有终结指令），所以尾声插在它前面。
    {
        auto wrap = [](const MCInst& mc) {
            MachineInstr mi(MachineInstr::Opcode::RawMC);
            mi.mc() = mc;
            return mi;
        };

        std::vector<MachineInstr>& entry = function.blocks().front().instrs();
        std::vector<MachineInstr> prologueInstrs;
        for (const MCInst& mc : layout_.prologue) prologueInstrs.push_back(wrap(mc));
        entry.insert(entry.begin(), prologueInstrs.begin(), prologueInstrs.end());

        // 尾声不插进指令流：交给指令选择在 Ret 处发射，这样返回值
        // 可以先搬进 rax，再恢复被调用者保存寄存器。
        function.setEpilogue(layout_.epilogue);
    }

    // 序言已 cm_stack_check(frameSize) 并完成 sub rsp 后，体里再
    // cm_function_enter(frameBytes) 会把「已占用的整帧」又算进 need，大帧必失败。
    // 改成 cm_cancel_enter：保留门闩/GC/取消，不再做栈检查。
    if (needPrologueStackCheck_) {
        for (MachineBasicBlock& block : function.blocks()) {
            for (MachineInstr& inst : block.instrs()) {
                if (inst.opcode() != MachineInstr::Opcode::Call) continue;
                if (inst.operands().size() < 2) continue;
                const MachineOperand& calleeOp = inst.operands()[1];
                if (calleeOp.kind() != MachineOperand::Kind::FunctionAddress) continue;
                if (calleeOp.symbol() != "cm_function_enter") continue;
                std::vector<MachineOperand> kept;
                kept.reserve(inst.operands().size());
                for (size_t i = 0; i < inst.operands().size(); ++i) {
                    const MachineOperand& op = inst.operands()[i];
                    if (i == 1) {
                        kept.push_back(MachineOperand::functionAddress("cm_cancel_enter"));
                        continue;
                    }
                    if (op.isFixedArg()) continue;
                    // 去掉 frameBytes 实参（非 def / 非 implicit 的寄存器 use）。
                    if (i >= 2 && op.isReg() && !op.isDef() && !op.isImplicit() &&
                        !op.isFixedReturn())
                        continue;
                    kept.push_back(op);
                }
                inst.operands() = std::move(kept);
            }
        }
    }

    return true;
}

} // namespace backend

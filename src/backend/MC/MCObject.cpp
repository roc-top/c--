#include "MCObject.h"

#include "../X86/X86MCCodeEmitter.h"
#include "../PhaseTiming.h"

#include <algorithm>
#include <map>
#include <unordered_set>
#include <vector>

namespace backend {

namespace {

void writeI32(std::vector<uint8_t>& out, uint32_t offset, int32_t value) {
    for (int i = 0; i < 4; ++i)
        out[offset + i] = static_cast<uint8_t>((static_cast<uint32_t>(value) >> (8 * i)) & 0xFF);
}

void writeI8(std::vector<uint8_t>& out, uint32_t offset, int8_t value) {
    out[offset] = static_cast<uint8_t>(value);
}

bool isLocalBranchOpcode(MCOpcode op) {
    switch (op) {
        case MCOpcode::JMP:
        case MCOpcode::JCC_E: case MCOpcode::JCC_NE: case MCOpcode::JCC_L:
        case MCOpcode::JCC_LE: case MCOpcode::JCC_G: case MCOpcode::JCC_GE:
        case MCOpcode::JCC_B: case MCOpcode::JCC_BE: case MCOpcode::JCC_A:
        case MCOpcode::JCC_AE: case MCOpcode::JCC_P: case MCOpcode::JCC_NP:
            return true;
        default:
            return false;
    }
}

// 窥孔：消恒等 mov；消跳到下一条指令的无条件 jmp（让出 fallthrough）。
void peepholeFunction(MCFunction& fn) {
    std::vector<MCInst> kept;
    kept.reserve(fn.instrs.size());
    const size_t oldPrologue = fn.prologueInstructions;
    std::map<size_t, std::string> newLabelAt;
    std::map<std::string, size_t> newLabels;

    auto isIdentityMov = [](const MCInst& inst) {
        if (inst.opcode != MCOpcode::MOV64rr && inst.opcode != MCOpcode::MOV32rr &&
            inst.opcode != MCOpcode::MOVSSrr && inst.opcode != MCOpcode::MOVSDrr &&
            inst.opcode != MCOpcode::MOVDQArr)
            return false;
        return inst.operands.size() == 2 && inst.operands[0].isReg() &&
               inst.operands[1].isReg() &&
               inst.operands[0].regValue == inst.operands[1].regValue;
    };

    std::vector<std::vector<std::string>> labelsByIndex(fn.instrs.size() + 1);
    auto addLabel = [&](size_t index, const std::string& label) {
        if (index >= labelsByIndex.size()) return;
        auto& list = labelsByIndex[index];
        if (std::find(list.begin(), list.end(), label) == list.end()) list.push_back(label);
    };
    for (const auto& entry : fn.labelAtInstr) addLabel(entry.first, entry.second);
    for (const auto& entry : fn.labels) addLabel(entry.second, entry.first);

    auto labelsAt = [&](size_t index, std::vector<std::string>& out) {
        if (index >= labelsByIndex.size()) return;
        for (const std::string& label : labelsByIndex[index]) {
            if (std::find(out.begin(), out.end(), label) == out.end())
                out.push_back(label);
        }
    };

    std::vector<std::string> pendingLabels;
    const size_t removed = ~size_t{0};
    std::vector<size_t> oldToNew(fn.instrs.size(), removed);
    for (size_t i = 0; i < fn.instrs.size(); ++i) {
        labelsAt(i, pendingLabels);
        const MCInst& inst = fn.instrs[i];
        if (isIdentityMov(inst)) continue;
        if (inst.opcode == MCOpcode::JMP && inst.operands.size() == 1 &&
            inst.operands[0].isSymbol()) {
            // 若目标是「下一条仍保留的指令」上的标签，则可删。
            const std::string& target = inst.operands[0].symbolName;
            size_t next = i + 1;
            while (next < fn.instrs.size() && isIdentityMov(fn.instrs[next])) ++next;
            bool fallsThrough = false;
            if (next < fn.instrs.size()) {
                auto at = fn.labelAtInstr.find(next);
                if (at != fn.labelAtInstr.end() && at->second == target) fallsThrough = true;
                auto lab = fn.labels.find(target);
                if (lab != fn.labels.end() && lab->second == next) fallsThrough = true;
            }
            if (fallsThrough) continue;
        }
        const size_t newIndex = kept.size();
        oldToNew[i] = newIndex;
        if (!pendingLabels.empty()) {
            newLabelAt[newIndex] = pendingLabels.front();
            for (const std::string& label : pendingLabels) newLabels[label] = newIndex;
            pendingLabels.clear();
        }
        kept.push_back(inst);
    }
    // 删掉的尾指令若带着标签，标签落到函数末尾。
    for (const std::string& label : pendingLabels) newLabels[label] = kept.size();
    fn.instrs = std::move(kept);
    fn.labelAtInstr = std::move(newLabelAt);
    fn.labels = std::move(newLabels);
    size_t newPrologue = 0;
    for (size_t i = 0; i < oldPrologue && i < oldToNew.size(); ++i)
        if (oldToNew[i] != removed) ++newPrologue;
    fn.prologueInstructions = static_cast<uint32_t>(newPrologue);
    // 被窥孔删掉的指令起点不再存在，其根点也一并丢弃；其余位置随下标平移。
    std::vector<MCFunction::GcPoint> gcPoints;
    gcPoints.reserve(fn.gcPoints.size());
    for (const auto& point : fn.gcPoints) {
        if (point.instrIndex >= oldToNew.size()) continue;
        const size_t mapped = oldToNew[point.instrIndex];
        if (mapped == removed) continue;
        gcPoints.push_back({mapped, point.gcPointId, point.registerMask,
                            point.stackOffsets});
    }
    fn.gcPoints = std::move(gcPoints);
}

// 在已知布局下尝试把能短跳的局部分支标成 shortBranch；返回是否有新变化。
bool relaxBranches(MCFunction& fn, const X86MCCodeEmitter& emitter, std::string& error) {
    std::vector<uint32_t> offsets(fn.instrs.size());
    std::vector<uint32_t> sizes(fn.instrs.size());
    uint32_t cursor = 0;
    for (size_t i = 0; i < fn.instrs.size(); ++i) {
        offsets[i] = cursor;
        MCEncodedInst out;
        if (!emitter.encode(fn.instrs[i], out, error)) return false;
        sizes[i] = static_cast<uint32_t>(out.bytes.size());
        cursor += sizes[i];
    }
    std::map<std::string, uint32_t> labelOff;
    for (const auto& entry : fn.labelAtInstr)
        if (entry.first < offsets.size()) labelOff[entry.second] = offsets[entry.first];
    for (const auto& entry : fn.labels)
        if (entry.second < offsets.size()) labelOff[entry.first] = offsets[entry.second];

    bool changed = false;
    for (size_t i = 0; i < fn.instrs.size(); ++i) {
        MCInst& inst = fn.instrs[i];
        if (!isLocalBranchOpcode(inst.opcode) || inst.shortBranch) continue;
        if (inst.operands.empty() || !inst.operands[0].isSymbol()) continue;
        auto target = labelOff.find(inst.operands[0].symbolName);
        if (target == labelOff.end()) continue;
        // 假设改成短跳后指令变短：jmp 5→2，jcc 6→2。
        const uint32_t shortSize = 2;
        const int32_t rel = static_cast<int32_t>(target->second) -
                            static_cast<int32_t>(offsets[i] + shortSize);
        if (rel >= -128 && rel <= 127) {
            inst.shortBranch = true;
            changed = true;
        }
    }
    return changed;
}

void appendU32(std::vector<uint8_t>& out, uint32_t value) {
    for (int i = 0; i < 4; ++i)
        out.push_back(static_cast<uint8_t>((value >> (8 * i)) & 0xFF));
}

void appendULEB(std::vector<uint8_t>& out, uint64_t value) {
    do {
        uint8_t byte = static_cast<uint8_t>(value & 0x7F);
        value >>= 7;
        if (value) byte |= 0x80;
        out.push_back(byte);
    } while (value);
}

void appendSLEB(std::vector<uint8_t>& out, int64_t value) {
    bool more = true;
    while (more) {
        uint8_t byte = static_cast<uint8_t>(value & 0x7F);
        value >>= 7;
        const bool sign = (byte & 0x40) != 0;
        if ((value == 0 && !sign) || (value == -1 && sign)) more = false;
        else byte |= 0x80;
        out.push_back(byte);
    }
}

// DWARF CFI for the fixed frame-pointer frame (document/impl/eh-frame.md).
constexpr uint8_t kDwarfRegRbp = 6;
constexpr uint8_t kDwarfRegRip = 16;
constexpr uint8_t kDwarfRegX29 = 29;
constexpr uint8_t kDwarfRegX30 = 30;
constexpr uint8_t kDwarfRegV0 = 64;

bool isArm64(MCArchitecture architecture) {
    return architecture == MCArchitecture::AArch64;
}

// DW_CFA_offset only encodes registers 0..63 in its opcode. AArch64 vector
// registers are DWARF 64..95, so they need DW_CFA_offset_extended.
void appendCfiOffset(std::vector<uint8_t>& out, uint8_t reg, uint64_t factor) {
    if (reg < 64) {
        out.push_back(static_cast<uint8_t>(0x80 | reg));
        appendULEB(out, factor);
    } else {
        out.push_back(0x05); // DW_CFA_offset_extended
        appendULEB(out, reg);
        appendULEB(out, factor);
    }
}

void appendCIE(std::vector<uint8_t>& out, MCArchitecture architecture) {
    const bool arm = isArm64(architecture);
    const size_t lengthAt = out.size();
    appendU32(out, 0);                 // length placeholder
    appendU32(out, 0);                 // CIE_id
    out.push_back(1);                  // version
    out.push_back('z');
    out.push_back('R');
    out.push_back(0);                  // augmentation
    appendULEB(out, arm ? 4 : 1);      // code_align
    appendSLEB(out, -8);               // data_align
    const uint8_t returnReg = arm ? kDwarfRegX30 : kDwarfRegRip;
    appendULEB(out, returnReg);        // return address column
    appendULEB(out, 1);                // augmentation_length
    out.push_back(0x1B);               // FDE encoding: pcrel | sdata4
    // 返回地址固定在 CFA-8（call 压栈 / stp x29,x30,[sp,#-16]! 的低 8 字节）。
    // CFA 与 callee-saved 集合因函数而异，放在每个 FDE 里。
    appendCfiOffset(out, returnReg, 1);
    while ((out.size() - lengthAt - 4) % 8 != 0) out.push_back(0);
    writeI32(out, static_cast<uint32_t>(lengthAt),
             static_cast<int32_t>(out.size() - lengthAt - 4));
}

void appendFDE(std::vector<uint8_t>& out, uint32_t cieOffset,
               const std::vector<uint8_t>& savedRegs,
               MCArchitecture architecture,
               uint32_t& pcBeginFieldOffset) {
    const bool arm = isArm64(architecture);
    const size_t lengthAt = out.size();
    appendU32(out, 0);                 // length placeholder
    // CIE pointer: negative offset from this field to CIE start.
    const uint32_t ciePointerAt = static_cast<uint32_t>(out.size());
    appendU32(out, ciePointerAt - cieOffset);
    pcBeginFieldOffset = static_cast<uint32_t>(out.size());
    appendU32(out, 0);                 // pc_begin (relocated)
    appendU32(out, 0);                 // pc_range placeholder, filled by caller
    appendULEB(out, 0);                // augmentation_length

    // DW_CFA_def_cfa <frame pointer>, 16.
    const uint8_t frameReg = arm ? kDwarfRegX29 : kDwarfRegRbp;
    out.push_back(0x0C);
    appendULEB(out, frameReg);
    out.push_back(0x10);
    // 保存的帧指针在 CFA-16（factor 2）。
    appendCfiOffset(out, frameReg, 2);

    // 其余 callee-saved 槽紧接着帧指针，从 CFA-24 开始。
    // AArch64 的编码把向量寄存器写成 32+reg；它们占 16 字节并映射到
    // DWARF 64+reg，其他槽占 8 字节。偏移按实际槽大小累加，顺序必须与
    // 序言保存/尾声恢复的 ehFrameSavedRegs 顺序一致。
    uint64_t savedBytes = 0;
    for (uint8_t saved : savedRegs) {
        uint8_t reg = saved;
        unsigned slotSize = 8;
        if (arm && saved >= 32) {
            reg = static_cast<uint8_t>(kDwarfRegV0 + (saved - 32));
            slotSize = 16;
        }
        savedBytes += slotSize;
        appendCfiOffset(out, reg, (16 + savedBytes) / 8);
    }
    while ((out.size() - lengthAt - 4) % 8 != 0) out.push_back(0);
    writeI32(out, static_cast<uint32_t>(lengthAt),
             static_cast<int32_t>(out.size() - lengthAt - 4));
}

// x64 COFF 展开信息只描述最终栈帧：push rbp、固定分配、以及分配后的
// callee-saved 恢复槽。Windows 的 UNWIND_CODE 用相对函数起点的字节偏移
// （操作指令的结束位置）排序；这里从已编码的指令边界和帧布局推导，避免
// 猜测序言字节长度。
struct CoffUnwindOp {
    uint32_t codeOffset = 0;
    uint8_t opcode = 0;
    uint8_t info = 0;
    std::vector<uint16_t> extra;
};

std::vector<uint8_t> buildCoffUnwind(const MCFunction& fn,
                                     const std::vector<uint32_t>& instrOffsets,
                                     uint32_t startOffset,
                                     uint32_t functionLength,
                                     bool& valid) {
    valid = false;
    if (fn.instrs.size() != instrOffsets.size() || fn.prologueInstructions == 0)
        return {};
    const size_t prologue =
        std::min<size_t>(fn.prologueInstructions, fn.instrs.size());
    auto endRel = [&](size_t index) -> uint32_t {
        if (index + 1 < instrOffsets.size()) return instrOffsets[index + 1] - startOffset;
        return functionLength;
    };
    const MCInst& first = fn.instrs.front();
    if (first.opcode != MCOpcode::PUSH64r || first.operands.size() != 1 ||
        !first.operands[0].isReg() || first.operands[0].regValue != X86Reg::RBP)
        return {};

    std::vector<CoffUnwindOp> operations;
    CoffUnwindOp push;
    push.codeOffset = endRel(0);
    push.opcode = 0; // UWOP_PUSH_NONVOL
    push.info = 5;   // RBP
    operations.push_back(push);

    // 取最后一次真正的 RSP 分配指令（probe 或多页分配后的剩余 sub）。probe
    // 循环内部和 cm_stack_check 的临时参数 push/pop 不在展开码里描述。
    bool hasAllocation = false;
    uint32_t allocationOffset = 0;
    for (size_t i = 0; i < prologue; ++i) {
        const MCInst& inst = fn.instrs[i];
        const bool subRsp = inst.opcode == MCOpcode::SUB64ri &&
            inst.operands.size() == 2 && inst.operands[0].isReg() &&
            inst.operands[0].regValue == X86Reg::RSP;
        if (inst.opcode == MCOpcode::STACK_PROBE || subRsp) {
            hasAllocation = true;
            allocationOffset = endRel(i);
        }
    }
    if (fn.frameSize && !hasAllocation) return {};

    for (size_t s = 0; s < fn.ehFrameSavedRegs.size(); ++s) {
        const int32_t displacement = -static_cast<int32_t>((s + 1) * 8);
        bool found = false;
        for (size_t i = 0; i < prologue && !found; ++i) {
            const MCInst& inst = fn.instrs[i];
            if (inst.opcode != MCOpcode::MOV64mr || inst.operands.size() != 2)
                continue;
            const MCOperand& dst = inst.operands[0];
            const MCOperand& src = inst.operands[1];
            if (!dst.isMem() || dst.mem.base != X86Reg::RBP ||
                dst.mem.displacement != displacement || !src.isReg())
                continue;
            const X86Reg reg = x86As64(src.regValue);
            if (x86IsXMMRegister(reg)) continue;
            if (fn.frameSize < (s + 1) * 8) return {};
            const uint32_t saveOffset = fn.frameSize - static_cast<uint32_t>((s + 1) * 8);
            if (saveOffset % 8 != 0) return {};
            CoffUnwindOp save;
            save.codeOffset = endRel(i);
            save.info = static_cast<uint8_t>(x86RegisterEncoding(reg));
            if (saveOffset < 512u * 1024u) {
                save.opcode = 4; // UWOP_SAVE_NONVOL
                save.extra.push_back(static_cast<uint16_t>(saveOffset / 8));
            } else {
                save.opcode = 5; // UWOP_SAVE_NONVOL_FAR
                save.extra.push_back(static_cast<uint16_t>(saveOffset & 0xFFFFu));
                save.extra.push_back(static_cast<uint16_t>((saveOffset >> 16) & 0xFFFFu));
            }
            operations.push_back(save);
            found = true;
        }
        if (!found) return {};
    }

    if (fn.frameSize) {
        CoffUnwindOp alloc;
        alloc.codeOffset = allocationOffset;
        if (fn.frameSize <= 128) {
            alloc.opcode = 2; // UWOP_ALLOC_SMALL
            alloc.info = static_cast<uint8_t>(fn.frameSize / 8 - 1);
        } else if (fn.frameSize <= 512u * 1024u - 8u) {
            alloc.opcode = 1; // UWOP_ALLOC_LARGE
            alloc.info = 0;
            alloc.extra.push_back(static_cast<uint16_t>(fn.frameSize / 8));
        } else {
            alloc.opcode = 1;
            alloc.info = 1;
            alloc.extra.push_back(static_cast<uint16_t>(fn.frameSize & 0xFFFFu));
            alloc.extra.push_back(static_cast<uint16_t>((fn.frameSize >> 16) & 0xFFFFu));
        }
        operations.push_back(alloc);
    }

    uint32_t prologSize = 0;
    size_t slotCount = 0;
    for (const CoffUnwindOp& op : operations) {
        if (op.codeOffset > 255) return {};
        prologSize = std::max(prologSize, op.codeOffset);
        slotCount += 1 + op.extra.size();
    }
    if (slotCount > 255) return {};
    std::stable_sort(operations.begin(), operations.end(),
                     [](const CoffUnwindOp& left, const CoffUnwindOp& right) {
                         return left.codeOffset > right.codeOffset;
                     });

    std::vector<uint8_t> data;
    data.push_back(1); // version 1, no flags
    data.push_back(static_cast<uint8_t>(prologSize));
    data.push_back(static_cast<uint8_t>(slotCount));
    data.push_back(0); // FrameRegister = 0, FrameOffset = 0
    for (const CoffUnwindOp& op : operations) {
        data.push_back(static_cast<uint8_t>(op.codeOffset));
        data.push_back(static_cast<uint8_t>((op.opcode & 0xF) | ((op.info & 0xF) << 4)));
        for (uint16_t slot : op.extra) {
            data.push_back(static_cast<uint8_t>(slot & 0xFF));
            data.push_back(static_cast<uint8_t>((slot >> 8) & 0xFF));
        }
    }
    if (slotCount % 2 != 0) {
        data.push_back(0);
        data.push_back(0);
    }
    valid = true;
    return data;
}

// ARM64 .xdata：序言/尾声代码由 AArch64 选择器按一指令一码记录，prologue
// 是逆序序列（含 end），epilogue 是正序共享序列（含 end）。这里只组装
// Microsoft ARM64 头部、尾声 scope 表和填充，不猜测指令边界。
std::vector<uint8_t> buildCoffUnwindArm64(const MCFunction& fn,
                                          uint32_t functionLength,
                                          bool& valid) {
    valid = false;
    const std::vector<uint8_t>& prologue = fn.winArm64Prologue;
    const std::vector<uint8_t>& epilogue = fn.winArm64Epilogue;
    if (prologue.empty() || functionLength == 0 || (functionLength & 3u))
        return {};
    const uint32_t lengthWords = functionLength / 4;
    if (lengthWords > 0x3FFFFu)
        return {};
    if (!fn.winArm64EpilogueOffsets.empty() && epilogue.empty())
        return {};

    std::vector<uint32_t> offsets = fn.winArm64EpilogueOffsets;
    std::sort(offsets.begin(), offsets.end());
    offsets.erase(std::unique(offsets.begin(), offsets.end()), offsets.end());
    for (uint32_t offset : offsets)
        if ((offset & 3u) || offset > functionLength)
            return {};
    const uint32_t epilogueIndex = static_cast<uint32_t>(prologue.size());
    if (epilogueIndex > 0x3FFu)
        return {};
    const uint64_t totalBytes = prologue.size() + epilogue.size();
    if (totalBytes == 0 || totalBytes > (256u * 4u))
        return {};
    const uint32_t codeWords = static_cast<uint32_t>((totalBytes + 3u) / 4u);
    const uint32_t epilogueCount = static_cast<uint32_t>(offsets.size());
    const bool extension = epilogueCount > 31u || totalBytes > 124u;
    if (extension && (codeWords > 0xFFu || epilogueCount > 0xFFFFu))
        return {};

    std::vector<uint8_t> data;
    uint32_t row1 = lengthWords;
    if (!extension) {
        row1 |= (epilogueCount & 0x1Fu) << 22;
        row1 |= (codeWords & 0x1Fu) << 27;
    }
    // E=0（使用显式尾声 scope），X=0（无 SEH handler），Version=0。
    appendU32(data, row1);
    if (extension) {
        appendU32(data, (codeWords & 0xFFu) << 16 | (epilogueCount & 0xFFFFu));
    }
    for (uint32_t offset : offsets) {
        const uint32_t row = (offset / 4u) | ((epilogueIndex & 0x3FFu) << 22);
        appendU32(data, row);
    }
    const size_t codeStart = data.size();
    data.insert(data.end(), prologue.begin(), prologue.end());
    data.insert(data.end(), epilogue.begin(), epilogue.end());
    while (data.size() - codeStart < static_cast<size_t>(codeWords) * 4u)
        data.push_back(0xE3);
    valid = true;
    return data;
}

} // namespace

bool MCObjectBuilder::build(const std::vector<MCFunction>& functions,
                            const std::vector<MCGlobal>& globals,
                            std::string& error) {
    return build(functions.size(),
        [&](size_t index, MCFunction& function, std::string&) {
            function = functions[index];
            return true;
        }, globals, error);
}

bool MCObjectBuilder::build(
    size_t functionCount,
    const std::function<bool(size_t, MCFunction&, std::string&)>& nextFunction,
    const std::vector<MCGlobal>& globals, std::string& error) {
    return build(functionCount, nextFunction, globals.size(),
        [&](size_t index, std::string&) { return &globals[index]; }, error);
}

bool MCObjectBuilder::build(
    size_t functionCount,
    const std::function<bool(size_t, MCFunction&, std::string&)>& nextFunction,
    size_t globalCount,
    const std::function<const MCGlobal*(size_t, std::string&)>& nextGlobal,
    std::string& error) {
    error.clear();
    sections_.clear();
    symbols_.clear();

    MCSection text;
    text.name = "__text";
    text.segname = "__TEXT";
    text.alignLog2 = 4;                       // 函数按 16 字节对齐
    text.flags = 0x80000400;                  // PURE_INSTRUCTIONS | SOME_INSTRUCTIONS
    sections_.push_back(std::move(text));

    X86MCCodeEmitter emitter;

    // 第一遍：把每个函数编码成字节，记下函数起始偏移与各标签偏移。
    // 函数内的分支要在这里就能算相对位移，所以必须先把整段编完。
    struct EncodedFn {
        std::string name;
        uint32_t startOffset = 0;
        uint32_t length = 0;
        std::vector<uint8_t> ehFrameSavedRegs;
        std::vector<uint8_t> coffUnwind;
        bool hasCoffUnwind = false;
        uint32_t coffXdataOffset = 0;
        std::map<std::string, uint32_t> labelOffsets;
        // 待回填的站内分支：字节偏移 + 目标标签 + 修正类型
        std::vector<std::pair<uint32_t, MCFixup>> intraBranch;
    };
    struct GcSpan {
        std::string name;
        uint32_t start = 0;
        uint32_t length = 0;
        uint32_t frameSize = 0;
        std::string bits;
        std::string values;
    };
    struct AsyncSpan {
        std::string name;
        uint32_t start = 0;
        uint32_t length = 0;
    };
    std::vector<EncodedFn> encoded;
    std::vector<GcSpan> gcSpans;
    std::vector<GcSpan> preciseSpans;
    std::vector<AsyncSpan> asyncSpans;
    std::vector<MCGlobal> frameGlobals;
    struct GcRootFunc {
        std::string name;
        uint32_t start = 0;
        uint32_t length = 0;
        std::string points;
        uint32_t count = 0;
    };
    std::vector<GcRootFunc> gcRootFuncs;
    struct GcStackRootFunc {
        std::string name;
        uint32_t start = 0;
        uint32_t length = 0;
        std::string points;
        std::string offsets;
        uint64_t count = 0;
    };
    std::vector<GcStackRootFunc> gcStackRootFuncs;
    auto appendPointU32 = [](std::vector<uint8_t>& bytes, uint32_t value) {
        for (int i = 0; i < 4; ++i)
            bytes.push_back(static_cast<uint8_t>((value >> (8 * i)) & 0xFF));
    };
    auto noteGc = [&](const MCFunction& f, uint32_t start, uint32_t length) {
        if (f.frameGcBitsName.empty() || f.frameSize < 8 || length == 0) return;
        GcSpan span;
        span.name = f.name;
        span.start = start;
        span.length = length;
        span.frameSize = f.frameSize;
        span.bits = f.frameGcBitsName;
        span.values = f.frameGcValuesName;
        gcSpans.push_back(std::move(span));
    };
    auto noteAsync = [&](const MCFunction& f, uint32_t start, uint32_t length) {
        if (length == 0) return;
        asyncSpans.push_back(AsyncSpan{f.name, start, length});
    };
    auto notePrecise = [&](const MCFunction& f, uint32_t start, uint32_t length) {
        if (f.framePreciseBitsName.empty() || f.frameSize < 8 || length == 0) return;
        GcSpan span;
        span.name = f.name;
        span.start = start;
        span.length = length;
        span.frameSize = f.frameSize;
        span.bits = f.framePreciseBitsName;
        span.values = f.framePreciseValuesName;
        preciseSpans.push_back(std::move(span));
    };
    for (size_t index = 0; index < functionCount; ++index) {
        MCFunction fn;
        if (!nextFunction(index, fn, error)) return false;
        PhaseTiming::Scope encoding("mc-encoding");
        if (!fn.frameGcBitsName.empty()) {
            MCGlobal bits;
            bits.name = fn.frameGcBitsName;
            bits.bytes = fn.frameGcBits;
            bits.align = 1;
            bits.readOnly = true;
            frameGlobals.push_back(std::move(bits));
        }
        if (!fn.frameGcValuesName.empty()) {
            MCGlobal values;
            values.name = fn.frameGcValuesName;
            values.bytes = fn.frameGcValues;
            values.align = 1;
            values.readOnly = true;
            frameGlobals.push_back(std::move(values));
        }
        if (!fn.framePreciseBitsName.empty()) {
            MCGlobal bits;
            bits.name = fn.framePreciseBitsName;
            bits.bytes = fn.framePreciseBits;
            bits.align = 1;
            bits.readOnly = true;
            frameGlobals.push_back(std::move(bits));
        }
        if (!fn.framePreciseValuesName.empty()) {
            MCGlobal values;
            values.name = fn.framePreciseValuesName;
            values.bytes = fn.framePreciseValues;
            values.align = 1;
            values.readOnly = true;
            frameGlobals.push_back(std::move(values));
        }
        if (!fn.words.empty()) {
            auto& code = sections_.front();
            while (code.bytes.size() % 16) code.bytes.push_back(0);
            if (code.bytes.size() + fn.words.size() * 4ull > INT32_MAX) {
                error = "目标文件代码段超过重定位范围";
                return false;
            }
            const auto base = static_cast<uint32_t>(code.bytes.size());
            symbols_.push_back(MCSymbol{fn.name, 1, base, true, true});
            for (auto word : fn.words)
                for (unsigned shift = 0; shift < 32; shift += 8)
                    code.bytes.push_back(static_cast<uint8_t>(word >> shift));
            for (auto& r : fn.relocations) {
                r.section = 1;
                r.offset += base;
                code.relocations.push_back(std::move(r));
            }
            noteGc(fn, base, static_cast<uint32_t>(fn.words.size() * 4));
            notePrecise(fn, base, static_cast<uint32_t>(fn.words.size() * 4));
            noteAsync(fn, base, static_cast<uint32_t>(fn.words.size() * 4));
            EncodedFn ef;
            ef.name = fn.name;
            ef.startOffset = base;
            ef.length = static_cast<uint32_t>(fn.words.size() * 4);
            ef.ehFrameSavedRegs = fn.ehFrameSavedRegs;
            if (format_ == MCObjectFormat::COFF) {
                bool valid = false;
                ef.coffUnwind = buildCoffUnwindArm64(fn, ef.length, valid);
                ef.hasCoffUnwind = valid;
            }
            encoded.push_back(std::move(ef));
            continue;
        }
        peepholeFunction(fn);
        // 分支放松：反复尝试短跳，直到布局稳定（短跳变短可能让更多跳可达）。
        for (unsigned round = 0; round < 8; ++round) {
            const bool changed = relaxBranches(fn, emitter, error);
            if (!error.empty()) return false;
            if (!changed) break;
        }

        MCSection& textSection = sections_.front();
        // 函数按 16 字节对齐：与常见 C 编译器一致，也让调用目标对齐。
        while (textSection.bytes.size() % 16 != 0) textSection.bytes.push_back(0);

        if (textSection.bytes.size() > INT32_MAX) {
            error = "目标文件代码段超过重定位范围";
            return false;
        }
        EncodedFn ef;
        ef.name = fn.name;
        ef.startOffset = static_cast<uint32_t>(textSection.bytes.size());
        ef.ehFrameSavedRegs = fn.ehFrameSavedRegs;

        // 标签落在「指令下标」上：它的字节偏移是该指令的开始。
        std::vector<uint32_t> instrOffsets;
        instrOffsets.reserve(fn.instrs.size());
        for (size_t i = 0; i < fn.instrs.size(); ++i) {
            instrOffsets.push_back(static_cast<uint32_t>(textSection.bytes.size()));

            MCEncodedInst out;
            if (!emitter.encode(fn.instrs[i], out, error)) {
                error = "函数 " + fn.name + " 的第 " + std::to_string(i) +
                        " 条指令编码失败: " + error;
                return false;
            }

            if (out.bytes.size() > INT32_MAX - textSection.bytes.size()) {
                error = "目标文件代码段超过重定位范围";
                return false;
            }

            // 修正项：目标可能在本函数内（直接回填）或外部（重定位）。
            for (const MCFixup& fixup : out.fixups) {
                const uint32_t at = static_cast<uint32_t>(textSection.bytes.size()) +
                                    fixup.offset;
                ef.intraBranch.emplace_back(at, fixup);
            }

            textSection.bytes.insert(textSection.bytes.end(), out.bytes.begin(), out.bytes.end());
        }
        ef.length = static_cast<uint32_t>(textSection.bytes.size()) - ef.startOffset;
        if (format_ == MCObjectFormat::COFF &&
            architecture_ == MCArchitecture::X86_64) {
            bool valid = false;
            ef.coffUnwind = buildCoffUnwind(fn, instrOffsets, ef.startOffset,
                                            ef.length, valid);
            ef.hasCoffUnwind = valid;
        }
        noteGc(fn, ef.startOffset, ef.length);
        notePrecise(fn, ef.startOffset, ef.length);
        noteAsync(fn, ef.startOffset, ef.length);
        if (!fn.gcPoints.empty()) {
            std::vector<std::pair<uint32_t, uint32_t>> roots;
            roots.reserve(fn.gcPoints.size());
            for (const auto& point : fn.gcPoints) {
                if (point.instrIndex >= instrOffsets.size()) continue;
                roots.emplace_back(
                    instrOffsets[point.instrIndex] - ef.startOffset,
                    point.registerMask);
            }
            std::sort(roots.begin(), roots.end(),
                      [](const auto& left, const auto& right) {
                          return left.first < right.first;
                      });
            if (!roots.empty()) {
                MCGlobal points;
                points.name = "cm$gc$roots$" + fn.name;
                points.readOnly = true;
                points.align = 4;
                for (const auto& root : roots) {
                    appendPointU32(points.bytes, root.first);
                    appendPointU32(points.bytes, root.second);
                }
                gcRootFuncs.push_back(GcRootFunc{
                    fn.name, ef.startOffset, ef.length, points.name,
                    static_cast<uint32_t>(roots.size())});
                frameGlobals.push_back(std::move(points));
            }
        }
        if (!fn.gcPoints.empty()) {
            struct StackPoint {
                uint32_t pcOffset = 0;
                std::vector<int32_t> offsets;
            };
            std::vector<StackPoint> stackPoints;
            for (const auto& point : fn.gcPoints) {
                if (point.stackOffsets.empty() ||
                    point.instrIndex >= instrOffsets.size())
                    continue;
                StackPoint entry;
                entry.pcOffset =
                    instrOffsets[point.instrIndex] - ef.startOffset;
                entry.offsets = point.stackOffsets;
                stackPoints.push_back(std::move(entry));
            }
            std::sort(stackPoints.begin(), stackPoints.end(),
                      [](const StackPoint& left, const StackPoint& right) {
                          return left.pcOffset < right.pcOffset;
                      });
            if (!stackPoints.empty()) {
                MCGlobal points;
                points.name = "cm$gs$" + fn.name;
                points.readOnly = true;
                points.align = 4;
                MCGlobal offsets;
                offsets.name = "cm$gso$" + fn.name;
                offsets.readOnly = true;
                offsets.align = 4;
                uint32_t offsetIndex = 0;
                for (const StackPoint& entry : stackPoints) {
                    appendPointU32(points.bytes, entry.pcOffset);
                    appendPointU32(points.bytes, offsetIndex);
                    appendPointU32(points.bytes,
                                   static_cast<uint32_t>(entry.offsets.size()));
                    for (int32_t off : entry.offsets)
                        appendPointU32(offsets.bytes, static_cast<uint32_t>(off));
                    offsetIndex += static_cast<uint32_t>(entry.offsets.size());
                }
                gcStackRootFuncs.push_back(GcStackRootFunc{
                    fn.name, ef.startOffset, ef.length, points.name, offsets.name,
                    stackPoints.size()});
                frameGlobals.push_back(std::move(points));
                frameGlobals.push_back(std::move(offsets));
            }
        }

        // 记录标签偏移。标签名在函数之间可能重复（都是 "bb"），
        // 所以只在本函数内解析。
        const uint32_t endOffset = static_cast<uint32_t>(textSection.bytes.size());
        for (const auto& entry : fn.labelAtInstr) {
            if (entry.first < instrOffsets.size())
                ef.labelOffsets[entry.second] = instrOffsets[entry.first];
            else if (entry.first == instrOffsets.size())
                ef.labelOffsets[entry.second] = endOffset;
        }
        for (const auto& entry : fn.labels) {
            if (entry.second < instrOffsets.size())
                ef.labelOffsets[entry.first] = instrOffsets[entry.second];
            else if (entry.second == instrOffsets.size())
                ef.labelOffsets[entry.first] = endOffset;
        }

        symbols_.push_back(MCSymbol{fn.name, 1, ef.startOffset, true, true});
        // Resolve local branches before discarding this function's labels.
        for (const auto& branch : ef.intraBranch) {
            const uint32_t at = branch.first;
            const MCFixup& fixup = branch.second;
            if (fixup.kind == MCFixupKind::LocalBranch32 ||
                fixup.kind == MCFixupKind::LocalBranch8) {
                auto target = ef.labelOffsets.find(fixup.symbol);
                if (target == ef.labelOffsets.end()) {
                    error = "函数 " + fn.name + " 缺少局部分支标签: " + fixup.symbol;
                    return false;
                }
                if (fixup.kind == MCFixupKind::LocalBranch8) {
                    const int32_t rel = static_cast<int32_t>(target->second) -
                                        static_cast<int32_t>(at + 1);
                    if (rel < -128 || rel > 127) {
                        error = "函数 " + fn.name + " 短跳超出范围: " + fixup.symbol;
                        return false;
                    }
                    writeI8(sections_.front().bytes, at, static_cast<int8_t>(rel));
                } else {
                    // rel32 相对「位移字段之后」的地址。
                    const int32_t rel = static_cast<int32_t>(target->second) -
                                        static_cast<int32_t>(at + 4);
                    writeI32(sections_.front().bytes, at, rel);
                }
            } else {
                // 跨函数调用：目标符号由链接器解析。
                MCRelocation reloc;
                reloc.section = 1;
                reloc.offset = at;
                reloc.symbol = fixup.symbol;
                reloc.pcRelative = true;
                reloc.addend = -4;   // 相对地址字段起点
                reloc.length = 2;
                reloc.type = fixup.kind == MCFixupKind::PCRel32Signed ? 1 : 2;
                sections_.front().relocations.push_back(reloc);
            }
        }
        encoded.push_back(std::move(ef));
    }

    // __eh_frame：所有函数编码完成后统一生成（FDE 需要函数长度）。
    // Mach-O：Darwin ld 不接受该段上的 SIGNED 重定位，按最终段布局直接写入
    // pcrel 值（nreloc=0），段序固定为 text 后紧跟 eh_frame。
    // ELF：保留 pc_begin 为 0，交给 .rela.eh_frame 的 PC32/PREL32 重定位，
    // 这样链接器可以移动 .text/.eh_frame。
    // COFF：没有可被 Windows 展开器消费的 .eh_frame，暂不生成。
    if (!encoded.empty() && format_ != MCObjectFormat::COFF) {
        MCSection eh;
        eh.name = "__eh_frame";
        eh.segname = "__TEXT";
        eh.alignLog2 = 3;
        const uint32_t cieOffset = 0;
        appendCIE(eh.bytes, architecture_);
        struct PendingPc {
            uint32_t fieldOffset = 0;
            uint32_t funcOffset = 0;
            uint32_t funcLength = 0;
        };
        std::vector<PendingPc> pending;
        for (const EncodedFn& ef : encoded) {
            uint32_t pcBeginAt = 0;
            appendFDE(eh.bytes, cieOffset, ef.ehFrameSavedRegs, architecture_,
                      pcBeginAt);
            writeI32(eh.bytes, pcBeginAt + 4, static_cast<int32_t>(ef.length));
            if (format_ == MCObjectFormat::MachO) {
                pending.push_back({pcBeginAt, ef.startOffset, ef.length});
                continue;
            }
            MCRelocation reloc;
            reloc.offset = pcBeginAt;
            reloc.symbol = ef.name;
            reloc.pcRelative = true;
            reloc.addend = 0;
            reloc.length = 2;
            reloc.type = 1;   // SIGNED pcrel sdata4 == ELF PC32/PREL32
            eh.relocations.push_back(std::move(reloc));
        }
        if (format_ == MCObjectFormat::MachO) {
            const uint32_t textAddr = 0; // MachOWriter 从 0 排布；__text 为第一段
            const uint32_t textSize = static_cast<uint32_t>(sections_.front().bytes.size());
            const uint32_t ehAlign = 1u << eh.alignLog2;
            const uint32_t ehAddr = (textSize + ehAlign - 1u) & ~(ehAlign - 1u);
            for (const PendingPc& pc : pending) {
                const int32_t rel = static_cast<int32_t>(textAddr + pc.funcOffset) -
                                    static_cast<int32_t>(ehAddr + pc.fieldOffset);
                writeI32(eh.bytes, pc.fieldOffset, rel);
            }
        } else {
            const uint32_t ehSectionIndex =
                static_cast<uint32_t>(sections_.size()) + 1;
            for (MCRelocation& reloc : eh.relocations)
                reloc.section = ehSectionIndex;
        }
        sections_.push_back(std::move(eh));
    }

    // COFF 展开表。x64：.xdata 保存 UNWIND_INFO，.pdata 保存 12 字节
    // RUNTIME_FUNCTION；ARM64：.xdata 保存带 scope 的异常信息，.pdata 保存
    // 8 字节记录。字段均为 image-relative（ADDR32NB），xdata 偏移作为字段
    // 内容/加数交给链接器。
    if (format_ == MCObjectFormat::COFF &&
        (architecture_ == MCArchitecture::X86_64 ||
         architecture_ == MCArchitecture::AArch64)) {
        bool anyUnwind = false;
        for (const EncodedFn& ef : encoded)
            if (ef.hasCoffUnwind) anyUnwind = true;
        if (anyUnwind) {
            MCSection xdata;
            xdata.name = ".xdata";
            xdata.segname = "__TEXT";
            xdata.alignLog2 = 2;
            for (EncodedFn& ef : encoded) {
                if (!ef.hasCoffUnwind) continue;
                while (xdata.bytes.size() % 4 != 0) xdata.bytes.push_back(0);
                ef.coffXdataOffset = static_cast<uint32_t>(xdata.bytes.size());
                xdata.bytes.insert(xdata.bytes.end(),
                                   ef.coffUnwind.begin(), ef.coffUnwind.end());
            }
            const uint32_t xdataIndex = static_cast<uint32_t>(sections_.size()) + 1;
            symbols_.push_back(MCSymbol{
                ".xdata", xdataIndex, 0, true, false});
            sections_.push_back(std::move(xdata));

            MCSection pdata;
            pdata.name = ".pdata";
            pdata.segname = "__TEXT";
            pdata.alignLog2 = 2;
            const uint32_t pdataIndex = static_cast<uint32_t>(sections_.size()) + 1;
            for (const EncodedFn& ef : encoded) {
                if (!ef.hasCoffUnwind) continue;
                const uint32_t at = static_cast<uint32_t>(pdata.bytes.size());
                auto addReloc = [&](uint32_t offset, const std::string& symbol) {
                    MCRelocation reloc;
                    reloc.section = pdataIndex;
                    reloc.offset = offset;
                    reloc.symbol = symbol;
                    reloc.pcRelative = false;
                    reloc.addend = 0;
                    reloc.length = 2;
                    reloc.type = architecture_ == MCArchitecture::AArch64 ? 1 : 3;
                    pdata.relocations.push_back(std::move(reloc));
                };
                if (architecture_ == MCArchitecture::AArch64) {
                    appendU32(pdata.bytes, 0);
                    appendU32(pdata.bytes, ef.coffXdataOffset);
                    addReloc(at, ef.name);
                    addReloc(at + 4, ".xdata");
                } else {
                    appendU32(pdata.bytes, 0);
                    appendU32(pdata.bytes, ef.length);
                    appendU32(pdata.bytes, ef.coffXdataOffset);
                    addReloc(at, ef.name);
                    addReloc(at + 4, ef.name);
                    addReloc(at + 8, ".xdata");
                }
            }
            sections_.push_back(std::move(pdata));
        }
    }

    MCSection readOnly, writable;
    readOnly.name = "__const";
    readOnly.segname = "__TEXT";
    writable.name = "__data";
    writable.segname = "__DATA";
    writable.alignLog2 = 3;
    std::vector<MCSymbol> readOnlySymbols, writableSymbols;
    auto emitGlobal = [&](const MCGlobal& g) -> bool {
        auto& section = g.readOnly ? readOnly : writable;
        auto& symbols = g.readOnly ? readOnlySymbols : writableSymbols;
        const unsigned align = g.align ? g.align : 1;
        if ((align & (align - 1)) != 0) {
            error = "全局对象对齐必须是 2 的幂: " + g.name;
            return false;
        }
        unsigned exponent = 0;
        for (unsigned value = align; value > 1; value >>= 1) ++exponent;
        section.alignLog2 = std::max(section.alignLog2, exponent);
        const size_t padding = (align - section.bytes.size() % align) % align;
        const uint64_t offset = uint64_t{section.bytes.size()} + padding;
        if (offset > INT32_MAX || g.bytes.size() > INT32_MAX - offset) {
            error = "目标文件数据段超过重定位范围";
            return false;
        }
        for (const MCRelocation& relocation : g.relocations) {
            if (relocation.length > 3 ||
                uint64_t{relocation.offset} + (uint64_t{1} << relocation.length) > g.bytes.size()) {
                error = "全局对象的重定位超出对象范围: " + g.name;
                return false;
            }
            MCRelocation adjusted = relocation;
            adjusted.offset = static_cast<uint32_t>(offset + relocation.offset);
            section.relocations.push_back(std::move(adjusted));
        }
        section.bytes.resize(offset, 0);
        section.bytes.insert(section.bytes.end(), g.bytes.begin(), g.bytes.end());
        symbols.push_back(MCSymbol{g.name, 0, static_cast<uint32_t>(offset), true, true});
        return true;
    };
    // 一张按起始地址排序的表：{start, end, frameSize, nbits, bits, values}。
    // 回收时用返回地址二分。每个编译单元一张；运行时有同名弱符号兜底。
    std::sort(gcSpans.begin(), gcSpans.end(), [](const GcSpan& a, const GcSpan& b) {
        return a.start < b.start;
    });
    {
        MCGlobal table;
        table.name = "cm$gc$frames";
        // Mach-O 不允许 __TEXT 里的绝对重定位，表里是函数地址，所以放数据段。
        table.readOnly = false;
        table.align = 8;
        auto appendU32 = [](std::vector<uint8_t>& bytes, uint32_t value) {
            for (int i = 0; i < 4; ++i)
                bytes.push_back(static_cast<uint8_t>((value >> (8 * i)) & 0xFF));
        };
        auto appendU64 = [](std::vector<uint8_t>& bytes, uint64_t value) {
            for (int i = 0; i < 8; ++i)
                bytes.push_back(static_cast<uint8_t>((value >> (8 * i)) & 0xFF));
        };
        auto relocAt = [](std::vector<MCRelocation>& relocs, uint32_t offset,
                          const std::string& symbol, int32_t addend) {
            MCRelocation reloc;
            reloc.offset = offset;
            reloc.symbol = symbol;
            reloc.pcRelative = false;
            reloc.addend = addend;
            reloc.length = 3;
            reloc.type = 0;
            relocs.push_back(std::move(reloc));
        };
        for (const GcSpan& span : gcSpans) {
            const uint32_t at = static_cast<uint32_t>(table.bytes.size());
            appendU64(table.bytes, 0);
            // Mach-O / COFF 的加数写在内容里；ELF RELA 用重定位的 addend。两边都填。
            appendU64(table.bytes, span.length);
            appendU32(table.bytes, span.frameSize);
            appendU32(table.bytes, span.frameSize / 8);
            appendU64(table.bytes, 0);
            appendU64(table.bytes, 0);
            relocAt(table.relocations, at, span.name, 0);
            relocAt(table.relocations, at + 8, span.name, static_cast<int32_t>(span.length));
            relocAt(table.relocations, at + 24, span.bits, 0);
            if (!span.values.empty())
                relocAt(table.relocations, at + 32, span.values, 0);
        }
        if (table.bytes.empty()) table.bytes.push_back(0);
        MCGlobal count;
        count.name = "cm$gc$frame_count";
        count.readOnly = true;
        count.align = 4;
        appendU32(count.bytes, static_cast<uint32_t>(gcSpans.size()));
        frameGlobals.push_back(std::move(table));
        frameGlobals.push_back(std::move(count));

        // 全函数区间表：GC/时间片信号只在生成代码内落地。表项按 start 排序，
        // 运行时用二分找到当前函数；栈图仍只给回收扫描用，异步停靠走整栈保守扫描。
        std::sort(asyncSpans.begin(), asyncSpans.end(),
                  [](const AsyncSpan& a, const AsyncSpan& b) { return a.start < b.start; });
        MCGlobal asyncTable;
        asyncTable.name = "cm$async$funcs";
        asyncTable.readOnly = false;
        asyncTable.align = 8;
        for (const AsyncSpan& span : asyncSpans) {
            const uint32_t at = static_cast<uint32_t>(asyncTable.bytes.size());
            appendU64(asyncTable.bytes, 0);
            appendU64(asyncTable.bytes, span.length);
            relocAt(asyncTable.relocations, at, span.name, 0);
            relocAt(asyncTable.relocations, at + 8, span.name,
                    static_cast<int32_t>(span.length));
        }
        if (asyncTable.bytes.empty()) asyncTable.bytes.push_back(0);
        MCGlobal asyncCount;
        asyncCount.name = "cm$async$func_count";
        asyncCount.readOnly = true;
        asyncCount.align = 4;
        appendU32(asyncCount.bytes, static_cast<uint32_t>(asyncSpans.size()));
        frameGlobals.push_back(std::move(asyncTable));
        frameGlobals.push_back(std::move(asyncCount));

        // 逐 PC 寄存器根表：每函数一张按偏移排序的 {offset, regMask} 数组，
        // 另有一张按函数起点排序的索引表。偏移相对函数起点，点只覆盖原始
        // 机器指令展开后的第一条 MC 指令；表中没有的 PC 不能异步停靠。
        std::sort(gcRootFuncs.begin(), gcRootFuncs.end(),
                  [](const GcRootFunc& a, const GcRootFunc& b) {
                      return a.start < b.start;
                  });
        MCGlobal rootTable;
        rootTable.name = "cm$gc$rootfuncs";
        rootTable.readOnly = false;
        rootTable.align = 8;
        for (const GcRootFunc& func : gcRootFuncs) {
            const uint32_t at = static_cast<uint32_t>(rootTable.bytes.size());
            appendU64(rootTable.bytes, 0);
            appendU64(rootTable.bytes, func.length);
            appendU64(rootTable.bytes, 0);
            appendU64(rootTable.bytes, func.count);
            relocAt(rootTable.relocations, at, func.name, 0);
            relocAt(rootTable.relocations, at + 8, func.name,
                    static_cast<int32_t>(func.length));
            relocAt(rootTable.relocations, at + 16, func.points, 0);
        }
        if (rootTable.bytes.empty()) rootTable.bytes.push_back(0);
        MCGlobal rootCount;
        rootCount.name = "cm$gc$rootfunc_count";
        rootCount.readOnly = true;
        rootCount.align = 4;
        appendU32(rootCount.bytes, static_cast<uint32_t>(gcRootFuncs.size()));
        frameGlobals.push_back(std::move(rootTable));
        frameGlobals.push_back(std::move(rootCount));

        // 逐 PC 栈溢出根表：每函数一张按 PC 偏移排序的
        // {pcOffset, stackIndex, stackCount} 数组和一张 rbp 相对偏移数组。
        std::sort(gcStackRootFuncs.begin(), gcStackRootFuncs.end(),
                  [](const GcStackRootFunc& a, const GcStackRootFunc& b) {
                      return a.start < b.start;
                  });
        MCGlobal stackTable;
        stackTable.name = "cm$gc$stackroots";
        stackTable.readOnly = false;
        stackTable.align = 8;
        for (const GcStackRootFunc& func : gcStackRootFuncs) {
            const uint32_t at = static_cast<uint32_t>(stackTable.bytes.size());
            appendU64(stackTable.bytes, 0);
            appendU64(stackTable.bytes, func.length);
            appendU64(stackTable.bytes, 0);
            appendU64(stackTable.bytes, func.count);
            appendU64(stackTable.bytes, 0);
            relocAt(stackTable.relocations, at, func.name, 0);
            relocAt(stackTable.relocations, at + 8, func.name,
                    static_cast<int32_t>(func.length));
            relocAt(stackTable.relocations, at + 16, func.points, 0);
            relocAt(stackTable.relocations, at + 32, func.offsets, 0);
        }
        if (stackTable.bytes.empty()) stackTable.bytes.push_back(0);
        MCGlobal stackCount;
        stackCount.name = "cm$gc$stackroot_count";
        stackCount.readOnly = true;
        stackCount.align = 4;
        appendU32(stackCount.bytes,
                  static_cast<uint32_t>(gcStackRootFuncs.size()));
        frameGlobals.push_back(std::move(stackTable));
        frameGlobals.push_back(std::move(stackCount));

        // 精确帧图：与 cm$gc$frames 同样布局，但只标出可能含引用/var 的字，
        // 且覆盖保存被调用者寄存器、出参区等特殊槽。运行时后续用它做
        // 逐帧精确栈扫描。
        std::sort(preciseSpans.begin(), preciseSpans.end(),
                  [](const GcSpan& a, const GcSpan& b) {
                      return a.start < b.start;
                  });
        MCGlobal preciseTable;
        preciseTable.name = "cm$gc$preciseframes";
        preciseTable.readOnly = false;
        preciseTable.align = 8;
        for (const GcSpan& span : preciseSpans) {
            const uint32_t at = static_cast<uint32_t>(preciseTable.bytes.size());
            appendU64(preciseTable.bytes, 0);
            appendU64(preciseTable.bytes, span.length);
            appendU32(preciseTable.bytes, span.frameSize);
            appendU32(preciseTable.bytes, span.frameSize / 8);
            appendU64(preciseTable.bytes, 0);
            appendU64(preciseTable.bytes, 0);
            relocAt(preciseTable.relocations, at, span.name, 0);
            relocAt(preciseTable.relocations, at + 8, span.name,
                    static_cast<int32_t>(span.length));
            relocAt(preciseTable.relocations, at + 24, span.bits, 0);
            if (!span.values.empty())
                relocAt(preciseTable.relocations, at + 32, span.values, 0);
        }
        if (preciseTable.bytes.empty()) preciseTable.bytes.push_back(0);
        MCGlobal preciseCount;
        preciseCount.name = "cm$gc$preciseframe_count";
        preciseCount.readOnly = true;
        preciseCount.align = 4;
        appendU32(preciseCount.bytes,
                  static_cast<uint32_t>(preciseSpans.size()));
        frameGlobals.push_back(std::move(preciseTable));
        frameGlobals.push_back(std::move(preciseCount));
    }
    for (const MCGlobal& g : frameGlobals) {
        if (!emitGlobal(g)) return false;
    }
    for (size_t i = 0; i < globalCount; ++i) {
        const MCGlobal* g = nextGlobal(i, error);
        if (!g) return false;
        if (!emitGlobal(*g)) return false;
    }
    auto appendSection = [&](MCSection& section, std::vector<MCSymbol>& symbols) {
        if (symbols.empty()) return;
        const unsigned index = static_cast<unsigned>(sections_.size()) + 1;
        for (auto& reloc : section.relocations) reloc.section = index;
        for (auto& symbol : symbols) {
            symbol.section = index;
            symbols_.push_back(std::move(symbol));
        }
        sections_.push_back(std::move(section));
    };
    appendSection(readOnly, readOnlySymbols);
    appendSection(writable, writableSymbols);

    // 被引用但没有在本模块定义的符号（运行时函数、外部变量）要进符号表，
    // 否则链接器无法解析重定位。它们排在已定义符号之后。
    std::unordered_set<std::string> defined;
    for (const MCSymbol& sym : symbols_) defined.insert(sym.name);
    std::unordered_set<std::string> undefined;
    for (const MCSection& section : sections_) {
        for (const MCRelocation& reloc : section.relocations) {
            if (defined.count(reloc.symbol) || undefined.count(reloc.symbol)) continue;
            undefined.insert(reloc.symbol);
            symbols_.push_back(MCSymbol{reloc.symbol, 0, 0, false, true});
        }
    }

    return true;
}

} // namespace backend

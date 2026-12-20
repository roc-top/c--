#ifndef cminus_backend_MachineFunction_h
#define cminus_backend_MachineFunction_h

#include "MachineBasicBlock.h"
#include "MachineRegisterInfo.h"
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace backend {

class MachineRegisterInfo;

class MachineFunction {
public:
    MachineFunction(const std::string& name, unsigned nextVirtual = 0)
        : name_(name), nextVirtual_(nextVirtual) {}

    const std::string& name() const { return name_; }
    const std::vector<MachineBasicBlock>& blocks() const { return blocks_; }
    std::vector<MachineBasicBlock>& blocks() { return blocks_; }
    MachineBasicBlock& addBlock(const std::string& name) {
        blocks_.emplace_back(name);
        return blocks_.back();
    }
    unsigned allocateVirtualRegister() { return ++nextVirtual_; }

    // 形参的虚拟寄存器，按声明顺序。寄存器分配用它决定溢出参数
    // 该从哪个 ABI 参数寄存器落栈。
    void addArgumentRegister(unsigned reg, bool isFloat = false, unsigned width = 64) {
        argumentRegs_.push_back(reg);
        argumentFloats_.push_back(isFloat);
        argumentWidths_.push_back(width);
    }
    const std::vector<unsigned>& argumentRegisters() const { return argumentRegs_; }
    bool argumentIsFloat(size_t index) const {
        return index < argumentFloats_.size() && argumentFloats_[index];
    }
    unsigned argumentWidth(size_t index) const {
        return index < argumentWidths_.size() ? argumentWidths_[index] : 64u;
    }

    MachineRegisterInfo& regInfo() { return regInfo_; }
    const MachineRegisterInfo& regInfo() const { return regInfo_; }

    unsigned allocateStackSlot(unsigned bytes = 8, unsigned align = 8,
                               uint64_t gcPtrWords = 0, uint64_t gcVarWords = 0) {
        unsigned slot = nextStackSlot_++;
        stackSlotSizes_[slot] = bytes;
        stackSlotAligns_[slot] = align;
        if (gcPtrWords) stackSlotGcPtr_[slot] = gcPtrWords;
        if (gcVarWords) stackSlotGcVar_[slot] = gcVarWords;
        return slot;
    }
    unsigned stackSlotBytes(unsigned slot) const {
        auto found = stackSlotSizes_.find(slot);
        return found == stackSlotSizes_.end() ? 8u : found->second;
    }
    // 所有栈槽，按分配顺序。帧布局据此给每个槽算 rbp 相对偏移。
    unsigned stackSlotAlign(unsigned slot) const { return stackSlotAligns_.at(slot); }
    uint64_t stackSlotGcPtrWords(unsigned slot) const {
        auto found = stackSlotGcPtr_.find(slot);
        return found == stackSlotGcPtr_.end() ? 0 : found->second;
    }
    uint64_t stackSlotGcVarWords(unsigned slot) const {
        auto found = stackSlotGcVar_.find(slot);
        return found == stackSlotGcVar_.end() ? 0 : found->second;
    }

    const std::unordered_map<unsigned, unsigned>& stackSlots() const { return stackSlotSizes_; }

    // 帧布局填好后写入：每个栈槽相对 rbp 的字节偏移（负数）。
    void setStackSlotOffset(unsigned slot, int32_t rbpOffset) {
        stackSlotOffsets_[slot] = rbpOffset;
    }
    // 未登记的槽返回 0（帧布局尚未运行时就是这样，调用方应视为错误）。
    int32_t stackSlotOffset(unsigned slot) const {
        auto found = stackSlotOffsets_.find(slot);
        return found == stackSlotOffsets_.end() ? 0 : found->second;
    }
    bool hasStackSlotOffset(unsigned slot) const { return stackSlotOffsets_.count(slot) != 0; }

    // 帧大小（不含被调用者保存区），由帧布局计算。
    void setFrameSize(unsigned bytes) { frameSize_ = bytes; }
    unsigned frameSize() const { return frameSize_; }

    // 出参区：调用者为栈上实参预留的空间。x86-64 要求第 7 个实参在
    // [rsp+0]，第 8 个在 [rsp+8]......所以这块区域必须紧贴 rsp。
    // 帧布局把它放在整帧底部，并写入相对 rbp 的基址（等于 -frameSize）。
    void setOutgoingArgBase(int32_t rbpOffset) {
        outgoingArgBase_ = rbpOffset;
        hasOutgoingArgBase_ = true;
    }
    bool hasOutgoingArgBase() const { return hasOutgoingArgBase_; }
    // Win64 用户 extern 的 shadow。非 0 时栈上实参从 [rsp+shadow] 起，
    // 语言调用保持 0，第 7 个实参仍在 [rsp+0]。
    void setWin64Shadow(unsigned bytes) { win64Shadow_ = bytes; }
    unsigned win64Shadow() const { return win64Shadow_; }
    int32_t outgoingArgOffset(unsigned index) const {
        return outgoingArgBase_ + static_cast<int32_t>(win64Shadow_ + 8 * index);
    }

    // 尾声：恢复被调用者保存寄存器 + leave。
    //
    // 不由帧布局直接插进指令流，而是交给指令选择在 Ret 处发射。
    // 原因：返回值必须先搬进 rax 再恢复被调用者保存寄存器，否则返回 1 的
    // 函数会因为 rbx 被恢复成调用者的值而返回垃圾。
    void setEpilogue(const std::vector<MCInst>& ep) { epilogue_ = ep; }
    const std::vector<MCInst>& epilogue() const { return epilogue_; }

    // 帧布局实际保存的被调用者保存寄存器（DWARF 编号，按 rbp-8、-16… 顺序）。
    // 供 __eh_frame FDE 生成；不得当作 GC 根信息。
    void setEhFrameSavedRegs(std::vector<uint8_t> regs) { ehFrameSavedRegs_ = std::move(regs); }
    const std::vector<uint8_t>& ehFrameSavedRegs() const { return ehFrameSavedRegs_; }

    // 静态帧 GC 位图（cm$fb$ / cm$fv$），由帧布局在含根槽时生成。
    void setFrameGcBitmap(std::string bitsName, std::vector<uint8_t> bits,
                          std::string valuesName = {}, std::vector<uint8_t> values = {}) {
        frameGcBitsName_ = std::move(bitsName);
        frameGcBits_ = std::move(bits);
        frameGcValuesName_ = std::move(valuesName);
        frameGcValues_ = std::move(values);
    }
    bool hasFrameGcBitmap() const { return !frameGcBitsName_.empty(); }
    const std::string& frameGcBitsName() const { return frameGcBitsName_; }
    const std::vector<uint8_t>& frameGcBits() const { return frameGcBits_; }
    const std::string& frameGcValuesName() const { return frameGcValuesName_; }
    const std::vector<uint8_t>& frameGcValues() const { return frameGcValues_; }

private:
    std::string name_;
    std::vector<MachineBasicBlock> blocks_;
    unsigned nextVirtual_;
    MachineRegisterInfo regInfo_;
    unsigned nextStackSlot_ = 0;
    std::unordered_map<unsigned, unsigned> stackSlotSizes_;
    std::unordered_map<unsigned, unsigned> stackSlotAligns_;
    std::unordered_map<unsigned, uint64_t> stackSlotGcPtr_;
    std::unordered_map<unsigned, uint64_t> stackSlotGcVar_;
    std::vector<unsigned> argumentRegs_;
    std::vector<bool> argumentFloats_;
    std::vector<unsigned> argumentWidths_;
    std::unordered_map<unsigned, int32_t> stackSlotOffsets_;
    unsigned frameSize_ = 0;
    int32_t outgoingArgBase_ = 0;
    bool hasOutgoingArgBase_ = false;
    unsigned win64Shadow_ = 0;
    std::vector<MCInst> epilogue_;
    std::vector<uint8_t> ehFrameSavedRegs_;
    std::string frameGcBitsName_;
    std::vector<uint8_t> frameGcBits_;
    std::string frameGcValuesName_;
    std::vector<uint8_t> frameGcValues_;
};

} // namespace backend

#endif

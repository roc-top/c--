#ifndef cminus_backend_MachineFunction_h
#define cminus_backend_MachineFunction_h

#include "MachineBasicBlock.h"
#include "MachineRegisterInfo.h"
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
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
    // 仅用于逐帧精确图：寄存器分配溢出的槽都可能承载 var/string 的
    // 条件引用，保守登记全部溢出槽；不改走现有保守帧位图的清零路径。
    void markStackSlotGcPrecise(unsigned slot, uint64_t words) {
        if (words) stackSlotGcPrecise_[slot] |= words;
    }
    uint64_t stackSlotGcPreciseWords(unsigned slot) const {
        auto found = stackSlotGcPrecise_.find(slot);
        return found == stackSlotGcPrecise_.end() ? 0 : found->second;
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

    // 二地址指令在 dst 与右操作数同寄存器时，用来暂存右操作数。
    void setTwoAddressScratchOffset(int32_t rbpOffset) {
        twoAddressScratchOffset_ = rbpOffset;
        hasTwoAddressScratch_ = true;
    }
    bool hasTwoAddressScratch() const { return hasTwoAddressScratch_; }
    int32_t twoAddressScratchOffset() const { return twoAddressScratchOffset_; }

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

    // 尾声：恢复被调用者保存寄存器 + lea rsp, [rbp] + pop rbp。
    //
    // 不由帧布局直接插进指令流，而是交给指令选择在 Ret 处发射。
    // 原因：返回值必须先搬进 rax 再恢复被调用者保存寄存器，否则返回 1 的
    // 函数会因为 rbx 被恢复成调用者的值而返回垃圾。
    void setEpilogue(const std::vector<MCInst>& ep) { epilogue_ = ep; }
    const std::vector<MCInst>& epilogue() const { return epilogue_; }

    // 帧布局插入的最前面的序言指令数；供对象层生成 x64 展开信息。
    void setPrologueInstructions(uint32_t count) { prologueInstructions_ = count; }
    uint32_t prologueInstructions() const { return prologueInstructions_; }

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
    // 静态精确帧图（cm$pb$ / cm$pv$）：只标出确实可能保存指针/var 的槽，
    // 供后续精确异步栈扫描使用；当前保守扫描仍使用 frameGcBits_。
    void setFramePreciseBitmap(std::string bitsName, std::vector<uint8_t> bits,
                               std::string valuesName = {},
                               std::vector<uint8_t> values = {}) {
        framePreciseBitsName_ = std::move(bitsName);
        framePreciseBits_ = std::move(bits);
        framePreciseValuesName_ = std::move(valuesName);
        framePreciseValues_ = std::move(values);
    }
    const std::string& framePreciseBitsName() const { return framePreciseBitsName_; }
    const std::vector<uint8_t>& framePreciseBits() const { return framePreciseBits_; }
    const std::string& framePreciseValuesName() const { return framePreciseValuesName_; }
    const std::vector<uint8_t>& framePreciseValues() const { return framePreciseValues_; }

    // 编译目标是异步抢占平台：x86-64 指令选择可把入口栈/取消检查内联，
    // 只在需要扩栈或取消时才落到 cm_function_enter / cm_cancel_enter。
    void setAsyncEntry(bool enabled) { asyncEntry_ = enabled; }
    bool asyncEntry() const { return asyncEntry_; }
    // AArch64 非 Windows/Android 目标用 x28 保存当前 LanguageFastContext，
    // 入口快路径直接读取 entryLimit。x86-64 使用 R15，不设置本标志。
    void setFastContext(bool enabled) { fastContext_ = enabled; }
    bool fastContext() const { return fastContext_; }
    // Windows ARM64 的展开数据要求静止序言；该标志在帧布局前设置，
    // 帧布局会据此把参数/保存区纳入固定帧，指令选择据此生成 COFF 展开码。
    void setWindowsArm64(bool enabled) { windowsArm64_ = enabled; }
    bool windowsArm64() const { return windowsArm64_; }
    // Windows ARM64 帧里保存 x0-x7/d0-d7 的固定区域大小（0 表示无）。
    void setArgSaveBytes(unsigned bytes) { argSaveBytes_ = bytes; }
    unsigned argSaveBytes() const { return argSaveBytes_; }

    // 指向托管堆（地址空间 1）的虚拟寄存器。逐 PC 根图、溢出槽标记和
    // 异步精确停靠都会从这份元数据出发，不能只靠值宽度猜测。
    void markGcPointer(unsigned reg) { gcPointerRegs_.insert(reg); }
    bool isGcPointerReg(unsigned reg) const { return gcPointerRegs_.count(reg) != 0; }
    const std::unordered_set<unsigned>& gcPointerRegs() const { return gcPointerRegs_; }
    // 函数使用 var/string/按值聚合：其寄存器位置可能携带 tag 条件引用，
    // 不能仅按 AS1 指针 vreg 的根掩码裁剪 GPR。
    void setHasGcAggregateValues(bool value = true) { hasGcAggregateValues_ = value; }
    bool hasGcAggregateValues() const { return hasGcAggregateValues_; }

    // 原始机器指令边界处的 live GC 根位置（按稳定 gcPointId 记录）。
    // 这是逐 PC 根图的编译器侧数据；对象发射与运行时消费在后续阶段接入。
    struct GcRootPoint {
        unsigned gcPointId = 0;
        std::vector<unsigned> registers;
        std::vector<unsigned> stackSlots;
        // 活着的宽 vreg（var/string/128 位聚合）落在 GPR 时，无法仅用
        // 一个寄存器位置覆盖两个机器字，只能在该根点退回全 GPR 扫描。
        bool allGpr = false;
    };
    void setGcRootPoints(std::vector<GcRootPoint> points) {
        gcRootPoints_ = std::move(points);
    }
    const std::vector<GcRootPoint>& gcRootPoints() const { return gcRootPoints_; }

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
    std::unordered_map<unsigned, uint64_t> stackSlotGcPrecise_;
    std::vector<unsigned> argumentRegs_;
    std::vector<bool> argumentFloats_;
    std::vector<unsigned> argumentWidths_;
    std::unordered_map<unsigned, int32_t> stackSlotOffsets_;
    unsigned frameSize_ = 0;
    int32_t twoAddressScratchOffset_ = 0;
    bool hasTwoAddressScratch_ = false;
    int32_t outgoingArgBase_ = 0;
    bool hasOutgoingArgBase_ = false;
    unsigned win64Shadow_ = 0;
    bool asyncEntry_ = false;
    bool fastContext_ = false;
    bool windowsArm64_ = false;
    unsigned argSaveBytes_ = 0;
    std::unordered_set<unsigned> gcPointerRegs_;
    bool hasGcAggregateValues_ = false;
    std::vector<GcRootPoint> gcRootPoints_;
    std::vector<MCInst> epilogue_;
    uint32_t prologueInstructions_ = 0;
    std::vector<uint8_t> ehFrameSavedRegs_;
    std::string frameGcBitsName_;
    std::vector<uint8_t> frameGcBits_;
    std::string frameGcValuesName_;
    std::vector<uint8_t> frameGcValues_;
    std::string framePreciseBitsName_;
    std::vector<uint8_t> framePreciseBits_;
    std::string framePreciseValuesName_;
    std::vector<uint8_t> framePreciseValues_;
};

} // namespace backend

#endif

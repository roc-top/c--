#ifndef cminus_backend_MachineOperand_h
#define cminus_backend_MachineOperand_h

#include <cstdint>
#include <string>

namespace backend {

class MachineOperand {
public:
    enum class ValueClass : uint8_t { GPR, XMM };

    enum class Kind : uint8_t {
        Invalid, Register, Immediate, FrameIndex, GlobalAddress, BlockAddress,
        // 函数地址。和 GlobalAddress 分开：函数地址只在「间接调用」里当
        // 目标用（可以直接变成 call rel32），而数据全局变量的地址必须
        // 真的物化成一个地址值（需要数据段 + RIP 相对寻址）。
        FunctionAddress,
        // 调用者栈帧上的入参：imm 是相对 rbp 的字节偏移（rbp+8 是返回地址，
        // rbp+16 是第一个栈传入参）。第 7 个及以后的参数从这里读。
        IncomingStackArg,
        // 调用实参的固定位置：number_ 是物理寄存器编号，signedNumber_ 是
        // 实参序号（0 起）。由调用降级在寄存器分配**之前**写入，分配器与
        // 指令选择都按它对准 ABI，不再各自重算调用约定。
        FixedArg,
        // 返回值位置：number_ 是物理寄存器编号（x86-64 System V 为 rax）。
        FixedReturn,
        // 调用者为栈上实参预留的抽象位置：signedNumber_ 是第几个栈上实参
        // （0 起）。具体地址由帧布局决定，必须落在 [rsp + 8*k]。
        OutgoingArg,
        // 帧布局之后的确定性访存：[base + disp]。
        // 编码阶段直接用它，不再需要寄存器分配/帧布局的信息。
        Memory
    };

    static constexpr unsigned kFirstVirtualRegister = 1;
    // 物理寄存器编号从这里开始。虚拟寄存器是「节点编号 + 1」，可以一直
    // 增长；如果物理寄存器从 64 开始，函数超过 63 个节点时虚拟寄存器就会
    // 撞进物理区间，被当成 rax/rcx 之类（分配器还会把它们改写成物理寄存器）。
    static constexpr unsigned kFirstPhysicalRegister = 0x40000000u;

    static bool isVirtualRegister(unsigned r) { return r >= kFirstVirtualRegister && r < kFirstPhysicalRegister; }
    static bool isPhysicalRegister(unsigned r) { return r >= kFirstPhysicalRegister; }

    static MachineOperand noCallResult() { return MachineOperand(Kind::Invalid, 0u); }
    static MachineOperand reg(unsigned r) { return MachineOperand(Kind::Register, r); }
    static MachineOperand imm(int64_t v) { return MachineOperand(Kind::Immediate, v); }
    static MachineOperand frameIndex(int64_t v) { return MachineOperand(Kind::FrameIndex, v); }
    static MachineOperand global(const std::string& n) { return MachineOperand(Kind::GlobalAddress, n); }
    static MachineOperand functionAddress(const std::string& n) {
        return MachineOperand(Kind::FunctionAddress, n);
    }
    static MachineOperand block(const std::string& n) { return MachineOperand(Kind::BlockAddress, n); }
    static MachineOperand incomingStackArg(int64_t rbpOffset) {
        return MachineOperand(Kind::IncomingStackArg, static_cast<int64_t>(rbpOffset));
    }
    // argIndex：第几个实参；physicalRegister：它必须落在的物理寄存器。
    static MachineOperand fixedArg(unsigned argIndex, unsigned physicalRegister) {
        MachineOperand o(Kind::FixedArg, physicalRegister);
        o.signedNumber_ = static_cast<int64_t>(argIndex);
        return o;
    }
    static MachineOperand fixedReturn(unsigned physicalRegister) {
        return MachineOperand(Kind::FixedReturn, physicalRegister);
    }
    static MachineOperand outgoingArg(int64_t index) {
        return MachineOperand(Kind::OutgoingArg, index);
    }
    // base 用 MachineRegisterInfo 的物理寄存器编号。
    static MachineOperand memory(unsigned base, int64_t disp) {
        MachineOperand o(Kind::Memory, 0u);
        o.number_ = base;
        o.signedNumber_ = disp;
        return o;
    }

    Kind kind() const { return kind_; }
    unsigned reg() const { return number_; }
    unsigned valueWidth() const { return valueWidth_; }
    MachineOperand& setValueWidth(unsigned width) { valueWidth_ = width; return *this; }
    ValueClass valueClass() const { return valueClass_; }
    MachineOperand& setValueClass(ValueClass cls) { valueClass_ = cls; return *this; }
    bool isFloat() const { return valueClass_ == ValueClass::XMM && !isVector_; }
    bool isVector() const { return isVector_; }
    bool isVar() const { return isVar_; }
    MachineOperand& setVar(bool v = true) { isVar_ = v; return *this; }
    MachineOperand& setVector(bool v = true) {
        isVector_ = v;
        if (v) valueClass_ = ValueClass::XMM;
        return *this;
    }
    MachineOperand& setFloat(bool v = true) {
        if (isVector_) return *this;
        valueClass_ = v ? ValueClass::XMM : ValueClass::GPR;
        return *this;
    }
    bool inXmmClass() const { return valueClass_ == ValueClass::XMM || isVector_; }
    int64_t imm() const { return signedNumber_; }
    const std::string& symbol() const { return symbol_; }

    bool isFrameIndex() const { return kind_ == Kind::FrameIndex; }
    int64_t frameIndex() const { return signedNumber_; }
    bool isMemory() const { return kind_ == Kind::Memory; }
    unsigned memoryBase() const { return number_; }
    int64_t memoryDisp() const { return signedNumber_; }
    bool isFixedArg() const { return kind_ == Kind::FixedArg; }
    unsigned fixedArgIndex() const { return static_cast<unsigned>(signedNumber_); }
    bool isFixedReturn() const { return kind_ == Kind::FixedReturn; }
    bool isOutgoingArg() const { return kind_ == Kind::OutgoingArg; }
    bool isReg() const { return kind_ == Kind::Register; }
    bool isVirtualReg() const { return isReg() && isVirtualRegister(number_); }
    bool isPhysicalReg() const { return isReg() && isPhysicalRegister(number_); }

    // 只改寄存器编号，保留 def/use/implicit/kill/dead 标记。
    // 重写虚拟寄存器时不能整体替换操作数，否则这些标记会丢。
    void setReg(unsigned r) {
        kind_ = Kind::Register;
        number_ = r;
    }

    bool isDef() const { return def_; }
    bool isImplicit() const { return implicit_; }
    bool isKill() const { return kill_; }
    bool isDead() const { return dead_; }

    MachineOperand& setDef(bool v = true) { def_ = v; return *this; }
    MachineOperand& setUse(bool v = true) { if (v) def_ = false; return *this; }
    MachineOperand& setImplicit(bool v = true) { implicit_ = v; return *this; }
    MachineOperand& setKill(bool v = true) { kill_ = v; return *this; }
    MachineOperand& setDead(bool v = true) { dead_ = v; return *this; }

private:
    MachineOperand(Kind k, unsigned r) : kind_(k), number_(r) {}
    MachineOperand(Kind k, int64_t v) : kind_(k), signedNumber_(v) {}
    explicit MachineOperand(Kind k, const std::string& n) : kind_(k), symbol_(n) {}

    Kind kind_ = Kind::Invalid;
    unsigned number_ = 0;
    int64_t signedNumber_ = 0;
    bool def_ = false;
    bool implicit_ = false;
    bool kill_ = false;
    bool dead_ = false;
    unsigned valueWidth_ = 0;
    ValueClass valueClass_ = ValueClass::GPR;
    bool isVar_ = false;
    bool isVector_ = false;
    std::string symbol_;
};

} // namespace backend

#endif

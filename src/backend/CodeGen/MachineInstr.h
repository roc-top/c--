#ifndef cminus_backend_MachineInstr_h
#define cminus_backend_MachineInstr_h

#include "MachineOperand.h"
#include "../MC/MCInst.h"
#include <cstdint>
#include <vector>

namespace backend {

class MachineInstr {
public:
    static constexpr unsigned kNoGcPoint = ~0u;

    enum class Opcode : uint16_t {
        Copy, Add, Sub, Mul, UDiv, SDiv, URem, SRem,
        And, Or, Xor, Shl, LShr, AShr, Rotr, Rotl,
        FAdd, FSub, FMul, FDiv, FNeg,
        ICmp, FCmp,
        Load, Store, LEA, Alloca,
        Trunc, ZExt, SExt, FPTrunc, FPExt,
        FPToSI, FPToUI, SIToFP, UIToFP,
        PtrToInt, IntToPtr, BitCast, AddrSpaceCast,
        Select, ExtractValue, InsertValue,
        InsertElement, ExtractElement, ShuffleVector,
        Call, Jump, CondJump, Switch, Ret, Trap,
        CopyToReg, CopyFromReg,
        // 已经选定目标指令的形态：opcode 与操作数由 MCInst 承载。
        // 序言/尾声、帧操作这类「帧布局阶段才知道具体指令」的位置用它。
        // 长期计划是让 MachineInstr 的 opcode 直接等于 MCOpcode（与 LLVM 一致），
        // 但那样要同时改 IRTranslator 与寄存器分配，先保留这层过渡。
        RawMC
    };

    MachineInstr(Opcode op, unsigned width = 64) : opcode_(op), width_(width) {}

    Opcode opcode() const { return opcode_; }
    unsigned width() const { return width_; }

    // 指令编号：活跃区间用它当位置。插入溢出代码后编号会重排，
    // 所以区间只在「编号稳定的那一遍」里使用（见 LiveIntervals）。
    unsigned id() const { return id_; }
    void setId(unsigned id) { id_ = id; }

    // 指令在编译前的稳定编号。插入的溢出访存/序言/尾声指令不携带此值；
    // 后续用它把编译期根图映射到最终 PC。
    unsigned gcPointId() const { return gcPointId_; }
    void setGcPointId(unsigned id) { gcPointId_ = id; }
    bool hasGcPoint() const { return gcPointId_ != kNoGcPoint; }

    // ICmp/FCmp 的比较谓词（IR 的 IPred 编号）。其它指令无意义。
    unsigned predicate() const { return predicate_; }
    void setPredicate(unsigned p) { predicate_ = p; }

    bool branchOnlyCompare() const { return branchOnlyCompare_; }
    void setBranchOnlyCompare() { branchOnlyCompare_ = true; }

    unsigned align() const { return align_; }
    void setAlign(unsigned a) { align_ = a; }

    // RawMC 形态的载荷。只有 opcode() == RawMC 时有意义。
    MCInst& mc() { return mc_; }
    const MCInst& mc() const { return mc_; }
    const std::vector<MachineOperand>& operands() const { return operands_; }
    std::vector<MachineOperand>& operands() { return operands_; }
    void addOperand(const MachineOperand& op) { operands_.push_back(op); }

private:
    Opcode opcode_;
    unsigned width_;
    unsigned id_ = 0;
    unsigned gcPointId_ = kNoGcPoint;
    unsigned predicate_ = 0;
    bool branchOnlyCompare_ = false;
    unsigned align_ = 0;
    MCInst mc_;
    std::vector<MachineOperand> operands_;
};

} // namespace backend

#endif

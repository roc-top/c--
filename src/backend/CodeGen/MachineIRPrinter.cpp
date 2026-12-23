#include "MachineIRPrinter.h"

#include "MachineFunction.h"
#include "MachineRegisterInfo.h"

#include <sstream>

namespace backend {

namespace {

const char* opcodeName(MachineInstr::Opcode op) {
    using O = MachineInstr::Opcode;
    switch (op) {
        case O::Copy: return "copy";
        case O::Add: return "add";
        case O::Sub: return "sub";
        case O::Mul: return "mul";
        case O::UDiv: return "udiv";
        case O::SDiv: return "sdiv";
        case O::URem: return "urem";
        case O::SRem: return "srem";
        case O::And: return "and";
        case O::Or: return "or";
        case O::Xor: return "xor";
        case O::Shl: return "shl";
        case O::LShr: return "lshr";
        case O::AShr: return "ashr";
        case O::Rotr: return "rotr";
        case O::Rotl: return "rotl";
        case O::FAdd: return "fadd";
        case O::FSub: return "fsub";
        case O::FMul: return "fmul";
        case O::FDiv: return "fdiv";
        case O::FNeg: return "fneg";
        case O::ICmp: return "icmp";
        case O::FCmp: return "fcmp";
        case O::Load: return "load";
        case O::Store: return "store";
        case O::LEA: return "lea";
        case O::Alloca: return "alloca";
        case O::Trunc: return "trunc";
        case O::ZExt: return "zext";
        case O::SExt: return "sext";
        case O::FPTrunc: return "fptrunc";
        case O::FPExt: return "fpext";
        case O::FPToSI: return "fptosi";
        case O::FPToUI: return "fptoui";
        case O::SIToFP: return "sitofp";
        case O::UIToFP: return "uitofp";
        case O::PtrToInt: return "ptrtoint";
        case O::IntToPtr: return "inttoptr";
        case O::BitCast: return "bitcast";
        case O::AddrSpaceCast: return "addrspacecast";
        case O::Select: return "select";
        case O::ExtractValue: return "extractvalue";
        case O::InsertValue: return "insertvalue";
        case O::InsertElement: return "insertelement";
        case O::ExtractElement: return "extractelement";
        case O::ShuffleVector: return "shufflevector";
        case O::Call: return "call";
        case O::Jump: return "jump";
        case O::CondJump: return "condjump";
        case O::Switch: return "switch";
        case O::Ret: return "ret";
        case O::Trap: return "trap";
        case O::CopyToReg: return "copy-to-reg";
        case O::CopyFromReg: return "copy-from-reg";
        case O::RawMC: return "raw-mc";
    }
    return "?";
}

std::string physName(unsigned reg) {
    static const char* kNames[] = {
        "rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
        "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"};
    const unsigned base = MachineRegisterInfo::PHYS_RAX;
    if (reg >= base && reg < base + 16) return kNames[reg - base];
    return "p" + std::to_string(reg);
}

void printOperand(std::ostringstream& os, const MachineOperand& op) {
    using K = MachineOperand::Kind;
    switch (op.kind()) {
        case K::Register:
            if (op.isVirtualReg()) os << "%" << op.reg();
            else os << physName(op.reg());
            if (op.isDef()) os << ":def";
            break;
        case K::Immediate:
            os << "$" << op.imm();
            break;
        case K::FrameIndex:
            os << "frame(" << op.frameIndex() << ")";
            break;
        case K::GlobalAddress:
            os << "@" << op.symbol();
            break;
        case K::FunctionAddress:
            os << "fn:@" << op.symbol();
            break;
        case K::BlockAddress:
            os << "label:" << op.symbol();
            break;
        case K::IncomingStackArg:
            os << "incoming(" << op.imm() << ")";
            break;
        case K::FixedArg:
            os << "arg" << op.fixedArgIndex() << ":" << physName(op.reg());
            break;
        case K::FixedReturn:
            os << "ret:" << physName(op.reg());
            break;
        case K::OutgoingArg:
            os << "outgoing(" << op.imm() << ")";
            break;
        case K::Memory:
            if (MachineOperand::isVirtualRegister(op.memoryBase()))
                os << "[%" << op.memoryBase();
            else
                os << "[" << physName(op.memoryBase());
            if (op.memoryDisp() > 0) os << "+" << op.memoryDisp();
            else if (op.memoryDisp() < 0) os << op.memoryDisp();
            os << "]";
            break;
        case K::Invalid:
            os << "<invalid>";
            break;
    }
}

// 隐式物理 def 单独打印成 clobber(...)，免得和普通操作数混在一起。
void printInstructionOperand(std::ostringstream& os, const MachineOperand& op) {
    if (op.isImplicit() && op.isPhysicalReg()) {
        os << (op.isDef() ? "clobber(" : "implicit(") << physName(op.reg()) << ")";
        return;
    }
    printOperand(os, op);
}

} // namespace

std::string formatMachineFunction(const MachineFunction& function) {
    std::ostringstream os;
    os << "函数 " << function.name() << ":\n";

    for (const MachineBasicBlock& block : function.blocks()) {
        os << "  " << block.name() << ":\n";
        for (const MachineInstr& inst : block.instrs()) {
            if (inst.opcode() == MachineInstr::Opcode::RawMC) {
                os << "    raw-mc\n";
                continue;
            }
            os << "    " << opcodeName(inst.opcode());
            for (const MachineOperand& op : inst.operands()) {
                os << " ";
                printInstructionOperand(os, op);
            }
            os << "\n";
        }
    }

    return os.str();
}

} // namespace backend

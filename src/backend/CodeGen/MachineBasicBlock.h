#ifndef cminus_backend_MachineBasicBlock_h
#define cminus_backend_MachineBasicBlock_h

#include "MachineInstr.h"
#include <cstddef>
#include <string>
#include <vector>

namespace backend {

// 一个机器基本块。
//
// 后继列表是 CFG 的依据：活跃区间必须知道控制流才能在分支处合并
// live-in/live-out。以前只有一条线性的指令列表，跨分支的活跃区间会重叠，
// 寄存器分配因此可能把同一个寄存器分给两个同时活跃的值。
class MachineBasicBlock {
public:
    explicit MachineBasicBlock(const std::string& name) : name_(name) {}

    const std::string& name() const { return name_; }
    const std::vector<MachineInstr>& instrs() const { return instrs_; }
    std::vector<MachineInstr>& instrs() { return instrs_; }

    void push(const MachineInstr& inst) { instrs_.push_back(inst); }
    // 在第 index 条指令之前插入（index >= size() 表示追加）。
    void insert(size_t index, const MachineInstr& inst) {
        if (index >= instrs_.size()) instrs_.push_back(inst);
        else instrs_.insert(instrs_.begin() + static_cast<std::ptrdiff_t>(index), inst);
    }

    const std::vector<size_t>& successors() const { return successors_; }
    std::vector<size_t>& successors() { return successors_; }
    const std::vector<size_t>& predecessors() const { return predecessors_; }
    std::vector<size_t>& predecessors() { return predecessors_; }
    void addSuccessor(size_t block) { successors_.push_back(block); }
    void addPredecessor(size_t block) { predecessors_.push_back(block); }
    void clearEdges() { successors_.clear(); predecessors_.clear(); }

    bool hasSuccessors() const { return !successors_.empty(); }

private:
    std::string name_;
    std::vector<MachineInstr> instrs_;
    std::vector<size_t> successors_;
    std::vector<size_t> predecessors_;
};

} // namespace backend

#endif

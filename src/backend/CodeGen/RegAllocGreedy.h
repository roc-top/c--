#ifndef cminus_backend_RegAllocGreedy_h
#define cminus_backend_RegAllocGreedy_h

#include "LiveIntervals.h"
#include "../Passes/PassManager.h"
#include <unordered_map>
#include <vector>

namespace backend {

// 一次寄存器分配的结论，供测试与后续 pass 查询。
struct AllocationResult {
    // 虚拟寄存器 -> 物理寄存器编号（已分配）
    std::unordered_map<unsigned, unsigned> assigned;
    // 虚拟寄存器 -> 栈槽编号（溢出）
    std::unordered_map<unsigned, unsigned> spilled;
    // 已插入的溢出访存指令数（store 与 load 各计一次）
    unsigned spillLoads = 0;
    unsigned spillStores = 0;
    // 着色前后需要的溢出槽数。两者相等说明没有可复用的槽。
    size_t spillSlotsBefore = 0;
    size_t spillSlotsAfter = 0;
};

// 简化的 LLVM Greedy 分配器。
//
// 1. 根据 CFG 计算每个虚拟寄存器的活跃段；
// 2. 按使用密度贪心分配，检查已分配活跃段和调用破坏点；
// 3. 分配不到的寄存器溢出到栈槽，并**在定义处插 Store、在每个使用处插 Load**。
//
// 第 3 步是必须的：直接把操作数换成栈槽会产出 `add <栈槽>, <栈槽>` 这种
// 非法指令。溢出必须变成真实的访存。
class RAGreedy : public MachineFunctionPass {
public:
    const char* name() const override { return "greedy-register-allocation"; }
    bool run(MachineFunction& function, std::string& error) override;

    const AllocationResult& result() const { return result_; }

private:
    LiveIntervals liveIntervals_;
    AllocationResult result_;
};

} // namespace backend

#endif

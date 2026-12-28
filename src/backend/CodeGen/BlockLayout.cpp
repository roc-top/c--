#include "BlockLayout.h"

#include "MachineFunction.h"
#include "MachineInstr.h"

#include <string>
#include <unordered_map>
#include <vector>

namespace backend {

bool BlockLayout::run(MachineFunction& function, std::string& error) {
    error.clear();
    auto& blocks = function.blocks();
    const size_t n = blocks.size();
    auto bypassJumpOnly = [&]() {
        std::unordered_map<std::string, std::string> jumpOnly;
        for (const auto& block : blocks) {
            if (block.instrs().size() != 1) continue;
            const MachineInstr& term = block.instrs().front();
            if (term.opcode() != MachineInstr::Opcode::Jump || term.operands().empty() ||
                term.operands()[0].kind() != MachineOperand::Kind::BlockAddress)
                continue;
            if (term.operands()[0].symbol() == block.name()) continue;
            jumpOnly[block.name()] = term.operands()[0].symbol();
        }
        if (jumpOnly.empty()) return;
        auto resolve = [&](std::string name) {
            for (int hop = 0; hop < 8; ++hop) {
                auto found = jumpOnly.find(name);
                if (found == jumpOnly.end() || found->second == name) break;
                name = found->second;
            }
            return name;
        };
        for (auto& block : blocks) {
            for (auto& inst : block.instrs()) {
                for (auto& op : inst.operands()) {
                    if (op.kind() != MachineOperand::Kind::BlockAddress) continue;
                    const std::string next = resolve(op.symbol());
                    if (next != op.symbol()) op = MachineOperand::block(next);
                }
            }
        }
    };
    if (n <= 2) {
        bypassJumpOnly();
        return true;
    }

    std::unordered_map<std::string, size_t> indexOf;
    indexOf.reserve(n);
    for (size_t i = 0; i < n; ++i) indexOf[blocks[i].name()] = i;
    auto preferredNext = [&](size_t bi) -> size_t {
        const auto& instrs = blocks[bi].instrs();
        if (instrs.empty()) return n;
        const MachineInstr& term = instrs.back();
        if (term.opcode() == MachineInstr::Opcode::CondJump &&
            term.operands().size() == 3 &&
            term.operands()[2].kind() == MachineOperand::Kind::BlockAddress) {
            auto found = indexOf.find(term.operands()[2].symbol());
            if (found != indexOf.end()) return found->second;
        }
        if (term.opcode() == MachineInstr::Opcode::Jump &&
            !term.operands().empty() &&
            term.operands()[0].kind() == MachineOperand::Kind::BlockAddress) {
            auto found = indexOf.find(term.operands()[0].symbol());
            if (found != indexOf.end()) return found->second;
        }
        if (!blocks[bi].successors().empty()) return blocks[bi].successors().front();
        return n;
    };

    std::vector<size_t> order;
    order.reserve(n);
    std::vector<bool> placed(n, false);
    size_t current = 0;
    while (order.size() < n) {
        if (current >= n || placed[current]) {
            current = n;
            for (size_t i = 0; i < n; ++i) {
                if (!placed[i]) { current = i; break; }
            }
            if (current >= n) break;
        }
        order.push_back(current);
        placed[current] = true;
        const size_t next = preferredNext(current);
        if (next < n && !placed[next]) current = next;
        else current = n;
    }

    bool identity = true;
    for (size_t i = 0; i < n; ++i)
        if (order[i] != i) { identity = false; break; }
    if (identity) {
        bypassJumpOnly();
        return true;
    }

    // oldIndex -> newIndex
    std::vector<size_t> remap(n);
    for (size_t neu = 0; neu < n; ++neu) remap[order[neu]] = neu;

    std::vector<MachineBasicBlock> rebuilt;
    rebuilt.reserve(n);
    for (size_t old : order) {
        rebuilt.push_back(std::move(blocks[old]));
        for (size_t& s : rebuilt.back().successors())
            if (s < n) s = remap[s];
        for (size_t& p : rebuilt.back().predecessors())
            if (p < n) p = remap[p];
    }
    blocks = std::move(rebuilt);
    bypassJumpOnly();
    return true;
}

} // namespace backend

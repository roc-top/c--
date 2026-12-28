#include "CodeGenPassPipeline.h"
#include "../PhaseTiming.h"

#include "../SelectionDAG/SelectionDAG.h"
#include "../IRTranslator/IRTranslator.h"
#include "../Passes/PassManager.h"
#include "BlockLayout.h"
#include "RegAllocGreedy.h"
#include "../X86/X86CallLowering.h"
#include "../AArch64/AArch64TargetMachine.h"
#include "../X86/X86FrameLowering.h"
#include "MachineFunction.h"
#include "MachineIRPrinter.h"
#include "../../ir/Module.h"

#include <algorithm>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace backend {

namespace {

// 开发期核对：CM_CODEGEN_DUMP=1 时在每个 machine pass 之后打印机器 IR。
// 第一份就是寄存器分配之前的形态：实参位置、返回位置、调用破坏集合都
// 已经写在指令上。
void attachDumpObserver(PassManager& passManager) {
    if (!std::getenv("CM_CODEGEN_DUMP")) return;
    passManager.setObserver([](const MachineFunction& function, const char* pass) {
        const std::string text = formatMachineFunction(function);
        std::fprintf(stderr, "== pass %s 之后: %s ==\n%s", pass,
                     function.name().c_str(), text.c_str());
    });
}

// Expose x86 two-address constraints before building live intervals.
class X86TwoAddressLowering : public MachineFunctionPass {
public:
    const char* name() const override { return "x86-two-address-lowering"; }
    bool run(MachineFunction& function, std::string& error) override {
        using Op = MachineInstr::Opcode;
        auto isTwoAddress = [](Op opcode) {
            return opcode == Op::Add || opcode == Op::Sub || opcode == Op::Mul ||
                   opcode == Op::And || opcode == Op::Or || opcode == Op::Xor ||
                   opcode == Op::Shl || opcode == Op::LShr || opcode == Op::AShr ||
                   opcode == Op::FAdd || opcode == Op::FSub || opcode == Op::FMul ||
                   opcode == Op::FDiv;
        };
        auto eachVirt = [](const MachineInstr& inst, bool defs, auto&& fn) {
            for (const auto& op : inst.operands()) {
                if (op.isVirtualReg() && op.isDef() == defs) fn(op.reg());
                if (!defs && op.isMemory() && MachineOperand::isVirtualRegister(op.memoryBase()))
                    fn(op.memoryBase());
            }
        };
        auto copyLike = [](unsigned dst, unsigned src, const MachineOperand& proto, unsigned width) {
            MachineInstr copy(Op::Copy, width);
            copy.addOperand(MachineOperand::reg(dst).setDef()
                                .setValueWidth(proto.valueWidth())
                                .setFloat(proto.isFloat())
                                .setVector(proto.isVector())
                                .setVar(proto.isVar()));
            copy.addOperand(MachineOperand::reg(src)
                                .setValueWidth(proto.valueWidth())
                                .setFloat(proto.isFloat())
                                .setVector(proto.isVector())
                                .setVar(proto.isVar()));
            return copy;
        };

        const size_t n = function.blocks().size();
        unsigned maxVirt = 0;
        for (size_t bi = 0; bi < n; ++bi) {
            for (const MachineInstr& inst : function.blocks()[bi].instrs()) {
                eachVirt(inst, true, [&](unsigned reg) {
                    if (reg > maxVirt) maxVirt = reg;
                });
                eachVirt(inst, false, [&](unsigned reg) {
                    if (reg > maxVirt) maxVirt = reg;
                });
            }
        }
        const unsigned virtCount = maxVirt + 1;
        const size_t words = (static_cast<size_t>(virtCount) + 63) / 64;
        auto bitIndex = [&](size_t bi, unsigned reg) { return bi * words + (reg >> 6); };
        auto bitMask = [](unsigned reg) { return 1ull << (reg & 63); };
        auto testBit = [&](const std::vector<uint64_t>& bits, size_t bi, unsigned reg) {
            return reg < virtCount && (bits[bitIndex(bi, reg)] & bitMask(reg)) != 0;
        };
        auto setBit = [&](std::vector<uint64_t>& bits, size_t bi, unsigned reg) {
            bits[bitIndex(bi, reg)] |= bitMask(reg);
        };
        // 整函数共用一块位图，避免按块反复分配 virtCount 大小的向量。
        std::vector<uint64_t> liveInBits(n * words, 0), liveOutBits(n * words, 0),
            blockDefBits(n * words, 0);
        std::vector<std::vector<unsigned>> pending(n);
        for (size_t bi = 0; bi < n; ++bi) {
            for (const MachineInstr& inst : function.blocks()[bi].instrs()) {
                eachVirt(inst, false, [&](unsigned reg) {
                    if (reg >= virtCount) return;
                    if (testBit(blockDefBits, bi, reg) || testBit(liveInBits, bi, reg)) return;
                    setBit(liveInBits, bi, reg);
                    pending[bi].push_back(reg);
                });
                eachVirt(inst, true, [&](unsigned reg) {
                    if (reg >= virtCount) return;
                    setBit(blockDefBits, bi, reg);
                });
            }
        }
        std::vector<std::vector<size_t>> predecessors(n);
        for (size_t bi = 0; bi < n; ++bi)
            for (size_t succ : function.blocks()[bi].successors())
                if (succ < n) predecessors[succ].push_back(bi);
        std::deque<size_t> work;
        std::vector<char> queued(n, 0);
        for (size_t bi = n; bi-- > 0;) {
            if (pending[bi].empty()) continue;
            queued[bi] = 1;
            work.push_back(bi);
        }
        std::vector<unsigned> delta;
        while (!work.empty()) {
            const size_t bi = work.front();
            work.pop_front();
            queued[bi] = 0;
            delta.swap(pending[bi]);
            for (size_t pred : predecessors[bi]) {
                for (unsigned reg : delta) {
                    if (reg >= virtCount) continue;
                    setBit(liveOutBits, pred, reg);
                    if (!testBit(blockDefBits, pred, reg) && !testBit(liveInBits, pred, reg)) {
                        setBit(liveInBits, pred, reg);
                        pending[pred].push_back(reg);
                    }
                }
                if (!queued[pred] && !pending[pred].empty()) {
                    queued[pred] = 1;
                    work.push_back(pred);
                }
            }
            delta.clear();
        }
        auto liveOutHas = [&](size_t bi, unsigned reg) {
            return testBit(liveOutBits, bi, reg);
        };

        for (size_t bi = 0; bi < n; ++bi) {
            auto& instrs = function.blocks()[bi].instrs();
            std::unordered_map<unsigned, std::vector<size_t>> defSites, useSites;
            for (size_t ii = 0; ii < instrs.size(); ++ii) {
                eachVirt(instrs[ii], true, [&](unsigned reg) {
                    if (reg < virtCount) defSites[reg].push_back(ii);
                });
                eachVirt(instrs[ii], false, [&](unsigned reg) {
                    if (reg < virtCount) useSites[reg].push_back(ii);
                });
            }
            // Query the original block's sorted use/def lists on demand.
            // A read at the next definition still consumes the old value.
            auto liveAfter = [&](size_t ii, unsigned reg) {
                auto nextSite = [&](const auto& sites) {
                    auto found = sites.find(reg);
                    if (found == sites.end()) return instrs.size();
                    const auto& points = found->second;
                    auto next = std::upper_bound(points.begin(), points.end(), ii);
                    return next == points.end() ? instrs.size() : *next;
                };
                size_t def = nextSite(defSites);
                if (def == instrs.size() && liveOutHas(bi, reg)) return true;
                size_t use = nextSite(useSites);
                return use < instrs.size() && use <= def;
            };

            struct Alias {
                unsigned home = 0;
                unsigned width = 64;
                MachineOperand proto = MachineOperand::reg(1);
            };
            std::unordered_map<unsigned, Alias> rename;
            auto resolve = [&](unsigned reg) {
                unsigned cur = reg;
                for (int hop = 0; hop < 8; ++hop) {
                    auto found = rename.find(cur);
                    if (found == rename.end() || found->second.home == cur) break;
                    cur = found->second.home;
                }
                return cur;
            };
            auto invalidateHome = [&](unsigned home) {
                rename.erase(home);
                for (auto it = rename.begin(); it != rename.end();) {
                    if (it->second.home == home || resolve(it->first) == home) it = rename.erase(it);
                    else ++it;
                }
            };
            auto restoreLiveAliases = [&](unsigned home, size_t ii, const MachineInstr& current,
                                          std::vector<MachineInstr>& lowered) {
                std::vector<unsigned> currentUses;
                eachVirt(current, false, [&](unsigned reg) { currentUses.push_back(reg); });
                std::vector<unsigned> restore;
                for (const auto& entry : rename) {
                    if (entry.first == home) continue;
                    if (entry.second.home != home && resolve(entry.first) != home) continue;
                    bool usedNow = false;
                    for (unsigned reg : currentUses)
                        if (reg == entry.first) usedNow = true;
                    const bool liveLater = liveAfter(ii, entry.first) ||
                                           liveOutHas(bi, entry.first) || usedNow;
                    if (liveLater) restore.push_back(entry.first);
                }
                for (unsigned dst : restore) {
                    const Alias& alias = rename[dst];
                    const unsigned src = resolve(dst);
                    if (dst == src) continue;
                    lowered.push_back(copyLike(dst, src, alias.proto, alias.width));
                }
                invalidateHome(home);
            };

            std::vector<MachineInstr> lowered;
            lowered.reserve(instrs.size() + 8);
            for (size_t ii = 0; ii < instrs.size(); ++ii) {
                const MachineInstr& original = instrs[ii];
                std::vector<unsigned> originalDefs;
                eachVirt(original, true, [&](unsigned reg) { originalDefs.push_back(reg); });
                for (unsigned def : originalDefs) {
                    const unsigned home = resolve(def);
                    bool aliasesHome = rename.count(def) != 0;
                    for (const auto& entry : rename)
                        if (entry.second.home == home || entry.second.home == def) aliasesHome = true;
                    if (aliasesHome) restoreLiveAliases(home, ii, original, lowered);
                    else rename.erase(def);
                }

                MachineInstr inst = original;
                for (auto& op : inst.operands()) {
                    if (!op.isVirtualReg()) continue;
                    const unsigned next = resolve(op.reg());
                    if (next != op.reg()) op.setReg(next);
                }

                if (isTwoAddress(original.opcode())) {
                    auto& ops = inst.operands();
                    if (ops.size() != 3 || !ops[0].isVirtualReg() || !ops[0].isDef() ||
                        !ops[1].isVirtualReg()) {
                        error = "x86 双地址降级: 无效的算术操作数";
                        return false;
                    }
                    const unsigned origDst = original.operands()[0].reg();
                    const unsigned dst = ops[0].reg();
                    const unsigned lhs = ops[1].reg();
                    if (dst != lhs) {
                        bool lhsKilled = !liveAfter(ii, lhs);
                        if (lhsKilled) {
                            for (const auto& entry : rename) {
                                if (liveAfter(ii, entry.first) && resolve(entry.first) == lhs) {
                                    lhsKilled = false;
                                    break;
                                }
                            }
                        }
                        const bool dstLiveLater = liveAfter(ii, origDst) || liveOutHas(bi, origDst);
                        bool lhsRedefined = false;
                        if (lhsKilled && dstLiveLater) {
                            const bool dstLiveOut = liveOutHas(bi, origDst);
                            size_t lastUse = ii;
                            auto useFound = useSites.find(origDst);
                            if (useFound != useSites.end()) {
                                const auto& sites = useFound->second;
                                auto it = std::upper_bound(sites.begin(), sites.end(), ii);
                                if (it != sites.end()) lastUse = sites.back();
                            }
                            const size_t scanEnd = dstLiveOut ? instrs.size() : lastUse + 1;
                            auto redefinedInWindow = [&](unsigned reg) {
                                auto found = defSites.find(reg);
                                if (found == defSites.end()) return false;
                                const auto& sites = found->second;
                                auto it = std::upper_bound(sites.begin(), sites.end(), ii);
                                return it != sites.end() && *it < scanEnd;
                            };
                            if (redefinedInWindow(lhs)) lhsRedefined = true;
                            if (!lhsRedefined) {
                                for (const auto& entry : rename) {
                                    if (resolve(entry.first) == lhs && redefinedInWindow(entry.first)) {
                                        lhsRedefined = true;
                                        break;
                                    }
                                }
                            }
                        }
                        if (lhsKilled && !lhsRedefined) {
                            ops[0].setReg(lhs);
                            if (dstLiveLater) {
                                rename[origDst] = {lhs, inst.width(), original.operands()[0]};
                            }
                        } else {
                            MachineOperand src = original.operands()[1];
                            src.setUse();
                            const unsigned srcReg = resolve(original.operands()[1].reg());
                            src.setReg(srcReg);
                            MachineInstr copy(Op::Copy, inst.width());
                            copy.addOperand(ops[0]);
                            copy.addOperand(src);
                            lowered.push_back(std::move(copy));
                            ops[1] = MachineOperand::reg(dst)
                                         .setValueWidth(ops[0].valueWidth())
                                         .setFloat(ops[0].isFloat())
                                         .setVector(ops[0].isVector())
                                         .setVar(ops[0].isVar());
                        }
                    }
                }
                lowered.push_back(std::move(inst));
            }

            if (!rename.empty() && !lowered.empty()) {
                std::vector<MachineInstr> trail;
                std::unordered_set<unsigned> emitted;
                for (const auto& entry : rename) {
                    const unsigned dst = entry.first;
                    const unsigned src = resolve(dst);
                    if (dst == src || !liveOutHas(bi, dst) || !emitted.insert(dst).second) continue;
                    trail.push_back(copyLike(dst, src, entry.second.proto, entry.second.width));
                }
                if (!trail.empty()) {
                    const Op term = lowered.back().opcode();
                    const bool hasTerm = term == Op::Jump || term == Op::CondJump || term == Op::Switch ||
                                         term == Op::Ret || term == Op::Trap;
                    if (hasTerm) {
                        MachineInstr jump = std::move(lowered.back());
                        lowered.pop_back();
                        for (auto& copy : trail) lowered.push_back(std::move(copy));
                        lowered.push_back(std::move(jump));
                    } else {
                        for (auto& copy : trail) lowered.push_back(std::move(copy));
                    }
                }
            }
            instrs = std::move(lowered);
        }
        return true;
    }
};

// x86 可以把 base + (index << 1/2/3) 收成一条 lea。移位结果若只被这一次加法使用，
// 就删掉移位，避免热环里先 shl 再 add。
class CombineShiftAdd : public MachineFunctionPass {
public:
    const char* name() const override { return "combine-shift-add"; }
    bool run(MachineFunction& function, std::string& error) override {
        using Op = MachineInstr::Opcode;
        (void)error;
        std::unordered_map<unsigned, unsigned> uses;
        for (const auto& block : function.blocks())
            for (const auto& inst : block.instrs())
                for (const auto& op : inst.operands())
                    if (op.isVirtualReg() && !op.isDef()) ++uses[op.reg()];

        for (auto& block : function.blocks()) {
            auto& instrs = block.instrs();

            std::unordered_map<unsigned, size_t> lastDef;
            std::vector<char> dead(instrs.size(), 0);
            for (size_t i = 0; i < instrs.size(); ++i) {
                MachineInstr& inst = instrs[i];
                if (inst.opcode() == Op::Add && inst.operands().size() == 3 &&
                    inst.operands()[0].isVirtualReg() && inst.operands()[1].isVirtualReg() &&
                    inst.operands()[2].isVirtualReg()) {
                    const unsigned dst = inst.operands()[0].reg();
                    unsigned base = inst.operands()[1].reg();
                    unsigned shifted = inst.operands()[2].reg();
                    auto tryShift = [&](unsigned candidate, unsigned other) -> bool {
                        auto def = lastDef.find(candidate);
                        if (def == lastDef.end() || uses[candidate] != 1) return false;
                        const MachineInstr& shl = instrs[def->second];
                        if (shl.opcode() != Op::Shl || shl.operands().size() != 3 ||
                            !shl.operands()[1].isVirtualReg() ||
                            shl.operands()[2].kind() != MachineOperand::Kind::Immediate)
                            return false;
                        const int64_t amount = shl.operands()[2].imm();
                        if (amount != 1 && amount != 2 && amount != 3) return false;
                        const unsigned index = shl.operands()[1].reg();
                        for (size_t j = def->second + 1; j < i; ++j) {
                            for (const auto& op : instrs[j].operands())
                                if (op.isVirtualReg() && op.isDef() && op.reg() == index)
                                    return false;
                        }
                        MachineInstr lea(Op::LEA, inst.width());
                        lea.addOperand(MachineOperand::reg(dst).setDef()
                                           .setValueWidth(inst.operands()[0].valueWidth()));
                        lea.addOperand(MachineOperand::reg(other)
                                           .setValueWidth(inst.operands()[1].valueWidth()));
                        lea.addOperand(MachineOperand::reg(index)
                                           .setValueWidth(shl.operands()[1].valueWidth()));
                        lea.addOperand(MachineOperand::imm(int64_t{1} << amount));
                        inst = std::move(lea);
                        dead[def->second] = 1;
                        uses[candidate] = 0;
                        return true;
                    };
                    if (!tryShift(shifted, base)) tryShift(base, shifted);
                }
                for (const auto& op : inst.operands())
                    if (op.isVirtualReg() && op.isDef()) lastDef[op.reg()] = i;
            }

            std::vector<MachineInstr> kept;
            kept.reserve(instrs.size());
            for (size_t i = 0; i < instrs.size(); ++i)
                if (!dead[i]) kept.push_back(std::move(instrs[i]));
            instrs = std::move(kept);
        }
        return true;
    }
};

// 把 alloca 的地址变成「用完即弃」的值。
//
// alloca 的结果是局部变量在语言栈上的地址。语言栈可以搬迁（扩容时整块复制到
// 更大的块），搬迁只会修正栈指针链，不会去猜「哪个寄存器/栈槽里放着栈地址」。
// 因此生成代码必须保证：任何持有栈地址的机器寄存器都活不过一条指令。
//
// 这里把每个使用点就地消解：Load/Store 的地址位直接折成帧槽（帧布局之后就是
// [rbp+off]），其余使用点（实参、指针运算、把地址存进内存）在紧邻处重新物化
// 一条 lea。折叠之后不再有跨调用的栈地址，顺带还少了一批 lea。
class AllocaAddressFold : public MachineFunctionPass {
public:
    const char* name() const override { return "alloca-address-fold"; }
    bool run(MachineFunction& function, std::string& error) override {
        using Op = MachineInstr::Opcode;
        std::unordered_map<unsigned, int64_t> slots;
        for (const auto& block : function.blocks()) {
            for (const auto& inst : block.instrs()) {
                if (inst.opcode() != Op::Alloca) continue;
                const auto& operands = inst.operands();
                if (operands.size() != 2 || !operands[0].isVirtualReg() ||
                    !operands[1].isFrameIndex()) {
                    error = "alloca 折叠: alloca 指令形态无效";
                    return false;
                }
                slots.emplace(operands[0].reg(), operands[1].frameIndex());
            }
        }
        if (slots.empty()) return true;

        for (auto& block : function.blocks()) {
            std::vector<MachineInstr> folded;
            folded.reserve(block.instrs().size() + 4);
            std::unordered_map<int64_t, unsigned> floatForward;
            std::unordered_map<unsigned, unsigned> copies;
            auto dropForwarded = [&](unsigned reg) {
                for (auto it = floatForward.begin(); it != floatForward.end();) {
                    if (it->second == reg) it = floatForward.erase(it);
                    else ++it;
                }
            };
            auto resolveSlot = [&](unsigned reg, int64_t& slot) {
                unsigned cur = reg;
                for (int hop = 0; hop < 8; ++hop) {
                    auto found = slots.find(cur);
                    if (found != slots.end()) {
                        slot = found->second;
                        return true;
                    }
                    auto copied = copies.find(cur);
                    if (copied == copies.end()) return false;
                    cur = copied->second;
                }
                return false;
            };
            for (auto& inst : block.instrs()) {
                if (inst.opcode() == Op::Alloca) continue;  // 结果已就地消解

                for (const auto& op : inst.operands()) {
                    if (op.isVirtualReg() && op.isDef()) {
                        dropForwarded(op.reg());
                        copies.erase(op.reg());
                    }
                }

                if (inst.opcode() == Op::Copy && inst.operands().size() == 2 &&
                    inst.operands()[0].isVirtualReg() && inst.operands()[1].isVirtualReg()) {
                    copies[inst.operands()[0].reg()] = inst.operands()[1].reg();
                }

                if (inst.operands().size() == 2 &&
                    (inst.opcode() == Op::Load || inst.opcode() == Op::Store)) {
                    const auto& addr = inst.operands()[1];
                    int64_t slot = 0;
                    const bool knownSlot = addr.isVirtualReg() && resolveSlot(addr.reg(), slot);
                    if (knownSlot) {
                        if (inst.opcode() == Op::Store) {
                            const auto& src = inst.operands()[0];
                            if (src.isVirtualReg() && src.isFloat())
                                floatForward[slot] = src.reg();
                            else
                                floatForward.erase(slot);
                        } else {
                            const auto& dst = inst.operands()[0];
                            auto forwarded = floatForward.find(slot);
                            if (dst.isVirtualReg() && dst.isFloat() && forwarded != floatForward.end()) {
                                MachineInstr copy(Op::Copy, inst.width());
                                copy.addOperand(dst);
                                copy.addOperand(MachineOperand::reg(forwarded->second)
                                                     .setValueWidth(inst.width()).setFloat());
                                folded.push_back(std::move(copy));
                                continue;
                            }
                        }
                    } else if (inst.opcode() == Op::Store) {
                        floatForward.clear();
                    }
                }

                std::vector<MachineInstr> materialized;
                auto& operands = inst.operands();
                for (size_t i = 0; i < operands.size(); ++i) {
                    if (!operands[i].isVirtualReg() || operands[i].isDef()) continue;
                    auto found = slots.find(operands[i].reg());
                    if (found == slots.end()) continue;
                    const bool address =
                        (inst.opcode() == Op::Load || inst.opcode() == Op::Store) && i == 1;
                    if (address) {
                        operands[i] = MachineOperand::frameIndex(found->second);
                        continue;
                    }
                    const unsigned scratch = function.allocateVirtualRegister();
                    MachineInstr lea(Op::Alloca, 64);
                    MachineOperand def = MachineOperand::reg(scratch);
                    def.setDef();
                    lea.addOperand(def);
                    lea.addOperand(MachineOperand::frameIndex(found->second));
                    materialized.push_back(std::move(lea));
                    operands[i].setReg(scratch);
                }
                for (auto& lea : materialized) folded.push_back(std::move(lea));
                folded.push_back(std::move(inst));
            }
            block.instrs() = std::move(folded);
        }
        return verifyNoStackAddressCallArgument(function, slots, error);
    }

private:
    // 折叠之后，栈地址只能出现在「紧邻的使用点」里。唯一会把它交给别人的形状是
    // 「先搬进实参寄存器、紧接着调用 f」：此时 f 若是普通（会做栈检查并可能搬迁
    // 语言栈的）函数，地址就会在 f 的入口变成悬空值。运行时入口都是 cm_*，它们
    // 不做搬迁，所以只允许这一类。
    static bool verifyNoStackAddressCallArgument(MachineFunction& function,
                                                 const std::unordered_map<unsigned, int64_t>& slots,
                                                 std::string& error) {
        using Op = MachineInstr::Opcode;
        std::unordered_set<unsigned> stackAddressRegs;
        for (const auto& block : function.blocks()) {
            const auto& instrs = block.instrs();
            for (size_t i = 0; i < instrs.size(); ++i) {
                const MachineInstr& inst = instrs[i];
                if (inst.opcode() == Op::Alloca) {
                    if (!inst.operands().empty() && inst.operands()[0].isVirtualReg())
                        stackAddressRegs.insert(inst.operands()[0].reg());
                    continue;
                }
                const auto& operands = inst.operands();
                if (inst.opcode() == Op::Copy && operands.size() == 2 &&
                    operands[0].isVirtualReg() && operands[1].isVirtualReg() &&
                    stackAddressRegs.count(operands[1].reg())) {
                    stackAddressRegs.insert(operands[0].reg());
                    continue;
                }
                // 形如 Copy <物理实参寄存器>, <栈地址>：找到紧随其后的调用看目标。
                if (inst.opcode() != Op::Copy || operands.size() != 2) continue;
                if (!operands[0].isPhysicalReg() || !operands[1].isVirtualReg()) continue;
                if (!stackAddressRegs.count(operands[1].reg())) continue;
                const unsigned physical = operands[0].reg();
                for (size_t j = i + 1; j < instrs.size() && j <= i + 4; ++j) {
                    const MachineInstr& next = instrs[j];
                    if (next.opcode() != Op::Call) continue;
                    bool passed = false;
                    const std::string* symbol = nullptr;
                    for (const MachineOperand& op : next.operands()) {
                        if (op.kind() == MachineOperand::Kind::FunctionAddress) symbol = &op.symbol();
                        if (op.isReg() && !op.isDef() && op.reg() == physical) passed = true;
                    }
                    if (!passed || !symbol || symbol->rfind("cm_", 0) == 0) break;
                    error = "寄存器分配前检查: 栈地址不能作为普通函数调用的实参（" + *symbol + "）";
                    return false;
                }
            }
        }
        (void)slots;
        return true;
    }
};

bool verifyMachineCFG(const MachineFunction& function, std::string& error) {
    using Op = MachineInstr::Opcode;
    const auto& blocks = function.blocks();
    std::unordered_map<std::string, size_t> labels;
    for (size_t i = 0; i < blocks.size(); ++i) {
        if (!labels.emplace(blocks[i].name(), i).second) {
            error = "机器 CFG 包含重复标签: " + blocks[i].name();
            return false;
        }
    }
    auto terminal = [](Op opcode) {
        return opcode == Op::Jump || opcode == Op::CondJump || opcode == Op::Switch ||
               opcode == Op::Ret || opcode == Op::Trap;
    };
    std::vector<std::unordered_set<size_t>> incoming(blocks.size());
    for (size_t i = 0; i < blocks.size(); ++i) {
        const auto& block = blocks[i];
        std::unordered_set<size_t> targets;
        for (size_t j = 0; j < block.instrs().size(); ++j) {
            const auto& inst = block.instrs()[j];
            if (terminal(inst.opcode()) != (j + 1 == block.instrs().size())) {
                error = "机器 CFG 的终结指令位置无效: " + block.name();
                return false;
            }
            for (const auto& op : inst.operands()) {
                if (op.kind() != MachineOperand::Kind::BlockAddress) continue;
                auto target = labels.find(op.symbol());
                if (!terminal(inst.opcode()) || target == labels.end()) {
                    error = "机器 CFG 的跳转目标无效: " + op.symbol();
                    return false;
                }
                targets.insert(target->second);
            }
        }
        if (block.instrs().empty() ||
            targets != std::unordered_set<size_t>(block.successors().begin(), block.successors().end())) {
            error = "机器 CFG 的后继与终结指令不一致: " + block.name();
            return false;
        }
        for (size_t target : targets) incoming[target].insert(i);
    }
    for (size_t i = 0; i < blocks.size(); ++i) {
        const auto& predecessors = blocks[i].predecessors();
        if (incoming[i] != std::unordered_set<size_t>(predecessors.begin(), predecessors.end())) {
            error = "机器 CFG 的前驱与后继关系不一致: " + blocks[i].name();
            return false;
        }
    }
    return true;
}

// 分配之后做块内物理拷贝传播。
//
// 二地址化会留下大量 `Copy dst, src`。若 src 在拷贝后已死，且在 dst
// 的最后一次使用前不会被重定义，就可以删掉拷贝，并把后续的 dst 改回 src。
// dst 若在块出口仍活跃，就在终结指令前补回一条拷贝，保证后继看到的寄存器不变。
class PropagatePhysicalCopies : public MachineFunctionPass {
public:
    explicit PropagatePhysicalCopies(bool arm) {
        // 调用会破坏调用方保存寄存器。必须把它们当成隐式定义参与活跃性
        // 和「源寄存器是否被重定义」的判定，否则会把返回寄存器拷贝拖到
        // 调用之后（例如把 x1 的拷贝移到 cm_exc_pending_fast 之后）。
        if (arm) {
            for (unsigned r = 0; r <= 18; ++r) callClobbers_.push_back(aarch64::X + r);
            callClobbers_.push_back(aarch64::X + 30);
            for (unsigned r = 0; r < 8; ++r) callClobbers_.push_back(aarch64::V + r);
            for (unsigned r = 16; r < 32; ++r) callClobbers_.push_back(aarch64::V + r);
        } else {
            callClobbers_.assign(MachineRegisterInfo::kCallClobberedRegisters,
                                 MachineRegisterInfo::kCallClobberedRegisters + 9);
            callClobbers_.insert(callClobbers_.end(),
                                 MachineRegisterInfo::kFloatCallClobberedRegisters,
                                 MachineRegisterInfo::kFloatCallClobberedRegisters + 16);
        }
    }
    const char* name() const override { return "propagate-physical-copies"; }
    bool run(MachineFunction& function, std::string& error) override {
        using Op = MachineInstr::Opcode;
        (void)error;
        const size_t n = function.blocks().size();
        if (n == 0) return true;

        auto eachPhys = [](const MachineInstr& inst, bool defs, auto&& fn) {
            for (const auto& op : inst.operands()) {
                if (op.isPhysicalReg() && op.isDef() == defs) fn(op.reg());
                if (!defs && op.isMemory() &&
                    MachineOperand::isPhysicalRegister(op.memoryBase()))
                    fn(op.memoryBase());
            }
        };
        auto eachDef = [&](const MachineInstr& inst, auto&& fn) {
            eachPhys(inst, true, fn);
            if (inst.opcode() == Op::Call || inst.opcode() == Op::RawMC)
                for (unsigned reg : callClobbers_) fn(reg);
        };

        unsigned maxPhys = 0;
        for (size_t bi = 0; bi < n; ++bi) {
            for (const MachineInstr& inst : function.blocks()[bi].instrs()) {
                eachDef(inst, [&](unsigned reg) {
                    const unsigned slot = reg - MachineOperand::kFirstPhysicalRegister;
                    if (slot > maxPhys) maxPhys = slot;
                });
                eachPhys(inst, false, [&](unsigned reg) {
                    const unsigned slot = reg - MachineOperand::kFirstPhysicalRegister;
                    if (slot > maxPhys) maxPhys = slot;
                });
            }
        }
        const unsigned physCount = maxPhys + 1;
        auto physSlot = [&](unsigned reg) {
            return reg - MachineOperand::kFirstPhysicalRegister;
        };
        std::vector<std::vector<char>> liveIn(n, std::vector<char>(physCount, 0));
        std::vector<std::vector<char>> liveOut(n, std::vector<char>(physCount, 0));
        std::vector<std::vector<char>> blockDef(n, std::vector<char>(physCount, 0));
        std::vector<std::vector<unsigned>> liveInList(n);
        for (size_t bi = 0; bi < n; ++bi) {
            std::vector<char> seenDef(physCount, 0);
            for (const MachineInstr& inst : function.blocks()[bi].instrs()) {
                eachPhys(inst, false, [&](unsigned reg) {
                    const unsigned slot = physSlot(reg);
                    if (slot >= physCount || seenDef[slot] || liveIn[bi][slot]) return;
                    liveIn[bi][slot] = 1;
                    liveInList[bi].push_back(reg);
                });
                eachDef(inst, [&](unsigned reg) {
                    const unsigned slot = physSlot(reg);
                    if (slot >= physCount) return;
                    seenDef[slot] = 1;
                    blockDef[bi][slot] = 1;
                });
            }
        }
        std::vector<std::vector<size_t>> predecessors(n);
        for (size_t bi = 0; bi < n; ++bi)
            for (size_t succ : function.blocks()[bi].successors())
                if (succ < n) predecessors[succ].push_back(bi);
        std::vector<std::vector<unsigned>> pending = liveInList;
        std::deque<size_t> work;
        std::vector<char> queued(n, 0);
        for (size_t bi = n; bi-- > 0;) {
            if (pending[bi].empty()) continue;
            queued[bi] = 1;
            work.push_back(bi);
        }
        std::vector<unsigned> delta;
        while (!work.empty()) {
            const size_t bi = work.front();
            work.pop_front();
            queued[bi] = 0;
            delta.swap(pending[bi]);
            for (size_t pred : predecessors[bi]) {
                for (unsigned reg : delta) {
                    const unsigned slot = physSlot(reg);
                    if (slot >= physCount) continue;
                    liveOut[pred][slot] = 1;
                    if (!blockDef[pred][slot] && !liveIn[pred][slot]) {
                        liveIn[pred][slot] = 1;
                        pending[pred].push_back(reg);
                    }
                }
                if (!queued[pred] && !pending[pred].empty()) {
                    queued[pred] = 1;
                    work.push_back(pred);
                }
            }
            delta.clear();
        }
        auto liveOutHas = [&](size_t bi, unsigned reg) {
            if (!MachineOperand::isPhysicalRegister(reg)) return false;
            const unsigned slot = physSlot(reg);
            return slot < physCount && liveOut[bi][slot];
        };

        for (size_t bi = 0; bi < n; ++bi) {
            auto& instrs = function.blocks()[bi].instrs();
            if (instrs.empty()) continue;

            std::vector<std::vector<char>> liveAfter(instrs.size(), std::vector<char>(physCount, 0));
            std::vector<char> live(physCount, 0);
            std::vector<unsigned> liveList;
            for (unsigned slot = 0; slot < physCount; ++slot) {
                if (!liveOut[bi][slot]) continue;
                live[slot] = 1;
                liveList.push_back(slot);
            }
            std::vector<std::vector<size_t>> useSites(physCount), defSites(physCount);
            for (size_t ii = 0; ii < instrs.size(); ++ii) {
                eachPhys(instrs[ii], false, [&](unsigned reg) {
                    const unsigned slot = physSlot(reg);
                    if (slot < physCount) useSites[slot].push_back(ii);
                });
                eachDef(instrs[ii], [&](unsigned reg) {
                    const unsigned slot = physSlot(reg);
                    if (slot < physCount) defSites[slot].push_back(ii);
                });
            }
            for (size_t ii = instrs.size(); ii-- > 0;) {
                for (unsigned slot : liveList) liveAfter[ii][slot] = 1;
                eachDef(instrs[ii], [&](unsigned reg) {
                    const unsigned slot = physSlot(reg);
                    if (slot < physCount) live[slot] = 0;
                });
                size_t keptLive = 0;
                for (unsigned slot : liveList)
                    if (live[slot]) liveList[keptLive++] = slot;
                liveList.resize(keptLive);
                eachPhys(instrs[ii], false, [&](unsigned reg) {
                    const unsigned slot = physSlot(reg);
                    if (slot >= physCount || live[slot]) return;
                    live[slot] = 1;
                    liveList.push_back(slot);
                });
            }
            auto liveAfterHas = [&](size_t ii, unsigned reg) {
                if (!MachineOperand::isPhysicalRegister(reg)) return false;
                const unsigned slot = physSlot(reg);
                return ii < liveAfter.size() && slot < physCount && liveAfter[ii][slot];
            };

            struct CopyAlias {
                unsigned src = 0;
                unsigned width = 64;
                bool isFloat = false;
                bool isVector = false;
            };
            std::unordered_map<unsigned, CopyAlias> rename;
            auto resolve = [&](unsigned reg) {
                unsigned cur = reg;
                for (int hop = 0; hop < 8; ++hop) {
                    auto found = rename.find(cur);
                    if (found == rename.end() || found->second.src == cur) break;
                    cur = found->second.src;
                }
                return cur;
            };
            auto applyRename = [&](MachineInstr& inst) {
                for (auto& op : inst.operands()) {
                    if (op.isPhysicalReg()) {
                        const unsigned next = resolve(op.reg());
                        if (next != op.reg()) op.setReg(next);
                    } else if (op.isMemory()) {
                        const unsigned next = resolve(op.memoryBase());
                        if (next != op.memoryBase())
                            op = MachineOperand::memory(next, op.memoryDisp());
                    }
                }
            };
            auto invalidate = [&](unsigned reg) {
                rename.erase(reg);
                for (auto it = rename.begin(); it != rename.end();) {
                    if (it->second.src == reg) it = rename.erase(it);
                    else ++it;
                }
            };

            std::vector<MachineInstr> kept;
            kept.reserve(instrs.size() + 4);
            for (size_t ii = 0; ii < instrs.size(); ++ii) {
                const MachineInstr& original = instrs[ii];
                const bool isCopy = original.opcode() == Op::Copy && original.operands().size() == 2 &&
                                    original.operands()[0].isPhysicalReg() &&
                                    original.operands()[1].isPhysicalReg();
                if (isCopy) {
                    const unsigned dst = original.operands()[0].reg();
                    const unsigned src = original.operands()[1].reg();
                    if (dst == src) continue;
                    // 浮点/向量寄存器和通用寄存器之间的复制是类别转换，
                    // 不能把后续通用寄存器使用改成 SIMD 寄存器。
                    auto fpBank = [](unsigned reg) {
                        if (reg >= MachineRegisterInfo::PHYS_XMM0 &&
                            reg < MachineRegisterInfo::PHYS_XMM0 + 16)
                            return true;
                        const unsigned v0 = MachineOperand::kFirstPhysicalRegister + 256 + 32;
                        return reg >= v0 && reg < v0 + 32;
                    };
                    const bool sameBank = fpBank(dst) == fpBank(src);

                    const bool srcKilled = !liveAfterHas(ii, src);
                    size_t lastUse = ii;
                    const bool dstLiveOut = liveOutHas(bi, dst);
                    bool dstLiveLater = dstLiveOut;
                    if (MachineOperand::isPhysicalRegister(dst)) {
                        const unsigned slot = physSlot(dst);
                        if (slot < physCount) {
                            const auto& sites = useSites[slot];
                            auto it = std::upper_bound(sites.begin(), sites.end(), ii);
                            if (it != sites.end()) {
                                lastUse = sites.back();
                                dstLiveLater = true;
                            }
                        }
                    }
                    // 源寄存器在 dst 仍被使用期间若被重定义，就不能把 dst 改回 src。
                    // dst 若活到块外，这段窗口一直延伸到块尾。
                    if (dstLiveOut) lastUse = instrs.size();
                    bool srcRedefined = false;
                    if (srcKilled && dstLiveLater && MachineOperand::isPhysicalRegister(src)) {
                        const size_t scanEnd = dstLiveOut ? instrs.size() : lastUse + 1;
                        const unsigned slot = physSlot(src);
                        if (slot < physCount) {
                            const auto& sites = defSites[slot];
                            auto it = std::upper_bound(sites.begin(), sites.end(), ii);
                            if (it != sites.end() && *it < scanEnd) srcRedefined = true;
                        }
                    }
                    if (sameBank && srcKilled && dstLiveLater && !srcRedefined) {
                        const unsigned home = resolve(src);
                        invalidate(dst);
                        rename[dst] = {home, original.width(), original.operands()[0].isFloat(),
                                       original.operands()[0].isVector()};
                        continue;
                    }
                }

                std::vector<unsigned> originalDefs;
                eachDef(original, [&](unsigned reg) { originalDefs.push_back(reg); });
                // home 若被一条无关指令重定义，先把仍活跃的别名 dst 写回 dst，
                // 再作废别名。否则后继仍按 dst 取数时会读到被覆盖前的旧值。
                std::vector<unsigned> clobberedHomes;
                for (unsigned reg : originalDefs) {
                    if (!rename.count(reg)) clobberedHomes.push_back(reg);
                }
                if (!clobberedHomes.empty()) {
                    std::vector<unsigned> restore;
                    for (const auto& entry : rename) {
                        const unsigned home = resolve(entry.first);
                        bool hit = false;
                        for (unsigned reg : clobberedHomes)
                            if (home == reg || entry.second.src == reg) hit = true;
                        if (!hit) continue;
                        const bool liveLater = liveAfterHas(ii, entry.first) ||
                                               liveOutHas(bi, entry.first);
                        if (liveLater) restore.push_back(entry.first);
                    }
                    for (unsigned dst : restore) {
                        const CopyAlias& alias = rename[dst];
                        const unsigned src = resolve(dst);
                        if (dst == src) continue;
                        MachineInstr copy(Op::Copy, alias.width);
                        copy.addOperand(MachineOperand::reg(dst).setDef()
                                            .setValueWidth(alias.isVector ? 128u : alias.width)
                                            .setFloat(alias.isFloat)
                                            .setVector(alias.isVector));
                        copy.addOperand(MachineOperand::reg(src)
                                            .setValueWidth(alias.isVector ? 128u : alias.width)
                                            .setFloat(alias.isFloat)
                                            .setVector(alias.isVector));
                        kept.push_back(std::move(copy));
                    }
                    for (unsigned reg : clobberedHomes) invalidate(reg);
                }
                MachineInstr inst = original;
                applyRename(inst);
                if (inst.opcode() == Op::Copy && inst.operands().size() == 2 &&
                    inst.operands()[0].isPhysicalReg() && inst.operands()[1].isPhysicalReg() &&
                    inst.operands()[0].reg() == inst.operands()[1].reg())
                    continue;
                kept.push_back(std::move(inst));
            }

            if (!rename.empty() && !kept.empty()) {
                std::vector<MachineInstr> trail;
                std::unordered_set<unsigned> emitted;
                for (const auto& entry : rename) {
                    const unsigned dst = entry.first;
                    const unsigned src = resolve(dst);
                    if (dst == src || !liveOutHas(bi, dst) || !emitted.insert(dst).second)
                        continue;
                    const CopyAlias& alias = rename[dst];
                    MachineInstr copy(Op::Copy, alias.width);
                    MachineOperand destOp = MachineOperand::reg(dst).setDef()
                                                .setValueWidth(alias.isVector ? 128u : alias.width)
                                                .setFloat(alias.isFloat)
                                                .setVector(alias.isVector);
                    MachineOperand srcOp = MachineOperand::reg(src)
                                               .setValueWidth(alias.isVector ? 128u : alias.width)
                                               .setFloat(alias.isFloat)
                                               .setVector(alias.isVector);
                    copy.addOperand(destOp);
                    copy.addOperand(srcOp);
                    trail.push_back(std::move(copy));
                }
                if (!trail.empty()) {
                    const bool hasTerm = kept.back().opcode() == Op::Jump ||
                                         kept.back().opcode() == Op::CondJump ||
                                         kept.back().opcode() == Op::Switch ||
                                         kept.back().opcode() == Op::Ret ||
                                         kept.back().opcode() == Op::Trap;
                    if (hasTerm) {
                        MachineInstr term = std::move(kept.back());
                        kept.pop_back();
                        for (auto& copy : trail) kept.push_back(std::move(copy));
                        kept.push_back(std::move(term));
                    } else {
                        for (auto& copy : trail) kept.push_back(std::move(copy));
                    }
                }
            }
            instrs = std::move(kept);
        }
        return true;
    }

private:
    std::vector<unsigned> callClobbers_;
};

// 帧布局之后，把「lea dst, [base+disp]；随后只拿 dst 做访存」收成
// [base+disp]。地址运算还要留给指针更新时，lea 本身保留。
class FoldLeaAddresses : public MachineFunctionPass {
public:
    const char* name() const override { return "fold-lea-addresses"; }
    bool run(MachineFunction& function, std::string& error) override {
        using Op = MachineInstr::Opcode;
        (void)error;
        for (auto& block : function.blocks()) {
            std::unordered_map<unsigned, std::pair<unsigned, int32_t>> known;
            auto kill = [&](unsigned reg) {
                known.erase(reg);
                for (auto it = known.begin(); it != known.end();) {
                    if (it->second.first == reg) it = known.erase(it);
                    else ++it;
                }
            };
            for (auto& inst : block.instrs()) {
                if (inst.opcode() == Op::Call || inst.opcode() == Op::RawMC) known.clear();
                if ((inst.opcode() == Op::Load || inst.opcode() == Op::Store) &&
                    inst.operands().size() == 2) {
                    MachineOperand& addr = inst.operands()[1];
                    if (addr.isPhysicalReg()) {
                        auto found = known.find(addr.reg());
                        if (found != known.end())
                            addr = MachineOperand::memory(found->second.first, found->second.second);
                    }
                }
                for (const auto& op : inst.operands()) {
                    if (op.isPhysicalReg() && op.isDef()) kill(op.reg());
                }
                if (inst.opcode() == Op::LEA && inst.operands().size() == 3 &&
                    inst.operands()[0].isPhysicalReg() && inst.operands()[1].isPhysicalReg() &&
                    inst.operands()[2].kind() == MachineOperand::Kind::Immediate) {
                    const unsigned dest = inst.operands()[0].reg();
                    const unsigned base = inst.operands()[1].reg();
                    const int64_t disp = inst.operands()[2].imm();
                    // dest 与 base 同寄存器时，lea 已经改写了 base。
                    // 再记成 [base+disp] 会把位移加第二次。
                    if (dest != base && disp >= INT32_MIN && disp <= INT32_MAX) {
                        known[dest] = {base, static_cast<int32_t>(disp)};
                    }
                }
            }
        }

        for (auto& block : function.blocks()) {
            auto& instrs = block.instrs();
            std::vector<char> dead(instrs.size(), 0);
            for (size_t i = 0; i < instrs.size(); ++i) {
                if (instrs[i].opcode() != Op::LEA || instrs[i].operands().empty() ||
                    !instrs[i].operands()[0].isPhysicalReg())
                    continue;
                const unsigned dest = instrs[i].operands()[0].reg();
                bool used = false;
                bool redefined = false;
                for (size_t j = i + 1; j < instrs.size(); ++j) {
                    for (const auto& op : instrs[j].operands()) {
                        if (op.isPhysicalReg() && op.reg() == dest && !op.isDef()) used = true;
                        if (op.isMemory() && op.memoryBase() == dest) used = true;
                    }
                    if (used) break;
                    for (const auto& op : instrs[j].operands()) {
                        if (op.isPhysicalReg() && op.reg() == dest && op.isDef()) {
                            redefined = true;
                            break;
                        }
                    }
                    if (redefined) break;
                }
                if (!used && redefined) dead[i] = 1;
            }
            std::vector<MachineInstr> kept;
            kept.reserve(instrs.size());
            for (size_t i = 0; i < instrs.size(); ++i) {
                if (!dead[i]) kept.push_back(std::move(instrs[i]));
            }
            instrs = std::move(kept);
        }
        return true;
    }
};

// 分配前把 `lea dst, [base+disp]` 且 dst 只作访存地址的用法收成 [base+disp]。
// 这样四路向量装载不必各自占一个地址寄存器，归纳变量也能留在寄存器里。
class FoldVirtualLeaAddresses : public MachineFunctionPass {
public:
    const char* name() const override { return "fold-virtual-lea-addresses"; }
    bool run(MachineFunction& function, std::string& error) override {
        using Op = MachineInstr::Opcode;
        (void)error;
        for (auto& block : function.blocks()) {
            std::unordered_map<unsigned, std::pair<unsigned, int32_t>> known;
            auto kill = [&](unsigned reg) {
                known.erase(reg);
                for (auto it = known.begin(); it != known.end();) {
                    if (it->second.first == reg) it = known.erase(it);
                    else ++it;
                }
            };
            for (auto& inst : block.instrs()) {
                if (inst.opcode() == Op::Call || inst.opcode() == Op::RawMC) known.clear();
                if ((inst.opcode() == Op::Load || inst.opcode() == Op::Store) &&
                    inst.operands().size() == 2) {
                    MachineOperand& addr = inst.operands()[1];
                    if (addr.isVirtualReg()) {
                        auto found = known.find(addr.reg());
                        if (found != known.end())
                            addr = MachineOperand::memory(found->second.first, found->second.second);
                    }
                }
                for (const auto& op : inst.operands()) {
                    if (op.isVirtualReg() && op.isDef()) kill(op.reg());
                }
                if (inst.opcode() == Op::LEA && inst.operands().size() == 3 &&
                    inst.operands()[0].isVirtualReg() && inst.operands()[1].isVirtualReg() &&
                    inst.operands()[2].kind() == MachineOperand::Kind::Immediate) {
                    const unsigned dest = inst.operands()[0].reg();
                    const unsigned base = inst.operands()[1].reg();
                    const int64_t disp = inst.operands()[2].imm();
                    if (dest != base && disp >= INT32_MIN && disp <= INT32_MAX)
                        known[dest] = {base, static_cast<int32_t>(disp)};
                }
            }
        }

        std::unordered_set<unsigned> used;
        for (const auto& block : function.blocks()) {
            for (const auto& inst : block.instrs()) {
                for (const auto& op : inst.operands()) {
                    if (op.isVirtualReg() && !op.isDef()) used.insert(op.reg());
                    if (op.isMemory() && MachineOperand::isVirtualRegister(op.memoryBase()))
                        used.insert(op.memoryBase());
                }
            }
        }
        for (auto& block : function.blocks()) {
            std::vector<MachineInstr> kept;
            kept.reserve(block.instrs().size());
            for (auto& inst : block.instrs()) {
                if (inst.opcode() == Op::LEA && !inst.operands().empty() &&
                    inst.operands()[0].isVirtualReg() &&
                    !used.count(inst.operands()[0].reg()))
                    continue;
                kept.push_back(std::move(inst));
            }
            block.instrs() = std::move(kept);
        }
        return true;
    }
};

// Check the representation before handing it to a stage that cannot
// resolve virtual registers or choose stack addresses.
class CheckMachineOperands : public MachineFunctionPass {
public:
    explicit CheckMachineOperands(bool afterFrame) : afterFrame_(afterFrame) {}
    const char* name() const override {
        return afterFrame_ ? "verify-frame-layout" : "verify-register-allocation";
    }
    bool run(MachineFunction& function, std::string& error) override {
        for (const auto& block : function.blocks()) {
            for (const auto& inst : block.instrs()) {
                const auto& operands = inst.operands();
                for (size_t i = 0; i < operands.size(); ++i) {
                    const auto& op = operands[i];
                    if ((op.kind() == MachineOperand::Kind::Invalid &&
                         (inst.opcode() != MachineInstr::Opcode::Call || i != 0)) ||
                        (op.isMemory() && !MachineOperand::isPhysicalRegister(op.memoryBase()))) {
                        error = std::string(name()) + ": " + block.name() +
                                " 包含无效的机器操作数";
                        return false;
                    }
                    if (op.isVirtualReg() ||
                        (afterFrame_ && (op.isFrameIndex() || op.isOutgoingArg()))) {
                        error = std::string(name()) + ": " + block.name() +
                                " 包含未解析的机器操作数";
                        return false;
                    }
                }
            }
        }
        return true;
    }
private:
    bool afterFrame_;
};

void markBranchOnlyCompares(MachineFunction& function) {
    using Op = MachineInstr::Opcode;
    std::unordered_map<unsigned, unsigned> uses;
    for (const auto& block : function.blocks())
        for (const auto& inst : block.instrs())
            for (const auto& operand : inst.operands())
                if (operand.isVirtualReg() && !operand.isDef()) ++uses[operand.reg()];

    for (auto& block : function.blocks()) {
        auto& instructions = block.instrs();
        for (size_t i = 0; i < instructions.size(); ++i) {
            auto& compare = instructions[i];
            if (compare.opcode() != Op::ICmp || compare.operands().empty()) continue;
            const auto& result = compare.operands().front();
            if (!result.isVirtualReg() || uses[result.reg()] != 1) continue;
            for (size_t j = i + 1; j < instructions.size(); ++j) {
                const auto& next = instructions[j];
                const auto op = next.opcode();
                const bool flagSafe = op == Op::Copy || op == Op::Load ||
                                      op == Op::Store || op == Op::LEA;
                if (flagSafe) {
                    if (!next.operands().empty() && next.operands().front().isDef() &&
                        next.operands().front().isVirtualReg() &&
                        next.operands().front().reg() == result.reg())
                        break;
                    continue;
                }
                if (op == Op::CondJump && !next.operands().empty() &&
                    next.operands().front().isVirtualReg() &&
                    next.operands().front().reg() == result.reg())
                    compare.setBranchOnlyCompare();
                break;
            }
        }
    }
}

} // namespace

bool CodeGenPassPipeline::run(cminus::ir::Module& irModule,
                              std::vector<MachineFunction>& machineFunctions,
                              std::string& error) {
    machineFunctions.clear();
    for (const auto& irFunction : irModule.functions()) {
        if (irFunction->isDeclaration()) continue;
        MachineFunction function(irFunction->name());
        if (!run(*irFunction, function, error)) return false;
        machineFunctions.push_back(std::move(function));
    }
    return true;
}

bool CodeGenPassPipeline::run(cminus::ir::Function& irFunction,
                              MachineFunction& function, std::string& error) {
    {
        PhaseTiming::Scope translate("ir-translate");
        {
            sd::SelectionDAG dag;
            sd::SelectionDAGBuilder dagBuilder;
            if (arm_) dagBuilder.setIntegerReturns(aarch64::X, aarch64::X + 1);
            dagBuilder.setDeepOptimize(deepOptimize_);
            IRTranslator translator;
            if (!dagBuilder.build(irFunction, dag, error) ||
                !translator.translate(dag, function, error)) return false;
        }
        if (!verifyMachineCFG(function, error)) return false;
        markBranchOnlyCompares(function);
    }
    // 帧布局需要知道 Windows ARM64；后续指令选择也要用它生成 .xdata。
    // 寄存器分配也要看到 fastContext/asyncEntry，才能把 POSIX 取消检查当成非 clobber 调用。
    function.setWindowsArm64(windowsArm64_);
    function.setFastContext(armFastContext_);
    function.setAsyncEntry(armAsyncEntry_);
    PassManager passManager;
    attachDumpObserver(passManager);

    // 顺序与 LLVM 一致：
    //   机器 IR 翻译及 Phi 消除 -> 调用 ABI 降级 -> 寄存器分配 -> 帧布局
    //
    // 调用降级必须在分配之前：分配器要看到实参/返回值的固定寄存器位置
    // 和调用破坏集合，否则跨调用值和实参搬移都只能靠事后猜测。
    // 帧布局要等分配完，才知道用到哪些被调用者保存寄存器、有多少栈槽，
    // 以及出参区要预留多少字节。
    X86CallLowering callLowering(windowsX64_);
    X86TwoAddressLowering twoAddressLowering;
    CombineShiftAdd combineShiftAdd;
    AllocaAddressFold allocaFold;
    RAGreedy registerAllocation;
    X86FrameLowering frameLowering;
    BlockLayout blockLayout;
    FoldLeaAddresses foldLea;
    PropagatePhysicalCopies propagateCopies(arm_);
    CheckMachineOperands checkAllocation(false);
    CheckMachineOperands checkFrame(true);
    aarch64::CallLowering armCalls(darwin_, armFastContext_);
    aarch64::RegisterAllocation armRegisters(armFastContext_);
    aarch64::FrameLowering armFrames;
    if (arm_) passManager.addMachineFunctionPass(&armCalls);
    else {
        passManager.addMachineFunctionPass(&callLowering);
        passManager.addMachineFunctionPass(&combineShiftAdd);
        passManager.addMachineFunctionPass(&twoAddressLowering);
    }
    // 必须在寄存器分配之前：分配器要看到的是「栈地址只有一条指令的活跃区间」，
    // 否则它会把栈地址放进被调用者保存寄存器或溢出槽，跨调用存活。
    passManager.addMachineFunctionPass(&allocaFold);
    FoldVirtualLeaAddresses foldVirtualLea;
    if (!arm_) passManager.addMachineFunctionPass(&foldVirtualLea);
    // 先按 fallthrough 排块，线性扫描才不会把快路径返回值算成跨越冷异常调用。
    passManager.addMachineFunctionPass(&blockLayout);
    if (arm_) passManager.addMachineFunctionPass(&armRegisters);
    else passManager.addMachineFunctionPass(&registerAllocation);
    passManager.addMachineFunctionPass(&checkAllocation);
    // AArch64 指令选择在若干指令里直接写固定临时寄存器（x0/x9-x11/x16/x17
    // 等），这些写不在 Machine IR 的物理定义里。物理拷贝传播据此判断源寄存器
    // 是否仍有效时会跨过这些隐式写，故 ARM 上暂不运行该优化，优先保证正确性。
    if (!arm_) passManager.addMachineFunctionPass(&propagateCopies);
    if (arm_) passManager.addMachineFunctionPass(&armFrames);
    else passManager.addMachineFunctionPass(&frameLowering);
    passManager.addMachineFunctionPass(&foldLea);
    passManager.addMachineFunctionPass(&checkFrame);
    // 帧布局之后、指令选择之前：按 fallthrough 重排块，消冗余 jmp。
    passManager.addMachineFunctionPass(&blockLayout);
    if (!passManager.runOnMachineFunction(function, error)) {
        error = "函数 " + function.name() + ": " + error;
        return false;
    }

    return true;
}

} // namespace backend

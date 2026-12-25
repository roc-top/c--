#include "DefaultOptimize.h"
#include "ArrayLoop.h"
#include "Vectorize.h"

#include "DeepOptimize.h"
#include "O2Optimize.h"
#include "../../ir/Instruction.h"
#include "../../ir/Module.h"
#include "../../ir/Type.h"
#include "../../ir/Value.h"

#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace backend {
namespace {

using cminus::ir::BasicBlock;
using cminus::ir::ConstantInt;
using cminus::ir::Function;
using cminus::ir::IPred;
using cminus::ir::Instruction;
using cminus::ir::Module;
using cminus::ir::Opcode;
using cminus::ir::Type;
using cminus::ir::Value;
using cminus::ir::rebuildCFG;

void eraseInst(BasicBlock* bb, Instruction* inst) {
    if (!bb || !inst) return;
    inst->dropAllReferences();
    bb->erase(inst);
}

Instruction* terminatorOf(BasicBlock* bb) {
    if (!bb || bb->instructions().empty()) return nullptr;
    Instruction* last = bb->instructions().back();
    return cminus::ir::isTerminator(last->opcode()) ? last : nullptr;
}

unsigned edgeCount(BasicBlock* pred, BasicBlock* succ) {
    Instruction* term = terminatorOf(pred);
    if (!term) return 0;
    unsigned n = 0;
    for (BasicBlock* s : term->successors())
        if (s == succ) ++n;
    return n;
}

void incomingEdges(BasicBlock* bb, std::vector<BasicBlock*>& out) {
    out.clear();
    for (BasicBlock* pred : bb->predecessors()) {
        const unsigned n = edgeCount(pred, bb);
        for (unsigned i = 0; i < n; ++i) out.push_back(pred);
    }
}

bool isPromotableType(Type* ty) {
    return ty && (ty->isInt() || ty->isFloat());
}

struct AllocaUses {
    bool escaped = false;
    bool typeMismatch = false;
};

void indexAllocaUses(Function& fn, std::unordered_map<Instruction*, AllocaUses>& uses) {
    uses.clear();
    for (BasicBlock* bb : fn.blocks()) {
        for (Instruction* inst : bb->instructions()) {
            if (inst->opcode() != Opcode::Alloca) continue;
            uses[inst] = AllocaUses();
        }
    }
    for (BasicBlock* bb : fn.blocks()) {
        for (Instruction* inst : bb->instructions()) {
            for (unsigned i = 0; i < inst->numOperands(); ++i) {
                Value* operand = inst->operand(i);
                if (!operand || !operand->isInstruction()) continue;
                auto* alloca = static_cast<Instruction*>(operand);
                if (alloca->opcode() != Opcode::Alloca) continue;
                auto found = uses.find(alloca);
                if (found == uses.end()) continue;
                Type* elem = alloca->sourceElementType();
                if (inst->opcode() == Opcode::Load && i == 0) {
                    if (!elem || !inst->type() || inst->type()->key() != elem->key())
                        found->second.typeMismatch = true;
                    continue;
                }
                if (inst->opcode() == Opcode::Store && i == 1) {
                    if (!elem || !inst->operand(0) || !inst->operand(0)->type() ||
                        inst->operand(0)->type()->key() != elem->key())
                        found->second.typeMismatch = true;
                    continue;
                }
                found->second.escaped = true;
            }
        }
    }
}

bool canPromote(Instruction* alloca, const AllocaUses& info) {
    if (!alloca || alloca->opcode() != Opcode::Alloca) return false;
    if (alloca->imm() != 1) return false;
    if (!isPromotableType(alloca->sourceElementType())) return false;
    return !info.escaped && !info.typeMismatch;
}

struct DomTree {
    std::unordered_map<BasicBlock*, BasicBlock*> idom;
    std::unordered_map<BasicBlock*, unsigned> rpoIndex;
    std::unordered_map<BasicBlock*, std::vector<BasicBlock*>> children;
    std::unordered_map<BasicBlock*, unsigned> tin;
    std::unordered_map<BasicBlock*, unsigned> tout;
    std::vector<BasicBlock*> rpo;
};

void dfsPost(BasicBlock* entry, std::unordered_set<BasicBlock*>& seen,
             std::vector<BasicBlock*>& post) {
    if (!entry || !seen.insert(entry).second) return;
    struct Frame {
        BasicBlock* bb = nullptr;
        size_t next = 0;
    };
    std::vector<Frame> stack;
    stack.push_back({entry, 0});
    while (!stack.empty()) {
        Frame& frame = stack.back();
        Instruction* term = terminatorOf(frame.bb);
        BasicBlock* succ = nullptr;
        if (term) {
            const auto& succs = term->successors();
            while (frame.next < succs.size()) {
                BasicBlock* candidate = succs[frame.next++];
                if (candidate && seen.insert(candidate).second) {
                    succ = candidate;
                    break;
                }
            }
        }
        if (succ) {
            stack.push_back({succ, 0});
            continue;
        }
        post.push_back(frame.bb);
        stack.pop_back();
    }
}

bool buildDomTree(Function& fn, DomTree& tree) {
    tree = DomTree();
    BasicBlock* entry = fn.entry();
    if (!entry) return false;
    const auto& blocks = fn.blocks();
    const unsigned n = static_cast<unsigned>(blocks.size());
    std::unordered_map<BasicBlock*, unsigned> index;
    index.reserve(n * 2);
    for (unsigned i = 0; i < n; ++i) index[blocks[i]] = i;
    std::unordered_set<BasicBlock*> seen;
    std::vector<BasicBlock*> post;
    dfsPost(entry, seen, post);
    tree.rpo.assign(post.rbegin(), post.rend());
    std::vector<unsigned> rpoIndex(n, ~0u);
    std::vector<int> idom(n, -1);
    for (unsigned i = 0; i < tree.rpo.size(); ++i) {
        auto found = index.find(tree.rpo[i]);
        if (found == index.end()) continue;
        rpoIndex[found->second] = i;
        tree.rpoIndex[tree.rpo[i]] = i;
    }
    auto entryFound = index.find(entry);
    if (entryFound == index.end()) return false;
    idom[entryFound->second] = static_cast<int>(entryFound->second);
    tree.idom[entry] = entry;
    bool changed = true;
    while (changed) {
        changed = false;
        for (BasicBlock* bb : tree.rpo) {
            if (bb == entry) continue;
            auto bbFound = index.find(bb);
            if (bbFound == index.end()) continue;
            int newIdom = -1;
            for (BasicBlock* pred : bb->predecessors()) {
                // No later predecessor can raise the common dominator above entry.
                if (newIdom == static_cast<int>(entryFound->second)) break;
                auto predFound = index.find(pred);
                if (predFound == index.end()) continue;
                const unsigned predIndex = predFound->second;
                if (rpoIndex[predIndex] == ~0u || idom[predIndex] < 0) continue;
                if (newIdom < 0) {
                    newIdom = static_cast<int>(predIndex);
                    continue;
                }
                unsigned a = predIndex;
                unsigned b = static_cast<unsigned>(newIdom);
                while (a != b) {
                    while (rpoIndex[a] > rpoIndex[b]) {
                        if (idom[a] < 0) break;
                        a = static_cast<unsigned>(idom[a]);
                    }
                    while (rpoIndex[b] > rpoIndex[a]) {
                        if (idom[b] < 0) break;
                        b = static_cast<unsigned>(idom[b]);
                    }
                    if (idom[a] < 0 || idom[b] < 0) break;
                }
                newIdom = static_cast<int>(a);
            }
            if (newIdom >= 0 && idom[bbFound->second] != newIdom) {
                idom[bbFound->second] = newIdom;
                tree.idom[bb] = blocks[static_cast<unsigned>(newIdom)];
                changed = true;
            }
        }
    }
    for (BasicBlock* bb : tree.rpo) {
        if (bb == entry) continue;
        BasicBlock* parent = tree.idom[bb];
        if (parent && parent != bb) tree.children[parent].push_back(bb);
    }
    unsigned time = 0;
    struct Frame {
        BasicBlock* bb = nullptr;
        size_t child = 0;
    };
    std::vector<Frame> stack;
    tree.tin[entry] = time++;
    stack.push_back({entry, 0});
    while (!stack.empty()) {
        Frame& frame = stack.back();
        const auto& kids = tree.children[frame.bb];
        if (frame.child < kids.size()) {
            BasicBlock* child = kids[frame.child++];
            tree.tin[child] = time++;
            stack.push_back({child, 0});
            continue;
        }
        tree.tout[frame.bb] = time++;
        stack.pop_back();
    }
    return tree.idom.count(entry) != 0;
}

BasicBlock* idomOf(const DomTree& tree, BasicBlock* bb) {
    auto it = tree.idom.find(bb);
    return it == tree.idom.end() ? nullptr : it->second;
}

bool dominates(const DomTree& tree, BasicBlock* a, BasicBlock* b) {
    if (!a || !b) return false;
    auto aIn = tree.tin.find(a);
    auto bIn = tree.tin.find(b);
    auto aOut = tree.tout.find(a);
    auto bOut = tree.tout.find(b);
    if (aIn == tree.tin.end() || bIn == tree.tin.end() ||
        aOut == tree.tout.end() || bOut == tree.tout.end())
        return false;
    return aIn->second <= bIn->second && bOut->second <= aOut->second;
}

void dominanceFrontiers(Function& fn, const DomTree& tree,
                        std::unordered_map<BasicBlock*, std::unordered_set<BasicBlock*>>& df) {
    df.clear();
    for (BasicBlock* bb : fn.blocks()) {
        if (bb->predecessors().size() < 2 || !tree.idom.count(bb)) continue;
        for (BasicBlock* pred : bb->predecessors()) {
            if (!tree.idom.count(pred)) continue;
            BasicBlock* runner = pred;
            while (runner && runner != idomOf(tree, bb)) {
                // A previously visited runner already covered all its ancestors.
                if (!df[runner].insert(bb).second) break;
                BasicBlock* next = idomOf(tree, runner);
                if (!next || next == runner) break;
                runner = next;
            }
        }
    }
}

Instruction* makePhi(Module& module, Function& fn, BasicBlock* bb, Type* ty,
                     const std::vector<BasicBlock*>& edges) {
    auto* phi = new Instruction(Opcode::Phi, ty, static_cast<unsigned>(edges.size()));
    phi->attachSide(&fn.sideTable());
    Value* undef = module.context().getUndef(ty);
    for (unsigned i = 0; i < edges.size(); ++i) {
        phi->setOperand(i, undef);
        phi->addIncoming(edges[i]);
    }
    if (bb->instructions().empty()) bb->append(phi);
    else bb->insertBefore(bb->instructions().front(), phi);
    return phi;
}

bool promoteFunction(Module& module, Function& fn) {
    std::unordered_map<Instruction*, AllocaUses> allocaUses;
    indexAllocaUses(fn, allocaUses);
    std::vector<Instruction*> allocas;
    for (BasicBlock* bb : fn.blocks()) {
        for (Instruction* inst : bb->instructions()) {
            auto found = allocaUses.find(inst);
            if (found != allocaUses.end() && canPromote(inst, found->second))
                allocas.push_back(inst);
        }
    }
    if (allocas.empty()) return false;

    rebuildCFG(fn);
    DomTree tree;
    if (!buildDomTree(fn, tree)) return false;

    std::unordered_map<BasicBlock*, std::unordered_set<BasicBlock*>> df;
    dominanceFrontiers(fn, tree, df);

    std::unordered_map<Instruction*, std::unordered_map<BasicBlock*, Instruction*>> phis;
    std::unordered_map<Instruction*, std::unordered_set<BasicBlock*>> defBlocksOf;
    std::unordered_map<Instruction*, std::vector<BasicBlock*>> upwardUses;
    std::unordered_set<Instruction*> allocaSet(allocas.begin(), allocas.end());
    for (BasicBlock* bb : tree.rpo) {
        for (Instruction* inst : bb->instructions()) {
            const bool store = inst->opcode() == Opcode::Store;
            if (!store && inst->opcode() != Opcode::Load) continue;
            auto* slot = dynamic_cast<Instruction*>(inst->operand(store ? 1 : 0));
            if (!slot || !allocaSet.count(slot)) continue;
            auto& defs = defBlocksOf[slot];
            if (store) defs.insert(bb);
            else if (!defs.count(bb)) upwardUses[slot].push_back(bb);
        }
    }
    std::unordered_map<BasicBlock*, std::vector<std::pair<Instruction*, Instruction*>>> phisIn;
    for (Instruction* alloca : allocas) {
        std::unordered_set<BasicBlock*>& defBlocks = defBlocksOf[alloca];
        // Pruned SSA: only a read before the first store needs the incoming
        // value. Stop propagation at definitions, including loop backedges.
        // In particular, common unwind exits rarely need any local values.
        if (defBlocks.empty()) continue;
        std::unordered_set<BasicBlock*> liveIn;
        auto& pending = upwardUses[alloca];
        while (!pending.empty()) {
            BasicBlock* bb = pending.back();
            pending.pop_back();
            if (!liveIn.insert(bb).second) continue;
            for (BasicBlock* pred : bb->predecessors()) {
                if (!defBlocks.count(pred) && tree.rpoIndex.count(pred))
                    pending.push_back(pred);
            }
        }
        if (liveIn.empty()) continue;
        std::vector<BasicBlock*> work(defBlocks.begin(), defBlocks.end());
        std::unordered_set<BasicBlock*> placed;
        for (size_t i = 0; i < work.size(); ++i) {
            BasicBlock* bb = work[i];
            for (BasicBlock* frontier : df[bb]) {
                if (!liveIn.count(frontier) || !placed.insert(frontier).second) continue;
                if (!tree.rpoIndex.count(frontier)) continue;
                std::vector<BasicBlock*> edges;
                incomingEdges(frontier, edges);
                if (edges.empty()) continue;
                Instruction* phi = makePhi(module, fn, frontier, alloca->sourceElementType(), edges);
                phis[alloca][frontier] = phi;
                phisIn[frontier].push_back({alloca, phi});
                work.push_back(frontier);
            }
        }
    }

    std::unordered_map<Instruction*, std::vector<Value*>> stacks;
    for (Instruction* alloca : allocas)
        stacks[alloca].push_back(module.context().getUndef(alloca->sourceElementType()));

    std::vector<Instruction*> deadLoads;
    std::vector<std::pair<BasicBlock*, Instruction*>> deadStores;

    struct Rename {
        Module& module;
        Function& fn;
        DomTree& tree;
        std::vector<Instruction*>& allocas;
        std::unordered_map<Instruction*, std::unordered_map<BasicBlock*, Instruction*>>& phis;
        std::unordered_map<BasicBlock*, std::vector<std::pair<Instruction*, Instruction*>>>& phisIn;
        std::unordered_map<Instruction*, std::vector<Value*>>& stacks;
        std::vector<Instruction*>& deadLoads;
        std::vector<std::pair<BasicBlock*, Instruction*>>& deadStores;
        std::unordered_set<BasicBlock*> seen;

        void enter(BasicBlock* bb, std::unordered_map<Instruction*, unsigned>& pushed) {
            auto pit = phisIn.find(bb);
            if (pit != phisIn.end()) {
                for (const auto& item : pit->second) {
                    stacks[item.first].push_back(item.second);
                    ++pushed[item.first];
                }
            }

            std::vector<Instruction*> insts = bb->instructions();
            for (Instruction* inst : insts) {
                if (inst->opcode() == Opcode::Load && inst->numOperands() >= 1) {
                    auto* alloca = dynamic_cast<Instruction*>(inst->operand(0));
                    if (!alloca || !stacks.count(alloca)) continue;
                    Value* cur = stacks[alloca].back();
                    inst->replaceAllUsesWith(cur);
                    deadLoads.push_back(inst);
                    continue;
                }
                if (inst->opcode() == Opcode::Store && inst->numOperands() >= 2) {
                    auto* alloca = dynamic_cast<Instruction*>(inst->operand(1));
                    if (!alloca || !stacks.count(alloca)) continue;
                    stacks[alloca].push_back(inst->operand(0));
                    ++pushed[alloca];
                    deadStores.push_back({bb, inst});
                }
            }

            Instruction* term = terminatorOf(bb);
            if (term) {
                for (BasicBlock* succ : term->successors()) {
                    auto sit = phisIn.find(succ);
                    if (sit == phisIn.end()) continue;
                    for (const auto& item : sit->second) {
                        Instruction* phi = item.second;
                        Value* cur = stacks[item.first].back();
                        const auto& incoming = phi->incomingBlocks();
                        for (unsigned i = 0; i < incoming.size(); ++i) {
                            if (incoming[i] == bb) phi->setOperand(i, cur);
                        }
                    }
                }
            }
        }

        void leave(const std::unordered_map<Instruction*, unsigned>& pushed) {
            for (const auto& item : pushed) {
                unsigned n = item.second;
                while (n--) stacks[item.first].pop_back();
            }
        }

        void walk(BasicBlock* entry) {
            if (!entry) return;
            struct Frame {
                BasicBlock* bb = nullptr;
                size_t child = 0;
                std::unordered_map<Instruction*, unsigned> pushed;
            };
            std::vector<Frame> stack;
            if (!seen.insert(entry).second) return;
            stack.push_back(Frame{entry, 0, {}});
            enter(entry, stack.back().pushed);
            while (!stack.empty()) {
                Frame& frame = stack.back();
                const auto& children = tree.children[frame.bb];
                if (frame.child < children.size()) {
                    BasicBlock* child = children[frame.child++];
                    if (!child || !seen.insert(child).second) continue;
                    stack.push_back(Frame{child, 0, {}});
                    enter(child, stack.back().pushed);
                    continue;
                }
                leave(frame.pushed);
                stack.pop_back();
            }
        }
    };

    Rename rename{module, fn, tree, allocas, phis, phisIn, stacks, deadLoads, deadStores};
    rename.walk(fn.entry());

    for (Instruction* load : deadLoads) {
        if (load && load->parent()) eraseInst(load->parent(), load);
    }
    for (const auto& item : deadStores) eraseInst(item.first, item.second);
    for (Instruction* alloca : allocas) {
        if (!alloca || !alloca->useEmpty()) continue;
        if (alloca->parent()) eraseInst(alloca->parent(), alloca);
    }
    return true;
}

bool promoteModule(Module& module) {
    bool changed = false;
    for (const auto& fn : module.functions()) {
        if (fn->isDeclaration()) continue;
        if (promoteFunction(module, *fn)) changed = true;
    }
    return changed;
}

ConstantInt* asConstInt(Value* v) { return dynamic_cast<ConstantInt*>(v); }

uint64_t maskOf(Type* ty) {
    if (!ty || !ty->isInt()) return ~uint64_t{0};
    const unsigned bits = ty->bits();
    return bits >= 64 ? ~uint64_t{0} : ((uint64_t{1} << bits) - 1);
}

Value* foldIdentity(Module& module, Instruction* inst) {
    if (!inst || !cminus::ir::isBinaryOp(inst->opcode()) || inst->numOperands() < 2)
        return nullptr;
    Value* lhs = inst->operand(0);
    Value* rhs = inst->operand(1);
    Type* ty = inst->type();
    if (!ty || !ty->isInt()) return nullptr;
    auto* cl = asConstInt(lhs);
    auto* cr = asConstInt(rhs);
    const uint64_t mask = maskOf(ty);
    const Opcode op = inst->opcode();
    if (cr) {
        const uint64_t c = cr->value() & mask;
        if (c == 0 && (op == Opcode::Add || op == Opcode::Sub || op == Opcode::Or ||
                       op == Opcode::Xor || op == Opcode::Shl || op == Opcode::LShr ||
                       op == Opcode::AShr))
            return lhs;
        if (c == 0 && (op == Opcode::Mul || op == Opcode::And))
            return module.context().getInt(ty, 0);
        if (c == 1 && op == Opcode::Mul) return lhs;
        if (c == mask && op == Opcode::And) return lhs;
        if (c == mask && op == Opcode::Or) return cr;
    }
    if (cl) {
        const uint64_t c = cl->value() & mask;
        if (c == 0 && (op == Opcode::Add || op == Opcode::Or || op == Opcode::Xor))
            return rhs;
        if (c == 0 && (op == Opcode::Mul || op == Opcode::And))
            return module.context().getInt(ty, 0);
        if (c == 1 && op == Opcode::Mul) return rhs;
        if (c == mask && op == Opcode::And) return rhs;
        if (c == mask && op == Opcode::Or) return cl;
    }
    if (lhs == rhs) {
        if (op == Opcode::And || op == Opcode::Or) return lhs;
        if (op == Opcode::Xor || op == Opcode::Sub) return module.context().getInt(ty, 0);
    }
    return nullptr;
}

Value* foldICmp(Module& module, Instruction* inst) {
    if (!inst || inst->opcode() != Opcode::ICmp || inst->numOperands() < 2) return nullptr;
    Type* ty = inst->type();
    if (!ty || !ty->isInt()) return nullptr;
    Value* lhs = inst->operand(0);
    Value* rhs = inst->operand(1);
    auto* cl = asConstInt(lhs);
    auto* cr = asConstInt(rhs);
    if (cl && cr && lhs->type() && lhs->type()->isInt()) {
        const unsigned bits = lhs->type()->bits();
        const uint64_t mask = bits >= 64 ? ~uint64_t{0} : ((uint64_t{1} << bits) - 1);
        const uint64_t a = cl->value() & mask;
        const uint64_t b = cr->value() & mask;
        const int64_t sa = cl->signedValue();
        const int64_t sb = cr->signedValue();
        bool result = false;
        switch (inst->ipred()) {
            case IPred::EQ: result = a == b; break;
            case IPred::NE: result = a != b; break;
            case IPred::UGT: result = a > b; break;
            case IPred::UGE: result = a >= b; break;
            case IPred::ULT: result = a < b; break;
            case IPred::ULE: result = a <= b; break;
            case IPred::SGT: result = sa > sb; break;
            case IPred::SGE: result = sa >= sb; break;
            case IPred::SLT: result = sa < sb; break;
            case IPred::SLE: result = sa <= sb; break;
        }
        return module.context().getInt(ty, result ? 1 : 0);
    }
    if (lhs == rhs) {
        switch (inst->ipred()) {
            case IPred::EQ: case IPred::UGE: case IPred::ULE:
            case IPred::SGE: case IPred::SLE:
                return module.context().getInt(ty, 1);
            case IPred::NE: case IPred::UGT: case IPred::ULT:
            case IPred::SGT: case IPred::SLT:
                return module.context().getInt(ty, 0);
        }
    }
    return nullptr;
}

std::string cseKey(Instruction* inst) {
    std::string key = std::to_string(static_cast<unsigned>(inst->opcode()));
    key.push_back(':');
    if (inst->opcode() == Opcode::ICmp)
        key += std::to_string(static_cast<unsigned>(inst->ipred()));
    key.push_back(':');
    // GEP 等变长指令必须纳入全部操作数，否则 `p[i]` 与 `p[j]` 会被当成同一个值。
    std::vector<Value*> ops;
    for (unsigned i = 0; i < inst->numOperands(); ++i) ops.push_back(inst->operand(i));
    if (cminus::ir::isCommutative(inst->opcode()) && ops.size() == 2 && ops[0] && ops[1] &&
        reinterpret_cast<uintptr_t>(ops[0]) > reinterpret_cast<uintptr_t>(ops[1])) {
        Value* tmp = ops[0];
        ops[0] = ops[1];
        ops[1] = tmp;
    }
    char buf[32];
    for (Value* op : ops) {
        std::snprintf(buf, sizeof(buf), "%p", static_cast<void*>(op));
        key += buf;
        key.push_back(',');
    }
    if (inst->sourceElementType()) key += inst->sourceElementType()->key();
    if (inst->type()) {
        key.push_back(':');
        key += inst->type()->key();
    }
    return key;
}

bool cseSafe(Instruction* inst) {
    if (!inst) return false;
    if (cminus::ir::isBinaryOp(inst->opcode()) || cminus::ir::isCast(inst->opcode()))
        return true;
    return inst->opcode() == Opcode::ICmp || inst->opcode() == Opcode::GetElementPtr;
}

bool simplifyExtra(Module& module, Function& fn) {
    bool changed = false;
    for (BasicBlock* bb : fn.blocks()) {
        std::unordered_map<std::string, Value*> seen;
        std::unordered_map<std::string, Value*> seenLoads;
        std::vector<Instruction*> dead;
        std::vector<std::pair<Instruction*, BasicBlock*>> constBr;
        for (Instruction* inst : bb->instructions()) {
            if (Value* folded = foldIdentity(module, inst)) {
                inst->replaceAllUsesWith(folded);
                dead.push_back(inst);
                changed = true;
                continue;
            }
            if (Value* folded = foldICmp(module, inst)) {
                inst->replaceAllUsesWith(folded);
                dead.push_back(inst);
                changed = true;
                continue;
            }
            // trunc(sext/zext(x)) 的低 N 位就是 x 的低 N 位。var 的 i64
            // 载荷经过装箱/拆箱后常留下这种链；若 N 不超过 x 的宽度，可以
            // 直接缩短到 x（N 更小时仍保留 trunc 的目标类型）。
            if (inst->opcode() == Opcode::Trunc && inst->numOperands() == 1) {
                auto* ext = dynamic_cast<Instruction*>(inst->operand(0));
                if (ext && (ext->opcode() == Opcode::SExt || ext->opcode() == Opcode::ZExt) &&
                    ext->numOperands() == 1) {
                    Value* src = ext->operand(0);
                    if (src && src->type() && inst->type() && src->type()->isInt() &&
                        inst->type()->isInt() &&
                        inst->type()->bits() <= src->type()->bits()) {
                        if (inst->type()->bits() == src->type()->bits()) {
                            inst->replaceAllUsesWith(src);
                            dead.push_back(inst);
                        } else {
                            inst->setOperand(0, src);
                        }
                        changed = true;
                        continue;
                    }
                }
            }
            if (inst->opcode() == Opcode::Select && inst->numOperands() >= 3) {
                auto* c = asConstInt(inst->operand(0));
                if (c) {
                    inst->replaceAllUsesWith(c->value() ? inst->operand(1) : inst->operand(2));
                    dead.push_back(inst);
                    changed = true;
                    continue;
                }
            }
            if (inst->opcode() == Opcode::Store || inst->opcode() == Opcode::Call)
                seenLoads.clear();
            if (inst->opcode() == Opcode::Load && inst->numOperands() >= 1 && inst->type()) {
                char buf[48];
                std::snprintf(buf, sizeof(buf), "%p:%s", static_cast<void*>(inst->operand(0)),
                              inst->type()->key().c_str());
                const std::string key = buf;
                auto it = seenLoads.find(key);
                if (it != seenLoads.end()) {
                    inst->replaceAllUsesWith(it->second);
                    dead.push_back(inst);
                    changed = true;
                    continue;
                }
                seenLoads[key] = inst;
            }
            if (cseSafe(inst)) {
                const std::string key = cseKey(inst);
                auto it = seen.find(key);
                if (it != seen.end()) {
                    inst->replaceAllUsesWith(it->second);
                    dead.push_back(inst);
                    changed = true;
                    continue;
                }
                seen[key] = inst;
            }
            if (inst->opcode() == Opcode::CondBr && inst->numOperands() >= 1 &&
                inst->successors().size() == 2) {
                auto* c = asConstInt(inst->operand(0));
                if (c) {
                    BasicBlock* dest = c->value() ? inst->successors()[0] : inst->successors()[1];
                    constBr.push_back({inst, dest});
                    changed = true;
                }
            }
        }
        for (Instruction* inst : dead) {
            if (!inst->useEmpty()) continue;
            eraseInst(bb, inst);
        }
        for (const auto& item : constBr) {
            Instruction* cbr = item.first;
            bool alive = false;
            for (Instruction* live : bb->instructions()) {
                if (live == cbr) { alive = true; break; }
            }
            if (!alive) continue;
            auto* plain = new Instruction(Opcode::Br, module.context().voidTy(), 0);
            plain->attachSide(&fn.sideTable());
            plain->addSuccessor(item.second);
            bb->insertBefore(cbr, plain);
            eraseInst(bb, cbr);
        }
    }
    return changed;
}

void reachableBlocks(Function& fn, std::unordered_set<BasicBlock*>& live) {
    live.clear();
    BasicBlock* entry = fn.entry();
    if (!entry) return;
    std::vector<BasicBlock*> work;
    live.insert(entry);
    work.push_back(entry);
    while (!work.empty()) {
        BasicBlock* bb = work.back();
        work.pop_back();
        Instruction* term = terminatorOf(bb);
        if (!term) continue;
        for (BasicBlock* succ : term->successors()) {
            if (succ && live.insert(succ).second) work.push_back(succ);
        }
    }
}

bool repairPhis(Module& module, Function& fn) {
    rebuildCFG(fn);
    std::unordered_set<BasicBlock*> live;
    reachableBlocks(fn, live);
    bool changed = false;
    for (BasicBlock* bb : fn.blocks()) {
        if (bb->instructions().empty() || bb->instructions().front()->opcode() != Opcode::Phi)
            continue;
        if (!live.count(bb)) continue;
        std::vector<BasicBlock*> edges;
        incomingEdges(bb, edges);
        // 不可达前驱仍可能保留指向这里的终结边。φ 只保留从入口走得到的入边。
        edges.erase(std::remove_if(edges.begin(), edges.end(),
                                   [&](BasicBlock* pred) { return !live.count(pred); }),
                    edges.end());
        std::vector<Instruction*> phis;
        for (Instruction* inst : bb->instructions()) {
            if (inst->opcode() != Opcode::Phi) break;
            phis.push_back(inst);
        }
        for (Instruction* phi : phis) {
            bool match = phi->incomingBlocks().size() == edges.size() &&
                         phi->numOperands() == edges.size();
            if (match) {
                for (unsigned i = 0; i < edges.size(); ++i) {
                    if (phi->incomingBlocks()[i] != edges[i]) { match = false; break; }
                }
            }
            if (match) continue;
            if (edges.empty()) {
                if (phi->useEmpty()) {
                    eraseInst(bb, phi);
                    changed = true;
                }
                continue;
            }
            auto* next = new Instruction(Opcode::Phi, phi->type(),
                                         static_cast<unsigned>(edges.size()));
            next->attachSide(&fn.sideTable());
            Value* undef = module.context().getUndef(phi->type());
            for (unsigned i = 0; i < edges.size(); ++i) {
                Value* incoming = undef;
                for (unsigned k = 0; k < phi->incomingBlocks().size(); ++k) {
                    if (phi->incomingBlocks()[k] == edges[i] && phi->operand(k)) {
                        incoming = phi->operand(k);
                        break;
                    }
                }
                next->setOperand(i, incoming);
                next->addIncoming(edges[i]);
            }
            bb->insertBefore(phi, next);
            phi->replaceAllUsesWith(next);
            eraseInst(bb, phi);
            changed = true;
        }
    }
    return changed;
}

bool dceFunction(Function& fn) {
    bool changed = false;
    bool local = true;
    while (local) {
        local = false;
        for (BasicBlock* bb : fn.blocks()) {
            std::vector<Instruction*> dead;
            for (Instruction* inst : bb->instructions()) {
                if (!cminus::ir::hasResultValue(*inst)) continue;
                if (cminus::ir::hasSideEffects(inst->opcode())) continue;
                if (inst->opcode() == Opcode::Load || inst->opcode() == Opcode::Call) continue;
                if (inst->useEmpty()) dead.push_back(inst);
            }
            for (Instruction* inst : dead) {
                eraseInst(bb, inst);
                local = true;
                changed = true;
            }
        }
    }
    return changed;
}

bool simplifyDefault(Module& module) {
    bool changed = false;
    for (unsigned round = 0; round < 4; ++round) {
        bool roundChanged = simplifyOptimizedModule(module);
        for (const auto& fn : module.functions()) {
            if (fn->isDeclaration()) continue;
            if (simplifyExtra(module, *fn)) roundChanged = true;
            if (dceFunction(*fn)) roundChanged = true;
            if (repairPhis(module, *fn)) roundChanged = true;
        }
        if (!roundChanged) return changed;
        changed = true;
        rebuildCFG(module);
    }
    for (const auto& fn : module.functions()) {
        if (!fn->isDeclaration()) repairPhis(module, *fn);
    }
    return changed;
}

bool eraseUnreachable(Function& fn) {
    std::unordered_set<BasicBlock*> live;
    reachableBlocks(fn, live);
    std::vector<BasicBlock*> dead;
    for (BasicBlock* bb : fn.blocks()) {
        if (!live.count(bb)) dead.push_back(bb);
    }
    if (dead.empty()) return false;
    // 活块里的 φ 可能仍记着不可达前驱。先拆掉这些入边，再删死块，
    // 否则会死块里的值仍被活 φ 使用。
    for (BasicBlock* bb : dead) {
        Instruction* term = terminatorOf(bb);
        if (!term) continue;
        for (BasicBlock* succ : term->successors()) {
            if (!succ || !live.count(succ)) continue;
            std::vector<Instruction*> phis;
            for (Instruction* inst : succ->instructions()) {
                if (inst->opcode() != Opcode::Phi) break;
                phis.push_back(inst);
            }
            for (Instruction* phi : phis) {
                std::vector<Value*> values;
                std::vector<BasicBlock*> preds;
                for (unsigned i = 0; i < phi->incomingBlocks().size(); ++i) {
                    if (phi->incomingBlocks()[i] == bb) continue;
                    values.push_back(phi->operand(i));
                    preds.push_back(phi->incomingBlocks()[i]);
                }
                if (preds.size() == phi->incomingBlocks().size() || preds.empty()) continue;
                auto* next = new Instruction(Opcode::Phi, phi->type(),
                                             static_cast<unsigned>(preds.size()));
                next->attachSide(&fn.sideTable());
                for (unsigned i = 0; i < preds.size(); ++i) {
                    next->setOperand(i, values[i]);
                    next->addIncoming(preds[i]);
                }
                succ->insertBefore(phi, next);
                phi->replaceAllUsesWith(next);
                eraseInst(succ, phi);
            }
        }
    }
    // 先拆掉所有不可达块里的引用，再删指令。同一片死代码里，后继块可能仍在用
    // 前驱块的 φ；按块逐个删会撞上「删除仍被使用的指令」。
    for (BasicBlock* bb : dead) {
        for (Instruction* inst : bb->instructions()) inst->dropAllReferences();
    }
    for (BasicBlock* bb : dead) {
        std::vector<Instruction*> insts = bb->instructions();
        for (Instruction* inst : insts) bb->erase(inst);
        fn.removeBlock(bb);
    }
    return true;
}

void eraseUnreachableModule(Module& module) {
    for (const auto& fn : module.functions()) {
        if (fn->isDeclaration()) continue;
        if (eraseUnreachable(*fn)) repairPhis(module, *fn);
    }
}

bool valueOutsideLoop(Value* v, const std::unordered_set<BasicBlock*>& loop,
                      const std::unordered_map<Instruction*, BasicBlock*>& home) {
    if (!v) return true;
    if (v->isConstant() || v->isArgument() || v->isGlobalValue()) return true;
    auto* inst = dynamic_cast<Instruction*>(v);
    if (!inst) return true;
    auto it = home.find(inst);
    if (it == home.end()) return true;
    return loop.count(it->second) == 0;
}

Value* stripPointerCasts(Value* value) {
    while (auto* inst = dynamic_cast<Instruction*>(value)) {
        if (inst->opcode() != Opcode::AddrSpaceCast && inst->opcode() != Opcode::BitCast)
            break;
        if (inst->numOperands() < 1) break;
        value = inst->operand(0);
    }
    return value;
}

Instruction* allocaBase(Value* value) {
    auto* inst = dynamic_cast<Instruction*>(stripPointerCasts(value));
    if (!inst || inst->opcode() != Opcode::Alloca) return nullptr;
    return inst;
}

bool refersToAlloca(Value* value, Instruction* alloca) {
    return allocaBase(value) == alloca;
}

bool allocaDefinedBefore(Instruction* alloca, BasicBlock* pre, const DomTree& tree,
                         Function& fn) {
    for (BasicBlock* bb : fn.blocks()) {
        for (Instruction* inst : bb->instructions()) {
            if (inst->opcode() == Opcode::Store && inst->numOperands() >= 2 &&
                refersToAlloca(inst->operand(1), alloca) &&
                (bb == pre || dominates(tree, bb, pre)))
                return true;
            // 引用槽经 cm_store_ref 写入，地址是 alloca 的 addrspacecast。
            if (inst->opcode() == Opcode::Call) {
                for (unsigned i = 0; i < inst->numOperands(); ++i) {
                    if (refersToAlloca(inst->operand(i), alloca) &&
                        (bb == pre || dominates(tree, bb, pre)))
                        return true;
                }
            }
        }
    }
    return false;
}

bool allocaStoredOnlyWith(Instruction* alloca, const std::unordered_set<BasicBlock*>& loop,
                          Value* value) {
    bool saw = false;
    for (BasicBlock* bb : loop) {
        for (Instruction* inst : bb->instructions()) {
            if (inst->opcode() == Opcode::Store && inst->numOperands() >= 2 &&
                refersToAlloca(inst->operand(1), alloca)) {
                if (inst->operand(0) != value) return false;
                saw = true;
            }
            if (inst->opcode() == Opcode::Call) {
                for (unsigned i = 0; i < inst->numOperands(); ++i)
                    if (refersToAlloca(inst->operand(i), alloca)) return false;
            }
        }
    }
    return saw;
}

bool allocaUsedOnlyInLoop(Instruction* alloca, const std::unordered_set<BasicBlock*>& loop,
                          Function& fn) {
    for (BasicBlock* bb : fn.blocks()) {
        if (loop.count(bb)) continue;
        for (Instruction* inst : bb->instructions()) {
            if (inst == alloca) continue;
            for (unsigned i = 0; i < inst->numOperands(); ++i)
                if (refersToAlloca(inst->operand(i), alloca)) return false;
        }
    }
    return true;
}

bool allocaStoredInLoop(Instruction* alloca, const std::unordered_set<BasicBlock*>& loop) {
    for (BasicBlock* bb : loop) {
        for (Instruction* inst : bb->instructions()) {
            if (inst->opcode() == Opcode::Store && inst->numOperands() >= 2 &&
                refersToAlloca(inst->operand(1), alloca))
                return true;
            if (inst->opcode() == Opcode::Call) {
                for (unsigned i = 0; i < inst->numOperands(); ++i)
                    if (refersToAlloca(inst->operand(i), alloca)) return true;
            }
        }
    }
    return false;
}

BasicBlock* uniquePreheader(BasicBlock* header, const std::unordered_set<BasicBlock*>& loop) {
    BasicBlock* pre = nullptr;
    for (BasicBlock* pred : header->predecessors()) {
        if (loop.count(pred)) continue;
        if (pre) return nullptr;
        pre = pred;
    }
    if (!pre) return nullptr;
    Instruction* term = terminatorOf(pre);
    if (!term || term->successors().size() != 1 || term->successors()[0] != header)
        return nullptr;
    return pre;
}

void collectLoop(BasicBlock* header, BasicBlock* latch,
                 std::unordered_set<BasicBlock*>& loop) {
    loop.clear();
    loop.insert(header);
    std::vector<BasicBlock*> work;
    if (latch != header) {
        loop.insert(latch);
        work.push_back(latch);
    }
    while (!work.empty()) {
        BasicBlock* bb = work.back();
        work.pop_back();
        for (BasicBlock* pred : bb->predecessors()) {
            if (pred == header) continue;
            if (loop.insert(pred).second) work.push_back(pred);
        }
    }
}

bool hoistFunction(Function& fn) {
    DomTree tree;
    if (!buildDomTree(fn, tree)) return false;
    bool changed = false;

    std::unordered_map<Instruction*, BasicBlock*> home;
    for (BasicBlock* bb : fn.blocks())
        for (Instruction* inst : bb->instructions()) home[inst] = bb;

    for (BasicBlock* latch : tree.rpo) {
        Instruction* term = terminatorOf(latch);
        if (!term) continue;
        for (BasicBlock* header : term->successors()) {
            if (!dominates(tree, header, latch)) continue;
            std::unordered_set<BasicBlock*> loop;
            collectLoop(header, latch, loop);
            BasicBlock* pre = uniquePreheader(header, loop);
            if (!pre) continue;

            bool local = true;
            while (local) {
                local = false;
                for (BasicBlock* bb : tree.rpo) {
                    if (!loop.count(bb)) continue;
                    std::vector<Instruction*> insts = bb->instructions();
                    for (Instruction* inst : insts) {
                        if (inst->opcode() == Opcode::Phi ||
                            cminus::ir::isTerminator(inst->opcode()))
                            continue;
                        bool invariant = true;
                        for (unsigned i = 0; i < inst->numOperands(); ++i) {
                            if (!valueOutsideLoop(inst->operand(i), loop, home)) {
                                invariant = false;
                                break;
                            }
                        }
                        if (!invariant) continue;

                        bool hoist = cminus::ir::isSafeToSpeculativelyExecute(inst->opcode());
                        if (!hoist && inst->opcode() == Opcode::Load && inst->numOperands() >= 1) {
                            Instruction* alloca = allocaBase(inst->operand(0));
                            // 槽必须在循环前已写入，且环内不再写；否则外提到 preheader
                            // 会读到尚未初始化的指针，随后解引用就会崩。
                            // 引用槽的更新走 cm_store_ref(addrspacecast(alloca))，必须算作环内写。
                            if (alloca &&
                                !allocaStoredInLoop(alloca, loop) &&
                                allocaDefinedBefore(alloca, pre, tree, fn))
                                hoist = true;
                        }
                        // 环内反复写入同一不变值的栈槽，外提一次即可。
                        // 槽地址不能在环外被用到，否则 0 次循环会看到被提前写入的值。
                        if (!hoist && inst->opcode() == Opcode::Store && inst->numOperands() >= 2) {
                            Instruction* alloca = allocaBase(inst->operand(1));
                            if (alloca && valueOutsideLoop(inst->operand(0), loop, home) &&
                                allocaStoredOnlyWith(alloca, loop, inst->operand(0)) &&
                                allocaUsedOnlyInLoop(alloca, loop, fn))
                                hoist = true;
                        }
                        if (!hoist) continue;

                        bb->moveBeforeTerminator(pre, inst);
                        home[inst] = pre;
                        loop.erase(pre);
                        local = true;
                        changed = true;
                    }
                }
            }

            // 根槽写入都已外提后，环里的 dirty 只留一次到前置块。
            bool rootStoreLeft = false;
            for (BasicBlock* bb : loop) {
                for (Instruction* inst : bb->instructions()) {
                    if (inst->opcode() != Opcode::Store || inst->numOperands() < 2) continue;
                    Instruction* alloca = allocaBase(inst->operand(1));
                    if (alloca && alloca->type() && alloca->type()->isPtr()) {
                        rootStoreLeft = true;
                        break;
                    }
                }
                if (rootStoreLeft) break;
            }
            if (!rootStoreLeft) {
                Instruction* keptDirty = nullptr;
                std::vector<std::pair<BasicBlock*, Instruction*>> extraDirty;
                for (BasicBlock* bb : loop) {
                    for (Instruction* inst : bb->instructions()) {
                        if (inst->opcode() != Opcode::Call || inst->numOperands() < 1) continue;
                        auto* callee = dynamic_cast<Function*>(inst->operand(0));
                        if (!callee || callee->name() != "cm_gc_stack_dirty") continue;
                        if (!keptDirty) keptDirty = inst;
                        else extraDirty.push_back({bb, inst});
                    }
                }
                for (const auto& item : extraDirty) {
                    eraseInst(item.first, item.second);
                    changed = true;
                }
                if (keptDirty) {
                    BasicBlock* homeBB = home[keptDirty];
                    if (homeBB && loop.count(homeBB)) {
                        homeBB->moveBeforeTerminator(pre, keptDirty);
                        home[keptDirty] = pre;
                        changed = true;
                    }
                }
            }
        }
    }
    return changed;
}

bool hoistModule(Module& module) {
    bool changed = false;
    rebuildCFG(module);
    for (const auto& fn : module.functions()) {
        if (fn->isDeclaration()) continue;
        if (hoistFunction(*fn)) changed = true;
    }
    if (changed) rebuildCFG(module);
    return changed;
}

bool quietLoopMemoryCall(Instruction* inst) {
    if (!inst || inst->opcode() != Opcode::Call || inst->numOperands() < 1) return false;
    auto* callee = dynamic_cast<Function*>(inst->operand(0));
    if (!callee) return false;
    const std::string& name = callee->name();
    return name == "cm_poll_address" || name == "cm_safepoint" ||
           name == "cm_exc_pending" || name == "cm_exc_pending_fast" || name == "cm_exc_trace" ||
           name == "cm_gc_stack_dirty";
}

Value* canonMemPtr(Value* ptr) {
    while (auto* inst = dynamic_cast<Instruction*>(ptr)) {
        if ((inst->opcode() != Opcode::BitCast && inst->opcode() != Opcode::AddrSpaceCast) ||
            inst->numOperands() < 1)
            break;
        ptr = inst->operand(0);
    }
    return ptr;
}

struct MemLoc {
    Value* root = nullptr;
    int64_t offset = 0;
    unsigned addrSpace = 0;
    bool valid = false;
};

bool sameMemLoc(const MemLoc& a, const MemLoc& b) {
    return a.valid && b.valid && a.root == b.root && a.offset == b.offset &&
           a.addrSpace == b.addrSpace;
}

bool addConstantGepOffset(const Module& module, Instruction* gep, int64_t& offset) {
    if (!gep || gep->opcode() != Opcode::GetElementPtr || gep->numOperands() < 2) return false;
    Type* element = gep->sourceElementType();
    if (!element) return false;
    const auto& layout = module.layout();
    for (unsigned i = 1; i < gep->numOperands(); ++i) {
        auto* index = dynamic_cast<ConstantInt*>(gep->operand(i));
        if (!index) return false;
        const int64_t idx = index->signedValue();
        if (i == 1) {
            offset += idx * static_cast<int64_t>(layout.allocSizeBytes(element));
            continue;
        }
        if (element->isArray() || element->isVector()) {
            element = element->element();
            if (!element) return false;
            offset += idx * static_cast<int64_t>(layout.allocSizeBytes(element));
        } else if (element->isStruct()) {
            if (idx < 0 || static_cast<size_t>(idx) >= element->fields().size()) return false;
            offset += static_cast<int64_t>(layout.fieldOffsetBytes(element, static_cast<size_t>(idx)));
            element = element->fields()[static_cast<size_t>(idx)];
        } else if (element->isVar()) {
            if (idx < 0 || idx > 1) return false;
            offset += idx * 8;
            element = nullptr;
        } else {
            return false;
        }
    }
    return true;
}

Value* uniqueAllocaPointer(Function& fn, Instruction* alloca,
                           const std::unordered_set<BasicBlock*>& loop) {
    if (!alloca) return nullptr;
    Value* stored = nullptr;
    unsigned stores = 0;
    for (BasicBlock* bb : fn.blocks()) {
        for (Instruction* inst : bb->instructions()) {
            for (unsigned i = 0; i < inst->numOperands(); ++i) {
                if (!refersToAlloca(inst->operand(i), alloca)) continue;
                const bool loadPtr = inst->opcode() == Opcode::Load && i == 0;
                const bool storePtr = inst->opcode() == Opcode::Store && i == 1;
                if (!loadPtr && !storePtr) return nullptr;
            }
            if (inst->opcode() != Opcode::Store || inst->numOperands() < 2) continue;
            if (!refersToAlloca(inst->operand(1), alloca)) continue;
            if (loop.count(bb)) return nullptr;
            ++stores;
            stored = inst->operand(0);
        }
    }
    return stores == 1 ? stored : nullptr;
}

MemLoc canonicalMemLoc(Module& module, Function& fn, Value* ptr,
                       const std::unordered_set<BasicBlock*>& loop,
                       const std::unordered_map<Instruction*, BasicBlock*>& home) {
    MemLoc loc;
    int64_t offset = 0;
    for (unsigned depth = 0; ptr && depth < 24; ++depth) {
        ptr = canonMemPtr(ptr);
        if (!ptr) return loc;
        loc.addrSpace = ptr->type() && ptr->type()->isPtr() ? ptr->type()->addrSpace() : 0;
        auto* inst = dynamic_cast<Instruction*>(ptr);
        if (inst && inst->opcode() == Opcode::GetElementPtr && inst->numOperands() >= 1) {
            if (!addConstantGepOffset(module, inst, offset)) {
                loc.root = inst;
                loc.offset = offset;
                loc.valid = valueOutsideLoop(inst, loop, home);
                return loc;
            }
            ptr = inst->operand(0);
            continue;
        }
        if (inst && inst->opcode() == Opcode::Load && inst->numOperands() >= 1 &&
            valueOutsideLoop(inst, loop, home)) {
            if (Instruction* alloca = allocaBase(inst->operand(0))) {
                if (Value* stored = uniqueAllocaPointer(fn, alloca, loop)) {
                    ptr = stored;
                    continue;
                }
            }
        }
        loc.root = ptr;
        loc.offset = offset;
        loc.valid = valueOutsideLoop(ptr, loop, home);
        return loc;
    }
    return loc;
}

Value* findPromotedField(const MemLoc& loc, const std::unordered_map<Value*, MemLoc>& fieldLoc) {
    if (!loc.valid) return nullptr;
    for (const auto& item : fieldLoc) {
        if (sameMemLoc(item.second, loc)) return item.first;
    }
    return nullptr;
}

bool blockHasSafepoint(BasicBlock* bb) {
    if (!bb) return false;
    for (Instruction* inst : bb->instructions()) {
        if (inst->opcode() != Opcode::Call || inst->numOperands() < 1) continue;
        auto* callee = dynamic_cast<Function*>(inst->operand(0));
        if (callee && callee->name() == "cm_safepoint") return true;
    }
    return false;
}

bool heapAccessMayAlias(const MemLoc& access, const std::unordered_map<Value*, MemLoc>& fieldLoc) {
    if (!access.valid) return true;
    for (const auto& item : fieldLoc) {
        const MemLoc& field = item.second;
        if (!field.valid) return true;
        if (access.addrSpace != field.addrSpace) continue;
        if (access.root == field.root && access.offset != field.offset) continue;
        if (!sameMemLoc(access, field)) return true;
    }
    return false;
}

Instruction* makeLoad(Function& fn, Type* ty, Value* ptr, unsigned align);
Instruction* makeMemStore(Module& module, Function& fn, Value* value, Value* ptr, unsigned align);

void writeBackOnExitEdges(Module& module, Function& fn, BasicBlock* bb,
                          const std::unordered_set<BasicBlock*>& loop,
                          const std::unordered_map<Value*, Type*>& fieldTy,
                          const std::unordered_map<Value*, unsigned>& fieldAlign,
                          const std::unordered_map<Value*, Value*>& fieldPtr,
                          const std::unordered_map<Value*, Value*>& current) {
    Instruction* term = terminatorOf(bb);
    if (!term) return;
    std::vector<BasicBlock*> exits;
    for (BasicBlock* succ : term->successors()) {
        if (loop.count(succ)) continue;
        bool seen = false;
        for (BasicBlock* already : exits)
            if (already == succ) seen = true;
        if (!seen) exits.push_back(succ);
    }
    for (BasicBlock* succ : exits) {
        unsigned stubId = 0;
        std::string label;
        for (;;) {
            label = "promote.exit." + std::to_string(stubId++);
            bool clash = false;
            for (BasicBlock* other : fn.blocks()) {
                if (other->label() == label) clash = true;
            }
            if (!clash) break;
        }
        BasicBlock* stub = fn.addBlock(label);
        for (const auto& item : fieldTy) {
            Instruction* store = makeMemStore(module, fn, current.at(item.first),
                                              fieldPtr.at(item.first), fieldAlign.at(item.first));
            stub->append(store);
        }
        auto* br = new Instruction(Opcode::Br, module.context().voidTy(), 0);
        br->attachSide(&fn.sideTable());
        br->addSuccessor(succ);
        stub->append(br);
        term->replaceSuccessor(succ, stub);
        for (Instruction* inst : succ->instructions()) {
            if (inst->opcode() != Opcode::Phi) break;
            for (unsigned i = 0; i < inst->incomingBlocks().size(); ++i) {
                if (inst->incomingBlocks()[i] == bb) inst->setIncomingBlock(i, stub);
            }
        }
    }
}

Instruction* makeLoad(Function& fn, Type* ty, Value* ptr, unsigned align) {
    auto* load = new Instruction(Opcode::Load, ty, 1);
    load->attachSide(&fn.sideTable());
    load->setOperand(0, ptr);
    load->setAlign(align);
    return load;
}

Instruction* makeMemStore(Module& module, Function& fn, Value* value, Value* ptr, unsigned align) {
    auto* store = new Instruction(Opcode::Store, module.context().voidTy(), 2);
    store->attachSide(&fn.sideTable());
    store->setOperand(0, value);
    store->setOperand(1, ptr);
    store->setAlign(align);
    return store;
}

bool promoteLoopFieldsFunction(Module& module, Function& fn) {
    rebuildCFG(fn);
    DomTree tree;
    if (!buildDomTree(fn, tree)) return false;

    std::unordered_map<Instruction*, BasicBlock*> home;
    for (BasicBlock* bb : fn.blocks())
        for (Instruction* inst : bb->instructions()) home[inst] = bb;

    for (BasicBlock* latch : tree.rpo) {
        Instruction* term = terminatorOf(latch);
        if (!term) continue;
        for (BasicBlock* header : term->successors()) {
            if (!dominates(tree, header, latch)) continue;
            if (header->label().find("promote.") == 0) continue;
            std::unordered_set<BasicBlock*> loop;
            collectLoop(header, latch, loop);
            BasicBlock* pre = uniquePreheader(header, loop);
            if (!pre) continue;

            bool bad = false;
            std::unordered_map<Value*, Type*> fieldTy;
            std::unordered_map<Value*, unsigned> fieldAlign;
            std::unordered_map<Value*, Value*> fieldPtr;
            std::unordered_map<Value*, MemLoc> fieldLoc;
            for (BasicBlock* bb : loop) {
                if (blockHasSafepoint(bb)) continue;
                for (Instruction* inst : bb->instructions()) {
                    if (inst->opcode() == Opcode::Call && !quietLoopMemoryCall(inst)) {
                        bad = true;
                        break;
                    }
                    if (inst->opcode() != Opcode::Load && inst->opcode() != Opcode::Store)
                        continue;
                    Value* raw = inst->opcode() == Opcode::Load ? inst->operand(0)
                                                               : inst->operand(1);
                    if (allocaBase(raw)) continue;
                    MemLoc loc = canonicalMemLoc(module, fn, raw, loop, home);
                    if (!loc.valid) {
                        if (inst->opcode() == Opcode::Store) {
                            bad = true;
                            break;
                        }
                        continue;
                    }
                    Type* ty = inst->opcode() == Opcode::Load ? inst->type()
                                                             : inst->operand(0)->type();
                    if (!isPromotableType(ty)) {
                        if (inst->opcode() == Opcode::Store) {
                            bad = true;
                            break;
                        }
                        continue;
                    }
                    // Only promote fields, never shared globals or arbitrary
                    // scalar pointers that can be observed between iterations.
                    auto* address = dynamic_cast<Instruction*>(raw);
                    if (!address || address->opcode() != Opcode::GetElementPtr) continue;
                    Value* key = findPromotedField(loc, fieldLoc);
                    if (!key) key = raw;
                    auto found = fieldTy.find(key);
                    if (found != fieldTy.end() && found->second != ty) {
                        bad = true;
                        break;
                    }
                    fieldTy[key] = ty;
                    fieldAlign[key] = inst->align() ? inst->align() : 1;
                    if (!fieldPtr.count(key) || valueOutsideLoop(raw, loop, home))
                        fieldPtr[key] = raw;
                    fieldLoc[key] = loc;
                }
                if (bad) break;
            }
            if (bad || fieldTy.empty()) continue;

            std::unordered_set<Value*> stored;
            std::unordered_set<Value*> loaded;
            for (BasicBlock* bb : loop) {
                if (blockHasSafepoint(bb)) continue;
                for (Instruction* inst : bb->instructions()) {
                    if (inst->opcode() != Opcode::Load && inst->opcode() != Opcode::Store)
                        continue;
                    Value* raw = inst->opcode() == Opcode::Load ? inst->operand(0)
                                                               : inst->operand(1);
                    if (allocaBase(raw)) continue;
                    MemLoc loc = canonicalMemLoc(module, fn, raw, loop, home);
                    Value* key = findPromotedField(loc, fieldLoc);
                    if (!key) continue;
                    if (inst->opcode() == Opcode::Store) stored.insert(key);
                    else loaded.insert(key);
                }
            }
            for (auto it = fieldTy.begin(); it != fieldTy.end();) {
                if (!stored.count(it->first) || !loaded.count(it->first)) {
                    fieldPtr.erase(it->first);
                    fieldAlign.erase(it->first);
                    fieldLoc.erase(it->first);
                    it = fieldTy.erase(it);
                } else {
                    ++it;
                }
            }
            if (fieldTy.empty()) continue;

            // Distinct SSA roots may designate the same object. Only promote
            // disjoint fields of one known allocation. Its address must be
            // available even on a zero-trip entry to the loop.
            Value* root = fieldLoc.begin()->second.root;
            auto* alloc = dynamic_cast<Instruction*>(root);
            if (!alloc || alloc->opcode() != Opcode::Call || !alloc->numOperands()) continue;
            auto* callee = dynamic_cast<Function*>(alloc->operand(0));
            if (!callee || callee->name() != "cm_alloc") continue;
            for (auto it = fieldLoc.begin(); it != fieldLoc.end(); ++it) {
                const MemLoc& loc = it->second;
                auto* addr = dynamic_cast<Instruction*>(fieldPtr.at(it->first));
                if (loc.root != root || loc.offset < 0 || !addr || !home.count(addr) ||
                    !dominates(tree, home.at(addr), pre)) {
                    bad = true;
                    break;
                }
                for (auto other = fieldLoc.begin(); other != it; ++other) {
                    const auto& prev = other->second;
                    const auto& first = loc.offset < prev.offset ? *it : *other;
                    const auto distance = static_cast<uint64_t>(
                        std::max(loc.offset, prev.offset) - std::min(loc.offset, prev.offset));
                    if (distance < module.layout().allocSizeBytes(fieldTy.at(first.first))) {
                        bad = true;
                        break;
                    }
                }
                if (bad) break;
            }
            if (bad) continue;

            for (BasicBlock* bb : loop) {
                if (blockHasSafepoint(bb)) continue;
                for (Instruction* inst : bb->instructions()) {
                    if (inst->opcode() != Opcode::Load && inst->opcode() != Opcode::Store)
                        continue;
                    Value* raw = inst->opcode() == Opcode::Load ? inst->operand(0)
                                                               : inst->operand(1);
                    if (allocaBase(raw)) continue;
                    MemLoc loc = canonicalMemLoc(module, fn, raw, loop, home);
                    if (findPromotedField(loc, fieldLoc)) continue;
                    if (heapAccessMayAlias(loc, fieldLoc)) {
                        bad = true;
                        break;
                    }
                }
                if (bad) break;
            }
            if (bad) continue;

            std::unordered_map<Value*, Instruction*> headerPhi;
            std::unordered_map<Value*, Value*> initVal;
            for (const auto& item : fieldTy) {
                Value* ptr = item.first;
                Instruction* load = makeLoad(fn, item.second, fieldPtr[ptr], fieldAlign[ptr]);
                pre->insertBeforeTerminator(load);
                initVal[ptr] = load;
                auto* phi = new Instruction(Opcode::Phi, item.second, 1);
                phi->attachSide(&fn.sideTable());
                phi->setOperand(0, load);
                phi->addIncoming(pre);
                if (header->instructions().empty()) header->append(phi);
                else header->insertBefore(header->instructions().front(), phi);
                headerPhi[ptr] = phi;
            }

            std::unordered_map<BasicBlock*, std::unordered_map<Value*, Value*>> outgoing;
            bool local = true;
            for (BasicBlock* bb : tree.rpo) {
                if (!loop.count(bb)) continue;
                std::unordered_map<Value*, Value*> current;
                if (bb == header) {
                    for (const auto& item : headerPhi) current[item.first] = item.second;
                } else {
                    std::vector<BasicBlock*> preds;
                    for (BasicBlock* pred : bb->predecessors()) {
                        if (loop.count(pred)) preds.push_back(pred);
                    }
                    if (preds.size() == 1 && outgoing.count(preds[0])) {
                        current = outgoing[preds[0]];
                    } else if (!preds.empty()) {
                        for (const auto& item : fieldTy) {
                            auto* phi = new Instruction(Opcode::Phi, item.second,
                                                        static_cast<unsigned>(preds.size()));
                            phi->attachSide(&fn.sideTable());
                            for (unsigned i = 0; i < preds.size(); ++i) {
                                Value* incoming = initVal[item.first];
                                auto found = outgoing.find(preds[i]);
                                if (found != outgoing.end() && found->second.count(item.first))
                                    incoming = found->second[item.first];
                                phi->setOperand(i, incoming);
                                phi->addIncoming(preds[i]);
                            }
                            if (bb->instructions().empty()) bb->append(phi);
                            else bb->insertBefore(bb->instructions().front(), phi);
                            current[item.first] = phi;
                        }
                    } else {
                        current = initVal;
                    }
                }

                std::vector<Instruction*> insts = bb->instructions();
                for (Instruction* inst : insts) {
                    if (inst->opcode() == Opcode::Load && inst->numOperands() >= 1) {
                        if (allocaBase(inst->operand(0))) continue;
                        MemLoc loc = canonicalMemLoc(module, fn, inst->operand(0), loop, home);
                        Value* ptr = findPromotedField(loc, fieldLoc);
                        if (!ptr || !current.count(ptr)) continue;
                        inst->replaceAllUsesWith(current[ptr]);
                        eraseInst(bb, inst);
                        local = true;
                    } else if (inst->opcode() == Opcode::Store && inst->numOperands() >= 2) {
                        if (allocaBase(inst->operand(1))) continue;
                        MemLoc loc = canonicalMemLoc(module, fn, inst->operand(1), loop, home);
                        Value* ptr = findPromotedField(loc, fieldLoc);
                        if (!ptr) continue;
                        current[ptr] = inst->operand(0);
                        eraseInst(bb, inst);
                        local = true;
                    } else if (inst->opcode() == Opcode::Call && inst->numOperands() >= 1) {
                        auto* callee = dynamic_cast<Function*>(inst->operand(0));
                        if (!callee || callee->name() != "cm_safepoint") continue;
                        for (const auto& item : fieldTy) {
                            Instruction* store = makeMemStore(module, fn, current[item.first],
                                                              fieldPtr[item.first],
                                                              fieldAlign[item.first]);
                            bb->insertBefore(inst, store);
                        }
                        Instruction* after = nullptr;
                        const auto& now = bb->instructions();
                        for (size_t i = 0; i < now.size(); ++i) {
                            if (now[i] == inst && i + 1 < now.size()) {
                                after = now[i + 1];
                                break;
                            }
                        }
                        for (const auto& item : fieldTy) {
                            Instruction* load = makeLoad(fn, item.second, fieldPtr[item.first],
                                                         fieldAlign[item.first]);
                            if (after) bb->insertBefore(after, load);
                            else bb->insertBeforeTerminator(load);
                            current[item.first] = load;
                        }
                    }
                }

                outgoing[bb] = current;
                writeBackOnExitEdges(module, fn, bb, loop, fieldTy, fieldAlign, fieldPtr, current);
            }

            for (BasicBlock* pred : header->predecessors()) {
                if (!loop.count(pred) || !outgoing.count(pred)) continue;
                for (const auto& item : headerPhi) {
                    Instruction* phi = item.second;
                    bool already = false;
                    for (BasicBlock* incoming : phi->incomingBlocks()) {
                        if (incoming == pred) already = true;
                    }
                    if (already) continue;
                    auto* next = new Instruction(Opcode::Phi, phi->type(), phi->numOperands() + 1);
                    next->attachSide(&fn.sideTable());
                    for (unsigned i = 0; i < phi->numOperands(); ++i) {
                        next->setOperand(i, phi->operand(i));
                        next->addIncoming(phi->incomingBlocks()[i]);
                    }
                    Value* back = outgoing[pred][item.first];
                    next->setOperand(phi->numOperands(), back ? back : initVal[item.first]);
                    next->addIncoming(pred);
                    header->insertBefore(phi, next);
                    phi->replaceAllUsesWith(next);
                    eraseInst(header, phi);
                    headerPhi[item.first] = next;
                }
            }

            if (local) {
                rebuildCFG(fn);
                return true;
            }
        }
    }
    return false;
}

bool promoteLoopFieldsModule(Module& module) {
    bool changed = false;
    rebuildCFG(module);
    for (const auto& fn : module.functions()) {
        if (fn->isDeclaration()) continue;
        for (unsigned n = 0; n < 32 && promoteLoopFieldsFunction(module, *fn); ++n)
            changed = true;
    }
    if (changed) rebuildCFG(module);
    return changed;
}

bool isEnterCallInst(Instruction* inst) {
    if (!inst || inst->opcode() != Opcode::Call || inst->numOperands() < 1) return false;
    auto* callee = dynamic_cast<Function*>(inst->operand(0));
    return callee && (callee->name() == "cm_function_enter" || callee->name() == "cm_cancel_enter");
}

bool loopHasCancelPoll(const std::unordered_set<BasicBlock*>& loop) {
    for (BasicBlock* bb : loop) {
        for (Instruction* inst : bb->instructions()) {
            if (inst->opcode() != Opcode::Call || inst->numOperands() < 1) continue;
            auto* callee = dynamic_cast<Function*>(inst->operand(0));
            if (!callee) continue;
            const std::string& name = callee->name();
            if (name == "cm_poll_address" || name == "cm_safepoint") return true;
        }
    }
    return false;
}

// 内联进来的入口若落在环里，取消改由环上的 poll/safepoint 观察。
// 直线代码里 `c.cancel(); touch();` 仍走 touch 自己的入口。
bool relaxLoopEntersFunction(Module& module, Function& fn) {
    DomTree tree;
    if (!buildDomTree(fn, tree)) return false;
    bool changed = false;

    for (BasicBlock* latch : tree.rpo) {
        Instruction* term = terminatorOf(latch);
        if (!term) continue;
        for (BasicBlock* header : term->successors()) {
            if (!dominates(tree, header, latch)) continue;
            std::unordered_set<BasicBlock*> loop;
            collectLoop(header, latch, loop);

            std::vector<std::pair<BasicBlock*, Instruction*>> enters;
            for (BasicBlock* bb : loop) {
                for (Instruction* inst : bb->instructions()) {
                    if (isEnterCallInst(inst)) enters.push_back({bb, inst});
                }
            }
            if (enters.empty()) continue;

            // Without an existing poll, retain the original entry and
            // its exception edge. A bare safepoint would lose that edge.
            if (!loopHasCancelPoll(loop)) continue;

            for (const auto& site : enters) {
                BasicBlock* bb = site.first;
                Instruction* call = site.second;
                bool alive = false;
                for (Instruction* inst : bb->instructions()) {
                    if (inst == call) { alive = true; break; }
                }
                if (!alive) continue;

                Instruction* icmp = nullptr;
                Instruction* cbr = nullptr;
                BasicBlock* cont = nullptr;
                const auto& insts = bb->instructions();
                for (size_t i = 0; i < insts.size(); ++i) {
                    if (insts[i] != call) continue;
                    if (i + 2 < insts.size() && insts[i + 1]->opcode() == Opcode::ICmp &&
                        insts[i + 2]->opcode() == Opcode::CondBr &&
                        insts[i + 2]->successors().size() == 2) {
                        icmp = insts[i + 1];
                        cbr = insts[i + 2];
                        cont = cbr->successors()[1];
                    }
                    break;
                }
                Value* nullPtr = module.context().getNull(module.context().ptrTy());
                if (!call->useEmpty()) call->replaceAllUsesWith(nullPtr);
                if (cbr && cont) {
                    auto* plain = new Instruction(Opcode::Br, module.context().voidTy(), 0);
                    plain->attachSide(&fn.sideTable());
                    plain->addSuccessor(cont);
                    bb->insertBefore(cbr, plain);
                    eraseInst(bb, cbr);
                    if (icmp && icmp->useEmpty()) eraseInst(bb, icmp);
                }
                eraseInst(bb, call);
                changed = true;
            }
        }
    }
    return changed;
}

bool relaxLoopEntersModule(Module& module) {
    bool changed = false;
    rebuildCFG(module);
    for (const auto& fn : module.functions()) {
        if (fn->isDeclaration()) continue;
        if (relaxLoopEntersFunction(module, *fn)) changed = true;
    }
    if (changed) rebuildCFG(module);
    return changed;
}

bool dropRedundantDirtyFunction(Function& fn) {
    bool changed = false;
    for (BasicBlock* bb : fn.blocks()) {
        std::vector<Instruction*> dead;
        bool sawRootStore = false;
        for (Instruction* inst : bb->instructions()) {
            if (inst->opcode() == Opcode::Store && inst->numOperands() >= 2) {
                Instruction* alloca = allocaBase(inst->operand(1));
                if (alloca && inst->operand(0) && inst->operand(0)->type() &&
                    inst->operand(0)->type()->isPtr())
                    sawRootStore = true;
            }
            if (inst->opcode() != Opcode::Call || inst->numOperands() < 1) continue;
            auto* callee = dynamic_cast<Function*>(inst->operand(0));
            if (!callee) continue;
            if (callee->name() == "cm_gc_stack_dirty") {
                if (!sawRootStore) dead.push_back(inst);
                sawRootStore = false;
            } else if (callee->name() != "cm_poll_address") {
                sawRootStore = false;
            }
        }
        for (Instruction* inst : dead) {
            eraseInst(bb, inst);
            changed = true;
        }
    }
    return changed;
}

bool dropRedundantDirtyModule(Module& module) {
    bool changed = false;
    for (const auto& fn : module.functions()) {
        if (fn->isDeclaration()) continue;
        if (dropRedundantDirtyFunction(*fn)) changed = true;
    }
    return changed;
}

} // namespace

bool relaxLoopEnters(cminus::ir::Module& module) {
    return relaxLoopEntersModule(module);
}

bool dropRedundantDirty(cminus::ir::Module& module) {
    return dropRedundantDirtyModule(module);
}

void refreshEnterFrameSizes(Module& module) {
    // 内联会把 callee 的 alloca 搬进调用方。入口 cm_function_enter 的字节数
    // 是降级时按当时的槽合计写死的，不重算就会按偏小的帧做栈检查。
    const cminus::ir::DataLayout layout = cminus::ir::DataLayout::x86_64();
    constexpr uint64_t kFrameSlack = 1024;
    Type* i64 = module.context().intTy(64);
    for (const auto& fn : module.functions()) {
        if (fn->isDeclaration()) continue;
        uint64_t bytes = 0;
        for (BasicBlock* bb : fn->blocks()) {
            for (Instruction* inst : bb->instructions()) {
                if (inst->opcode() != Opcode::Alloca || !inst->sourceElementType()) continue;
                int64_t count = inst->imm();
                if (count < 1) count = 1;
                const uint64_t one = layout.allocSizeBytes(inst->sourceElementType());
                if (one == UINT64_MAX) continue;
                bytes += one * static_cast<uint64_t>(count);
            }
        }
        Value* size = module.context().getInt(i64, bytes + kFrameSlack);
        for (BasicBlock* bb : fn->blocks()) {
            for (Instruction* inst : bb->instructions()) {
                if (inst->opcode() != Opcode::Call || inst->numOperands() < 2) continue;
                auto* callee = dynamic_cast<Function*>(inst->operand(0));
                if (!callee || callee->name() != "cm_function_enter") continue;
                inst->setOperand(1, size);
            }
        }
    }
}

void runDefaultOptimize(cminus::ir::Module& module) {
    rebuildCFG(module);
    runO2Early(module);
    promoteModule(module);
    simplifyDefault(module);
    runO2IPO(module);
    promoteModule(module);
    simplifyDefault(module);
    inlineOptimizedModule(module, false);
    omitQuietLeafEnters(module);
    rebuildCFG(module);
    relaxLoopEntersModule(module);
    dropRedundantDirtyModule(module);
    promoteModule(module);
    simplifyDefault(module);
    runO2Middle(module);
    runO2Loops(module);
    hoistModule(module);
    promoteLoopFieldsModule(module);
    dropRedundantDirtyModule(module);
    simplifyDefault(module);
    runArrayLoopChecks(module);
    eraseUnreachableModule(module);
    runSimplifyCFG(module);
    simplifyDefault(module);
    hoistModule(module);
    simplifyDefault(module);
    runLoopVectorize(module);
    hoistModule(module);
    simplifyDefault(module);
    runO2Unroll(module);
    hoistModule(module);
    promoteLoopFieldsModule(module);
    simplifyDefault(module);
    runO2Late(module);
    eraseUnreachableModule(module);
    rebuildCFG(module);
    refreshEnterFrameSizes(module);

    std::string error;
    if (!cminus::ir::verifyModule(module, error)) {
        // 默认管线改写后的 IR 必须仍可校验；失败时停在这里，避免把坏 IR 交给后端。
        throw std::runtime_error("默认优化后 IR 校验失败: " + error);
    }
}

} // namespace backend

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
using cminus::ir::Constant;
using cminus::ir::ConstantAggregate;
using cminus::ir::ConstantAggregateZero;
using cminus::ir::ConstantInt;
using cminus::ir::ConstantPointerNull;
using cminus::ir::Function;
using cminus::ir::GlobalVariable;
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

bool isStringStruct(Type* ty) {
    if (!ty || !ty->isStruct() || ty->fields().size() != 2) return false;
    Type* data = ty->fields()[0];
    Type* len = ty->fields()[1];
    return data && data->isPtr() && data->addrSpace() == 1 &&
           len && len->isInt() && len->bits() == 64;
}

bool isPromotableType(Type* ty) {
    return ty && (ty->isInt() || ty->isFloat() || ty->isVar() || isStringStruct(ty));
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
    seen.reserve(n * 2);
    tree.idom.reserve(n * 2);
    tree.rpoIndex.reserve(n * 2);
    tree.children.reserve(n * 2);
    tree.tin.reserve(n * 2);
    tree.tout.reserve(n * 2);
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

uint64_t mixKey(uint64_t hash, uint64_t value) {
    hash ^= value;
    hash *= 1099511628211ull;
    return hash;
}

uint64_t cseHash(Instruction* inst) {
    uint64_t hash = 1469598103934665603ull;
    hash = mixKey(hash, static_cast<unsigned>(inst->opcode()));
    hash = mixKey(hash, inst->opcode() == Opcode::ICmp
                            ? static_cast<unsigned>(inst->ipred())
                            : 0u);
    const unsigned operands = inst->numOperands();
    if (cminus::ir::isCommutative(inst->opcode()) && operands == 2) {
        Value* first = inst->operand(0);
        Value* second = inst->operand(1);
        if (first && second &&
            reinterpret_cast<uintptr_t>(first) > reinterpret_cast<uintptr_t>(second)) {
            Value* tmp = first;
            first = second;
            second = tmp;
        }
        hash = mixKey(hash, reinterpret_cast<uintptr_t>(first));
        hash = mixKey(hash, reinterpret_cast<uintptr_t>(second));
    } else {
        for (unsigned i = 0; i < operands; ++i)
            hash = mixKey(hash, reinterpret_cast<uintptr_t>(inst->operand(i)));
    }
    hash = mixKey(hash, reinterpret_cast<uintptr_t>(inst->sourceElementType()));
    hash = mixKey(hash, reinterpret_cast<uintptr_t>(inst->type()));
    return hash;
}

// 类型由 Context 唯一化；类型指针相等与比较 Type::key() 等价。
bool sameCse(Instruction* left, Instruction* right) {
    if (left == right) return true;
    if (left->opcode() != right->opcode()) return false;
    if (left->opcode() == Opcode::ICmp && left->ipred() != right->ipred()) return false;
    if (left->sourceElementType() != right->sourceElementType()) return false;
    if (left->type() != right->type()) return false;
    const unsigned operands = left->numOperands();
    if (right->numOperands() != operands) return false;
    if (cminus::ir::isCommutative(left->opcode()) && operands == 2) {
        Value* l0 = left->operand(0);
        Value* l1 = left->operand(1);
        Value* r0 = right->operand(0);
        Value* r1 = right->operand(1);
        return (l0 == r0 && l1 == r1) || (l0 == r1 && l1 == r0);
    }
    for (unsigned i = 0; i < operands; ++i)
        if (left->operand(i) != right->operand(i)) return false;
    return true;
}

struct LoadKey {
    Value* base = nullptr;
    Type* type = nullptr;
    bool operator==(const LoadKey& other) const {
        return base == other.base && type == other.type;
    }
};

struct LoadKeyHash {
    size_t operator()(const LoadKey& key) const {
        uint64_t hash = 1469598103934665603ull;
        hash = mixKey(hash, reinterpret_cast<uintptr_t>(key.base));
        hash = mixKey(hash, reinterpret_cast<uintptr_t>(key.type));
        return static_cast<size_t>(hash);
    }
};

bool cseSafe(Instruction* inst) {
    if (!inst) return false;
    if (cminus::ir::isBinaryOp(inst->opcode()) || cminus::ir::isCast(inst->opcode()))
        return true;
    return inst->opcode() == Opcode::ICmp || inst->opcode() == Opcode::GetElementPtr;
}

bool simplifyExtra(Module& module, Function& fn) {
    bool changed = false;
    for (BasicBlock* bb : fn.blocks()) {
        std::unordered_map<uint64_t, std::vector<Instruction*>> seen;
        std::unordered_map<LoadKey, Value*, LoadKeyHash> seenLoads;
        std::vector<Instruction*> dead;
        std::vector<std::pair<Instruction*, BasicBlock*>> constBr;
        for (Instruction* inst : bb->instructions()) {
            if (Value* folded = foldIdentity(module, inst)) {
                inst->replaceAllUsesWith(folded);
                dead.push_back(inst);
                changed = true;
                continue;
            }
            // 移位硬件已经按位宽掩码。and amt, bits-1 只挡住 IR 层的超宽位移，
            // 选指前剥掉后就能生成立即数移位。
            if ((inst->opcode() == Opcode::Shl || inst->opcode() == Opcode::LShr ||
                 inst->opcode() == Opcode::AShr) &&
                inst->numOperands() >= 2 && inst->type() && inst->type()->isInt()) {
                auto* mask = dynamic_cast<Instruction*>(inst->operand(1));
                if (mask && mask->opcode() == Opcode::And && mask->numOperands() >= 2) {
                    const uint64_t widthMask = inst->type()->bits() - 1u;
                    Value* amount = nullptr;
                    auto* rightMask = asConstInt(mask->operand(1));
                    auto* leftMask = asConstInt(mask->operand(0));
                    if (rightMask && (rightMask->value() & maskOf(mask->type())) == widthMask)
                        amount = mask->operand(0);
                    else if (leftMask && (leftMask->value() & maskOf(mask->type())) == widthMask)
                        amount = mask->operand(1);
                    if (amount && amount->type() && inst->type() &&
                        amount->type()->bits() == inst->type()->bits()) {
                        inst->setOperand(1, amount);
                        changed = true;
                    }
                }
            }
            if (Value* folded = foldICmp(module, inst)) {
                inst->replaceAllUsesWith(folded);
                dead.push_back(inst);
                changed = true;
                continue;
            }
            if (inst->opcode() == Opcode::ExtractValue && inst->numOperands() >= 1 && inst->type()) {
                Value* src = inst->operand(0);
                const unsigned index = static_cast<unsigned>(inst->imm());
                Value* folded = nullptr;
                if (auto* agg = dynamic_cast<ConstantAggregate*>(src)) {
                    if (index < agg->elements().size()) folded = agg->elements()[index];
                } else if (dynamic_cast<ConstantAggregateZero*>(src)) {
                    if (inst->type()->isInt()) folded = module.context().getInt(inst->type(), 0);
                    else if (inst->type()->isPtr()) folded = module.context().getNull(inst->type());
                    else folded = module.context().getZero(inst->type());
                } else {
                    while (auto* insert = dynamic_cast<Instruction*>(src)) {
                        if (insert->opcode() != Opcode::InsertValue || insert->numOperands() < 2)
                            break;
                        if (static_cast<unsigned>(insert->imm()) == index) {
                            folded = insert->operand(1);
                            break;
                        }
                        src = insert->operand(0);
                    }
                }
                if (folded && folded->type() && inst->type()->key() == folded->type()->key()) {
                    inst->replaceAllUsesWith(folded);
                    dead.push_back(inst);
                    changed = true;
                    continue;
                }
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
                const LoadKey key{inst->operand(0), inst->type()};
                auto it = seenLoads.find(key);
                if (it != seenLoads.end()) {
                    inst->replaceAllUsesWith(it->second);
                    dead.push_back(inst);
                    changed = true;
                    continue;
                }
                seenLoads.emplace(key, inst);
            }
            if (cseSafe(inst)) {
                auto& bucket = seen[cseHash(inst)];
                Instruction* duplicate = nullptr;
                for (Instruction* candidate : bucket)
                    if (sameCse(inst, candidate)) {
                        duplicate = candidate;
                        break;
                    }
                if (duplicate) {
                    inst->replaceAllUsesWith(duplicate);
                    dead.push_back(inst);
                    changed = true;
                    continue;
                }
                bucket.push_back(inst);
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
                if (!stored.count(it->first) && !loaded.count(it->first)) {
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
                            if (!stored.count(item.first)) continue;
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
                            if (!stored.count(item.first)) continue;
                            Instruction* load = makeLoad(fn, item.second, fieldPtr[item.first],
                                                         fieldAlign[item.first]);
                            if (after) bb->insertBefore(after, load);
                            else bb->insertBeforeTerminator(load);
                            current[item.first] = load;
                        }
                    }
                }

                outgoing[bb] = current;
                std::unordered_map<Value*, Type*> storedTy;
                std::unordered_map<Value*, unsigned> storedAlign;
                std::unordered_map<Value*, Value*> storedPtr;
                for (const auto& item : fieldTy) {
                    if (!stored.count(item.first)) continue;
                    storedTy[item.first] = item.second;
                    storedAlign[item.first] = fieldAlign[item.first];
                    storedPtr[item.first] = fieldPtr[item.first];
                }
                if (!storedTy.empty())
                    writeBackOnExitEdges(module, fn, bb, loop, storedTy, storedAlign, storedPtr, current);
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

bool quietCountedCall(Instruction* inst) {
    if (!inst || inst->opcode() != Opcode::Call || inst->numOperands() < 1) return false;
    auto* callee = dynamic_cast<Function*>(inst->operand(0));
    if (!callee) return false;
    const std::string& name = callee->name();
    return name == "cm_poll_address" || name == "cm_safepoint" ||
           name == "cm_exc_pending" || name == "cm_exc_pending_fast" ||
           name == "cm_gc_point" || name == "cm_gc_stack_dirty";
}

Instruction* insertBeforeTerm(Function& fn, BasicBlock* bb, Instruction* inst) {
    inst->attachSide(&fn.sideTable());
    if (Instruction* term = terminatorOf(bb)) bb->insertBefore(term, inst);
    else bb->append(inst);
    return inst;
}

Value* stripCasts(Value* value) {
    while (auto* inst = dynamic_cast<Instruction*>(value)) {
        if ((inst->opcode() != Opcode::BitCast && inst->opcode() != Opcode::AddrSpaceCast &&
             inst->opcode() != Opcode::PtrToInt && inst->opcode() != Opcode::IntToPtr) ||
            inst->numOperands() < 1)
            break;
        value = inst->operand(0);
    }
    return value;
}

Value* stripIntCasts(Value* value) {
    while (auto* inst = dynamic_cast<Instruction*>(value)) {
        if ((inst->opcode() != Opcode::ZExt && inst->opcode() != Opcode::SExt &&
             inst->opcode() != Opcode::Trunc) ||
            inst->numOperands() < 1)
            break;
        value = inst->operand(0);
    }
    return value;
}

Value* extractConstField(Value* value) {
    auto* inst = dynamic_cast<Instruction*>(value);
    if (!inst || inst->opcode() != Opcode::ExtractValue || inst->numOperands() < 1) return value;
    auto* agg = dynamic_cast<ConstantAggregate*>(inst->operand(0));
    if (!agg) return value;
    const unsigned index = static_cast<unsigned>(inst->imm());
    if (index >= agg->elements().size()) return value;
    return agg->elements()[index];
}

Value* resolveLenValue(Value* len) {
    len = extractConstField(len);
    auto* inst = dynamic_cast<Instruction*>(len);
    if (inst && inst->opcode() == Opcode::And && inst->numOperands() >= 2) {
        if (asConstInt(inst->operand(0))) len = inst->operand(0);
        else if (asConstInt(inst->operand(1))) len = inst->operand(1);
        else len = inst->operand(0);
        len = extractConstField(len);
    }
    return len;
}

Value* resolveStringData(Value* data) {
    for (int hop = 0; hop < 6; ++hop) {
        Value* next = extractConstField(stripCasts(data));
        if (next == data) break;
        data = next;
    }
    return stripCasts(data);
}

bool readGlobalString(Value* data, std::string& text) {
    data = resolveStringData(data);
    auto* global = dynamic_cast<GlobalVariable*>(data);
    if (!global || !global->isReadOnlyGlobal() || !global->initializer()) return false;
    auto* init = dynamic_cast<ConstantAggregate*>(global->initializer());
    if (!init || init->elements().empty()) return false;
    text.clear();
    for (size_t i = 0; i < init->elements().size(); ++i) {
        auto* byte = dynamic_cast<ConstantInt*>(init->elements()[i]);
        if (!byte) return false;
        if (i + 1 == init->elements().size() && byte->value() == 0) break;
        text.push_back(static_cast<char>(byte->value() & 0xff));
    }
    return true;
}

bool readConstString(Value* data, Value* len, std::string& text) {
    auto* n = asConstInt(resolveLenValue(extractConstField(len)));
    if (!n) {
        len = extractConstField(len);
        n = asConstInt(resolveLenValue(len));
    }
    if (!n || !readGlobalString(data, text)) return false;
    const uint64_t raw = n->value() & 0x7fffffffffffffffULL;
    return raw == text.size();
}

Value* makeStringConstant(Module& module, const std::string& text) {
    Type* strTy = module.context().structTy({module.context().ptrTy(1), module.context().intTy(64)});
    if (text.empty()) {
        return module.context().getAggregate(
            strTy, {module.context().getNull(module.context().ptrTy(1)),
                    module.context().getInt(module.context().intTy(64), 0)});
    }
    std::string name;
    for (unsigned i = 0;; ++i) {
        name = "cm$str$fold$" + std::to_string(i);
        bool used = false;
        for (const auto& global : module.globals()) {
            if (global && global->name() == name) {
                used = true;
                break;
            }
        }
        if (!used) break;
    }
    std::vector<Constant*> bytes;
    bytes.reserve(text.size() + 1);
    Type* i8 = module.context().intTy(8);
    for (unsigned char c : text) bytes.push_back(module.context().getInt(i8, c));
    bytes.push_back(module.context().getInt(i8, 0));
    Type* arrTy = module.context().arrayTy(i8, text.size() + 1);
    auto* global = module.addGlobal(arrTy, name, true);
    global->setInitializer(module.context().getAggregate(arrTy, bytes));
    global->setAlign(1);
    uint64_t tagged = static_cast<uint64_t>(text.size());
    bool ascii = true;
    for (unsigned char c : text) {
        if (c >= 0x80) ascii = false;
    }
    if (ascii) tagged |= 0x8000000000000000ULL;
    return module.context().getAggregate(
        strTy, {global, module.context().getInt(module.context().intTy(64), tagged)});
}

Instruction* uniqueAlloca(Value* ptr) {
    ptr = stripCasts(ptr);
    auto* alloca = dynamic_cast<Instruction*>(ptr);
    if (!alloca || alloca->opcode() != Opcode::Alloca) return nullptr;
    return alloca;
}

bool storeFoldedString(Function& fn, Instruction* call, Value* outPtr, Value* folded) {
    Instruction* alloca = uniqueAlloca(outPtr);
    if (!alloca || !call->parent() || !fn.parent()) return false;
    auto* store = new Instruction(Opcode::Store, fn.parent()->context().voidTy(), 2);
    store->setOperand(0, folded);
    store->setOperand(1, alloca);
    store->setAlign(8);
    call->parent()->insertBefore(call, store);
    store->attachSide(&fn.sideTable());
    return true;
}

bool foldConstantStringCallsFunction(Module& module, Function& fn) {
    bool changed = false;
    for (BasicBlock* bb : fn.blocks()) {
        std::vector<Instruction*> insts = bb->instructions();
        for (Instruction* inst : insts) {
            if (inst->opcode() != Opcode::Call || inst->numOperands() < 1) continue;
            auto* callee = dynamic_cast<Function*>(inst->operand(0));
            if (!callee) continue;
            if (callee->name() == "cm_str_try_append" && inst->numOperands() >= 6) {
                std::string base;
                std::string add;
                if (!readConstString(inst->operand(2), inst->operand(3), base) ||
                    !readConstString(inst->operand(4), inst->operand(5), add))
                    continue;
                Value* folded = makeStringConstant(module, base + add);
                if (!storeFoldedString(fn, inst, inst->operand(1), folded)) continue;
                inst->replaceAllUsesWith(module.context().getInt(module.context().intTy(32), 1));
                eraseInst(bb, inst);
                changed = true;
            } else if (callee->name() == "cm_str_build" && inst->numOperands() >= 4) {
                auto* n = asConstInt(inst->operand(3));
                Instruction* words = uniqueAlloca(inst->operand(2));
                if (!n || n->signedValue() <= 0 || n->signedValue() > 8 || !words) continue;
                std::vector<std::string> pieces(static_cast<size_t>(n->signedValue()));
                std::vector<char> seenData(pieces.size(), 0);
                std::vector<char> seenLen(pieces.size(), 0);
                bool ok = true;
                for (BasicBlock* home : fn.blocks()) {
                    for (Instruction* store : home->instructions()) {
                        if (store->opcode() != Opcode::Store || store->numOperands() < 2) continue;
                        auto* gep = dynamic_cast<Instruction*>(stripCasts(store->operand(1)));
                        if (!gep || gep->opcode() != Opcode::GetElementPtr || gep->numOperands() < 2)
                            continue;
                        if (uniqueAlloca(gep->operand(0)) != words) continue;
                        auto* idx = asConstInt(gep->operand(gep->numOperands() - 1));
                        if (!idx) {
                            ok = false;
                            break;
                        }
                        const int64_t slot = idx->signedValue();
                        if (slot < 0 || slot % 4 > 1) continue;
                        const size_t piece = static_cast<size_t>(slot / 4);
                        if (piece >= pieces.size()) {
                            ok = false;
                            break;
                        }
                        if (slot % 4 == 0) {
                            if (!readGlobalString(store->operand(0), pieces[piece])) ok = false;
                            else seenData[piece] = 1;
                        } else {
                            auto* len = asConstInt(resolveLenValue(store->operand(0)));
                            if (!len) ok = false;
                            else seenLen[piece] = 1;
                            if (len && seenData[piece] &&
                                (len->value() & 0x7fffffffffffffffULL) != pieces[piece].size())
                                ok = false;
                        }
                    }
                    if (!ok) break;
                }
                if (!ok) continue;
                std::string text;
                for (size_t i = 0; i < pieces.size(); ++i) {
                    if (!seenData[i] || !seenLen[i]) {
                        ok = false;
                        break;
                    }
                    text += pieces[i];
                }
                if (!ok) continue;
                Value* folded = makeStringConstant(module, text);
                if (!storeFoldedString(fn, inst, inst->operand(1), folded)) continue;
                eraseInst(bb, inst);
                changed = true;
            }
        }
    }
    return changed;
}

bool foldConstantStringCallsModule(Module& module) {
    bool changed = false;
    for (unsigned round = 0; round < 8; ++round) {
        bool local = false;
        for (const auto& fn : module.functions()) {
            if (fn->isDeclaration()) continue;
            if (foldConstantStringCallsFunction(module, *fn)) local = true;
        }
        if (!local) break;
        changed = true;
    }
    return changed;
}

Value* phiIncoming(Instruction* phi, BasicBlock* pred) {
    if (!phi) return nullptr;
    for (unsigned i = 0; i < phi->incomingBlocks().size(); ++i) {
        if (phi->incomingBlocks()[i] == pred) return phi->operand(i);
    }
    return nullptr;
}

bool matchIvUpdate(Value* next, Instruction* iv, int64_t& step) {
    auto* add = dynamic_cast<Instruction*>(next);
    if (!add || add->opcode() != Opcode::Add || add->numOperands() < 2) return false;
    Value* other = nullptr;
    if (add->operand(0) == iv) other = add->operand(1);
    else if (add->operand(1) == iv) other = add->operand(0);
    auto* c = asConstInt(other);
    if (!c) return false;
    step = c->signedValue();
    return step == 1;
}

Value* boxedPayload(Value* value) {
    if (auto* agg = dynamic_cast<ConstantAggregate*>(value)) {
        if (agg->elements().size() == 2) return agg->elements()[1];
        return nullptr;
    }
    Value* payload = nullptr;
    Value* cur = value;
    for (int hop = 0; hop < 4; ++hop) {
        auto* inst = dynamic_cast<Instruction*>(cur);
        if (!inst || inst->opcode() != Opcode::InsertValue || inst->numOperands() < 2) break;
        if (inst->imm() == 1) payload = inst->operand(1);
        cur = inst->operand(0);
    }
    return payload;
}

bool sameIv(Value* value, Instruction* iv) {
    return value && iv && stripIntCasts(value) == iv;
}

Value* castIntWidth(Module&, Function& fn, BasicBlock* bb, Value* value, Type* ty,
                    bool sign) {
    if (!value || !ty || !value->type() || !value->type()->isInt() || !ty->isInt()) return nullptr;
    if (value->type()->bits() == ty->bits()) return value;
    auto* cast = new Instruction(value->type()->bits() < ty->bits()
                                     ? (sign ? Opcode::SExt : Opcode::ZExt)
                                     : Opcode::Trunc,
                                 ty, 1);
    cast->setOperand(0, value);
    return insertBeforeTerm(fn, bb, cast);
}

Value* asI32(Module& module, Function& fn, BasicBlock* bb, Value* value) {
    if (!value || !value->type() || !value->type()->isInt()) return nullptr;
    if (value->type()->bits() == 32) return value;
    if (value->type()->bits() > 32) {
        auto* tr = new Instruction(Opcode::Trunc, module.context().intTy(32), 1);
        tr->setOperand(0, value);
        return insertBeforeTerm(fn, bb, tr);
    }
    auto* ext = new Instruction(Opcode::SExt, module.context().intTy(32), 1);
    ext->setOperand(0, value);
    return insertBeforeTerm(fn, bb, ext);
}

Value* boxIntLike(Module& module, Function& fn, BasicBlock* bb, Value* sample, Value* payload) {
    Type* varTy = sample && sample->type() ? sample->type() : module.context().varTy();
    Value* wide = payload;
    if (payload && payload->type() && payload->type()->isInt() && payload->type()->bits() != 64) {
        auto* ext = new Instruction(payload->type()->bits() < 64 ? Opcode::SExt : Opcode::Trunc,
                                    module.context().intTy(64), 1);
        ext->setOperand(0, payload);
        wide = insertBeforeTerm(fn, bb, ext);
    }
    auto* boxed = new Instruction(Opcode::InsertValue, varTy, 2);
    boxed->setOperand(0, sample);
    boxed->setOperand(1, wide);
    boxed->setImm(1);
    return insertBeforeTerm(fn, bb, boxed);
}

bool loopHasOnlyCountedExit(const std::unordered_set<BasicBlock*>& loop, BasicBlock* exit) {
    for (BasicBlock* bb : loop) {
        Instruction* term = terminatorOf(bb);
        if (!term) return false;
        for (BasicBlock* succ : term->successors()) {
            if (succ && !loop.count(succ) && succ != exit) return false;
        }
    }
    return true;
}

bool closeCountedLoopsFunction(Module& module, Function& fn) {
    rebuildCFG(fn);
    DomTree tree;
    if (!buildDomTree(fn, tree)) return false;
    std::unordered_map<Instruction*, BasicBlock*> home;
    for (BasicBlock* bb : fn.blocks())
        for (Instruction* inst : bb->instructions()) home[inst] = bb;

    for (BasicBlock* latch : tree.rpo) {
        Instruction* latchTerm = terminatorOf(latch);
        if (!latchTerm) continue;
        for (BasicBlock* header : latchTerm->successors()) {
            if (!dominates(tree, header, latch)) continue;
            std::unordered_set<BasicBlock*> loop;
            collectLoop(header, latch, loop);
            BasicBlock* pre = uniquePreheader(header, loop);
            if (!pre) continue;
            Instruction* headerTerm = terminatorOf(header);
            if (!headerTerm || headerTerm->opcode() != Opcode::CondBr ||
                headerTerm->successors().size() != 2)
                continue;
            BasicBlock* exit = nullptr;
            const bool trueInLoop = loop.count(headerTerm->successors()[0]) != 0;
            const bool falseInLoop = loop.count(headerTerm->successors()[1]) != 0;
            if (!trueInLoop && falseInLoop) exit = headerTerm->successors()[0];
            else if (trueInLoop && !falseInLoop) exit = headerTerm->successors()[1];
            if (!exit || !loopHasOnlyCountedExit(loop, exit)) continue;

            bool bad = false;
            for (BasicBlock* bb : loop) {
                for (Instruction* inst : bb->instructions()) {
                    if (inst->opcode() == Opcode::Store || inst->opcode() == Opcode::Load) {
                        bad = true;
                        break;
                    }
                    if (inst->opcode() == Opcode::Call && !quietCountedCall(inst)) {
                        bad = true;
                        break;
                    }
                }
                if (bad) break;
            }
            if (bad) continue;

            Instruction* iv = nullptr;
            Value* start = nullptr;
            Value* bound = nullptr;
            auto* cmp = dynamic_cast<Instruction*>(headerTerm->operand(0));
            if (!cmp || cmp->opcode() != Opcode::ICmp || cmp->numOperands() < 2) continue;
            const bool continueOnTrue = trueInLoop;
            IPred pred = cmp->ipred();
            Value* lhs = cmp->operand(0);
            Value* rhs = cmp->operand(1);
            if (!continueOnTrue) {
                if (pred == IPred::SLT) pred = IPred::SGE;
                else if (pred == IPred::SGE) pred = IPred::SLT;
                else continue;
            }
            if (pred != IPred::SLT) continue;

            for (Instruction* inst : header->instructions()) {
                if (inst->opcode() != Opcode::Phi) break;
                if (!inst->type() || !inst->type()->isInt() || inst->type()->bits() != 32) continue;
                if (lhs != inst) continue;
                Value* init = phiIncoming(inst, pre);
                Value* next = phiIncoming(inst, latch);
                int64_t step = 0;
                if (!init || !next || !matchIvUpdate(next, inst, step)) continue;
                if (!valueOutsideLoop(rhs, loop, home) || !valueOutsideLoop(init, loop, home))
                    continue;
                iv = inst;
                start = init;
                bound = rhs;
                break;
            }
            if (!iv || !start || !bound) continue;

            struct PhiPlan {
                Instruction* phi = nullptr;
                enum Kind { Iv, Add, Series, Last, Invariant } kind = Invariant;
                Value* addend = nullptr;
            };
            std::vector<PhiPlan> plans;
            bool closedAll = true;
            for (Instruction* inst : header->instructions()) {
                if (inst->opcode() != Opcode::Phi) break;
                Value* init = phiIncoming(inst, pre);
                Value* next = phiIncoming(inst, latch);
                if (!init || !next) {
                    closedAll = false;
                    break;
                }
                PhiPlan plan;
                plan.phi = inst;
                if (inst == iv) {
                    plan.kind = PhiPlan::Iv;
                    plans.push_back(plan);
                    continue;
                }
                auto* add = dynamic_cast<Instruction*>(next);
                if (add && add->opcode() == Opcode::Add && inst->type() && inst->type()->isInt()) {
                    Value* inv = nullptr;
                    if (add->operand(0) == inst) inv = add->operand(1);
                    else if (add->operand(1) == inst) inv = add->operand(0);
                    if (inv && valueOutsideLoop(inv, loop, home)) {
                        plan.kind = PhiPlan::Add;
                        plan.addend = inv;
                        plans.push_back(plan);
                        continue;
                    }
                    // s += iv 或 s += zext/sext(iv)：IV 从非负常量起步时收成
                    // trips*start + trips*(trips-1)/2，避免和 clang 的闭式差出一个数量级。
                    auto* startConst = asConstInt(start);
                    if (inv && sameIv(inv, iv) && startConst && startConst->signedValue() >= 0) {
                        plan.kind = PhiPlan::Series;
                        plan.addend = inv;
                        plans.push_back(plan);
                        continue;
                    }
                }
                if (sameIv(next, iv) || sameIv(boxedPayload(next), iv)) {
                    Value* initInt = inst->type() && inst->type()->isInt() ? init : boxedPayload(init);
                    if (!initInt || !initInt->type() || !initInt->type()->isInt()) {
                        closedAll = false;
                        break;
                    }
                    plan.kind = PhiPlan::Last;
                    plans.push_back(plan);
                    continue;
                }
                if (next == inst || (valueOutsideLoop(next, loop, home) && next == init)) {
                    plan.kind = PhiPlan::Invariant;
                    plans.push_back(plan);
                    continue;
                }
                closedAll = false;
                break;
            }
            if (!closedAll) continue;

            Type* i32 = module.context().intTy(32);
            auto* gt = new Instruction(Opcode::ICmp, module.context().intTy(1), 2);
            gt->setIpred(IPred::SGT);
            gt->setOperand(0, bound);
            gt->setOperand(1, start);
            insertBeforeTerm(fn, pre, gt);
            auto* diff = new Instruction(Opcode::Sub, i32, 2);
            diff->setOperand(0, bound);
            diff->setOperand(1, start);
            insertBeforeTerm(fn, pre, diff);
            auto* trips = new Instruction(Opcode::Select, i32, 3);
            trips->setOperand(0, gt);
            trips->setOperand(1, diff);
            trips->setOperand(2, module.context().getInt(i32, 0));
            insertBeforeTerm(fn, pre, trips);
            auto* ivExit = new Instruction(Opcode::Add, i32, 2);
            ivExit->setOperand(0, start);
            ivExit->setOperand(1, trips);
            insertBeforeTerm(fn, pre, ivExit);
            auto* lastIv = new Instruction(Opcode::Sub, i32, 2);
            lastIv->setOperand(0, ivExit);
            lastIv->setOperand(1, module.context().getInt(i32, 1));
            insertBeforeTerm(fn, pre, lastIv);
            auto* ran = new Instruction(Opcode::ICmp, module.context().intTy(1), 2);
            ran->setIpred(IPred::SGT);
            ran->setOperand(0, trips);
            ran->setOperand(1, module.context().getInt(i32, 0));
            insertBeforeTerm(fn, pre, ran);

            for (const PhiPlan& plan : plans) {
                Value* closed = nullptr;
                Value* init = phiIncoming(plan.phi, pre);
                if (plan.kind == PhiPlan::Iv) {
                    closed = ivExit;
                } else if (plan.kind == PhiPlan::Add) {
                    auto* mul = new Instruction(Opcode::Mul, plan.phi->type(), 2);
                    mul->setOperand(0, plan.addend);
                    mul->setOperand(1, trips);
                    insertBeforeTerm(fn, pre, mul);
                    auto* sum = new Instruction(Opcode::Add, plan.phi->type(), 2);
                    sum->setOperand(0, init);
                    sum->setOperand(1, mul);
                    closed = insertBeforeTerm(fn, pre, sum);
                } else if (plan.kind == PhiPlan::Series) {
                    Type* i64 = module.context().intTy(64);
                    Type* phiTy = plan.phi->type();
                    Value* startAdd = start;
                    if (plan.addend != iv) {
                        startAdd = castIntWidth(module, fn, pre, start, plan.addend->type(), false);
                    }
                    Value* trips64 = castIntWidth(module, fn, pre, trips, i64, false);
                    Value* start64 = castIntWidth(module, fn, pre, startAdd, i64, false);
                    if (!startAdd || !trips64 || !start64 || !phiTy) continue;
                    auto* minusOne = new Instruction(Opcode::Sub, i64, 2);
                    minusOne->setOperand(0, trips64);
                    minusOne->setOperand(1, module.context().getInt(i64, 1));
                    insertBeforeTerm(fn, pre, minusOne);
                    auto* pair = new Instruction(Opcode::Mul, i64, 2);
                    pair->setOperand(0, trips64);
                    pair->setOperand(1, minusOne);
                    insertBeforeTerm(fn, pre, pair);
                    auto* half = new Instruction(Opcode::LShr, i64, 2);
                    half->setOperand(0, pair);
                    half->setOperand(1, module.context().getInt(i64, 1));
                    insertBeforeTerm(fn, pre, half);
                    auto* base = new Instruction(Opcode::Mul, i64, 2);
                    base->setOperand(0, trips64);
                    base->setOperand(1, start64);
                    insertBeforeTerm(fn, pre, base);
                    auto* series64 = new Instruction(Opcode::Add, i64, 2);
                    series64->setOperand(0, base);
                    series64->setOperand(1, half);
                    insertBeforeTerm(fn, pre, series64);
                    Value* series = castIntWidth(module, fn, pre, series64, phiTy, false);
                    if (!series) continue;
                    auto* sum = new Instruction(Opcode::Add, phiTy, 2);
                    sum->setOperand(0, init);
                    sum->setOperand(1, series);
                    closed = insertBeforeTerm(fn, pre, sum);
                } else if (plan.kind == PhiPlan::Last) {
                    Value* initInt = plan.phi->type() && plan.phi->type()->isInt()
                                         ? init
                                         : boxedPayload(init);
                    initInt = asI32(module, fn, pre, initInt);
                    if (!initInt) continue;
                    auto* pick = new Instruction(Opcode::Select, i32, 3);
                    pick->setOperand(0, ran);
                    pick->setOperand(1, lastIv);
                    pick->setOperand(2, initInt);
                    insertBeforeTerm(fn, pre, pick);
                    closed = plan.phi->type() && plan.phi->type()->isInt()
                                 ? static_cast<Value*>(pick)
                                 : boxIntLike(module, fn, pre, init, pick);
                } else {
                    closed = init;
                }
                plan.phi->replaceAllUsesWith(closed);
            }

            Instruction* preTerm = terminatorOf(pre);
            if (!preTerm) return false;
            preTerm->replaceSuccessor(header, exit);
            for (Instruction* inst : exit->instructions()) {
                if (inst->opcode() != Opcode::Phi) break;
                for (unsigned i = 0; i < inst->incomingBlocks().size(); ++i) {
                    if (inst->incomingBlocks()[i] == header) inst->setIncomingBlock(i, pre);
                }
            }
            rebuildCFG(fn);
            repairPhis(module, fn);
            return true;
        }
    }
    return false;
}

bool closeCountedLoopsModule(Module& module) {
    bool changed = false;
    for (const auto& fn : module.functions()) {
        if (fn->isDeclaration()) continue;
        for (unsigned n = 0; n < 16 && closeCountedLoopsFunction(module, *fn); ++n)
            changed = true;
    }
    return changed;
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

// 定长局部数组若只被写成常量，每次调用都重新填表是白做的。
// 收成只读全局后，SHA 这类内核不必在热路径上反复写 k[64]。
bool hoistConstantStackArraysFunction(Module& module, Function& fn) {
    BasicBlock* entry = fn.entry();
    if (!entry) return false;
    bool changed = false;
    std::vector<Instruction*> allocas;
    for (BasicBlock* bb : fn.blocks()) {
        for (Instruction* inst : bb->instructions()) {
            if (inst->opcode() == Opcode::Alloca) allocas.push_back(inst);
        }
    }
    unsigned serial = 0;
    for (Instruction* alloca : allocas) {
        Type* elem = alloca->sourceElementType();
        const int64_t count = alloca->imm();
        if (!elem || !elem->isInt() || count < 2 || count > 256) continue;

        std::vector<Instruction*> derived;
        std::vector<Instruction*> stores;
        bool bad = false;
        bool sawZeroFill = false;
        std::vector<Value*> work;
        std::unordered_set<Value*> seen;
        work.push_back(alloca);
        seen.insert(alloca);
        while (!work.empty() && !bad) {
            Value* cur = work.back();
            work.pop_back();
            for (cminus::ir::Use* use = cur->useBegin(); use; use = use->next()) {
                auto* user = dynamic_cast<Instruction*>(use->user());
                if (!user) {
                    bad = true;
                    break;
                }
                if (user->opcode() == Opcode::GetElementPtr && user->numOperands() == 2 &&
                    user->operand(0) == cur) {
                    if (seen.insert(user).second) {
                        derived.push_back(user);
                        work.push_back(user);
                    }
                    continue;
                }
                if ((user->opcode() == Opcode::BitCast || user->opcode() == Opcode::AddrSpaceCast) &&
                    user->numOperands() >= 1 && user->operand(0) == cur) {
                    if (seen.insert(user).second) work.push_back(user);
                    continue;
                }
                if (user->opcode() == Opcode::Load && user->numOperands() >= 1 &&
                    user->operand(0) == cur) {
                    continue;
                }
                if (user->opcode() == Opcode::Store && user->numOperands() >= 2 &&
                    user->operand(1) == cur) {
                    stores.push_back(user);
                    continue;
                }
                bad = true;
                break;
            }
        }
        if (bad || stores.empty()) continue;

        std::vector<ConstantInt*> table(static_cast<size_t>(count), nullptr);
        for (Instruction* store : stores) {
            auto* value = asConstInt(store->operand(0));
            if (!value) {
                bad = true;
                break;
            }
            auto* gep = dynamic_cast<Instruction*>(store->operand(1));
            if (!gep || gep->opcode() != Opcode::GetElementPtr || gep->numOperands() < 2) {
                bad = true;
                break;
            }
            if (auto* index = asConstInt(gep->operand(gep->numOperands() - 1))) {
                const int64_t at = index->signedValue();
                if (at < 0 || at >= count) {
                    bad = true;
                    break;
                }
                table[static_cast<size_t>(at)] = value;
            } else if (value->value() == 0) {
                sawZeroFill = true;
            } else {
                bad = true;
                break;
            }
        }
        if (bad) continue;
        bool complete = true;
        for (ConstantInt* item : table) {
            if (!item) complete = false;
        }
        if (!complete && !sawZeroFill) continue;

        Type* arrayTy = module.context().arrayTy(elem, static_cast<uint64_t>(count));
        std::vector<Constant*> init;
        init.reserve(static_cast<size_t>(count));
        for (int64_t i = 0; i < count; ++i) {
            ConstantInt* item = table[static_cast<size_t>(i)];
            init.push_back(item ? item : module.context().getInt(elem, 0));
        }
        const std::string name = "cm$ctab$" + fn.name() + "$" + std::to_string(++serial);
        GlobalVariable* global = module.addGlobal(arrayTy, name, true);
        global->setInitializer(module.context().getAggregate(arrayTy, init));
        global->setAlign(alloca->align() ? alloca->align() : 4);

        auto* cast = new Instruction(Opcode::AddrSpaceCast, alloca->type(), 1);
        cast->attachSide(&fn.sideTable());
        cast->setOperand(0, global);
        entry->insertBeforeFirstNonAlloca(cast);

        for (Instruction* store : stores) {
            BasicBlock* home = store->parent();
            if (!home) continue;
            store->dropAllReferences();
            home->erase(store);
        }
        alloca->replaceAllUsesWith(cast);
        if (alloca->useEmpty()) {
            alloca->dropAllReferences();
            if (alloca->parent()) alloca->parent()->erase(alloca);
        }
        changed = true;
    }
    return changed;
}

bool hoistConstantStackArraysModule(Module& module) {
    bool changed = false;
    for (const auto& fn : module.functions()) {
        if (fn->isDeclaration()) continue;
        if (hoistConstantStackArraysFunction(module, *fn)) changed = true;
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
    // 先去掉纯计算叶的入口，rotr/ch/maj 这类热函数才能按默认门槛内联。
    omitQuietLeafEnters(module);
    rebuildCFG(module);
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
    promoteModule(module);
    simplifyDefault(module);
    foldConstantStringCallsModule(module);
    promoteModule(module);
    simplifyDefault(module);
    eraseUnreachableModule(module);
    runSimplifyCFG(module);
    simplifyDefault(module);
    foldConstantStringCallsModule(module);
    promoteModule(module);
    simplifyDefault(module);
    eraseUnreachableModule(module);
    runSimplifyCFG(module);
    simplifyDefault(module);
    closeCountedLoopsModule(module);
    simplifyDefault(module);
    hoistConstantStackArraysModule(module);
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
    promoteModule(module);
    simplifyDefault(module);
    foldConstantStringCallsModule(module);
    promoteModule(module);
    simplifyDefault(module);
    eraseUnreachableModule(module);
    runSimplifyCFG(module);
    simplifyDefault(module);
    closeCountedLoopsModule(module);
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

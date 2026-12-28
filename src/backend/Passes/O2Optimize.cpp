#include "O2Optimize.h"
#include "KeyFormat.h"

#include "../../ir/Instruction.h"
#include "../../ir/Module.h"
#include "../../ir/Type.h"
#include "../../ir/Value.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace backend {
namespace {

using cminus::ir::Argument;
using cminus::ir::BasicBlock;
using cminus::ir::Constant;
using cminus::ir::ConstantAggregate;
using cminus::ir::ConstantAggregateZero;
using cminus::ir::ConstantFP;
using cminus::ir::ConstantInt;
using cminus::ir::ConstantPointerNull;
using cminus::ir::Function;
using cminus::ir::IPred;
using cminus::ir::Instruction;
using cminus::ir::Module;
using cminus::ir::Opcode;
using cminus::ir::Type;
using cminus::ir::Use;
using cminus::ir::User;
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

ConstantInt* asConstInt(Value* v) { return dynamic_cast<ConstantInt*>(v); }
Function* asFunction(Value* v) { return dynamic_cast<Function*>(v); }
Instruction* asInst(Value* v) {
    return v && v->isInstruction() ? static_cast<Instruction*>(v) : nullptr;
}

uint64_t maskOf(Type* ty) {
    if (!ty || !ty->isInt()) return ~uint64_t{0};
    const unsigned bits = ty->bits();
    return bits >= 64 ? ~uint64_t{0} : ((uint64_t{1} << bits) - 1);
}

bool sameType(Type* a, Type* b) {
    return a && b && a->key() == b->key();
}

Instruction* makeBr(Module& module, Function& fn, BasicBlock* dest) {
    auto* br = new Instruction(Opcode::Br, module.context().voidTy(), 0);
    br->attachSide(&fn.sideTable());
    br->addSuccessor(dest);
    return br;
}

Instruction* makeCondBr(Module& module, Function& fn, Value* cond,
                        BasicBlock* yes, BasicBlock* no) {
    auto* br = new Instruction(Opcode::CondBr, module.context().voidTy(), 1);
    br->attachSide(&fn.sideTable());
    br->setOperand(0, cond);
    br->addSuccessor(yes);
    br->addSuccessor(no);
    return br;
}

Instruction* makeBin(Module& module, Function& fn, BasicBlock* bb, Opcode op, Type* ty,
                     Value* lhs, Value* rhs) {
    auto* bin = new Instruction(op, ty, 2);
    bin->attachSide(&fn.sideTable());
    bin->setOperand(0, lhs);
    bin->setOperand(1, rhs);
    Instruction* term = terminatorOf(bb);
    if (term) bb->insertBefore(term, bin);
    else bb->append(bin);
    return bin;
}

Instruction* makeCmp(Module& module, Function& fn, BasicBlock* bb, IPred pred,
                     Value* lhs, Value* rhs) {
    auto* cmp = new Instruction(Opcode::ICmp, module.context().intTy(1), 2);
    cmp->attachSide(&fn.sideTable());
    cmp->setIpred(pred);
    cmp->setOperand(0, lhs);
    cmp->setOperand(1, rhs);
    Instruction* term = terminatorOf(bb);
    if (term) bb->insertBefore(term, cmp);
    else bb->append(cmp);
    return cmp;
}

void replaceTerminator(BasicBlock* bb, Instruction* next) {
    Instruction* term = terminatorOf(bb);
    if (term) {
        bb->insertBefore(term, next);
        eraseInst(bb, term);
    } else {
        bb->append(next);
    }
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

void repairModule(Module& module) {
    rebuildCFG(module);
    for (const auto& fn : module.functions()) {
        if (!fn->isDeclaration()) repairPhis(module, *fn);
    }
    rebuildCFG(module);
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
    if (!tree.idom.count(entry)) return false;
    for (BasicBlock* bb : tree.rpo) {
        if (bb == entry) continue;
        BasicBlock* parent = tree.idom[bb];
        if (parent && parent != bb) tree.children[parent].push_back(bb);
    }
    // 支配树欧拉区间：查询变成两次比较，避免每次沿 idom 链走哈希表。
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
    return true;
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

BasicBlock* homeOf(Function& fn, Instruction* inst) {
    if (!inst) return nullptr;
    if (inst->parent() && inst->parent()->parent() == &fn) return inst->parent();
    for (BasicBlock* bb : fn.blocks()) {
        for (Instruction* cur : bb->instructions())
            if (cur == inst) return bb;
    }
    return nullptr;
}

bool instDominates(const DomTree& tree, Function& fn, Instruction* a, Instruction* b) {
    if (!a || !b) return false;
    BasicBlock* ba = homeOf(fn, a);
    BasicBlock* bb = homeOf(fn, b);
    if (!ba || !bb) return false;
    if (ba != bb) return dominates(tree, ba, bb);
    for (Instruction* inst : ba->instructions()) {
        if (inst == a) return true;
        if (inst == b) return false;
    }
    return false;
}

Value* foldIntBinary(Module& module, Opcode op, Value* lhs, Value* rhs, Type* ty) {
    auto* cl = asConstInt(lhs);
    auto* cr = asConstInt(rhs);
    if (!cl || !cr || !ty || !ty->isInt()) return nullptr;
    const unsigned bits = ty->bits();
    const uint64_t mask = maskOf(ty);
    const uint64_t a = cl->value() & mask;
    const uint64_t b = cr->value() & mask;
    uint64_t r = 0;
    switch (op) {
        case Opcode::Add: r = (a + b) & mask; break;
        case Opcode::Sub: r = (a - b) & mask; break;
        case Opcode::Mul: r = (a * b) & mask; break;
        case Opcode::And: r = a & b; break;
        case Opcode::Or: r = a | b; break;
        case Opcode::Xor: r = a ^ b; break;
        case Opcode::Shl: r = (b >= bits) ? 0 : ((a << (b & 63)) & mask); break;
        case Opcode::LShr: r = (b >= bits) ? 0 : (a >> (b & 63)); break;
        case Opcode::AShr: {
            if (b >= bits) r = (a & (uint64_t{1} << (bits - 1))) ? mask : 0;
            else r = static_cast<uint64_t>(cl->signedValue() >> (b & 63)) & mask;
            break;
        }
        case Opcode::UDiv: r = b == 0 ? 0 : (a / b); break;
        case Opcode::URem: r = b == 0 ? 0 : (a % b); break;
        case Opcode::SDiv: {
            if (b == 0) r = 0;
            else {
                const int64_t sa = cl->signedValue();
                const int64_t sb = cr->signedValue();
                r = static_cast<uint64_t>(sa / sb) & mask;
            }
            break;
        }
        case Opcode::SRem: {
            if (b == 0) r = 0;
            else {
                const int64_t sa = cl->signedValue();
                const int64_t sb = cr->signedValue();
                r = static_cast<uint64_t>(sa % sb) & mask;
            }
            break;
        }
        default: return nullptr;
    }
    return module.context().getInt(ty, r);
}

Value* foldICmp(Module& module, Instruction* inst) {
    if (!inst || inst->opcode() != Opcode::ICmp || inst->numOperands() < 2) return nullptr;
    Type* ty = inst->type();
    if (!ty || !ty->isInt()) return nullptr;
    Value* lhs = inst->operand(0);
    Value* rhs = inst->operand(1);
    // Object allocation returns a valid reference on the normal path.
    if (auto* alloc = asInst(lhs)) {
        if (alloc->opcode() == Opcode::Call && alloc->numOperands() == 3 &&
            dynamic_cast<ConstantPointerNull*>(rhs) &&
            (inst->ipred() == IPred::NE || inst->ipred() == IPred::EQ)) {
            auto* callee = dynamic_cast<Function*>(alloc->operand(0));
            if (callee && callee->name() == "cm_alloc")
                return module.context().getInt(ty, inst->ipred() == IPred::NE);
        }
    }
    auto* cl = asConstInt(lhs);
    auto* cr = asConstInt(rhs);
    if (cl && cr && lhs->type() && lhs->type()->isInt()) {
        const uint64_t mask = maskOf(lhs->type());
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

bool foldConstBranches(Module& module, Function& fn) {
    bool changed = false;
    for (BasicBlock* bb : fn.blocks()) {
        Instruction* term = terminatorOf(bb);
        if (!term) continue;
        if (term->opcode() == Opcode::CondBr && term->numOperands() >= 1 &&
            term->successors().size() == 2) {
            auto* c = asConstInt(term->operand(0));
            if (!c) continue;
            BasicBlock* dest = c->value() ? term->successors()[0] : term->successors()[1];
            replaceTerminator(bb, makeBr(module, fn, dest));
            changed = true;
        } else if (term->opcode() == Opcode::Switch && term->numOperands() >= 1 &&
                   !term->successors().empty()) {
            auto* c = asConstInt(term->operand(0));
            if (!c) continue;
            BasicBlock* dest = term->successors().back();
            // i1 的 signedValue 会把 true 收成 -1，而 case 里存的是 1。按位宽比较。
            const uint64_t mask = maskOf(c->type());
            const uint64_t v = c->value() & mask;
            for (unsigned i = 0; i < term->caseValues().size() && i + 1 < term->successors().size();
                 ++i) {
                if ((static_cast<uint64_t>(term->caseValues()[i]) & mask) == v) {
                    dest = term->successors()[i];
                    break;
                }
            }
            replaceTerminator(bb, makeBr(module, fn, dest));
            changed = true;
        } else if (term->opcode() == Opcode::CondBr && term->successors().size() == 2 &&
                   term->successors()[0] == term->successors()[1]) {
            replaceTerminator(bb, makeBr(module, fn, term->successors()[0]));
            changed = true;
        }
    }
    return changed;
}

bool mergeTrivialBlocks(Function& fn) {
    bool changed = false;
    std::vector<BasicBlock*> blocks;
    for (BasicBlock* bb : fn.blocks()) blocks.push_back(bb);
    for (BasicBlock* bb : blocks) {
        Instruction* term = terminatorOf(bb);
        if (!term || term->opcode() != Opcode::Br || term->successors().size() != 1) continue;
        BasicBlock* succ = term->successors()[0];
        if (!succ || succ == bb || succ == fn.entry()) continue;
        if (succ->predecessors().size() != 1 || succ->predecessors()[0] != bb) continue;

        std::vector<Instruction*> phis;
        for (Instruction* inst : succ->instructions()) {
            if (inst->opcode() != Opcode::Phi) break;
            phis.push_back(inst);
        }
        bool phiOk = true;
        for (Instruction* phi : phis) {
            if (phi->numOperands() != 1 || !phi->operand(0)) { phiOk = false; break; }
        }
        if (!phiOk) continue;
        for (Instruction* phi : phis) {
            phi->replaceAllUsesWith(phi->operand(0));
            eraseInst(succ, phi);
        }

        Instruction* succTerm = terminatorOf(succ);
        std::vector<Instruction*> move;
        for (Instruction* inst : succ->instructions()) {
            if (inst == succTerm) break;
            move.push_back(inst);
        }
        eraseInst(bb, term);
        for (Instruction* inst : move) succ->transferTo(bb, inst);
        if (succTerm) {
            succ->transferTo(bb, succTerm);
            for (BasicBlock* next : succTerm->successors()) {
                if (!next) continue;
                for (Instruction* inst : next->instructions()) {
                    if (inst->opcode() != Opcode::Phi) break;
                    for (unsigned i = 0; i < inst->incomingBlocks().size(); ++i) {
                        if (inst->incomingBlocks()[i] == succ) inst->setIncomingBlock(i, bb);
                    }
                }
            }
        }
        if (succ->instructions().empty()) {
            auto* unreachable = new Instruction(Opcode::Unreachable, succ->parent()->parent()->context().voidTy(), 0);
            unreachable->attachSide(&fn.sideTable());
            succ->append(unreachable);
        }
        changed = true;
    }
    return changed;
}

bool simplifyCFGFunction(Module& module, Function& fn) {
    bool changed = false;
    for (unsigned round = 0; round < 8; ++round) {
        rebuildCFG(fn);
        bool local = foldConstBranches(module, fn);
        rebuildCFG(fn);
        if (mergeTrivialBlocks(fn)) local = true;
        if (!local) break;
        changed = true;
        repairPhis(module, fn);
    }
    return changed;
}

bool simplifyCFGModule(Module& module) {
    bool changed = false;
    for (const auto& fn : module.functions()) {
        if (fn->isDeclaration()) continue;
        if (simplifyCFGFunction(module, *fn)) changed = true;
    }
    if (changed) repairModule(module);
    return changed;
}

bool onlyDirectCalls(Function* fn) {
    if (!fn) return false;
    for (Use* u = fn->useBegin(); u; u = u->next()) {
        auto* call = dynamic_cast<Instruction*>(u->user());
        if (!call || call->opcode() != Opcode::Call || call->numOperands() < 1 ||
            call->operand(0) != fn)
            return false;
    }
    return true;
}

void collectCallSites(Module& module, Function* callee,
                      std::vector<Instruction*>& sites) {
    sites.clear();
    for (const auto& fn : module.functions()) {
        if (fn->isDeclaration()) continue;
        for (BasicBlock* bb : fn->blocks()) {
            for (Instruction* inst : bb->instructions()) {
                if (inst->opcode() == Opcode::Call && inst->numOperands() >= 1 &&
                    inst->operand(0) == callee)
                    sites.push_back(inst);
            }
        }
    }
}

bool ipsccpModule(Module& module) {
    bool changed = false;
    for (const auto& fn : module.functions()) {
        if (fn->isDeclaration() || !onlyDirectCalls(fn.get())) continue;
        if (fn->name() == "cm$main" || fn->name() == "cm_main") continue;
        std::vector<Instruction*> sites;
        collectCallSites(module, fn.get(), sites);
        if (sites.empty()) continue;
        for (unsigned i = 0; i < fn->argumentCount(); ++i) {
            Argument* arg = fn->argument(i);
            if (!arg || !arg->type() || !(arg->type()->isInt() || arg->type()->isPtr()))
                continue;
            Value* agreed = nullptr;
            bool ok = true;
            for (Instruction* call : sites) {
                if (i + 1 >= call->numOperands() || !call->operand(i + 1) ||
                    !call->operand(i + 1)->isConstant()) {
                    ok = false;
                    break;
                }
                if (!agreed) agreed = call->operand(i + 1);
                else if (agreed != call->operand(i + 1)) {
                    auto* a = asConstInt(agreed);
                    auto* b = asConstInt(call->operand(i + 1));
                    if (!a || !b || a->value() != b->value() ||
                        !sameType(a->type(), b->type())) {
                        ok = false;
                        break;
                    }
                }
            }
            if (!ok || !agreed) continue;
            arg->replaceAllUsesWith(agreed);
            changed = true;
        }
    }
    return changed;
}

bool globalOptModule(Module& module) {
    bool changed = false;
    for (const auto& g : module.globals()) {
        if (!g->isReadOnlyGlobal() || !g->initializer()) continue;
        Constant* init = g->initializer();
        if (!dynamic_cast<ConstantInt*>(init) && !dynamic_cast<ConstantFP*>(init) &&
            !dynamic_cast<ConstantPointerNull*>(init) &&
            !dynamic_cast<ConstantAggregateZero*>(init))
            continue;
        std::vector<Instruction*> loads;
        for (Use* u = g->useBegin(); u; u = u->next()) {
            auto* inst = dynamic_cast<Instruction*>(u->user());
            if (!inst) continue;
            if (inst->opcode() == Opcode::Load && inst->numOperands() >= 1 &&
                inst->operand(0) == g.get() && sameType(inst->type(), init->type()))
                loads.push_back(inst);
        }
        for (Instruction* load : loads) {
            load->replaceAllUsesWith(init);
            changed = true;
        }
    }
    if (!changed) return false;
    for (const auto& fn : module.functions()) {
        if (fn->isDeclaration()) continue;
        for (BasicBlock* bb : fn->blocks()) {
            std::vector<Instruction*> dead;
            for (Instruction* inst : bb->instructions()) {
                if (inst->opcode() == Opcode::Load && inst->useEmpty()) dead.push_back(inst);
            }
            for (Instruction* inst : dead) eraseInst(bb, inst);
        }
    }
    return true;
}

Value* valueOnEdge(Value* v, BasicBlock* from) {
    auto* phi = dynamic_cast<Instruction*>(v);
    if (!phi || phi->opcode() != Opcode::Phi) return v;
    for (unsigned i = 0; i < phi->incomingBlocks().size(); ++i) {
        if (phi->incomingBlocks()[i] == from) return phi->operand(i);
    }
    return v;
}

bool destHasPhi(BasicBlock* bb) {
    if (!bb || bb->instructions().empty()) return false;
    return bb->instructions().front()->opcode() == Opcode::Phi;
}

bool jumpThreadFunction(Module& module, Function& fn) {
    rebuildCFG(fn);
    bool changed = false;
    for (BasicBlock* pred : fn.blocks()) {
        Instruction* term = terminatorOf(pred);
        if (!term || term->opcode() != Opcode::Br || term->successors().size() != 1) continue;
        BasicBlock* mid = term->successors()[0];
        if (!mid || mid == pred) continue;
        Instruction* midTerm = terminatorOf(mid);
        if (!midTerm || midTerm->opcode() != Opcode::CondBr || midTerm->numOperands() < 1 ||
            midTerm->successors().size() != 2)
            continue;
        // 只跳过纯分支或仅供该分支使用的条件 phi，避免跳过副作用或其他路径需要的定义。
        const auto& body = mid->instructions();
        if (body.size() != 1 &&
            !(body.size() == 2 && body.front()->opcode() == Opcode::Phi &&
              body.front() == midTerm->operand(0) && !body.front()->useBegin()->next())) continue;
        Value* cond = valueOnEdge(midTerm->operand(0), pred);
        auto* c = asConstInt(cond);
        if (!c) continue;
        BasicBlock* dest = c->value() ? midTerm->successors()[0] : midTerm->successors()[1];
        if (!dest || destHasPhi(dest)) continue;
        replaceTerminator(pred, makeBr(module, fn, dest));
        changed = true;
    }
    if (changed) repairPhis(module, fn);
    return changed;
}

bool jumpThreadModule(Module& module) {
    bool changed = false;
    for (const auto& fn : module.functions()) {
        if (fn->isDeclaration()) continue;
        if (jumpThreadFunction(module, *fn)) changed = true;
    }
    return changed;
}

bool cvpFunction(Module& module, Function& fn) {
    rebuildCFG(fn);
    DomTree tree;
    if (!buildDomTree(fn, tree)) return false;
    bool changed = false;
    for (BasicBlock* pred : fn.blocks()) {
        Instruction* term = terminatorOf(pred);
        if (!term || term->opcode() != Opcode::CondBr || term->numOperands() < 1 ||
            term->successors().size() != 2)
            continue;
        auto* cmp = dynamic_cast<Instruction*>(term->operand(0));
        if (!cmp || cmp->opcode() != Opcode::ICmp) continue;
        for (unsigned edge = 0; edge < 2; ++edge) {
            BasicBlock* dest = term->successors()[edge];
            if (!dest || dest->predecessors().size() != 1) continue;
            const bool truth = edge == 0;
            for (Instruction* inst : dest->instructions()) {
                if (inst->opcode() != Opcode::ICmp || inst->numOperands() < 2) continue;
                if (inst->operand(0) != cmp->operand(0) || inst->operand(1) != cmp->operand(1))
                    continue;
                if (inst->ipred() != cmp->ipred()) continue;
                if (!dominates(tree, dest, homeOf(fn, inst)) && homeOf(fn, inst) != dest)
                    continue;
                inst->replaceAllUsesWith(module.context().getInt(inst->type(), truth ? 1 : 0));
                changed = true;
            }
        }
    }
    if (!changed) return false;
    for (BasicBlock* bb : fn.blocks()) {
        std::vector<Instruction*> dead;
        for (Instruction* inst : bb->instructions()) {
            if (inst->opcode() == Opcode::ICmp && inst->useEmpty()) dead.push_back(inst);
        }
        for (Instruction* inst : dead) eraseInst(bb, inst);
    }
    return true;
}

bool cvpModule(Module& module) {
    bool changed = false;
    for (const auto& fn : module.functions()) {
        if (fn->isDeclaration()) continue;
        if (cvpFunction(module, *fn)) changed = true;
    }
    return changed;
}

bool constraintFunction(Module& module, Function& fn) {
    bool changed = false;
    for (BasicBlock* bb : fn.blocks()) {
        std::unordered_map<std::string, Value*> known;
        for (Instruction* inst : bb->instructions()) {
            if (inst->opcode() != Opcode::ICmp || inst->numOperands() < 2) continue;
            if (Value* folded = foldICmp(module, inst)) {
                inst->replaceAllUsesWith(folded);
                changed = true;
                continue;
            }
            std::string key = std::to_string(static_cast<unsigned>(inst->ipred())) + ":" +
                              std::to_string(reinterpret_cast<uintptr_t>(inst->operand(0))) +
                              ":" +
                              std::to_string(reinterpret_cast<uintptr_t>(inst->operand(1)));
            auto it = known.find(key);
            if (it != known.end()) {
                inst->replaceAllUsesWith(it->second);
                changed = true;
            } else {
                known[key] = inst;
            }
        }
        std::vector<Instruction*> dead;
        for (Instruction* inst : bb->instructions()) {
            if (inst->opcode() == Opcode::ICmp && inst->useEmpty()) dead.push_back(inst);
        }
        for (Instruction* inst : dead) eraseInst(bb, inst);
    }
    return changed;
}

bool reassociateFunction(Module& module, Function& fn) {
    bool changed = false;
    for (BasicBlock* bb : fn.blocks()) {
        std::vector<Instruction*> insts = bb->instructions();
        for (Instruction* inst : insts) {
            if (!cminus::ir::isAssociative(inst->opcode()) || inst->numOperands() < 2)
                continue;
            if (!inst->type() || !inst->type()->isInt()) continue;
            auto* rhs = dynamic_cast<Instruction*>(inst->operand(1));
            auto* lhsC = asConstInt(inst->operand(0));
            auto* rhsC = asConstInt(inst->operand(1));
            if (rhs && rhs->opcode() == inst->opcode() && rhsC == nullptr &&
                asConstInt(rhs->operand(1)) && !lhsC) {
                // (x op c1) 已是规范形；处理 x op (y op c) 且该内层只被这里用。
            }
            if (rhs && rhs->opcode() == inst->opcode() && rhs->numOperands() >= 2 &&
                rhs->useBegin() && !rhs->useBegin()->next()) {
                auto* c1 = asConstInt(inst->operand(0));
                auto* c2 = asConstInt(rhs->operand(1));
                if (!c1) c1 = asConstInt(rhs->operand(0));
                if (asConstInt(inst->operand(0)) && asConstInt(rhs->operand(1))) {
                    Value* folded = foldIntBinary(module, inst->opcode(), inst->operand(0),
                                                  rhs->operand(1), inst->type());
                    if (folded) {
                        inst->setOperand(0, rhs->operand(0));
                        inst->setOperand(1, folded);
                        changed = true;
                    }
                }
                (void)c2;
            }
            if (lhsC && rhs && rhs->opcode() == inst->opcode()) {
                auto* innerC = asConstInt(rhs->operand(1));
                if (innerC) {
                    Value* folded = foldIntBinary(module, inst->opcode(), lhsC, innerC, inst->type());
                    if (folded) {
                        inst->setOperand(0, rhs->operand(0));
                        inst->setOperand(1, folded);
                        changed = true;
                    }
                }
            }
        }
    }
    return changed;
}

std::string gvnKey(Instruction* inst) {
    std::string key;
    size_t reserveHint = 48;
    if (inst->sourceElementType())
        reserveHint += inst->sourceElementType()->key().size();
    if (inst->type()) reserveHint += inst->type()->key().size() + 1;
    key.reserve(reserveHint);
    keyfmt::appendUnsigned(key, static_cast<unsigned>(inst->opcode()));
    key.push_back(':');
    if (inst->opcode() == Opcode::ICmp)
        keyfmt::appendUnsigned(key, static_cast<unsigned>(inst->ipred()));
    key.push_back(':');
    auto appendOperand = [&](Value* op) {
        keyfmt::appendPointer(key, op);
        key.push_back(',');
    };
    if (cminus::ir::isCommutative(inst->opcode()) && inst->numOperands() == 2) {
        Value* first = inst->operand(0);
        Value* second = inst->operand(1);
        if (first && second &&
            reinterpret_cast<uintptr_t>(first) > reinterpret_cast<uintptr_t>(second)) {
            Value* tmp = first;
            first = second;
            second = tmp;
        }
        appendOperand(first);
        appendOperand(second);
    } else {
        for (unsigned i = 0; i < inst->numOperands(); ++i)
            appendOperand(inst->operand(i));
    }
    if (inst->sourceElementType()) key += inst->sourceElementType()->key();
    if (inst->type()) {
        key.push_back(':');
        key += inst->type()->key();
    }
    return key;
}

bool gvnSafe(Instruction* inst) {
    if (!inst) return false;
    if (cminus::ir::isBinaryOp(inst->opcode()) || cminus::ir::isCast(inst->opcode()))
        return true;
    return inst->opcode() == Opcode::ICmp || inst->opcode() == Opcode::GetElementPtr ||
           inst->opcode() == Opcode::Select;
}

bool gvnFunction(Function& fn) {
    DomTree tree;
    if (!buildDomTree(fn, tree)) return false;
    bool changed = false;
    std::unordered_map<std::string, std::vector<Instruction*>> table;
    for (BasicBlock* bb : tree.rpo) {
        std::unordered_map<Value*, Instruction*> lastLoad;
        for (Instruction* inst : bb->instructions()) {
            if (inst->opcode() == Opcode::Store || inst->opcode() == Opcode::Call)
                lastLoad.clear();
            if (inst->opcode() == Opcode::Load && inst->numOperands() >= 1) {
                auto it = lastLoad.find(inst->operand(0));
                if (it != lastLoad.end() && sameType(it->second->type(), inst->type())) {
                    inst->replaceAllUsesWith(it->second);
                    changed = true;
                    continue;
                }
                lastLoad[inst->operand(0)] = inst;
            }
            if (!gvnSafe(inst)) continue;
            const std::string key = gvnKey(inst);
            Instruction* avail = nullptr;
            for (Instruction* cand : table[key]) {
                if (instDominates(tree, fn, cand, inst)) {
                    avail = cand;
                    break;
                }
            }
            if (avail) {
                inst->replaceAllUsesWith(avail);
                changed = true;
            } else {
                table[key].push_back(inst);
            }
        }
    }
    if (!changed) return false;
    for (BasicBlock* bb : fn.blocks()) {
        std::vector<Instruction*> dead;
        for (Instruction* inst : bb->instructions()) {
            if (inst->useEmpty() && (gvnSafe(inst) || inst->opcode() == Opcode::Load))
                dead.push_back(inst);
        }
        for (Instruction* inst : dead) eraseInst(bb, inst);
    }
    return true;
}

enum class Lattice : uint8_t { Unknown, Const, Overdefined };

struct SCCPValue {
    Lattice kind = Lattice::Unknown;
    Value* constant = nullptr;
};

bool sccpFunction(Module& module, Function& fn) {
    rebuildCFG(fn);
    std::unordered_map<Value*, SCCPValue> lattice;
    std::unordered_set<BasicBlock*> executable;
    std::unordered_set<uint64_t> liveEdges;
    std::unordered_map<BasicBlock*, unsigned> blockId;
    unsigned nextId = 0;
    for (BasicBlock* bb : fn.blocks()) blockId[bb] = nextId++;

    auto edgeKey = [&](BasicBlock* from, BasicBlock* to) -> uint64_t {
        return (static_cast<uint64_t>(blockId[from]) << 32) | blockId[to];
    };

    std::vector<BasicBlock*> dirty;
    std::unordered_set<BasicBlock*> queued;
    auto enqueue = [&](BasicBlock* bb) {
        if (bb && queued.insert(bb).second) dirty.push_back(bb);
    };
    auto enqueueUsers = [&](Value* v) {
        if (!v) return;
        for (Use* u = v->useBegin(); u; u = u->next()) {
            auto* user = dynamic_cast<Instruction*>(u->user());
            if (user && user->parent()) enqueue(user->parent());
        }
    };

    auto markOver = [&](Value* v) {
        if (!v || v->isConstant()) return;
        SCCPValue& s = lattice[v];
        if (s.kind != Lattice::Overdefined) {
            s.kind = Lattice::Overdefined;
            s.constant = nullptr;
            enqueueUsers(v);
        }
    };
    auto markConst = [&](Value* v, Value* c) {
        if (!v || !c) return;
        SCCPValue& s = lattice[v];
        if (s.kind == Lattice::Overdefined) return;
        if (s.kind == Lattice::Const && s.constant != c) {
            auto* a = asConstInt(s.constant);
            auto* b = asConstInt(c);
            if (!a || !b || a->value() != b->value()) {
                s.kind = Lattice::Overdefined;
                s.constant = nullptr;
                enqueueUsers(v);
                return;
            }
        }
        if (s.kind != Lattice::Const || s.constant != c) {
            s.kind = Lattice::Const;
            s.constant = c;
            enqueueUsers(v);
        }
    };

    for (unsigned i = 0; i < fn.argumentCount(); ++i) markOver(fn.argument(i));
    executable.insert(fn.entry());
    enqueue(fn.entry());

    bool converged = false;
    unsigned steps = 0;
    unsigned instCount = 0;
    for (BasicBlock* block : fn.blocks())
        instCount += static_cast<unsigned>(block->instructions().size());
    const unsigned stepLimit = instCount * 4 + static_cast<unsigned>(fn.blocks().size()) * 4 + 64;
    while (!dirty.empty() && steps++ < stepLimit) {
        BasicBlock* bb = dirty.back();
        dirty.pop_back();
        queued.erase(bb);
        if (!executable.count(bb)) continue;
        {
            for (Instruction* inst : bb->instructions()) {
                if (inst->opcode() == Opcode::Phi) {
                    SCCPValue meet;
                    for (unsigned i = 0; i < inst->incomingBlocks().size(); ++i) {
                        BasicBlock* pred = inst->incomingBlocks()[i];
                        if (!liveEdges.count(edgeKey(pred, bb)) && pred != fn.entry() &&
                            !executable.count(pred))
                            continue;
                        if (!executable.count(pred) && pred != fn.entry()) continue;
                        Value* incoming = inst->operand(i);
                        SCCPValue cur;
                        if (incoming && incoming->isConstant()) {
                            cur.kind = Lattice::Const;
                            cur.constant = incoming;
                        } else if (incoming) {
                            cur = lattice[incoming];
                        }
                        if (cur.kind == Lattice::Unknown) continue;
                        if (meet.kind == Lattice::Unknown) meet = cur;
                        else if (meet.kind == Lattice::Const && cur.kind == Lattice::Const) {
                            auto* a = asConstInt(meet.constant);
                            auto* b = asConstInt(cur.constant);
                            if (meet.constant != cur.constant &&
                                (!a || !b || a->value() != b->value())) {
                                meet.kind = Lattice::Overdefined;
                                meet.constant = nullptr;
                            }
                        } else if (cur.kind == Lattice::Overdefined) {
                            meet.kind = Lattice::Overdefined;
                            meet.constant = nullptr;
                        }
                    }
                    SCCPValue& slot = lattice[inst];
                    if (meet.kind != Lattice::Unknown &&
                        (slot.kind != meet.kind || slot.constant != meet.constant)) {
                        slot = meet;
                        enqueueUsers(inst);
                    }
                    continue;
                }

                auto operandLattice = [&](Value* v) -> SCCPValue {
                    SCCPValue cur;
                    if (!v) return cur;
                    if (v->isConstant()) {
                        cur.kind = Lattice::Const;
                        cur.constant = v;
                        return cur;
                    }
                    return lattice[v];
                };

                if (cminus::ir::isBinaryOp(inst->opcode()) && inst->numOperands() >= 2) {
                    SCCPValue a = operandLattice(inst->operand(0));
                    SCCPValue b = operandLattice(inst->operand(1));
                    if (a.kind == Lattice::Const && b.kind == Lattice::Const) {
                        if (Value* folded = foldIntBinary(module, inst->opcode(), a.constant,
                                                          b.constant, inst->type())) {
                            if (lattice[inst].kind != Lattice::Const ||
                                lattice[inst].constant != folded) {
                                markConst(inst, folded);
                            }
                            continue;
                        }
                    }
                    if ((a.kind == Lattice::Overdefined || a.kind == Lattice::Const) &&
                        (b.kind == Lattice::Overdefined || b.kind == Lattice::Const)) {
                        if (lattice[inst].kind != Lattice::Overdefined) {
                            markOver(inst);
                        }
                    }
                    continue;
                }
                if (inst->opcode() == Opcode::ICmp) {
                    SCCPValue a = operandLattice(inst->operand(0));
                    SCCPValue b = operandLattice(inst->operand(1));
                    if (a.kind == Lattice::Const && b.kind == Lattice::Const) {
                        Instruction tmp(Opcode::ICmp, inst->type(), 2);
                        tmp.setIpred(inst->ipred());
                        tmp.setOperand(0, a.constant);
                        tmp.setOperand(1, b.constant);
                        if (Value* folded = foldICmp(module, &tmp)) {
                            markConst(inst, folded);
                            continue;
                        }
                    }
                    if (a.kind != Lattice::Unknown && b.kind != Lattice::Unknown) {
                        if (lattice[inst].kind != Lattice::Overdefined) {
                            markOver(inst);
                        }
                    }
                    continue;
                }
                if (inst->opcode() == Opcode::Select && inst->numOperands() >= 3) {
                    SCCPValue c = operandLattice(inst->operand(0));
                    if (c.kind == Lattice::Const) {
                        auto* ci = asConstInt(c.constant);
                        Value* picked = (ci && ci->value()) ? inst->operand(1) : inst->operand(2);
                        SCCPValue p = operandLattice(picked);
                        if (p.kind == Lattice::Const) {
                            markConst(inst, p.constant);
                            continue;
                        }
                    }
                    if (c.kind != Lattice::Unknown) {
                        markOver(inst);
                    }
                    continue;
                }
                if (cminus::ir::hasResultValue(*inst) && inst->opcode() != Opcode::Phi) {
                    if (lattice[inst].kind == Lattice::Unknown) {
                        markOver(inst);
                    }
                }

                if (!cminus::ir::isTerminator(inst->opcode())) continue;
                if (inst->opcode() == Opcode::Br && !inst->successors().empty()) {
                    BasicBlock* succ = inst->successors()[0];
                    if (succ && liveEdges.insert(edgeKey(bb, succ)).second) {
                        executable.insert(succ);
                        enqueue(succ);
                    }
                } else if (inst->opcode() == Opcode::CondBr && inst->numOperands() >= 1 &&
                           inst->successors().size() == 2) {
                    SCCPValue c = operandLattice(inst->operand(0));
                    if (c.kind == Lattice::Const) {
                        auto* ci = asConstInt(c.constant);
                        BasicBlock* succ = (ci && ci->value()) ? inst->successors()[0]
                                                               : inst->successors()[1];
                        if (succ && liveEdges.insert(edgeKey(bb, succ)).second) {
                            executable.insert(succ);
                            enqueue(succ);
                        }
                    } else if (c.kind == Lattice::Overdefined) {
                        for (BasicBlock* succ : inst->successors()) {
                            if (succ && liveEdges.insert(edgeKey(bb, succ)).second) {
                                executable.insert(succ);
                                enqueue(succ);
                            }
                        }
                    }
                } else if (inst->opcode() == Opcode::Switch) {
                    SCCPValue c = operandLattice(inst->operand(0));
                    if (c.kind == Lattice::Const) {
                        auto* ci = asConstInt(c.constant);
                        BasicBlock* dest = inst->successors().empty() ? nullptr
                                                                      : inst->successors().back();
                        if (ci) {
                            for (unsigned i = 0; i < inst->caseValues().size() &&
                                                i + 1 < inst->successors().size();
                                 ++i) {
                                const uint64_t mask = maskOf(ci->type());
                                if ((static_cast<uint64_t>(inst->caseValues()[i]) & mask) ==
                                    (ci->value() & mask)) {
                                    dest = inst->successors()[i];
                                    break;
                                }
                            }
                        }
                        if (dest && liveEdges.insert(edgeKey(bb, dest)).second) {
                            executable.insert(dest);
                            enqueue(dest);
                        }
                    } else if (c.kind == Lattice::Overdefined) {
                        for (BasicBlock* succ : inst->successors()) {
                            if (succ && liveEdges.insert(edgeKey(bb, succ)).second) {
                                executable.insert(succ);
                                enqueue(succ);
                            }
                        }
                    }
                }
            }
        }
    }
    converged = dirty.empty();
    if (!converged) return false;

    bool changed = false;
    for (BasicBlock* bb : fn.blocks()) {
        if (!executable.count(bb)) continue;
        std::vector<Instruction*> dead;
        for (Instruction* inst : bb->instructions()) {
            auto it = lattice.find(inst);
            if (it == lattice.end() || it->second.kind != Lattice::Const || !it->second.constant)
                continue;
            if (inst->opcode() == Opcode::Call || inst->opcode() == Opcode::Load) continue;
            inst->replaceAllUsesWith(it->second.constant);
            dead.push_back(inst);
            changed = true;
        }
        for (Instruction* inst : dead) {
            if (inst->useEmpty()) eraseInst(bb, inst);
        }
        Instruction* term = terminatorOf(bb);
        if (term && term->opcode() == Opcode::CondBr && term->numOperands() >= 1) {
            Value* cond = term->operand(0);
            auto* c = asConstInt(cond);
            if (!c) {
                auto it = lattice.find(cond);
                if (it != lattice.end() && it->second.kind == Lattice::Const)
                    c = asConstInt(it->second.constant);
            }
            if (c && term->successors().size() == 2) {
                BasicBlock* dest = c->value() ? term->successors()[0] : term->successors()[1];
                replaceTerminator(bb, makeBr(module, fn, dest));
                changed = true;
            }
        }
    }
    if (changed) repairPhis(module, fn);
    return changed;
}

bool isLiveRoot(Instruction* inst) {
    if (!inst) return false;
    if (cminus::ir::isTerminator(inst->opcode())) return true;
    if (inst->opcode() == Opcode::Store || inst->opcode() == Opcode::Call) return true;
    return false;
}

bool adceFunction(Function& fn) {
    std::unordered_set<Instruction*> live;
    std::vector<Instruction*> work;
    std::unordered_map<Instruction*, BasicBlock*> home;
    for (BasicBlock* bb : fn.blocks()) {
        for (Instruction* inst : bb->instructions()) {
            home[inst] = bb;
            if (isLiveRoot(inst)) {
                live.insert(inst);
                work.push_back(inst);
            }
        }
    }
    while (!work.empty()) {
        Instruction* inst = work.back();
        work.pop_back();
        for (unsigned i = 0; i < inst->numOperands(); ++i) {
            auto* def = dynamic_cast<Instruction*>(inst->operand(i));
            if (def && live.insert(def).second) work.push_back(def);
        }
        if (inst->opcode() == Opcode::Phi) {
            for (BasicBlock* pred : inst->incomingBlocks()) {
                Instruction* term = terminatorOf(pred);
                if (term && live.insert(term).second) work.push_back(term);
            }
        }
    }
    bool changed = false;
    for (BasicBlock* bb : fn.blocks()) {
        std::vector<Instruction*> dead;
        for (Instruction* inst : bb->instructions()) {
            if (live.count(inst)) continue;
            if (inst->opcode() == Opcode::Call || inst->opcode() == Opcode::Store) continue;
            if (cminus::ir::isTerminator(inst->opcode())) continue;
            dead.push_back(inst);
        }
        for (Instruction* inst : dead) {
            Value* filler = inst;
            if (inst->type() && inst->type()->isPtr())
                filler = fn.parent()->context().getNull(inst->type());
            else if (inst->type() && !inst->type()->isVoid())
                filler = fn.parent()->context().getUndef(inst->type());
            if (filler != inst) inst->replaceAllUsesWith(filler);
            if (inst->useEmpty() || !cminus::ir::hasResultValue(*inst)) {
                eraseInst(bb, inst);
                changed = true;
            } else if (inst->useEmpty()) {
                eraseInst(bb, inst);
                changed = true;
            }
        }
    }
    return changed;
}

Value* stripCasts(Value* v) {
    while (auto* inst = dynamic_cast<Instruction*>(v)) {
        if (inst->opcode() != Opcode::BitCast && inst->opcode() != Opcode::AddrSpaceCast)
            break;
        if (inst->numOperands() < 1) break;
        v = inst->operand(0);
    }
    return v;
}

bool dseFunction(Function& fn) {
    bool changed = false;
    for (BasicBlock* bb : fn.blocks()) {
        std::unordered_map<Value*, Instruction*> lastStore;
        std::vector<Instruction*> dead;
        for (Instruction* inst : bb->instructions()) {
            if (inst->opcode() == Opcode::Call || inst->opcode() == Opcode::Load) {
                lastStore.clear();
                continue;
            }
            if (inst->opcode() != Opcode::Store || inst->numOperands() < 2) continue;
            Value* ptr = stripCasts(inst->operand(1));
            auto* base = dynamic_cast<Instruction*>(ptr);
            if (!base || base->opcode() != Opcode::Alloca) {
                lastStore.clear();
                continue;
            }
            auto it = lastStore.find(ptr);
            if (it != lastStore.end()) dead.push_back(it->second);
            lastStore[ptr] = inst;
        }
        for (Instruction* inst : dead) {
            eraseInst(bb, inst);
            changed = true;
        }
    }
    return changed;
}

bool memcpyOptFunction(Function& fn) {
    bool changed = false;
    for (BasicBlock* bb : fn.blocks()) {
        Instruction* lastLoad = nullptr;
        std::vector<Instruction*> dead;
        for (Instruction* inst : bb->instructions()) {
            if (inst->opcode() == Opcode::Call || inst->opcode() == Opcode::Store) {
                if (inst->opcode() == Opcode::Store && lastLoad && inst->numOperands() >= 2 &&
                    lastLoad->operand(0) == inst->operand(1) &&
                    lastLoad == inst->operand(0)) {
                    dead.push_back(inst);
                    continue;
                }
                lastLoad = nullptr;
                continue;
            }
            if (inst->opcode() == Opcode::Load) lastLoad = inst;
        }
        for (Instruction* inst : dead) {
            eraseInst(bb, inst);
            changed = true;
        }
    }
    return changed;
}

// 非逃逸 alloca 的块内 store→load 转发。只跟踪地址从未被 cast/GEP/调用
// 带出的 alloca，因此在同一基本块里，两次直接 Store 之间的 Load 一定读到最后
// 一次 Store 的值；调用和非直接 Store 会清空映射。保留 Store 本身，先让后续
// SCCP/ADCE 能拿到 SSA 值，再考虑更激进的死槽删除。
bool storeLoadForwardFunction(Function& fn) {
    std::unordered_set<Instruction*> forwardable;
    for (BasicBlock* bb : fn.blocks()) {
        for (Instruction* inst : bb->instructions()) {
            if (inst->opcode() != Opcode::Alloca) continue;
            bool ok = true;
            for (Use* use = inst->useBegin(); use && ok; use = use->next()) {
                auto* user = dynamic_cast<Instruction*>(use->user());
                if (!user) {
                    ok = false;
                    break;
                }
                if (user->opcode() == Opcode::Load) {
                    if (user->numOperands() < 1 || user->operand(0) != inst) ok = false;
                } else if (user->opcode() == Opcode::Store) {
                    if (user->numOperands() < 2 || user->operand(1) != inst ||
                        user->operand(0) == inst)
                        ok = false;
                } else {
                    ok = false;
                }
            }
            if (ok) forwardable.insert(inst);
        }
    }
    if (forwardable.empty()) return false;

    bool changed = false;
    for (BasicBlock* bb : fn.blocks()) {
        std::unordered_map<Value*, Value*> lastStore;
        std::vector<Instruction*> order;
        for (Instruction* inst : bb->instructions()) order.push_back(inst);
        for (Instruction* inst : order) {
            if (!inst->parent()) continue;
            if (inst->opcode() == Opcode::Call) {
                lastStore.clear();
                continue;
            }
            if (inst->opcode() == Opcode::Store && inst->numOperands() >= 2) {
                Value* ptr = stripCasts(inst->operand(1));
                auto* alloca = dynamic_cast<Instruction*>(ptr);
                if (alloca && forwardable.count(alloca) && inst->operand(0) != ptr)
                    lastStore[ptr] = inst->operand(0);
                else
                    lastStore.clear();
                continue;
            }
            if (inst->opcode() != Opcode::Load || inst->numOperands() < 1) continue;
            Value* ptr = stripCasts(inst->operand(0));
            auto found = lastStore.find(ptr);
            if (found == lastStore.end()) continue;
            if (!sameType(inst->type(), found->second->type())) continue;
            inst->replaceAllUsesWith(found->second);
            eraseInst(bb, inst);
            changed = true;
        }
    }
    return changed;
}

// 把 extractvalue(insertvalue(...), k) 折到插入的值；索引不同则越过这层
// insertvalue，最终把 extract 的源改成更早的 base。var/string 的聚合值在
// irgen 里就是 insertvalue 链，这一步让 SCCP 能看到常量 tag。
bool aggregatePeepholeFunction(Function& fn) {
    bool changed = false;
    for (BasicBlock* bb : fn.blocks()) {
        std::vector<Instruction*> order;
        for (Instruction* inst : bb->instructions()) order.push_back(inst);
        for (Instruction* inst : order) {
            if (!inst->parent() || inst->opcode() != Opcode::ExtractValue ||
                inst->numOperands() < 1)
                continue;
            Value* src = inst->operand(0);
            const unsigned index = static_cast<unsigned>(inst->imm());
            while (auto* insert = asInst(src)) {
                if (insert->opcode() != Opcode::InsertValue || insert->numOperands() < 2)
                    break;
                const unsigned inserted = static_cast<unsigned>(insert->imm());
                if (inserted == index) {
                    if (sameType(inst->type(), insert->operand(1)->type())) {
                        inst->replaceAllUsesWith(insert->operand(1));
                        eraseInst(bb, inst);
                        inst = nullptr;
                        changed = true;
                    }
                    break;
                }
                src = insert->operand(0);
            }
            if (inst && src != inst->operand(0)) {
                inst->setOperand(0, src);
                changed = true;
            }
        }
    }
    return changed;
}

bool typeHasManagedReference(const Type* type) {
    if (!type) return false;
    if (type->isPtr()) return type->addrSpace() == 1;
    if (type->isVar()) return true;
    if (type->isStruct()) {
        for (Type* field : type->fields())
            if (typeHasManagedReference(field)) return true;
        return false;
    }
    if (type->isArray()) return typeHasManagedReference(type->element());
    if (type->isVector()) return typeHasManagedReference(type->element());
    return false;
}

// var 的 meta 是聚合的第 0 个字。只接受编译期常量 tag；非 reference
// representation（包括 null、标量和短字符串）不会让 GC 把 payload 当引用。
bool constantVarTag(Value* value, uint64_t& tag) {
    if (dynamic_cast<ConstantAggregateZero*>(value)) {
        tag = 0;
        return true;
    }
    if (auto* aggregate = dynamic_cast<ConstantAggregate*>(value)) {
        if (aggregate->elements().empty()) return false;
        auto* first = dynamic_cast<ConstantInt*>(aggregate->elements()[0]);
        if (!first) return false;
        tag = first->value();
        return true;
    }
    auto* inst = asInst(value);
    if (!inst || inst->opcode() != Opcode::InsertValue || inst->numOperands() < 2)
        return false;
    if (inst->imm() == 0) {
        auto* constant = asConstInt(inst->operand(1));
        if (!constant) return false;
        tag = constant->value();
        return true;
    }
    return constantVarTag(inst->operand(0), tag);
}

// 转发之后，只剩 Store 的 alloca 可以整体删除。引用槽不删：即使当前没有
// Load，保守保留它的 GC 根生命周期更稳。var 槽只有在每个 Store 的 tag
// 都是编译期非引用表示时才删，标量槽可直接删。
bool deadAllocaFunction(Function& fn) {
    bool changed = false;
    std::vector<Instruction*> allocas;
    for (BasicBlock* bb : fn.blocks())
        for (Instruction* inst : bb->instructions())
            if (inst->opcode() == Opcode::Alloca) allocas.push_back(inst);

    for (Instruction* alloca : allocas) {
        if (!alloca->parent()) continue;
        bool onlyStores = true;
        std::vector<Instruction*> stores;
        for (Use* use = alloca->useBegin(); use && onlyStores; use = use->next()) {
            auto* user = dynamic_cast<Instruction*>(use->user());
            if (!user || user->opcode() != Opcode::Store || user->numOperands() < 2 ||
                user->operand(1) != alloca || user->operand(0) == alloca) {
                onlyStores = false;
                break;
            }
            stores.push_back(user);
        }
        if (!onlyStores) continue;

        Type* type = alloca->sourceElementType();
        if (type && type->isVar()) {
            bool safe = true;
            for (Instruction* store : stores) {
                uint64_t tag = 0;
                if (!constantVarTag(store->operand(0), tag) ||
                    ((tag >> 8) & 0xf) == 2) {
                    safe = false;
                    break;
                }
            }
            if (!safe) continue;
        } else if (typeHasManagedReference(type)) {
            continue;
        }

        for (Instruction* store : stores)
            if (store->parent()) eraseInst(store->parent(), store);
        eraseInst(alloca->parent(), alloca);
        changed = true;
    }
    return changed;
}

bool divRemFunction(Module& module, Function& fn) {
    bool changed = false;
    for (BasicBlock* bb : fn.blocks()) {
        std::vector<Instruction*> insts = bb->instructions();
        for (Instruction* inst : insts) {
            if ((inst->opcode() != Opcode::SRem && inst->opcode() != Opcode::URem) ||
                inst->numOperands() < 2 || !inst->type() || !inst->type()->isInt())
                continue;
            Instruction* div = nullptr;
            const Opcode divOp = inst->opcode() == Opcode::SRem ? Opcode::SDiv : Opcode::UDiv;
            for (Instruction* cand : bb->instructions()) {
                // 乘法插在余数之前，只能复用已经定义的商。
                if (cand == inst) break;
                if (cand->opcode() == divOp && cand->numOperands() >= 2 &&
                    cand->operand(0) == inst->operand(0) &&
                    cand->operand(1) == inst->operand(1)) {
                    div = cand;
                    break;
                }
            }
            if (!div) continue;
            auto* mul = new Instruction(Opcode::Mul, inst->type(), 2);
            mul->attachSide(&fn.sideTable());
            mul->setOperand(0, div);
            mul->setOperand(1, inst->operand(1));
            auto* sub = new Instruction(Opcode::Sub, inst->type(), 2);
            sub->attachSide(&fn.sideTable());
            sub->setOperand(0, inst->operand(0));
            sub->setOperand(1, mul);
            bb->insertBefore(inst, mul);
            bb->insertBefore(inst, sub);
            inst->replaceAllUsesWith(sub);
            eraseInst(bb, inst);
            changed = true;
        }
    }
    (void)module;
    return changed;
}

void collectLoop(BasicBlock* header, BasicBlock* latch,
                 std::unordered_set<BasicBlock*>& loop, size_t limit = 0) {
    loop.clear();
    loop.insert(header);
    std::vector<BasicBlock*> work;
    if (latch != header) {
        loop.insert(latch);
        work.push_back(latch);
    }
    while (!work.empty()) {
        if (limit && loop.size() > limit) return;
        BasicBlock* bb = work.back();
        work.pop_back();
        for (BasicBlock* pred : bb->predecessors()) {
            if (pred == header) continue;
            if (loop.insert(pred).second) work.push_back(pred);
        }
    }
}

bool loopHasSideEffect(const std::unordered_set<BasicBlock*>& loop) {
    for (BasicBlock* bb : loop) {
        for (Instruction* inst : bb->instructions()) {
            if (inst->opcode() == Opcode::Call || inst->opcode() == Opcode::Store)
                return true;
        }
    }
    return false;
}

bool insertPreheader(Module& module, Function& fn, BasicBlock* header,
                     const std::unordered_set<BasicBlock*>& loop) {
    std::vector<BasicBlock*> outside;
    for (BasicBlock* pred : header->predecessors()) {
        if (!loop.count(pred)) outside.push_back(pred);
    }
    if (outside.size() <= 1) return false;
    BasicBlock* pre = fn.addBlock("o2.pre");
    std::vector<Instruction*> phis;
    for (Instruction* inst : header->instructions()) {
        if (inst->opcode() != Opcode::Phi) break;
        phis.push_back(inst);
    }
    struct PhiSplit {
        Instruction* phi;
        std::vector<Value*> outsideVals;
        std::vector<BasicBlock*> outsidePreds;
        std::vector<Value*> insideVals;
        std::vector<BasicBlock*> insidePreds;
    };
    std::vector<PhiSplit> splits;
    for (Instruction* phi : phis) {
        PhiSplit split;
        split.phi = phi;
        for (unsigned i = 0; i < phi->incomingBlocks().size(); ++i) {
            BasicBlock* pred = phi->incomingBlocks()[i];
            if (loop.count(pred)) {
                split.insideVals.push_back(phi->operand(i));
                split.insidePreds.push_back(pred);
            } else {
                split.outsideVals.push_back(phi->operand(i));
                split.outsidePreds.push_back(pred);
            }
        }
        splits.push_back(split);
    }
    for (BasicBlock* pred : outside) {
        Instruction* term = terminatorOf(pred);
        if (!term) continue;
        term->replaceSuccessor(header, pre);
    }
    pre->append(makeBr(module, fn, header));
    for (PhiSplit& split : splits) {
        if (split.outsideVals.empty()) continue;
        auto* prePhi = new Instruction(Opcode::Phi, split.phi->type(),
                                       static_cast<unsigned>(split.outsideVals.size()));
        prePhi->attachSide(&fn.sideTable());
        for (unsigned i = 0; i < split.outsideVals.size(); ++i) {
            prePhi->setOperand(i, split.outsideVals[i]);
            prePhi->addIncoming(split.outsidePreds[i]);
        }
        pre->insertBefore(pre->instructions().front(), prePhi);

        auto* next = new Instruction(Opcode::Phi, split.phi->type(),
                                     static_cast<unsigned>(split.insideVals.size() + 1));
        next->attachSide(&fn.sideTable());
        next->setOperand(0, prePhi);
        next->addIncoming(pre);
        for (unsigned i = 0; i < split.insideVals.size(); ++i) {
            next->setOperand(i + 1, split.insideVals[i]);
            next->addIncoming(split.insidePreds[i]);
        }
        header->insertBefore(split.phi, next);
        split.phi->replaceAllUsesWith(next);
        eraseInst(header, split.phi);
    }
    return true;
}

bool loopSimplifyFunction(Module& module, Function& fn) {
    rebuildCFG(fn);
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
            if (insertPreheader(module, fn, header, loop)) {
                changed = true;
                rebuildCFG(fn);
            }
        }
    }
    if (changed) repairPhis(module, fn);
    return changed;
}

bool indVarsFunction(Module& module, Function& fn) {
    rebuildCFG(fn);
    DomTree tree;
    if (!buildDomTree(fn, tree)) return false;
    bool changed = false;
    for (BasicBlock* latch : tree.rpo) {
        Instruction* term = terminatorOf(latch);
        if (!term) continue;
        for (BasicBlock* header : term->successors()) {
            if (!dominates(tree, header, latch)) continue;
            for (Instruction* inst : header->instructions()) {
                if (inst->opcode() != Opcode::Phi) break;
                if (!inst->type() || !inst->type()->isInt() || inst->numOperands() < 2)
                    continue;
                Value* start = nullptr;
                Value* stepVal = nullptr;
                Instruction* add = nullptr;
                for (unsigned i = 0; i < inst->incomingBlocks().size(); ++i) {
                    BasicBlock* pred = inst->incomingBlocks()[i];
                    if (pred == latch) {
                        add = dynamic_cast<Instruction*>(inst->operand(i));
                    } else if (!start) {
                        start = inst->operand(i);
                    }
                }
                if (!add || add->opcode() != Opcode::Add || add->numOperands() < 2) continue;
                if (add->operand(0) == inst) stepVal = add->operand(1);
                else if (add->operand(1) == inst) stepVal = add->operand(0);
                auto* step = asConstInt(stepVal);
                if (!step || !start) continue;
                // 规范归纳变量：把环内 `iv + 0` 收成 iv。真正的下标化简留给后续 GVN。
                for (Use* u = inst->useBegin(); u; u = u->next()) {
                    auto* user = dynamic_cast<Instruction*>(u->user());
                    if (!user || user->opcode() != Opcode::Add || user->numOperands() < 2)
                        continue;
                    Value* other = user->operand(0) == inst ? user->operand(1) : user->operand(0);
                    auto* z = asConstInt(other);
                    if (z && (z->value() & maskOf(user->type())) == 0) {
                        user->replaceAllUsesWith(inst);
                        changed = true;
                    }
                }
            }
        }
    }
    if (!changed) return false;
    for (BasicBlock* bb : fn.blocks()) {
        std::vector<Instruction*> dead;
        for (Instruction* inst : bb->instructions()) {
            if (inst->opcode() == Opcode::Add && inst->useEmpty()) dead.push_back(inst);
        }
        for (Instruction* inst : dead) eraseInst(bb, inst);
    }
    (void)module;
    return true;
}

bool loopDeleteFunction(Module& module, Function& fn) {
    rebuildCFG(fn);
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
            if (loopHasSideEffect(loop)) continue;
            // 只删能证明会结束的环：header 用常量界比较归纳变量。
            bool finite = false;
            for (Instruction* inst : header->instructions()) {
                if (inst->opcode() != Opcode::Phi) break;
                Instruction* headerTermPhi = terminatorOf(header);
                if (!headerTermPhi || headerTermPhi->opcode() != Opcode::CondBr) break;
                auto* cmp = dynamic_cast<Instruction*>(headerTermPhi->operand(0));
                if (cmp && cmp->opcode() == Opcode::ICmp &&
                    (cmp->operand(0) == inst || cmp->operand(1) == inst) &&
                    (asConstInt(cmp->operand(0)) || asConstInt(cmp->operand(1))))
                    finite = true;
            }
            if (!finite) continue;
            bool usedOutside = false;
            for (BasicBlock* bb : loop) {
                for (Instruction* inst : bb->instructions()) {
                    for (Use* u = inst->useBegin(); u; u = u->next()) {
                        auto* user = dynamic_cast<Instruction*>(u->user());
                        if (!user) { usedOutside = true; break; }
                        BasicBlock* uh = homeOf(fn, user);
                        if (!uh || !loop.count(uh)) { usedOutside = true; break; }
                    }
                    if (usedOutside) break;
                }
                if (usedOutside) break;
            }
            if (usedOutside) continue;
            Instruction* headerTerm = terminatorOf(header);
            if (!headerTerm) continue;
            BasicBlock* exit = nullptr;
            for (BasicBlock* succ : headerTerm->successors()) {
                if (succ && !loop.count(succ)) {
                    if (exit) { exit = nullptr; break; }
                    exit = succ;
                }
            }
            if (!exit || destHasPhi(exit)) continue;
            BasicBlock* pre = nullptr;
            for (BasicBlock* pred : header->predecessors()) {
                if (!loop.count(pred)) {
                    if (pre) { pre = nullptr; break; }
                    pre = pred;
                }
            }
            if (!pre) continue;
            replaceTerminator(pre, makeBr(module, fn, exit));
            changed = true;
        }
    }
    if (changed) repairPhis(module, fn);
    return changed;
}

unsigned blockInstCount(BasicBlock* bb) {
    unsigned n = 0;
    for (Instruction* inst : bb->instructions()) {
        if (inst->opcode() == Opcode::Phi || cminus::ir::isTerminator(inst->opcode())) continue;
        ++n;
    }
    return n;
}

bool cloneLoopOnce(Module& module, Function& fn, BasicBlock* header, BasicBlock* latch,
                   const std::unordered_set<BasicBlock*>& loop) {
    if (loopHasSideEffect(loop)) return false;
    if (loop.size() != 1 && loop.size() != 2) return false;
    unsigned insts = 0;
    for (BasicBlock* bb : loop) insts += blockInstCount(bb);
    if (insts > 12) return false;
    std::vector<BasicBlock*> loopBlocks;
    for (BasicBlock* bb : fn.blocks()) {
        if (loop.count(bb)) loopBlocks.push_back(bb);
    }
    std::unordered_map<BasicBlock*, BasicBlock*> blockMap;
    std::unordered_map<Value*, Value*> valueMap;
    unsigned seq = 0;
    const unsigned tag = static_cast<unsigned>(fn.blocks().size());
    for (BasicBlock* bb : loopBlocks)
        blockMap[bb] = fn.addBlock("o2.unroll." + std::to_string(tag) + "." +
                                   std::to_string(++seq));
    for (BasicBlock* bb : loopBlocks) {
        BasicBlock* clone = blockMap[bb];
        for (Instruction* inst : bb->instructions()) {
            Instruction* copy = inst->clone();
            copy->attachSide(&fn.sideTable());
            if (inst->opcode() == Opcode::Phi) {
                for (BasicBlock* in : inst->incomingBlocks()) copy->addIncoming(in);
            } else if (cminus::ir::isTerminator(inst->opcode())) {
                for (BasicBlock* s : inst->successors()) {
                    auto it = blockMap.find(s);
                    copy->addSuccessor(it == blockMap.end() ? s : it->second);
                }
                if (inst->opcode() == Opcode::Switch) {
                    for (int64_t c : inst->caseValues()) copy->addCase(c);
                }
            }
            clone->append(copy);
            valueMap[inst] = copy;
        }
    }
    for (BasicBlock* bb : loopBlocks) {
        BasicBlock* clone = blockMap[bb];
        for (Instruction* inst : clone->instructions()) {
            for (unsigned i = 0; i < inst->numOperands(); ++i) {
                auto it = valueMap.find(inst->operand(i));
                if (it != valueMap.end()) inst->setOperand(i, it->second);
            }
            if (inst->opcode() != Opcode::Phi) continue;
            for (unsigned i = 0; i < inst->incomingBlocks().size(); ++i) {
                BasicBlock* pred = inst->incomingBlocks()[i];
                auto bit = blockMap.find(pred);
                if (bit != blockMap.end()) inst->setIncomingBlock(i, bit->second);
                auto vit = valueMap.find(inst->operand(i));
                if (vit != valueMap.end()) inst->setOperand(i, vit->second);
            }
        }
    }
    Instruction* latchTerm = terminatorOf(latch);
    if (!latchTerm) return false;

    std::vector<Instruction*> origPhis;
    std::vector<Value*> latchVals;
    for (Instruction* inst : header->instructions()) {
        if (inst->opcode() != Opcode::Phi) break;
        origPhis.push_back(inst);
        Value* fromLatch = module.context().getUndef(inst->type());
        for (unsigned i = 0; i < inst->incomingBlocks().size(); ++i) {
            if (inst->incomingBlocks()[i] == latch && inst->operand(i))
                fromLatch = inst->operand(i);
        }
        latchVals.push_back(fromLatch);
    }

    latchTerm->replaceSuccessor(header, blockMap[header]);
    Instruction* cloneLatchTerm = terminatorOf(blockMap[latch]);
    if (cloneLatchTerm) cloneLatchTerm->replaceSuccessor(blockMap[header], header);

    // 原 header 的回边改从展开副本进来，入值是副本 latch 的对应更新。
    for (size_t p = 0; p < origPhis.size(); ++p) {
        Instruction* inst = origPhis[p];
        for (unsigned i = 0; i < inst->incomingBlocks().size(); ++i) {
            if (inst->incomingBlocks()[i] != latch) continue;
            Value* fromClone = latchVals[p];
            auto it = valueMap.find(fromClone);
            if (it != valueMap.end()) fromClone = it->second;
            inst->setIncomingBlock(i, blockMap[latch]);
            inst->setOperand(i, fromClone);
        }
    }

    // 副本 header 只从原 latch 进入，入值是原 latch 算出的第一份更新。
    std::vector<Instruction*> clonePhis;
    for (Instruction* inst : blockMap[header]->instructions()) {
        if (inst->opcode() != Opcode::Phi) break;
        clonePhis.push_back(inst);
    }
    for (size_t p = 0; p < clonePhis.size() && p < latchVals.size(); ++p) {
        Instruction* phi = clonePhis[p];
        auto* next = new Instruction(Opcode::Phi, phi->type(), 1);
        next->attachSide(&fn.sideTable());
        next->setOperand(0, latchVals[p]);
        next->addIncoming(latch);
        blockMap[header]->insertBefore(phi, next);
        phi->replaceAllUsesWith(next);
        eraseInst(blockMap[header], phi);
    }

    // 原 header 支配出口，但克隆块退出时，出口要看到的是克隆后的归纳值。
    // 不在出口补 φ，奇数次循环会读到上一轮原 header 的旧累加值。
    rebuildCFG(fn);
    BasicBlock* cloneHeader = blockMap[header];
    std::vector<Instruction*> closedClonePhis;
    for (Instruction* inst : cloneHeader->instructions()) {
        if (inst->opcode() != Opcode::Phi) break;
        closedClonePhis.push_back(inst);
    }
    // 副本 header 的旧 φ 已被单入边 φ 替换，映射必须改到替换后的那份。
    for (size_t p = 0; p < origPhis.size() && p < closedClonePhis.size(); ++p)
        valueMap[origPhis[p]] = closedClonePhis[p];

    std::unordered_map<BasicBlock*, BasicBlock*> cloneOrig;
    for (const auto& entry : blockMap) cloneOrig[entry.second] = entry.first;

    std::unordered_set<BasicBlock*> expanded = loop;
    for (BasicBlock* bb : loopBlocks) expanded.insert(blockMap[bb]);

    std::vector<BasicBlock*> exits;
    for (BasicBlock* bb : expanded) {
        Instruction* term = terminatorOf(bb);
        if (!term) continue;
        for (BasicBlock* succ : term->successors()) {
            if (!succ || expanded.count(succ)) continue;
            if (std::find(exits.begin(), exits.end(), succ) == exits.end())
                exits.push_back(succ);
        }
    }

    auto remapCloneValue = [&](Value* v) -> Value* {
        if (!v) return v;
        auto it = valueMap.find(v);
        return it == valueMap.end() ? v : it->second;
    };
    auto sourceOf = [&](BasicBlock* pred, bool& cloned) -> BasicBlock* {
        auto it = cloneOrig.find(pred);
        if (it == cloneOrig.end()) {
            cloned = false;
            return pred;
        }
        cloned = true;
        return it->second;
    };
    DomTree loopDom;
    const bool haveLoopDom = buildDomTree(fn, loopDom);
    auto dominatesLoopValue = [&](Value* v, BasicBlock* bb) -> bool {
        if (!v || v->isConstant() || v->isArgument() || v->isGlobalValue()) return true;
        auto* inst = dynamic_cast<Instruction*>(v);
        if (!inst) return true;
        BasicBlock* home = homeOf(fn, inst);
        if (!home) return false;
        if (home == bb) return true;
        return haveLoopDom && dominates(loopDom, home, bb);
    };
    auto rewriteOutsideUses = [&](Instruction* orig, Instruction* closed) {
        std::vector<Instruction*> users;
        for (Use* u = orig->useBegin(); u; u = u->next()) {
            auto* user = dynamic_cast<Instruction*>(u->user());
            if (!user || user == closed) continue;
            BasicBlock* home = homeOf(fn, user);
            if (home && expanded.count(home)) continue;
            users.push_back(user);
        }
        for (Instruction* user : users) {
            for (unsigned i = 0; i < user->numOperands(); ++i) {
                if (user->operand(i) != orig) continue;
                // 出口 φ 从环内块进来的入值必须仍是该块自己的值，不能改成出口闭合 φ。
                if (user->opcode() == Opcode::Phi && i < user->incomingBlocks().size()) {
                    BasicBlock* pred = user->incomingBlocks()[i];
                    if (pred && expanded.count(pred)) continue;
                }
                user->setOperand(i, closed);
            }
        }
    };

    for (BasicBlock* exit : exits) {
        std::vector<BasicBlock*> edges;
        incomingEdges(exit, edges);
        std::vector<Instruction*> exitPhis;
        for (Instruction* inst : exit->instructions()) {
            if (inst->opcode() != Opcode::Phi) break;
            exitPhis.push_back(inst);
        }
        for (Instruction* phi : exitPhis) {
            auto* next = new Instruction(Opcode::Phi, phi->type(),
                                         static_cast<unsigned>(edges.size()));
            next->attachSide(&fn.sideTable());
            for (unsigned i = 0; i < edges.size(); ++i) {
                BasicBlock* pred = edges[i];
                bool cloned = false;
                BasicBlock* source = sourceOf(pred, cloned);
                Value* incoming = module.context().getUndef(phi->type());
                for (unsigned k = 0; k < phi->incomingBlocks().size(); ++k) {
                    if (phi->incomingBlocks()[k] == source && phi->operand(k)) {
                        incoming = phi->operand(k);
                        break;
                    }
                }
                if (cloned) incoming = remapCloneValue(incoming);
                next->setOperand(i, incoming);
                next->addIncoming(pred);
            }
            exit->insertBefore(phi, next);
            phi->replaceAllUsesWith(next);
            eraseInst(exit, phi);
        }

        // 环内值若被出口后的代码直接使用，要在出口收成 φ。
        // 克隆块退出时取克隆出来的那份；原块退出时仍取原值。
        std::vector<Instruction*> loopVals;
        for (BasicBlock* bb : loopBlocks) {
            for (Instruction* inst : bb->instructions()) {
                if (cminus::ir::isTerminator(inst->opcode())) continue;
                if (inst->opcode() != Opcode::Phi && !cminus::ir::hasResultValue(*inst)) continue;
                loopVals.push_back(inst);
            }
        }
        for (Instruction* orig : loopVals) {
            bool usedOutside = false;
            for (Use* u = orig->useBegin(); u; u = u->next()) {
                auto* user = dynamic_cast<Instruction*>(u->user());
                if (!user) { usedOutside = true; break; }
                BasicBlock* home = homeOf(fn, user);
                if (!home || !expanded.count(home)) { usedOutside = true; break; }
            }
            if (!usedOutside) continue;

            Value* mapped = remapCloneValue(orig);
            auto* closed = new Instruction(Opcode::Phi, orig->type(),
                                           static_cast<unsigned>(edges.size()));
            closed->attachSide(&fn.sideTable());
            for (unsigned i = 0; i < edges.size(); ++i) {
                BasicBlock* pred = edges[i];
                bool cloned = false;
                BasicBlock* source = sourceOf(pred, cloned);
                Value* incoming = module.context().getUndef(orig->type());
                if (dominatesLoopValue(orig, source))
                    incoming = cloned ? mapped : orig;
                closed->setOperand(i, incoming);
                closed->addIncoming(pred);
            }
            if (exit->instructions().empty()) exit->append(closed);
            else exit->insertBefore(exit->instructions().front(), closed);
            rewriteOutsideUses(orig, closed);
        }
    }
    return true;
}

bool countedBoundOutside(Value* bound, Function& fn,
                         const std::unordered_set<BasicBlock*>& loop) {
    if (!bound) return false;
    if (bound->isConstant() || bound->isArgument() || bound->isGlobalValue()) return true;
    auto* inst = dynamic_cast<Instruction*>(bound);
    if (!inst) return true;
    BasicBlock* home = homeOf(fn, inst);
    return home && !loop.count(home);
}

bool unrollCountedBy4(Module& module, Function& fn, BasicBlock* header, BasicBlock* latch,
                      const std::unordered_set<BasicBlock*>& loop) {
    if ((loop.size() != 1 && loop.size() != 2) || !loop.count(header) || !loop.count(latch))
        return false;
    if (header->label().find("o2.unroll4.") == 0) return false;

    BasicBlock* pre = nullptr;
    for (BasicBlock* pred : header->predecessors()) {
        if (loop.count(pred)) continue;
        if (pre) return false;
        pre = pred;
    }
    if (!pre || pre->label().find("o2.rem4.") == 0) return false;
    Instruction* preTerm = terminatorOf(pre);
    if (!preTerm || preTerm->opcode() != Opcode::Br || preTerm->successors().size() != 1 ||
        preTerm->successors()[0] != header)
        return false;

    Instruction* term = terminatorOf(header);
    Instruction* latchTerm = terminatorOf(latch);
    if (!term || term->opcode() != Opcode::CondBr || term->numOperands() < 1 ||
        term->successors().size() != 2 || !latchTerm)
        return false;
    if (latch != header) {
        if (latchTerm->opcode() != Opcode::Br || latchTerm->successors().size() != 1 ||
            latchTerm->successors()[0] != header)
            return false;
    }
    BasicBlock* exit = nullptr;
    bool staysInLoop = false;
    for (BasicBlock* succ : term->successors()) {
        if (loop.count(succ)) staysInLoop = true;
        else {
            if (exit) return false;
            exit = succ;
        }
    }
    if (!staysInLoop || !exit) return false;
    if (latch == header) {
        bool hasBackedge = false;
        for (BasicBlock* succ : term->successors())
            if (succ == header) hasBackedge = true;
        if (!hasBackedge) return false;
    }

    unsigned insts = 0;
    for (BasicBlock* bb : {header, latch}) {
        if (bb != header && bb != latch) continue;
        for (Instruction* inst : bb->instructions()) {
            if (inst->opcode() == Opcode::Call) return false;
            if (inst->type() && inst->type()->isVector()) return false;
            if (inst->opcode() != Opcode::Phi && !cminus::ir::isTerminator(inst->opcode())) ++insts;
        }
        if (bb == latch) break;
    }
    if (insts == 0 || insts > 24) return false;

    auto* cmp = dynamic_cast<Instruction*>(term->operand(0));
    if (!cmp || cmp->opcode() != Opcode::ICmp || cmp->numOperands() < 2) return false;
    const IPred pred = cmp->ipred();
    if (pred != IPred::SLT && pred != IPred::ULT && pred != IPred::SLE && pred != IPred::ULE)
        return false;

    std::vector<Instruction*> phis;
    for (Instruction* inst : header->instructions()) {
        if (inst->opcode() != Opcode::Phi) break;
        phis.push_back(inst);
    }
    if (phis.empty()) return false;

    Instruction* iv = nullptr;
    Instruction* ivNext = nullptr;
    Value* start = nullptr;
    for (Instruction* phi : phis) {
        if (!phi->type() || !phi->type()->isInt()) continue;
        const unsigned bits = phi->type()->bits();
        if (bits != 32 && bits != 64) continue;
        Value* fromPre = nullptr;
        Value* fromLatch = nullptr;
        for (unsigned i = 0; i < phi->incomingBlocks().size(); ++i) {
            if (phi->incomingBlocks()[i] == pre) fromPre = phi->operand(i);
            if (phi->incomingBlocks()[i] == latch) fromLatch = phi->operand(i);
        }
        auto* next = dynamic_cast<Instruction*>(fromLatch);
        if (!fromPre || !next || next->opcode() != Opcode::Add || next->numOperands() < 2)
            continue;
        ConstantInt* step = nullptr;
        if (next->operand(0) == phi) step = asConstInt(next->operand(1));
        else if (next->operand(1) == phi) step = asConstInt(next->operand(0));
        if (!step || step->value() != 1) continue;
        if (cmp->operand(0) != phi && cmp->operand(1) != phi &&
            cmp->operand(0) != next && cmp->operand(1) != next)
            continue;
        iv = phi;
        ivNext = next;
        start = fromPre;
        break;
    }
    if (!iv || !ivNext || !start) return false;
    auto* startC = asConstInt(start);
    if (!startC) return false;

    if (cmp->operand(0) == ivNext || cmp->operand(1) == ivNext) return false;
    Value* bound = nullptr;
    if (cmp->operand(0) == iv) bound = cmp->operand(1);
    else if (cmp->operand(1) == iv) bound = cmp->operand(0);
    if (!countedBoundOutside(bound, fn, loop)) return false;

    Type* ivTy = iv->type();
    const unsigned bits = ivTy->bits();
    const bool signedPred = pred == IPred::SLT || pred == IPred::SLE;
    const int64_t startVal = startC->signedValue();
    if (signedPred && startVal < 0) return false;
    const uint64_t startBits = startC->value();
    const uint64_t maxVal = bits >= 64 ? ~uint64_t{0} : ((uint64_t{1} << bits) - 1);
    const uint64_t need = (pred == IPred::SLE || pred == IPred::ULE) ? 3u : 4u;
    if (startBits > maxVal - need) return false;

    const unsigned tag = static_cast<unsigned>(fn.blocks().size());
    BasicBlock* unrollPre = fn.addBlock("o2.unroll4.pre." + std::to_string(tag));
    BasicBlock* unrollHead = fn.addBlock("o2.unroll4." + std::to_string(tag));
    BasicBlock* remPre = fn.addBlock("o2.rem4." + std::to_string(tag));

    Value* can = nullptr;
    {
        Value* first = module.context().getInt(ivTy, startBits + need);
        auto* gate = new Instruction(Opcode::ICmp, module.context().intTy(1), 2);
        gate->attachSide(&fn.sideTable());
        gate->setIpred(signedPred ? IPred::SGE : IPred::UGE);
        gate->setOperand(0, bound);
        gate->setOperand(1, first);
        pre->insertBefore(preTerm, gate);
        can = gate;
    }
    replaceTerminator(pre, makeCondBr(module, fn, can, unrollPre, remPre));

    const uint64_t bias = (pred == IPred::SLE || pred == IPred::ULE) ? 3u : 4u;
    Value* limit = makeBin(module, fn, unrollPre, Opcode::Sub, ivTy, bound,
                           module.context().getInt(ivTy, bias));
    unrollPre->append(makeBr(module, fn, unrollHead));

    std::vector<Instruction*> unrollPhis;
    std::unordered_map<Instruction*, Value*> startOf;
    for (Instruction* phi : phis) {
        Value* fromPre = module.context().getUndef(phi->type());
        for (unsigned i = 0; i < phi->incomingBlocks().size(); ++i)
            if (phi->incomingBlocks()[i] == pre) fromPre = phi->operand(i);
        startOf[phi] = fromPre;
        auto* up = new Instruction(Opcode::Phi, phi->type(), 2);
        up->attachSide(&fn.sideTable());
        up->setOperand(0, fromPre);
        up->addIncoming(unrollPre);
        up->setOperand(1, fromPre);
        up->addIncoming(unrollHead);
        unrollHead->append(up);
        unrollPhis.push_back(up);
    }
    Instruction* unrollIv = nullptr;
    for (size_t i = 0; i < phis.size(); ++i)
        if (phis[i] == iv) unrollIv = unrollPhis[i];
    if (!unrollIv) return false;

    std::unordered_map<Instruction*, Value*> carried;
    for (size_t i = 0; i < phis.size(); ++i) carried[phis[i]] = unrollPhis[i];

    for (unsigned chunk = 0; chunk < 4; ++chunk) {
        std::unordered_map<Value*, Value*> map;
        for (Instruction* phi : phis) map[phi] = carried[phi];
        if (chunk != 0) {
            Value* stepped = makeBin(module, fn, unrollHead, Opcode::Add, ivTy, unrollIv,
                                     module.context().getInt(ivTy, chunk));
            map[iv] = stepped;
        }
        auto cloneBody = [&](BasicBlock* bb) {
            for (Instruction* inst : bb->instructions()) {
                if (inst->opcode() == Opcode::Phi || cminus::ir::isTerminator(inst->opcode()))
                    continue;
                if (inst == cmp) continue;
                Instruction* copy = inst->clone();
                copy->attachSide(&fn.sideTable());
                for (unsigned i = 0; i < copy->numOperands(); ++i) {
                    auto found = map.find(copy->operand(i));
                    if (found != map.end()) copy->setOperand(i, found->second);
                }
                Instruction* headTerm = terminatorOf(unrollHead);
                if (headTerm) unrollHead->insertBefore(headTerm, copy);
                else unrollHead->append(copy);
                map[inst] = copy;
            }
        };
        cloneBody(header);
        if (latch != header) cloneBody(latch);
        for (Instruction* phi : phis) {
            Value* next = module.context().getUndef(phi->type());
            for (unsigned i = 0; i < phi->incomingBlocks().size(); ++i)
                if (phi->incomingBlocks()[i] == latch) next = phi->operand(i);
            auto found = map.find(next);
            carried[phi] = found == map.end() ? next : found->second;
        }
    }

    Value* iv4 = carried[iv];
    unrollIv->setOperand(1, iv4);
    for (size_t i = 0; i < phis.size(); ++i)
        unrollPhis[i]->setOperand(1, carried[phis[i]]);

    Value* more = makeCmp(module, fn, unrollHead,
                          signedPred ? IPred::SLE : IPred::ULE, iv4, limit);
    unrollHead->append(makeCondBr(module, fn, more, unrollHead, remPre));

    std::unordered_map<Instruction*, Instruction*> remPhis;
    for (Instruction* phi : phis) {
        auto* rp = new Instruction(Opcode::Phi, phi->type(), 2);
        rp->attachSide(&fn.sideTable());
        rp->setOperand(0, startOf[phi]);
        rp->addIncoming(pre);
        rp->setOperand(1, carried[phi]);
        rp->addIncoming(unrollHead);
        remPre->append(rp);
        remPhis[phi] = rp;
    }
    remPre->append(makeBr(module, fn, header));

    for (Instruction* phi : phis) {
        for (unsigned i = 0; i < phi->incomingBlocks().size(); ++i) {
            if (phi->incomingBlocks()[i] != pre) continue;
            phi->setIncomingBlock(i, remPre);
            phi->setOperand(i, remPhis[phi]);
        }
    }
    return true;
}

uint64_t doubleBitsOf(int64_t value) {
    const double converted = static_cast<double>(value);
    uint64_t bits = 0;
    std::memcpy(&bits, &converted, sizeof(bits));
    return bits;
}

bool affineBiasFrom(Value* value, Instruction* iv, int64_t& bias) {
    bias = 0;
    for (unsigned depth = 0; depth < 8; ++depth) {
        if (value == iv) return true;
        auto* add = dynamic_cast<Instruction*>(value);
        if (!add || add->opcode() != Opcode::Add || add->numOperands() < 2) return false;
        ConstantInt* constant = asConstInt(add->operand(1));
        Value* other = add->operand(0);
        if (!constant) {
            constant = asConstInt(add->operand(0));
            other = add->operand(1);
        }
        if (!constant) return false;
        bias += constant->signedValue();
        value = other;
    }
    return false;
}

bool floatStrengthReduceFunction(Module& module, Function& fn) {
    bool hasConvert = false;
    for (BasicBlock* bb : fn.blocks()) {
        for (Instruction* inst : bb->instructions()) {
            if (inst->opcode() == Opcode::SIToFP) {
                hasConvert = true;
                break;
            }
        }
        if (hasConvert) break;
    }
    if (!hasConvert) return false;
    rebuildCFG(fn);
    DomTree tree;
    if (!buildDomTree(fn, tree)) return false;
    Type* f64 = module.context().floatTy(64);
    bool changed = false;
    std::unordered_set<BasicBlock*> seenHeaders;

    for (BasicBlock* latch : tree.rpo) {
        Instruction* term = terminatorOf(latch);
        if (!term) continue;
        for (BasicBlock* header : term->successors()) {
            if (!dominates(tree, header, latch) || !seenHeaders.insert(header).second) continue;
            std::unordered_set<BasicBlock*> loop;
            collectLoop(header, latch, loop);

            BasicBlock* pre = nullptr;
            bool uniquePre = true;
            for (BasicBlock* pred : header->predecessors()) {
                if (loop.count(pred)) continue;
                if (pre) uniquePre = false;
                pre = pred;
            }
            if (!uniquePre || !pre || header->predecessors().size() != 2) continue;

            Instruction* iv = nullptr;
            Instruction* ivNext = nullptr;
            Value* start = nullptr;
            int64_t step = 0;
            for (Instruction* inst : header->instructions()) {
                if (inst->opcode() != Opcode::Phi) break;
                if (!inst->type() || !inst->type()->isInt() || inst->type()->bits() != 32) continue;
                if (inst->incomingBlocks().size() != 2) continue;
                Value* fromPre = nullptr;
                Value* fromLatch = nullptr;
                for (unsigned i = 0; i < inst->incomingBlocks().size(); ++i) {
                    if (inst->incomingBlocks()[i] == pre) fromPre = inst->operand(i);
                    if (inst->incomingBlocks()[i] == latch) fromLatch = inst->operand(i);
                }
                auto* next = dynamic_cast<Instruction*>(fromLatch);
                int64_t stepVal = 0;
                if (!fromPre || !next || !affineBiasFrom(fromLatch, inst, stepVal)) continue;
                if (stepVal <= 0 || stepVal > 1024) continue;
                iv = inst;
                ivNext = next;
                start = fromPre;
                step = stepVal;
                break;
            }
            if (!iv || !ivNext || !start) continue;

            struct Convert {
                Instruction* inst = nullptr;
                int64_t bias = 0;
            };
            std::vector<Convert> converts;
            for (BasicBlock* bb : loop) {
                for (Instruction* inst : bb->instructions()) {
                    if (inst->opcode() != Opcode::SIToFP || !inst->type() ||
                        inst->type() != f64 || inst->numOperands() < 1)
                        continue;
                    int64_t bias = 0;
                    if (!affineBiasFrom(inst->operand(0), iv, bias)) continue;
                    converts.push_back({inst, bias});
                }
            }
            if (converts.empty()) continue;

            Value* startF = nullptr;
            if (auto* startC = asConstInt(start)) {
                startF = module.context().getFpBits(f64, doubleBitsOf(startC->signedValue()));
            } else {
                auto* cast = new Instruction(Opcode::SIToFP, f64, 1);
                cast->attachSide(&fn.sideTable());
                cast->setOperand(0, start);
                Instruction* preTerm = terminatorOf(pre);
                if (preTerm) pre->insertBefore(preTerm, cast);
                else pre->append(cast);
                startF = cast;
            }

            auto* phi = new Instruction(Opcode::Phi, f64, 2);
            phi->attachSide(&fn.sideTable());
            phi->setOperand(0, startF);
            phi->addIncoming(pre);
            phi->setOperand(1, startF);
            phi->addIncoming(latch);
            if (!header->instructions().empty())
                header->insertBefore(header->instructions().front(), phi);
            else
                header->append(phi);

            auto* nextF = new Instruction(Opcode::FAdd, f64, 2);
            nextF->attachSide(&fn.sideTable());
            nextF->setOperand(0, phi);
            nextF->setOperand(1, module.context().getFpBits(f64, doubleBitsOf(step)));
            Instruction* latchTerm = terminatorOf(latch);
            if (latchTerm) latch->insertBefore(latchTerm, nextF);
            else latch->append(nextF);
            phi->setOperand(1, nextF);

            for (const Convert& item : converts) {
                Value* replacement = phi;
                if (item.bias != 0) {
                    auto* biased = new Instruction(Opcode::FAdd, f64, 2);
                    biased->attachSide(&fn.sideTable());
                    biased->setOperand(0, phi);
                    biased->setOperand(1, module.context().getFpBits(f64, doubleBitsOf(item.bias)));
                    BasicBlock* bb = homeOf(fn, item.inst);
                    if (bb) bb->insertBefore(item.inst, biased);
                    replacement = biased;
                }
                item.inst->replaceAllUsesWith(replacement);
                if (BasicBlock* bb = homeOf(fn, item.inst)) eraseInst(bb, item.inst);
            }
            changed = true;
        }
    }
    if (changed) rebuildCFG(module);
    return changed;
}

bool unrollFunction(Module& module, Function& fn) {
    bool changed = floatStrengthReduceFunction(module, fn);
    // 每函数最多展开若干个小环，避免体积失控；每展开一次都重算支配关系。
    for (unsigned round = 0; round < 4; ++round) {
        rebuildCFG(fn);
        DomTree tree;
        if (!buildDomTree(fn, tree)) break;
        std::vector<std::pair<BasicBlock*, BasicBlock*>> loops;
        for (BasicBlock* latch : tree.rpo) {
            Instruction* term = terminatorOf(latch);
            if (!term) continue;
            for (BasicBlock* header : term->successors()) {
                if (dominates(tree, header, latch)) loops.push_back({header, latch});
            }
        }
        bool local = false;
        for (const auto& item : loops) {
            std::unordered_set<BasicBlock*> loop;
            collectLoop(item.first, item.second, loop, 2);
            if (loop.size() > 2) continue;
            if (unrollCountedBy4(module, fn, item.first, item.second, loop) ||
                cloneLoopOnce(module, fn, item.first, item.second, loop)) {
                local = true;
                changed = true;
                break;
            }
        }
        if (!local) break;
    }
    if (changed) repairPhis(module, fn);
    floatStrengthReduceFunction(module, fn);
    return changed;
}

bool isSelfTailSite(Function& fn, Instruction* call, Instruction*& retOut,
                    BasicBlock*& retBB) {
    if (!call || call->opcode() != Opcode::Call || call->operand(0) != &fn) return false;
    BasicBlock* bb = homeOf(fn, call);
    if (!bb) return false;
    const auto& insts = bb->instructions();
    size_t i = 0;
    for (; i < insts.size(); ++i) if (insts[i] == call) break;
    if (i + 1 >= insts.size()) return false;
    Instruction* next = insts[i + 1];
    if (next->opcode() == Opcode::Ret) {
        if (call->type() && !call->type()->isVoid()) {
            if (next->numOperands() < 1 || next->operand(0) != call) return false;
        }
        retOut = next;
        retBB = bb;
        return true;
    }
    // call; pending; icmp; condbr; 续块 ret
    if (i + 3 >= insts.size()) return false;
    auto* pendingFn = asFunction(next->operand(0));
    if (next->opcode() != Opcode::Call || !pendingFn ||
        (pendingFn->name() != "cm_exc_pending" && pendingFn->name() != "cm_exc_pending_fast"))
        return false;
    Instruction* cmp = insts[i + 2];
    Instruction* cbr = insts[i + 3];
    if (cmp->opcode() != Opcode::ICmp || cbr->opcode() != Opcode::CondBr ||
        cbr->successors().size() != 2)
        return false;
    BasicBlock* cont = cbr->successors()[1];
    Instruction* ret = terminatorOf(cont);
    if (!ret || ret->opcode() != Opcode::Ret) return false;
    if (call->type() && !call->type()->isVoid()) {
        if (ret->numOperands() < 1 || ret->operand(0) != call) return false;
    }
    retOut = ret;
    retBB = cont;
    return true;
}

bool isEnterCall(Instruction* inst) {
    if (!inst || inst->opcode() != Opcode::Call || inst->numOperands() < 1) return false;
    auto* fn = asFunction(inst->operand(0));
    return fn && (fn->name() == "cm_function_enter" || fn->name() == "cm_cancel_enter");
}

BasicBlock* bodyStartAfterEnter(Function& fn) {
    BasicBlock* entry = fn.entry();
    if (!entry) return nullptr;
    bool sawEnter = false;
    for (Instruction* inst : entry->instructions()) {
        if (isEnterCall(inst)) sawEnter = true;
    }
    if (!sawEnter) return entry;
    Instruction* term = terminatorOf(entry);
    if (term && term->opcode() == Opcode::CondBr && term->successors().size() == 2)
        return term->successors()[1];
    if (term && term->opcode() == Opcode::Br && !term->successors().empty())
        return term->successors()[0];
    return entry;
}

bool tailRecurseFunction(Module& module, Function& fn) {
    rebuildCFG(fn);
    std::vector<Instruction*> tails;
    for (BasicBlock* bb : fn.blocks()) {
        for (Instruction* inst : bb->instructions()) {
            Instruction* ret = nullptr;
            BasicBlock* retBB = nullptr;
            if (isSelfTailSite(fn, inst, ret, retBB)) tails.push_back(inst);
        }
    }
    if (tails.empty() || !fn.entry()) return false;

    BasicBlock* entry = fn.entry();
    BasicBlock* reentry = bodyStartAfterEnter(fn);
    if (!reentry) return false;
    BasicBlock* header = fn.addBlock("o2.tail");
    BasicBlock* firstPred = entry;

    if (reentry == entry) {
        std::vector<Instruction*> move;
        bool afterEnter = false;
        bool sawEnter = false;
        for (Instruction* inst : entry->instructions()) {
            if (inst->opcode() == Opcode::Alloca || inst->opcode() == Opcode::Store) continue;
            if (isEnterCall(inst)) { sawEnter = true; continue; }
            if (sawEnter && !afterEnter) {
                auto* callee = inst->opcode() == Opcode::Call ? asFunction(inst->operand(0)) : nullptr;
                if (callee && (callee->name() == "cm_exc_pending" ||
                               callee->name() == "cm_exc_pending_fast" ||
                               callee->name() == "cm_exc_trace"))
                    continue;
                if (inst->opcode() == Opcode::ICmp || inst->opcode() == Opcode::CondBr) continue;
            }
            move.push_back(inst);
        }
        for (Instruction* inst : move) entry->transferTo(header, inst);
        if (!terminatorOf(entry)) entry->append(makeBr(module, fn, header));
        firstPred = entry;
    } else {
        Instruction* term = terminatorOf(entry);
        if (term) term->replaceSuccessor(reentry, header);
        header->append(makeBr(module, fn, reentry));
        firstPred = header;
        for (Instruction* inst : reentry->instructions()) {
            if (inst->opcode() != Opcode::Phi) break;
            for (unsigned i = 0; i < inst->incomingBlocks().size(); ++i) {
                if (inst->incomingBlocks()[i] == entry) inst->setIncomingBlock(i, header);
            }
        }
    }

    std::vector<Instruction*> phis;
    for (unsigned i = 0; i < fn.argumentCount(); ++i) {
        Argument* arg = fn.argument(i);
        auto* phi = new Instruction(Opcode::Phi, arg->type(), 1);
        phi->attachSide(&fn.sideTable());
        phi->setOperand(0, arg);
        phi->addIncoming(reentry == entry ? entry : entry);
        if (header->instructions().empty()) header->append(phi);
        else header->insertBefore(header->instructions().front(), phi);
        arg->replaceAllUsesWith(phi);
        phi->setOperand(0, arg);
        phis.push_back(phi);
    }
    (void)firstPred;

    for (Instruction* call : tails) {
        Instruction* ret = nullptr;
        BasicBlock* retBB = nullptr;
        if (!isSelfTailSite(fn, call, ret, retBB)) continue;
        BasicBlock* callBB = homeOf(fn, call);
        if (!callBB) continue;
        // 扩展每个参数 φ 的入边。
        for (unsigned i = 0; i < phis.size(); ++i) {
            Instruction* old = phis[i];
            auto* next = new Instruction(Opcode::Phi, old->type(), old->numOperands() + 1);
            next->attachSide(&fn.sideTable());
            for (unsigned k = 0; k < old->numOperands(); ++k) {
                next->setOperand(k, old->operand(k));
                next->addIncoming(old->incomingBlocks()[k]);
            }
            Value* incoming = (i + 1 < call->numOperands()) ? call->operand(i + 1)
                                                            : module.context().getUndef(old->type());
            next->setOperand(old->numOperands(), incoming);
            next->addIncoming(callBB);
            header->insertBefore(old, next);
            old->replaceAllUsesWith(next);
            next->setOperand(old->numOperands(), incoming);
            eraseInst(header, old);
            phis[i] = next;
        }
        // 去掉尾调用及其后的 pending 探测，改跳回环头。
        std::vector<Instruction*> kill;
        bool seen = false;
        for (Instruction* inst : callBB->instructions()) {
            if (inst == call) seen = true;
            if (seen) kill.push_back(inst);
        }
        // 从尾部往前删：先去掉 ret / pending 探测，尾调用的结果才会变成无用。
        for (size_t k = kill.size(); k-- > 0;) {
            Instruction* inst = kill[k];
            if (!inst->useEmpty()) {
                Value* filler = inst->type() && inst->type()->isPtr()
                    ? static_cast<Value*>(module.context().getNull(inst->type()))
                    : static_cast<Value*>(module.context().getUndef(
                          inst->type() ? inst->type() : module.context().intTy(1)));
                inst->replaceAllUsesWith(filler);
            }
            eraseInst(callBB, inst);
        }
        callBB->append(makeBr(module, fn, header));
        if (retBB && retBB != callBB) {
            Instruction* retTerm = terminatorOf(retBB);
            if (retTerm && retTerm->opcode() == Opcode::Ret) {
                replaceTerminator(retBB, makeBr(module, fn, header));
            }
        }
    }
    repairPhis(module, fn);
    return true;
}

bool quietAccumCall(Function* callee, Function& fn) {
    if (!callee) return false;
    if (callee == &fn) return true;
    const std::string& name = callee->name();
    return name == "cm_function_enter" || name == "cm_cancel_enter" ||
           name == "cm_exc_pending" || name == "cm_exc_pending_fast" ||
           name == "cm_exc_trace" ||
           name == "cm_task_join_implicit" || name == "cm_gc_stack_dirty" ||
           name == "cm_frame_push" || name == "cm_frame_pop" ||
           name == "cm_poll_address" || name == "cm_safepoint";
}

bool pointerRootsAtAllocaO2(Value* ptr) {
    for (unsigned depth = 0; ptr && depth < 16; ++depth) {
        Instruction* inst = asInst(ptr);
        if (!inst) return false;
        if (inst->opcode() == Opcode::Alloca) return true;
        if ((inst->opcode() == Opcode::GetElementPtr || inst->opcode() == Opcode::BitCast ||
             inst->opcode() == Opcode::AddrSpaceCast) &&
            inst->numOperands() >= 1) {
            ptr = inst->operand(0);
            continue;
        }
        return false;
    }
    return false;
}

Instruction* selfCallOf(Value* v, Function& fn) {
    Instruction* inst = asInst(v);
    if (!inst || inst->opcode() != Opcode::Call || inst->numOperands() < 1) return nullptr;
    return inst->operand(0) == &fn ? inst : nullptr;
}

bool unwindReturnBlock(BasicBlock* bb) {
    if (!bb) return false;
    if (bb->label().find("unwind") == 0) return true;
    for (Instruction* inst : bb->instructions()) {
        if (inst->opcode() != Opcode::Call || inst->numOperands() < 1) continue;
        auto* callee = asFunction(inst->operand(0));
        if (callee && callee->name() == "cm_task_join_implicit") return true;
    }
    return false;
}

Value* accumIdentity(Module& module, Opcode op, Type* ty) {
    if (!ty || !ty->isInt()) return nullptr;
    if (op == Opcode::Add || op == Opcode::Xor || op == Opcode::Or)
        return module.context().getInt(ty, 0);
    if (op == Opcode::Mul) return module.context().getInt(ty, 1);
    if (op == Opcode::And) return module.context().getInt(ty, maskOf(ty));
    return nullptr;
}

// 把 return f(...) ⊕ x 收成累加环，fib 这类双递归就能少掉一半调用。
bool accumRecurseFunction(Module& module, Function& fn) {
    rebuildCFG(fn);
    Type* sig = fn.signature();
    Type* retTy = sig ? sig->returnType() : nullptr;
    if (!retTy || !retTy->isInt() || !fn.entry()) return false;

    std::vector<Instruction*> selfCalls;
    for (BasicBlock* bb : fn.blocks()) {
        for (Instruction* inst : bb->instructions()) {
            if (inst->opcode() == Opcode::Store && inst->numOperands() >= 2 &&
                !pointerRootsAtAllocaO2(inst->operand(1)))
                return false;
            if (inst->opcode() != Opcode::Call || inst->numOperands() < 1) continue;
            auto* callee = asFunction(inst->operand(0));
            if (!quietAccumCall(callee, fn)) return false;
            if (callee == &fn) selfCalls.push_back(inst);
        }
    }
    if (selfCalls.empty() || selfCalls.size() > 2) return false;

    Instruction* accumRet = nullptr;
    Instruction* accumOp = nullptr;
    BasicBlock* accumBB = nullptr;
    Instruction* loopCall = nullptr;
    Value* kept = nullptr;
    unsigned baseRets = 0;
    for (BasicBlock* bb : fn.blocks()) {
        Instruction* term = terminatorOf(bb);
        if (!term || term->opcode() != Opcode::Ret) continue;
        if (unwindReturnBlock(bb)) continue;
        if (term->numOperands() < 1) return false;
        Instruction* op = asInst(term->operand(0));
        Instruction* leftCall = op && op->numOperands() >= 2 ? selfCallOf(op->operand(0), fn) : nullptr;
        Instruction* rightCall = op && op->numOperands() >= 2 ? selfCallOf(op->operand(1), fn) : nullptr;
        if (op && cminus::ir::isAssociative(op->opcode()) && op->type() && op->type()->isInt() &&
            (leftCall || rightCall)) {
            if (accumRet) return false;
            accumRet = term;
            accumOp = op;
            accumBB = bb;
            if (leftCall && rightCall) {
                loopCall = rightCall;
                kept = op->operand(0);
            } else if (rightCall) {
                loopCall = rightCall;
                kept = op->operand(0);
            } else {
                loopCall = leftCall;
                kept = op->operand(1);
            }
        } else {
            if (selfCallOf(term->operand(0), fn)) return false;
            ++baseRets;
        }
    }
    if (!accumRet || !accumOp || !loopCall || !kept || baseRets == 0) return false;
    if (loopCall->numOperands() != fn.argumentCount() + 1) return false;
    Value* identity = accumIdentity(module, accumOp->opcode(), retTy);
    if (!identity) return false;
    // The backedge replaces the call and its continuation. A value computed
    // after the call (e.g. a load from a local array) cannot be used there.
    if (selfCalls.size() == 2 && !selfCallOf(kept, fn)) return false;
    if (auto* producer = asInst(kept)) {
        DomTree tree;
        if (!buildDomTree(fn, tree) || !instDominates(tree, fn, producer, loopCall))
            return false;
    }

    BasicBlock* entry = fn.entry();
    BasicBlock* reentry = bodyStartAfterEnter(fn);
    if (!reentry) return false;
    BasicBlock* header = fn.addBlock("o2.accum");
    if (reentry == entry) {
        std::vector<Instruction*> move;
        bool sawEnter = false;
        bool afterEnter = false;
        for (Instruction* inst : entry->instructions()) {
            if (inst->opcode() == Opcode::Alloca || inst->opcode() == Opcode::Store) continue;
            if (isEnterCall(inst)) { sawEnter = true; continue; }
            if (sawEnter && !afterEnter) {
                auto* callee = inst->opcode() == Opcode::Call ? asFunction(inst->operand(0)) : nullptr;
                if (callee && (callee->name() == "cm_exc_pending" ||
                               callee->name() == "cm_exc_pending_fast" ||
                               callee->name() == "cm_exc_trace"))
                    continue;
                if (inst->opcode() == Opcode::ICmp || inst->opcode() == Opcode::CondBr) continue;
            }
            move.push_back(inst);
        }
        for (Instruction* inst : move) entry->transferTo(header, inst);
        if (!terminatorOf(entry)) entry->append(makeBr(module, fn, header));
    } else {
        Instruction* term = terminatorOf(entry);
        if (term) term->replaceSuccessor(reentry, header);
        header->append(makeBr(module, fn, reentry));
        for (Instruction* inst : reentry->instructions()) {
            if (inst->opcode() != Opcode::Phi) break;
            for (unsigned i = 0; i < inst->incomingBlocks().size(); ++i) {
                if (inst->incomingBlocks()[i] == entry) inst->setIncomingBlock(i, header);
            }
        }
    }

    std::vector<Instruction*> argPhis;
    for (unsigned i = 0; i < fn.argumentCount(); ++i) {
        Argument* arg = fn.argument(i);
        auto* phi = new Instruction(Opcode::Phi, arg->type(), 1);
        phi->attachSide(&fn.sideTable());
        phi->setOperand(0, arg);
        phi->addIncoming(reentry == entry ? entry : entry);
        if (header->instructions().empty()) header->append(phi);
        else header->insertBefore(header->instructions().front(), phi);
        arg->replaceAllUsesWith(phi);
        phi->setOperand(0, arg);
        // kept is a local pointer, so replaceAllUsesWith does not update it.
        if (kept == arg) kept = phi;
        argPhis.push_back(phi);
    }
    auto* accPhi = new Instruction(Opcode::Phi, retTy, 1);
    accPhi->attachSide(&fn.sideTable());
    accPhi->setOperand(0, identity);
    accPhi->addIncoming(entry);
    if (header->instructions().empty()) header->append(accPhi);
    else header->insertBefore(header->instructions().front(), accPhi);

    for (BasicBlock* bb : fn.blocks()) {
        Instruction* term = terminatorOf(bb);
        if (!term || term->opcode() != Opcode::Ret || unwindReturnBlock(bb)) continue;
        if (term == accumRet) continue;
        if (term->numOperands() < 1) continue;
        auto* sum = new Instruction(accumOp->opcode(), retTy, 2);
        sum->attachSide(&fn.sideTable());
        sum->setOperand(0, accPhi);
        sum->setOperand(1, term->operand(0));
        bb->insertBefore(term, sum);
        term->setOperand(0, sum);
    }

    BasicBlock* callBB = homeOf(fn, loopCall);
    if (!callBB) return false;
    std::vector<Value*> nextArgs;
    for (unsigned i = 1; i < loopCall->numOperands(); ++i) nextArgs.push_back(loopCall->operand(i));

    // 环调用后面的 pending 探测一起拿掉，回边不再走第二次递归。
    {
        std::vector<Instruction*> kill;
        bool seen = false;
        for (Instruction* inst : callBB->instructions()) {
            if (inst == loopCall) seen = true;
            if (seen) kill.push_back(inst);
        }
        BasicBlock* cont = nullptr;
        if (kill.size() >= 4) {
            auto* pendingFn = kill[1]->opcode() == Opcode::Call ? asFunction(kill[1]->operand(0)) : nullptr;
            if (pendingFn && (pendingFn->name() == "cm_exc_pending" ||
                               pendingFn->name() == "cm_exc_pending_fast") &&
                kill[2]->opcode() == Opcode::ICmp && kill[3]->opcode() == Opcode::CondBr &&
                kill[3]->successors().size() == 2)
                cont = kill[3]->successors()[1];
        }
        for (size_t i = kill.size(); i-- > 0;) {
            Instruction* inst = kill[i];
            if (!inst->useEmpty()) {
                Value* filler = inst->type() && inst->type()->isPtr()
                    ? static_cast<Value*>(module.context().getNull(inst->type()))
                    : static_cast<Value*>(module.context().getUndef(
                          inst->type() ? inst->type() : module.context().intTy(1)));
                inst->replaceAllUsesWith(filler);
            }
            eraseInst(callBB, inst);
        }
        if (cont && cont != callBB && !terminatorOf(cont)) {
            // 继续块若只剩累加返回，后面统一改成回边。
        }
        (void)cont;
    }

    auto* nextAcc = new Instruction(accumOp->opcode(), retTy, 2);
    nextAcc->attachSide(&fn.sideTable());
    nextAcc->setOperand(0, accPhi);
    nextAcc->setOperand(1, kept);
    if (terminatorOf(callBB)) callBB->insertBefore(terminatorOf(callBB), nextAcc);
    else callBB->append(nextAcc);
    if (terminatorOf(callBB)) replaceTerminator(callBB, makeBr(module, fn, header));
    else callBB->append(makeBr(module, fn, header));

    if (accumBB && accumBB != callBB && terminatorOf(accumBB) &&
        terminatorOf(accumBB)->opcode() == Opcode::Ret) {
        replaceTerminator(accumBB, makeBr(module, fn, header));
    }

    for (unsigned i = 0; i < argPhis.size(); ++i) {
        Instruction* old = argPhis[i];
        auto* next = new Instruction(Opcode::Phi, old->type(), old->numOperands() + 1);
        next->attachSide(&fn.sideTable());
        for (unsigned k = 0; k < old->numOperands(); ++k) {
            next->setOperand(k, old->operand(k));
            next->addIncoming(old->incomingBlocks()[k]);
        }
        next->setOperand(old->numOperands(), nextArgs[i]);
        next->addIncoming(callBB);
        header->insertBefore(old, next);
        old->replaceAllUsesWith(next);
        next->setOperand(old->numOperands(), nextArgs[i]);
        eraseInst(header, old);
        argPhis[i] = next;
    }
    {
        auto* next = new Instruction(Opcode::Phi, retTy, 2);
        next->attachSide(&fn.sideTable());
        next->setOperand(0, identity);
        next->addIncoming(entry);
        next->setOperand(1, nextAcc);
        next->addIncoming(callBB);
        header->insertBefore(accPhi, next);
        accPhi->replaceAllUsesWith(next);
        eraseInst(header, accPhi);
    }

    repairPhis(module, fn);
    return true;
}

bool constantMergeModule(Module& module) {
    bool changed = false;
    std::vector<cminus::ir::GlobalVariable*> globals;
    for (const auto& g : module.globals()) globals.push_back(g.get());
    for (size_t i = 0; i < globals.size(); ++i) {
        if (!globals[i]->isReadOnlyGlobal() || !globals[i]->initializer()) continue;
        for (size_t j = i + 1; j < globals.size(); ++j) {
            if (!globals[j]->isReadOnlyGlobal() || !globals[j]->initializer()) continue;
            if (!sameType(globals[i]->valueType(), globals[j]->valueType())) continue;
            auto* a = dynamic_cast<ConstantInt*>(globals[i]->initializer());
            auto* b = dynamic_cast<ConstantInt*>(globals[j]->initializer());
            if (!a || !b || a->value() != b->value()) continue;
            globals[j]->replaceAllUsesWith(globals[i]);
            changed = true;
        }
    }
    return changed;
}

bool globalDCEModule(Module& module) {
    bool changed = false;
    bool local = true;
    while (local) {
        local = false;
        for (const auto& fn : module.functions()) {
            if (fn->isDeclaration()) continue;
            if (fn->name() == "cm$main" || fn->name() == "cm_main") continue;
            if (!fn->useEmpty()) continue;
            for (BasicBlock* bb : fn->blocks()) {
                for (Instruction* inst : bb->instructions()) inst->dropAllReferences();
            }
            fn->setDeclaration(true);
            local = true;
            changed = true;
        }
    }
    return changed;
}

template <typename Fn>
bool forEachDefined(Module& module, Fn fn) {
    bool changed = false;
    for (const auto& function : module.functions()) {
        if (function->isDeclaration()) continue;
        if (fn(*function)) changed = true;
    }
    return changed;
}

} // namespace

void runO2Early(cminus::ir::Module& module) {
    rebuildCFG(module);
    simplifyCFGModule(module);
}

void runO2IPO(cminus::ir::Module& module) {
    ipsccpModule(module);
    globalOptModule(module);
    simplifyCFGModule(module);
}

void runO2Middle(cminus::ir::Module& module) {
    jumpThreadModule(module);
    cvpModule(module);
    simplifyCFGModule(module);
    forEachDefined(module, [&](Function& fn) { return reassociateFunction(module, fn); });
    forEachDefined(module, [&](Function& fn) { return constraintFunction(module, fn); });
    forEachDefined(module, [&](Function& fn) { return gvnFunction(fn); });
    forEachDefined(module, [&](Function& fn) { return storeLoadForwardFunction(fn); });
    forEachDefined(module, [&](Function& fn) { return aggregatePeepholeFunction(fn); });
    forEachDefined(module, [&](Function& fn) { return deadAllocaFunction(fn); });
    forEachDefined(module, [&](Function& fn) { return sccpFunction(module, fn); });
    simplifyCFGModule(module);
    forEachDefined(module, [&](Function& fn) { return adceFunction(fn); });
    forEachDefined(module, [&](Function& fn) { return dseFunction(fn); });
    forEachDefined(module, [&](Function& fn) { return memcpyOptFunction(fn); });
    forEachDefined(module, [&](Function& fn) { return deadAllocaFunction(fn); });
    forEachDefined(module, [&](Function& fn) { return divRemFunction(module, fn); });
    simplifyCFGModule(module);
}

void runO2Loops(cminus::ir::Module& module) {
    forEachDefined(module, [&](Function& fn) { return loopSimplifyFunction(module, fn); });
    forEachDefined(module, [&](Function& fn) { return tailRecurseFunction(module, fn); });
    forEachDefined(module, [&](Function& fn) { return accumRecurseFunction(module, fn); });
    forEachDefined(module, [&](Function& fn) { return indVarsFunction(module, fn); });
    forEachDefined(module, [&](Function& fn) { return loopDeleteFunction(module, fn); });
}

void runO2Unroll(cminus::ir::Module& module) {
    forEachDefined(module, [&](Function& fn) { return unrollFunction(module, fn); });
}

// Extend the base range of pure integer recurrences after accumulator lowering.
// Match the entire normal path, including the exception check. A small bounded
// prefix avoids building recursive frames near the leaves of the call tree.
static bool extendRecurrenceBase(Module& module, Function& fn) {
    if (fn.argumentCount() != 1 || !fn.entry()) return false;
    auto* arg = fn.argument(0);
    auto* ty = arg->type();
    if (!ty->isInt() || ty->bits() != 32 || fn.signature()->returnType() != ty) return false;
    auto* entry = terminatorOf(fn.entry());
    if (!entry || entry->opcode() != Opcode::CondBr || fn.entry()->instructions().size() != 3 ||
        !isEnterCall(fn.entry()->instructions().front())) return false;
    auto* head = entry->successors()[1];
    auto* br = terminatorOf(head);
    if (!br || br->opcode() != Opcode::CondBr || head->instructions().size() != 4) return false;
    auto* test = asInst(br->operand(0));
    if (!test || test->opcode() != Opcode::ICmp || test->ipred() != IPred::SLT) return false;
    auto* n = asInst(test->operand(0));
    auto* limit = asConstInt(test->operand(1));
    if (!n || n->opcode() != Opcode::Phi || n->numOperands() != 2 || n->operand(0) != arg ||
        !limit || limit->value() < 1 || limit->value() > 8) return false;
    auto* base = br->successors()[0];
    auto* body = br->successors()[1];
    auto* ret = terminatorOf(base);
    auto* check = terminatorOf(body);
    if (!ret || ret->opcode() != Opcode::Ret || base->instructions().size() != 2 ||
        !check || check->opcode() != Opcode::CondBr || body->instructions().size() != 5) return false;
    auto* latch = check->successors()[1];
    auto* back = terminatorOf(latch);
    if (!back || back->opcode() != Opcode::Br || back->successors()[0] != head ||
        latch->instructions().size() != 3 || n->incomingBlocks()[1] != latch) return false;
    auto* sum = asInst(ret->operand(0));
    if (!sum || sum->opcode() != Opcode::Add || sum->operand(1) != n) return false;
    auto* acc = asInst(sum->operand(0));
    if (!acc || acc->opcode() != Opcode::Phi || acc->numOperands() != 2 ||
        acc->incomingBlocks() != n->incomingBlocks() || !asConstInt(acc->operand(0)) ||
        asConstInt(acc->operand(0))->value() != 0) return false;
    auto* step = asInst(acc->operand(1));
    if (!step || step->opcode() != Opcode::Add || step->operand(0) != acc) return false;
    auto* call = selfCallOf(step->operand(1), fn);
    auto* cmp = asInst(check->operand(0));
    if (!call || call->numOperands() != 2 || !cmp || cmp->opcode() != Opcode::ICmp ||
        cmp->ipred() != IPred::NE || !dynamic_cast<ConstantPointerNull*>(cmp->operand(1))) return false;
    auto* pending = asInst(cmp->operand(0));
    if (!pending || pending->opcode() != Opcode::Call || !asFunction(pending->operand(0)) ||
        (asFunction(pending->operand(0))->name() != "cm_exc_pending" &&
         asFunction(pending->operand(0))->name() != "cm_exc_pending_fast")) return false;
    const unsigned start = limit->value();
    auto decrement = [&](Value* v) -> unsigned {
        auto* sub = asInst(v);
        if (!sub || sub->opcode() != Opcode::Sub || sub->operand(0) != n) return 0;
        auto* k = asConstInt(sub->operand(1));
        return k && k->value() <= start ? k->value() : 0;
    };
    unsigned a = decrement(call->operand(1)), b = decrement(n->operand(1));
    if (!a || !b || call->operand(1) == n->operand(1) || homeOf(fn, call) != body ||
        homeOf(fn, step) != latch || homeOf(fn, sum) != base || homeOf(fn, test) != head ||
        homeOf(fn, pending) != body || homeOf(fn, cmp) != body ||
        homeOf(fn, asInst(call->operand(1))) != body ||
        homeOf(fn, asInst(n->operand(1))) != latch) return false;

    auto& ctx = module.context();
    constexpr unsigned extra = 8;
    uint32_t values[8 + extra] = {};
    for (unsigned i = 0; i < start; ++i) values[i] = i;
    Value* result = n;
    for (unsigned i = start; i < start + extra; ++i) {
        values[i] = values[i-a] + values[i-b];
        if (values[i] == i) continue;
        auto* eq = new Instruction(Opcode::ICmp, ctx.intTy(1), 2);
        eq->attachSide(&fn.sideTable());
        eq->setIpred(IPred::EQ);
        eq->setOperand(0, n);
        eq->setOperand(1, ctx.getInt(ty, i));
        base->insertBefore(sum, eq);
        auto* pick = new Instruction(Opcode::Select, ty, 3);
        pick->attachSide(&fn.sideTable());
        pick->setOperand(0, eq);
        pick->setOperand(1, ctx.getInt(ty, values[i]));
        pick->setOperand(2, result);
        base->insertBefore(sum, pick);
        result = pick;
    }
    sum->setOperand(1, result);
    test->setOperand(1, ctx.getInt(ty, start + extra));
    return true;
}

void runO2Late(cminus::ir::Module& module) {
    forEachDefined(module, [&](Function& fn) { return constraintFunction(module, fn); });
    simplifyCFGModule(module);
    forEachDefined(module, [&](Function& fn) { return extendRecurrenceBase(module, fn); });
    constantMergeModule(module);
    globalDCEModule(module);
}

void runSimplifyCFG(cminus::ir::Module& module) {
    simplifyCFGModule(module);
}

} // namespace backend

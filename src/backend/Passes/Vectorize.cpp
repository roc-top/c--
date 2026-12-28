#include "Vectorize.h"

#include "../../ir/Instruction.h"
#include "../../ir/Module.h"
#include "../../ir/Type.h"
#include "../../ir/Value.h"

#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace backend {
namespace {

using cminus::ir::BasicBlock;
using cminus::ir::ConstantAggregate;
using cminus::ir::ConstantInt;
using cminus::ir::Function;
using cminus::ir::IPred;
using cminus::ir::Instruction;
using cminus::ir::Module;
using cminus::ir::Opcode;
using cminus::ir::Type;
using cminus::ir::Value;
using cminus::ir::rebuildCFG;

Instruction* terminatorOf(BasicBlock* bb) {
    if (!bb || bb->instructions().empty()) return nullptr;
    Instruction* last = bb->instructions().back();
    return cminus::ir::isTerminator(last->opcode()) ? last : nullptr;
}

void eraseInst(BasicBlock* bb, Instruction* inst) {
    if (!bb || !inst) return;
    inst->dropAllReferences();
    bb->erase(inst);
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

Instruction* insertBeforeTerm(Function& fn, BasicBlock* bb, Instruction* inst) {
    inst->attachSide(&fn.sideTable());
    Instruction* term = terminatorOf(bb);
    if (term) bb->insertBefore(term, inst);
    else bb->append(inst);
    return inst;
}

ConstantInt* asInt(Value* v) { return dynamic_cast<ConstantInt*>(v); }

bool invariantInLoop(Value* v, const std::unordered_set<BasicBlock*>& loop) {
    auto* inst = dynamic_cast<Instruction*>(v);
    if (!inst) return true;
    for (BasicBlock* bb : loop)
        for (Instruction* item : bb->instructions())
            if (item == inst) return false;
    return true;
}

bool isVecBinOp(Opcode op) {
    return op == Opcode::Add || op == Opcode::Sub || op == Opcode::And ||
           op == Opcode::Or || op == Opcode::Xor;
}

bool isReduceOp(Opcode op) {
    return op == Opcode::Add || op == Opcode::Xor || op == Opcode::And || op == Opcode::Or;
}

Value* incomingFrom(Instruction* phi, BasicBlock* pred) {
    if (!phi) return nullptr;
    for (unsigned i = 0; i < phi->incomingBlocks().size(); ++i)
        if (phi->incomingBlocks()[i] == pred) return phi->operand(i);
    return nullptr;
}

BasicBlock* uniqueOutsidePred(BasicBlock* header, const std::unordered_set<BasicBlock*>& loop) {
    BasicBlock* found = nullptr;
    for (BasicBlock* pred : header->predecessors()) {
        if (loop.count(pred)) continue;
        if (found) return nullptr;
        found = pred;
    }
    return found;
}

void collectLoop(BasicBlock* header, BasicBlock* latch, std::unordered_set<BasicBlock*>& loop,
                 size_t limit = 0) {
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

struct DomTree {
    std::unordered_map<BasicBlock*, BasicBlock*> idom;
    std::unordered_map<BasicBlock*, unsigned> rpoIndex;
    std::unordered_map<BasicBlock*, std::vector<BasicBlock*>> children;
    std::unordered_map<BasicBlock*, unsigned> tin;
    std::unordered_map<BasicBlock*, unsigned> tout;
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
    std::unordered_set<BasicBlock*> seen;
    const size_t blockReserve = fn.blocks().size() * 2 + 1;
    seen.reserve(blockReserve);
    tree.rpoIndex.reserve(blockReserve);
    tree.idom.reserve(blockReserve);
    tree.children.reserve(blockReserve);
    tree.tin.reserve(blockReserve);
    tree.tout.reserve(blockReserve);
    std::vector<BasicBlock*> post;
    dfsPost(entry, seen, post);
    std::vector<BasicBlock*> rpo(post.rbegin(), post.rend());
    for (unsigned i = 0; i < rpo.size(); ++i) tree.rpoIndex[rpo[i]] = i;
    tree.idom[entry] = entry;
    bool changed = true;
    while (changed) {
        changed = false;
        for (BasicBlock* bb : rpo) {
            if (bb == entry) continue;
            BasicBlock* newIdom = nullptr;
            for (BasicBlock* pred : bb->predecessors()) {
                // No later predecessor can raise the common dominator above entry.
                if (newIdom == entry) break;
                if (!tree.rpoIndex.count(pred) || !tree.idom.count(pred)) continue;
                if (!newIdom) {
                    newIdom = pred;
                    continue;
                }
                BasicBlock* a = pred;
                BasicBlock* b = newIdom;
                while (a != b) {
                    while (tree.rpoIndex[a] > tree.rpoIndex[b]) a = tree.idom[a];
                    while (tree.rpoIndex[b] > tree.rpoIndex[a]) b = tree.idom[b];
                }
                newIdom = a;
            }
            if (newIdom && tree.idom[bb] != newIdom) {
                tree.idom[bb] = newIdom;
                changed = true;
            }
        }
    }
    if (!tree.idom.count(entry)) return false;
    for (BasicBlock* bb : rpo) {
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

Value* stripPointerCasts(Value* value) {
    while (auto* inst = dynamic_cast<Instruction*>(value)) {
        if (inst->opcode() != Opcode::AddrSpaceCast && inst->opcode() != Opcode::BitCast)
            break;
        if (inst->numOperands() < 1) break;
        value = inst->operand(0);
    }
    return value;
}

unsigned provenBaseAlign(Value* base) {
    Value* cur = stripPointerCasts(base);
    for (unsigned hop = 0; hop < 4 && cur; ++hop) {
        auto* inst = dynamic_cast<Instruction*>(cur);
        if (!inst) return 1;
        if (inst->opcode() == Opcode::Alloca) {
            if (inst->align() >= 16) return 16;
            Type* elem = inst->sourceElementType();
            if (inst->imm() > 1 && elem && elem->isInt() && elem->bits() == 32 &&
                inst->align() >= 16)
                return 16;
            return 1;
        }
        if (inst->opcode() == Opcode::GetElementPtr && inst->numOperands() >= 1) {
            cur = stripPointerCasts(inst->operand(0));
            continue;
        }
        if (inst->opcode() == Opcode::AddrSpaceCast || inst->opcode() == Opcode::BitCast) {
            cur = stripPointerCasts(inst->operand(0));
            continue;
        }
        return 1;
    }
    return 1;
}

struct LoopPlan {
    BasicBlock* header = nullptr;
    BasicBlock* latch = nullptr;
    BasicBlock* preheader = nullptr;
    BasicBlock* exit = nullptr;
    Instruction* iv = nullptr;
    Instruction* ivNext = nullptr;
    Value* bound = nullptr;
    IPred pred = IPred::SLT;
    bool compareNext = false;
    std::vector<Instruction*> reductions;
    std::unordered_map<Instruction*, Instruction*> reduceOp;
    Value* base = nullptr;
    unsigned align = 1;
    bool hasLoad = false;
    bool hasMul = false;
    bool ivAsData = false;
};

bool matchIndex(Value* index, Instruction* iv) {
    if (index == iv) return true;
    auto* inst = dynamic_cast<Instruction*>(index);
    if (!inst) return false;
    if ((inst->opcode() == Opcode::ZExt || inst->opcode() == Opcode::SExt) &&
        inst->operand(0) == iv)
        return true;
    return false;
}

bool isIvValue(Value* v, Instruction* iv, Instruction* ivNext) {
    if (v == iv || v == ivNext) return true;
    auto* inst = dynamic_cast<Instruction*>(v);
    if (!inst) return false;
    return (inst->opcode() == Opcode::ZExt || inst->opcode() == Opcode::SExt ||
            inst->opcode() == Opcode::Trunc) &&
           inst->operand(0) == iv;
}

bool analyzeLoop(Function& fn, BasicBlock* header, BasicBlock* latch, LoopPlan& plan) {
    (void)fn;
    std::unordered_set<BasicBlock*> loop;
    collectLoop(header, latch, loop, 2);
    if (loop.size() > 2) return false;
    plan.header = header;
    plan.latch = latch;
    plan.preheader = uniqueOutsidePred(header, loop);
    if (!plan.preheader) return false;

    Instruction* latchTerm = terminatorOf(latch);
    Instruction* headerTerm = terminatorOf(header);
    if (!latchTerm || !headerTerm) return false;

    BasicBlock* exit = nullptr;
    auto takeExit = [&](Instruction* term, BasicBlock* from) {
        if (term->opcode() != Opcode::CondBr || term->successors().size() != 2) return false;
        BasicBlock* a = term->successors()[0];
        BasicBlock* b = term->successors()[1];
        const bool aLoop = loop.count(a);
        const bool bLoop = loop.count(b);
        if (aLoop == bLoop) return false;
        exit = aLoop ? b : a;
        (void)from;
        return true;
    };
    if (latch == header) {
        if (!takeExit(headerTerm, header)) return false;
    } else if (!takeExit(latchTerm, latch) && !takeExit(headerTerm, header)) {
        return false;
    }
    plan.exit = exit;

    Instruction* iv = nullptr;
    Value* start = nullptr;
    Instruction* ivNext = nullptr;
    for (Instruction* inst : header->instructions()) {
        if (inst->opcode() != Opcode::Phi) break;
        if (!inst->type() || !inst->type()->isInt()) return false;
        Value* fromPre = incomingFrom(inst, plan.preheader);
        Value* fromLatch = incomingFrom(inst, latch);
        auto* step = dynamic_cast<Instruction*>(fromLatch);
        if (step && step->opcode() == Opcode::Add &&
            ((step->operand(0) == inst && asInt(step->operand(1)) &&
              asInt(step->operand(1))->value() == 1) ||
             (step->operand(1) == inst && asInt(step->operand(0)) &&
              asInt(step->operand(0))->value() == 1))) {
            if (iv) return false;
            iv = inst;
            start = fromPre;
            ivNext = step;
        }
    }
    if (!iv || !start || !asInt(start) || asInt(start)->value() != 0) return false;
    plan.iv = iv;
    plan.ivNext = ivNext;

    Instruction* cmp = nullptr;
    Instruction* branch = latch == header ? headerTerm : latchTerm;
    if (branch->opcode() != Opcode::CondBr) branch = headerTerm;
    if (branch->opcode() != Opcode::CondBr) return false;
    cmp = dynamic_cast<Instruction*>(branch->operand(0));
    if (!cmp || cmp->opcode() != Opcode::ICmp) return false;
    Value* left = cmp->operand(0);
    Value* right = cmp->operand(1);
    IPred pred = cmp->ipred();
    if (left == ivNext || left == iv) {
        plan.compareNext = left == ivNext;
        plan.bound = right;
    } else if (right == ivNext || right == iv) {
        plan.compareNext = right == ivNext;
        plan.bound = left;
        switch (pred) {
            case IPred::SLT: pred = IPred::SGT; break;
            case IPred::SGT: pred = IPred::SLT; break;
            case IPred::SLE: pred = IPred::SGE; break;
            case IPred::SGE: pred = IPred::SLE; break;
            case IPred::ULT: pred = IPred::UGT; break;
            case IPred::UGT: pred = IPred::ULT; break;
            case IPred::ULE: pred = IPred::UGE; break;
            case IPred::UGE: pred = IPred::ULE; break;
            default: break;
        }
    } else {
        return false;
    }
    if (pred != IPred::SLT && pred != IPred::ULT) return false;
    if (plan.compareNext) return false;
    plan.pred = pred;
    if (!plan.bound || !plan.bound->type() || !plan.bound->type()->isInt()) return false;
    if (plan.bound->type()->key() != iv->type()->key()) return false;
    if (!invariantInLoop(plan.bound, loop)) return false;
    if (plan.compareNext && branch->successors()[0] != header &&
        branch->successors()[1] != header)
        return false;

    Value* base = nullptr;
    unsigned memoryOps = 0;
    for (BasicBlock* bb : loop) {
        for (Instruction* inst : bb->instructions()) {
            const Opcode op = inst->opcode();
            if (op == Opcode::Phi || op == Opcode::Br || op == Opcode::CondBr) continue;
            if (op == Opcode::Call || op == Opcode::Switch || op == Opcode::Ret)
                return false;
            if (op == Opcode::Load || op == Opcode::Store) {
                Value* ptr = op == Opcode::Load ? inst->operand(0) : inst->operand(1);
                Type* ty = op == Opcode::Load ? inst->type() : inst->operand(0)->type();
                if (!ty || !ty->isInt() || ty->bits() != 32) return false;
                auto* gep = dynamic_cast<Instruction*>(ptr);
                if (!gep || gep->opcode() != Opcode::GetElementPtr || gep->numOperands() < 2)
                    return false;
                if (!gep->sourceElementType() || !gep->sourceElementType()->isInt() ||
                    gep->sourceElementType()->bits() != 32)
                    return false;
                if (!matchIndex(gep->operand(gep->numOperands() - 1), iv))
                    return false;
                if (!invariantInLoop(gep->operand(0), loop)) return false;
                if (!base) base = gep->operand(0);
                else if (base != gep->operand(0)) return false;
                if (op == Opcode::Load) plan.hasLoad = true;
                ++memoryOps;
                continue;
            }
            if (op == Opcode::GetElementPtr || op == Opcode::ICmp ||
                op == Opcode::ZExt || op == Opcode::SExt || op == Opcode::Trunc ||
                isVecBinOp(op) || op == Opcode::Mul)
                continue;
            return false;
        }
    }
    if (!memoryOps || !base) return false;
    plan.base = base;
    plan.align = provenBaseAlign(base);

    for (BasicBlock* bb : loop) {
        for (Instruction* inst : bb->instructions()) {
            if (inst->opcode() == Opcode::Mul) plan.hasMul = true;
            for (unsigned i = 0; i < inst->numOperands(); ++i) {
                if (!isIvValue(inst->operand(i), iv, ivNext)) continue;
                if (inst == ivNext) continue;
                if (inst->opcode() == Opcode::Phi) continue;
                if (inst->opcode() == Opcode::ICmp) continue;
                if (inst->opcode() == Opcode::ZExt || inst->opcode() == Opcode::SExt ||
                    inst->opcode() == Opcode::Trunc)
                    continue;
                if (inst->opcode() == Opcode::GetElementPtr && i + 1 == inst->numOperands())
                    continue;
                if (isVecBinOp(inst->opcode()) || inst->opcode() == Opcode::Mul ||
                    inst->opcode() == Opcode::Store)
                    plan.ivAsData = true;
                else
                    return false;
            }
        }
    }

    for (Instruction* inst : header->instructions()) {
        if (inst->opcode() != Opcode::Phi) break;
        if (inst == iv) continue;
        Value* next = incomingFrom(inst, latch);
        Value* start = incomingFrom(inst, plan.preheader);
        // 快路径里长度/容量这类只携带、不再改写的 φ 不参与向量化。
        if (next == inst || (next && next == start && invariantInLoop(next, loop)))
            continue;
        if (!inst->type() || !inst->type()->isInt() || inst->type()->bits() != 32)
            return false;
        auto* red = dynamic_cast<Instruction*>(next);
        if (!red || !isReduceOp(red->opcode())) return false;
        if (red->operand(0) != inst && red->operand(1) != inst) return false;
        plan.reductions.push_back(inst);
        plan.reduceOp[inst] = red;
    }
    return true;
}

Instruction* emitBin(Module& module, Function& fn, BasicBlock* bb, Opcode op, Type* ty,
                     Value* lhs, Value* rhs) {
    auto* bin = new Instruction(op, ty, 2);
    bin->setOperand(0, lhs);
    bin->setOperand(1, rhs);
    insertBeforeTerm(fn, bb, bin);
    return bin;
}

Instruction* emitSplat(Module& module, Function& fn, BasicBlock* bb, Value* scalar) {
    Type* vecTy = module.context().vectorTy(module.context().intTy(32), 4);
    Type* i32 = module.context().intTy(32);
    auto* zero = module.context().getZero(vecTy);
    auto* ins = new Instruction(Opcode::InsertElement, vecTy, 3);
    ins->setOperand(0, zero);
    ins->setOperand(1, scalar);
    ins->setOperand(2, module.context().getInt(i32, 0));
    insertBeforeTerm(fn, bb, ins);
    auto* shuf = new Instruction(Opcode::ShuffleVector, vecTy, 3);
    shuf->setOperand(0, ins);
    shuf->setOperand(1, zero);
    shuf->setOperand(2, zero);
    insertBeforeTerm(fn, bb, shuf);
    return shuf;
}

Value* emitLanes(Module& module, Function& fn, BasicBlock* bb, Value* v0, Value* v1,
                 Value* v2, Value* v3) {
    Type* vecTy = module.context().vectorTy(module.context().intTy(32), 4);
    Type* i32 = module.context().intTy(32);
    Value* vec = module.context().getZero(vecTy);
    Value* lanes[4] = {v0, v1, v2, v3};
    for (unsigned lane = 0; lane < 4; ++lane) {
        auto* ins = new Instruction(Opcode::InsertElement, vecTy, 3);
        ins->setOperand(0, vec);
        ins->setOperand(1, lanes[lane]);
        ins->setOperand(2, module.context().getInt(i32, lane));
        insertBeforeTerm(fn, bb, ins);
        vec = ins;
    }
    return vec;
}

Value* emitReduce(Module& module, Function& fn, BasicBlock* bb, Value* vec, Opcode op) {
    Type* i32 = module.context().intTy(32);
    Value* acc = nullptr;
    for (unsigned lane = 0; lane < 4; ++lane) {
        auto* ext = new Instruction(Opcode::ExtractElement, i32, 2);
        ext->setOperand(0, vec);
        ext->setOperand(1, module.context().getInt(i32, lane));
        insertBeforeTerm(fn, bb, ext);
        if (!acc) {
            acc = ext;
            continue;
        }
        acc = emitBin(module, fn, bb, op, i32, acc, ext);
    }
    return acc;
}

Value* asI32(Module& module, Function& fn, BasicBlock* bb, Value* v) {
    if (!v || !v->type() || !v->type()->isInt()) return nullptr;
    if (v->type()->bits() == 32) return v;
    auto* tr = new Instruction(v->type()->bits() > 32 ? Opcode::Trunc : Opcode::SExt,
                               module.context().intTy(32), 1);
    tr->setOperand(0, v);
    insertBeforeTerm(fn, bb, tr);
    return tr;
}

struct Affine {
    bool ok = false;
    int32_t scale = 0;
    Value* bias = nullptr;
    Value* biasLhs = nullptr;
    Value* biasRhs = nullptr;
    Opcode biasOp = Opcode::Add;
    bool biasPending = false;
};

Affine matchAffine(Module& module, Value* v, Instruction* iv, Instruction* ivNext,
                   const std::unordered_set<BasicBlock*>& loop,
                   std::unordered_map<Value*, Affine>& memo) {
    Affine bad;
    if (!v) return bad;
    auto found = memo.find(v);
    if (found != memo.end()) return found->second;
    memo[v] = bad;

    Type* i32 = module.context().intTy(32);
    Affine out;
    if (v == ivNext) {
        out.ok = true;
        out.scale = 1;
        out.bias = module.context().getInt(i32, 1);
        memo[v] = out;
        return out;
    }
    if (v == iv || isIvValue(v, iv, ivNext)) {
        out.ok = true;
        out.scale = 1;
        out.bias = module.context().getInt(i32, 0);
        memo[v] = out;
        return out;
    }
    if (asInt(v) && v->type() && v->type()->isInt() && v->type()->bits() == 32) {
        out.ok = true;
        out.scale = 0;
        out.bias = v;
        memo[v] = out;
        return out;
    }
    if (invariantInLoop(v, loop) && v->type() && v->type()->isInt() && v->type()->bits() == 32) {
        out.ok = true;
        out.scale = 0;
        out.bias = v;
        memo[v] = out;
        return out;
    }
    auto* inst = dynamic_cast<Instruction*>(v);
    if (!inst || !inst->type() || !inst->type()->isInt() || inst->type()->bits() != 32)
        return bad;
    if (inst->opcode() == Opcode::ZExt || inst->opcode() == Opcode::SExt ||
        inst->opcode() == Opcode::Trunc) {
        Affine inner = matchAffine(module, inst->operand(0), iv, ivNext, loop, memo);
        memo[v] = inner;
        return inner;
    }
    if (inst->opcode() == Opcode::Add || inst->opcode() == Opcode::Sub) {
        Affine lhs = matchAffine(module, inst->operand(0), iv, ivNext, loop, memo);
        Affine rhs = matchAffine(module, inst->operand(1), iv, ivNext, loop, memo);
        if (!lhs.ok || !rhs.ok || lhs.biasPending || rhs.biasPending) return bad;
        out.ok = true;
        out.scale = inst->opcode() == Opcode::Add ? lhs.scale + rhs.scale : lhs.scale - rhs.scale;
        if (inst->opcode() == Opcode::Add) {
            if (asInt(lhs.bias) && asInt(lhs.bias)->value() == 0) out.bias = rhs.bias;
            else if (asInt(rhs.bias) && asInt(rhs.bias)->value() == 0) out.bias = lhs.bias;
            else {
                out.biasPending = true;
                out.biasOp = Opcode::Add;
                out.biasLhs = lhs.bias;
                out.biasRhs = rhs.bias;
            }
        } else if (asInt(rhs.bias) && asInt(rhs.bias)->value() == 0) {
            out.bias = lhs.bias;
        } else {
            out.biasPending = true;
            out.biasOp = Opcode::Sub;
            out.biasLhs = lhs.bias;
            out.biasRhs = rhs.bias;
        }
        memo[v] = out;
        return out;
    }
    if (inst->opcode() == Opcode::Mul) {
        Affine lhs = matchAffine(module, inst->operand(0), iv, ivNext, loop, memo);
        Affine rhs = matchAffine(module, inst->operand(1), iv, ivNext, loop, memo);
        if (!lhs.ok || !rhs.ok || lhs.biasPending || rhs.biasPending) return bad;
        if (lhs.scale != 0 && rhs.scale != 0) return bad;
        const Affine& scaled = lhs.scale != 0 ? lhs : rhs;
        const Affine& factor = lhs.scale != 0 ? rhs : lhs;
        auto* c = asInt(factor.bias);
        if (!c) return bad;
        out.ok = true;
        out.scale = scaled.scale * static_cast<int32_t>(c->signedValue());
        if (!scaled.bias || (asInt(scaled.bias) && asInt(scaled.bias)->value() == 0) ||
            c->signedValue() == 0) {
            out.bias = module.context().getInt(i32, 0);
        } else if (c->signedValue() == 1) {
            out.bias = scaled.bias;
        } else if (auto* b = asInt(scaled.bias)) {
            out.bias = module.context().getInt(
                i32, static_cast<uint32_t>(b->signedValue() * c->signedValue()));
        } else {
            out.biasPending = true;
            out.biasOp = Opcode::Mul;
            out.biasLhs = scaled.bias;
            out.biasRhs = factor.bias;
        }
        memo[v] = out;
        return out;
    }
    return bad;
}

bool vectorizeLoop(Module& module, Function& fn, LoopPlan& plan) {
    Type* i32 = module.context().intTy(32);
    Type* ivTy = plan.iv->type();
    Type* vecTy = module.context().vectorTy(i32, 4);
    if (!vecTy) return false;

    std::unordered_set<BasicBlock*> loop{plan.header, plan.latch};
    Instruction* store = nullptr;
    for (BasicBlock* bb : {plan.header, plan.latch}) {
        if (bb == plan.latch && plan.latch == plan.header) {
            // handled below
        }
        for (Instruction* inst : bb->instructions())
            if (inst->opcode() == Opcode::Store) store = inst;
        if (bb == plan.latch && plan.latch == plan.header) break;
    }

    Affine affine;
    const bool affineFill = plan.hasMul || plan.ivAsData;
    if (affineFill) {
        if (!store || plan.hasLoad) return false;
        std::unordered_map<Value*, Affine> memo;
        affine = matchAffine(module, store->operand(0), plan.iv, plan.ivNext, loop, memo);
        if (!affine.ok || (!affine.bias && !affine.biasPending)) return false;
    } else if (plan.hasMul) {
        return false;
    }
    if (plan.reductions.size() > 8) return false;

    static unsigned serial = 0;
    const std::string tag = std::to_string(++serial);
    BasicBlock* guard = fn.addBlock("vec.guard." + tag);
    BasicBlock* vecPre = fn.addBlock("vec.pre." + tag);
    BasicBlock* vecHead = fn.addBlock("vec.head." + tag);
    BasicBlock* reduce = fn.addBlock("vec.reduce." + tag);
    BasicBlock* scalarPre = fn.addBlock("vec.scalar." + tag);

    replaceTerminator(plan.preheader, makeBr(module, fn, guard));

    const int64_t stepImm = 16;
    auto* step = module.context().getInt(ivTy, stepImm);
    auto* wideMin = module.context().getInt(ivTy, 16);
    auto* mask = module.context().getInt(ivTy, static_cast<uint64_t>(-16));
    auto* vecBound = new Instruction(Opcode::And, ivTy, 2);
    vecBound->setOperand(0, plan.bound);
    vecBound->setOperand(1, mask);
    insertBeforeTerm(fn, guard, vecBound);
    auto* wide = new Instruction(Opcode::ICmp, module.context().intTy(1), 2);
    wide->setIpred(plan.pred == IPred::ULT ? IPred::UGE : IPred::SGE);
    wide->setOperand(0, plan.bound);
    wide->setOperand(1, wideMin);
    insertBeforeTerm(fn, guard, wide);
    guard->append(makeCondBr(module, fn, wide, vecPre, scalarPre));

    std::unordered_map<Value*, Value*> splatCache;
    auto splatInPre = [&](Value* scalar) -> Value* {
        auto it = splatCache.find(scalar);
        if (it != splatCache.end()) return it->second;
        Value* s = emitSplat(module, fn, vecPre, scalar);
        splatCache[scalar] = s;
        return s;
    };

    Value* laneIndex = nullptr;
    if (!affineFill && plan.ivAsData)
        laneIndex = emitLanes(module, fn, vecPre, module.context().getInt(i32, 0),
                              module.context().getInt(i32, 1), module.context().getInt(i32, 2),
                              module.context().getInt(i32, 3));

    Value* affineStart = nullptr;
    Value* affineStep = nullptr;
    Value* affineChunk[4] = {nullptr, nullptr, nullptr, nullptr};
    if (affineFill) {
        Value* bias = affine.bias;
        if (affine.biasPending)
            bias = emitBin(module, fn, vecPre, affine.biasOp, i32, affine.biasLhs, affine.biasRhs);
        if (!bias) return false;
        Value* scale = module.context().getInt(i32, static_cast<uint32_t>(affine.scale));
        Value* lane0 = bias;
        Value* lane1 = affine.scale == 0 ? bias
                                         : emitBin(module, fn, vecPre, Opcode::Add, i32, bias, scale);
        Value* two = module.context().getInt(i32, static_cast<uint32_t>(affine.scale * 2));
        Value* three = module.context().getInt(i32, static_cast<uint32_t>(affine.scale * 3));
        Value* lane2 = affine.scale == 0 ? bias
                                         : emitBin(module, fn, vecPre, Opcode::Add, i32, bias, two);
        Value* lane3 = affine.scale == 0 ? bias
                                         : emitBin(module, fn, vecPre, Opcode::Add, i32, bias, three);
        affineStart = emitLanes(module, fn, vecPre, lane0, lane1, lane2, lane3);
        affineStep = splatInPre(module.context().getInt(
            i32, static_cast<uint32_t>(affine.scale * 16)));
        for (unsigned chunk = 0; chunk < 4; ++chunk) {
            if (chunk == 0 || affine.scale == 0) {
                affineChunk[chunk] = affineStart;
            } else {
                affineChunk[chunk] = splatInPre(module.context().getInt(
                    i32, static_cast<uint32_t>(affine.scale * static_cast<int32_t>(chunk * 4))));
            }
        }
    }

    vecPre->append(makeBr(module, fn, vecHead));

    auto* ivVec = new Instruction(Opcode::Phi, ivTy, 2);
    ivVec->attachSide(&fn.sideTable());
    ivVec->setOperand(0, module.context().getInt(ivTy, 0));
    ivVec->addIncoming(vecPre);
    ivVec->setOperand(1, ivVec);
    ivVec->addIncoming(vecHead);
    vecHead->append(ivVec);

    auto* ptrVec = new Instruction(Opcode::Phi, plan.base->type(), 2);
    ptrVec->attachSide(&fn.sideTable());
    ptrVec->setOperand(0, plan.base);
    ptrVec->addIncoming(vecPre);
    ptrVec->setOperand(1, ptrVec);
    ptrVec->addIncoming(vecHead);
    vecHead->append(ptrVec);

    Instruction* affinePhi = nullptr;
    if (affineFill) {
        affinePhi = new Instruction(Opcode::Phi, vecTy, 2);
        affinePhi->attachSide(&fn.sideTable());
        affinePhi->setOperand(0, affineStart);
        affinePhi->addIncoming(vecPre);
        affinePhi->setOperand(1, affinePhi);
        affinePhi->addIncoming(vecHead);
        vecHead->append(affinePhi);
    }

    std::vector<Instruction*> vecRed;
    for (Instruction* red : plan.reductions) {
        auto* phi = new Instruction(Opcode::Phi, vecTy, 2);
        phi->attachSide(&fn.sideTable());
        phi->setOperand(0, module.context().getZero(vecTy));
        phi->addIncoming(vecPre);
        phi->setOperand(1, phi);
        phi->addIncoming(vecHead);
        vecHead->append(phi);
        vecRed.push_back(phi);
    }
    const bool dualReduce = plan.reductions.size() == 1 && plan.hasLoad && !affineFill;
    Instruction* vecRedB = nullptr;
    if (dualReduce) {
        vecRedB = new Instruction(Opcode::Phi, vecTy, 2);
        vecRedB->attachSide(&fn.sideTable());
        vecRedB->setOperand(0, module.context().getZero(vecTy));
        vecRedB->addIncoming(vecPre);
        vecRedB->setOperand(1, vecRedB);
        vecRedB->addIncoming(vecHead);
        vecHead->append(vecRedB);
    }

    auto emitIndex = [&](Value* baseIv, int64_t add) -> Value* {
        if (add == 0) return baseIv;
        return emitBin(module, fn, vecHead, Opcode::Add, ivTy, baseIv,
                       module.context().getInt(ivTy, add));
    };

    Value* redCur[8] = {};
    for (size_t i = 0; i < plan.reductions.size(); ++i)
        redCur[i] = vecRed[i];
    Value* accA = vecRed.empty() ? nullptr : vecRed[0];
    Value* accB = vecRedB;

    Value* lastReduce[8] = {};
    for (unsigned chunk = 0; chunk < 4; ++chunk) {
        Value* index = emitIndex(ivVec, static_cast<int64_t>(chunk * 4));
        Value* gep = ptrVec;
        if (chunk != 0) {
            auto* addr = new Instruction(Opcode::GetElementPtr, plan.base->type(), 2);
            addr->setSourceElementType(i32);
            addr->setOperand(0, ptrVec);
            addr->setOperand(1, module.context().getInt(ivTy, static_cast<int64_t>(chunk * 4)));
            insertBeforeTerm(fn, vecHead, addr);
            gep = addr;
        }

        Instruction* load = nullptr;
        if (plan.hasLoad) {
            load = new Instruction(Opcode::Load, vecTy, 1);
            load->setOperand(0, gep);
            load->setAlign(plan.align);
            insertBeforeTerm(fn, vecHead, load);
        }

        if (affineFill) {
            Value* stored = affinePhi;
            if (chunk != 0 && affine.scale != 0)
                stored = emitBin(module, fn, vecHead, Opcode::Add, vecTy, affinePhi,
                                 affineChunk[chunk]);
            auto* vst = new Instruction(Opcode::Store, module.context().voidTy(), 2);
            vst->setOperand(0, stored);
            vst->setOperand(1, gep);
            vst->setAlign(plan.align);
            insertBeforeTerm(fn, vecHead, vst);
            continue;
        }

        std::unordered_map<Value*, Value*> vecOf;
        vecOf[plan.iv] = ivVec;
        vecOf[plan.ivNext] = ivVec;
        if (dualReduce) redCur[0] = (chunk % 2 == 0) ? accA : accB;
        for (size_t i = 0; i < plan.reductions.size(); ++i)
            vecOf[plan.reductions[i]] = redCur[i];
        if (load) {
            for (BasicBlock* bb : {plan.header, plan.latch}) {
                for (Instruction* inst : bb->instructions())
                    if (inst->opcode() == Opcode::Load) vecOf[inst] = load;
            }
        }

        Value* ivData = nullptr;
        auto ivVector = [&]() -> Value* {
            if (ivData) return ivData;
            Value* iv32 = asI32(module, fn, vecHead, index);
            if (!iv32) return nullptr;
            Value* base = emitSplat(module, fn, vecHead, iv32);
            ivData = laneIndex ? emitBin(module, fn, vecHead, Opcode::Add, vecTy, base, laneIndex)
                               : base;
            return ivData;
        };

        auto splatIfNeeded = [&](Value* v) -> Value* {
            if (!v) return v;
            if (v->type() && v->type()->isVector()) return v;
            auto found = vecOf.find(v);
            if (found != vecOf.end() && found->second->type() && found->second->type()->isVector())
                return found->second;
            if (v == plan.ivNext) {
                Value* next = ivVector();
                if (!next) return nullptr;
                return emitBin(module, fn, vecHead, Opcode::Add, vecTy, next, splatInPre(module.context().getInt(i32, 1)));
            }
            if (isIvValue(v, plan.iv, plan.ivNext) || v == plan.iv) return ivVector();
            if ((invariantInLoop(v, loop) || dynamic_cast<ConstantInt*>(v)) &&
                v->type() && v->type()->isInt() && v->type()->bits() == 32)
                return splatInPre(v);
            return nullptr;
        };

        Instruction* chunkStore = nullptr;
        for (BasicBlock* bb : {plan.header, plan.latch}) {
            if (bb == plan.latch && plan.latch == plan.header) {
                // process once
            }
            for (Instruction* inst : bb->instructions()) {
                if (inst->opcode() == Opcode::Load) {
                    if (load) vecOf[inst] = load;
                    continue;
                }
                if (inst->opcode() == Opcode::Store) {
                    chunkStore = inst;
                    continue;
                }
                if (inst == plan.ivNext) continue;
                if (inst->opcode() == Opcode::ZExt || inst->opcode() == Opcode::SExt ||
                    inst->opcode() == Opcode::Trunc) {
                    if (inst->operand(0) == plan.ivNext) {
                        Value* next = ivVector();
                        if (next)
                            vecOf[inst] = emitBin(module, fn, vecHead, Opcode::Add, vecTy, next,
                                                  splatInPre(module.context().getInt(i32, 1)));
                    } else if (isIvValue(inst, plan.iv, plan.ivNext) || inst->operand(0) == plan.iv) {
                        vecOf[inst] = ivVector();
                    }
                    continue;
                }
                if (!isVecBinOp(inst->opcode()) || !inst->type() || inst->type()->bits() != 32)
                    continue;
                bool isReduce = false;
                for (Instruction* red : plan.reductions)
                    if (plan.reduceOp[red] == inst) isReduce = true;
                Value* lhs = splatIfNeeded(inst->operand(0));
                Value* rhs = splatIfNeeded(inst->operand(1));
                if (!lhs || !rhs) return false;
                auto* bin = new Instruction(inst->opcode(), vecTy, 2);
                bin->setOperand(0, lhs);
                bin->setOperand(1, rhs);
                insertBeforeTerm(fn, vecHead, bin);
                vecOf[inst] = bin;
                if (isReduce) {
                    for (size_t i = 0; i < plan.reductions.size(); ++i)
                        if (plan.reduceOp[plan.reductions[i]] == inst) {
                            vecOf[plan.reductions[i]] = bin;
                            redCur[i] = bin;
                            lastReduce[i] = bin;
                            if (dualReduce && i == 0) {
                                if (chunk % 2 == 0) accA = bin;
                                else accB = bin;
                            }
                        }
                }
            }
            if (bb == plan.latch && plan.latch == plan.header) break;
        }
        if (chunkStore) {
            Value* storedVec = splatIfNeeded(chunkStore->operand(0));
            if (!storedVec) return false;
            auto* vst = new Instruction(Opcode::Store, module.context().voidTy(), 2);
            vst->setOperand(0, storedVec);
            vst->setOperand(1, gep);
            vst->setAlign(plan.align);
            insertBeforeTerm(fn, vecHead, vst);
        }
    }

    auto* ivNext = new Instruction(Opcode::Add, ivTy, 2);
    ivNext->setOperand(0, ivVec);
    ivNext->setOperand(1, step);
    insertBeforeTerm(fn, vecHead, ivNext);
    ivVec->setOperand(1, ivNext);
    auto* ptrNext = new Instruction(Opcode::GetElementPtr, plan.base->type(), 2);
    ptrNext->setSourceElementType(i32);
    ptrNext->setOperand(0, ptrVec);
    ptrNext->setOperand(1, step);
    insertBeforeTerm(fn, vecHead, ptrNext);
    ptrVec->setOperand(1, ptrNext);
    if (affinePhi) {
        Value* nextAff = emitBin(module, fn, vecHead, Opcode::Add, vecTy, affinePhi, affineStep);
        affinePhi->setOperand(1, nextAff);
    }
    for (size_t i = 0; i < plan.reductions.size(); ++i) {
        Value* next = dualReduce && i == 0 ? accA : (lastReduce[i] ? lastReduce[i] : redCur[i]);
        if (!next) return false;
        vecRed[i]->setOperand(1, next);
    }
    if (dualReduce) {
        if (!accB) return false;
        vecRedB->setOperand(1, accB);
    }
    auto* more = new Instruction(Opcode::ICmp, module.context().intTy(1), 2);
    more->setIpred(plan.pred);
    more->setOperand(0, ivNext);
    more->setOperand(1, vecBound);
    insertBeforeTerm(fn, vecHead, more);
    vecHead->append(makeCondBr(module, fn, more, vecHead, reduce));

    std::vector<Value*> reduced;
    for (size_t i = 0; i < plan.reductions.size(); ++i) {
        Value* next = vecRed[i]->operand(1);
        if (dualReduce && i == 0) {
            next = emitBin(module, fn, reduce, plan.reduceOp[plan.reductions[i]]->opcode(),
                           vecTy, accA, accB);
        }
        if (!next) return false;
        Value* part = emitReduce(module, fn, reduce, next, plan.reduceOp[plan.reductions[i]]->opcode());
        Value* start = incomingFrom(plan.reductions[i], plan.preheader);
        auto* comb = new Instruction(plan.reduceOp[plan.reductions[i]]->opcode(), i32, 2);
        comb->setOperand(0, start);
        comb->setOperand(1, part);
        insertBeforeTerm(fn, reduce, comb);
        reduced.push_back(comb);
    }
    reduce->append(makeBr(module, fn, scalarPre));

    auto* ivStart = new Instruction(Opcode::Phi, ivTy, 2);
    ivStart->attachSide(&fn.sideTable());
    ivStart->setOperand(0, module.context().getInt(ivTy, 0));
    ivStart->addIncoming(guard);
    ivStart->setOperand(1, vecBound);
    ivStart->addIncoming(reduce);
    scalarPre->append(ivStart);

    std::vector<Instruction*> redStart;
    for (size_t i = 0; i < plan.reductions.size(); ++i) {
        auto* phi = new Instruction(Opcode::Phi, i32, 2);
        phi->attachSide(&fn.sideTable());
        phi->setOperand(0, incomingFrom(plan.reductions[i], plan.preheader));
        phi->addIncoming(guard);
        phi->setOperand(1, reduced[i]);
        phi->addIncoming(reduce);
        scalarPre->append(phi);
        redStart.push_back(phi);
    }
    scalarPre->append(makeBr(module, fn, plan.header));

    for (Instruction* inst : plan.header->instructions()) {
        if (inst->opcode() != Opcode::Phi) break;
        for (unsigned i = 0; i < inst->incomingBlocks().size(); ++i) {
            if (inst->incomingBlocks()[i] != plan.preheader) continue;
            inst->setIncomingBlock(i, scalarPre);
            if (inst == plan.iv) inst->setOperand(i, ivStart);
            else {
                for (size_t r = 0; r < plan.reductions.size(); ++r)
                    if (plan.reductions[r] == inst) inst->setOperand(i, redStart[r]);
            }
        }
    }
    return true;
}

bool vectorizeFunction(Module& module, Function& fn) {
    rebuildCFG(fn);
    DomTree tree;
    if (!buildDomTree(fn, tree)) return false;
    bool changed = false;
    std::vector<std::pair<BasicBlock*, BasicBlock*>> loops;
    for (BasicBlock* latch : fn.blocks()) {
        Instruction* term = terminatorOf(latch);
        if (!term) continue;
        for (BasicBlock* header : term->successors()) {
            if (dominates(tree, header, latch)) loops.push_back({header, latch});
        }
    }
    for (const auto& item : loops) {
        LoopPlan plan;
        if (!analyzeLoop(fn, item.first, item.second, plan)) continue;
        if (!vectorizeLoop(module, fn, plan)) continue;
        changed = true;
        rebuildCFG(fn);
        break;
    }
    return changed;
}

} // namespace

void runLoopVectorize(cminus::ir::Module& module) {
    for (const auto& fn : module.functions()) {
        if (!fn || fn->isDeclaration()) continue;
        for (unsigned n = 0; n < 8; ++n)
            if (!vectorizeFunction(module, *fn)) break;
    }
    rebuildCFG(module);
}

} // namespace backend

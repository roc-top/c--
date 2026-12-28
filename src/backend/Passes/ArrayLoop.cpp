#include "ArrayLoop.h"

#include "../../ir/Instruction.h"
#include "../../ir/Module.h"
#include "../../ir/Type.h"
#include "../../ir/Value.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace backend {
namespace {

using cminus::ir::BasicBlock;
using cminus::ir::ConstantInt;
using cminus::ir::ConstantPointerNull;
using cminus::ir::Function;
using cminus::ir::IPred;
using cminus::ir::Instruction;
using cminus::ir::Module;
using cminus::ir::Opcode;
using cminus::ir::Type;
using cminus::ir::Value;
using cminus::ir::rebuildCFG;

unsigned nextCloneSerial() {
    static unsigned serial = 0;
    return ++serial;
}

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

void replaceTerminator(BasicBlock* bb, Instruction* next) {
    Instruction* term = terminatorOf(bb);
    if (term) {
        bb->insertBefore(term, next);
        eraseInst(bb, term);
    } else {
        bb->append(next);
    }
}

Instruction* insertBeforeTerm(Function& fn, BasicBlock* bb, Instruction* inst) {
    inst->attachSide(&fn.sideTable());
    Instruction* term = terminatorOf(bb);
    if (term) bb->insertBefore(term, inst);
    else bb->append(inst);
    return inst;
}

ConstantInt* asInt(Value* v) { return dynamic_cast<ConstantInt*>(v); }

bool definedInLoop(Value* v, const std::unordered_set<BasicBlock*>& loop) {
    auto* inst = dynamic_cast<Instruction*>(v);
    return inst && inst->parent() && loop.count(inst->parent());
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
            // 自然循环只从 latch 往回走，停在 header，不把 header 的前驱收进来。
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
    tree.rpo.assign(post.rbegin(), post.rend());
    for (unsigned i = 0; i < tree.rpo.size(); ++i) tree.rpoIndex[tree.rpo[i]] = i;
    tree.idom[entry] = entry;
    bool changed = true;
    while (changed) {
        changed = false;
        for (BasicBlock* bb : tree.rpo) {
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

Value* incomingFrom(Instruction* phi, BasicBlock* pred) {
    if (!phi) return nullptr;
    for (unsigned i = 0; i < phi->incomingBlocks().size(); ++i)
        if (phi->incomingBlocks()[i] == pred) return phi->operand(i);
    return nullptr;
}

bool affineIvOffset(Value* index, Instruction* iv, int64_t& offset, int depth = 0) {
    offset = 0;
    if (!index || !iv || depth > 6) return false;
    if (index == iv) return true;
    auto* inst = dynamic_cast<Instruction*>(index);
    if (!inst) return false;
    if ((inst->opcode() == Opcode::ZExt || inst->opcode() == Opcode::SExt ||
         inst->opcode() == Opcode::Trunc) &&
        inst->numOperands() >= 1)
        return affineIvOffset(inst->operand(0), iv, offset, depth + 1);
    if (inst->numOperands() < 2) return false;
    auto* leftConst = asInt(inst->operand(0));
    auto* rightConst = asInt(inst->operand(1));
    if (inst->opcode() == Opcode::Add) {
        if (rightConst && affineIvOffset(inst->operand(0), iv, offset, depth + 1)) {
            offset += rightConst->signedValue();
            return true;
        }
        if (leftConst && affineIvOffset(inst->operand(1), iv, offset, depth + 1)) {
            offset += leftConst->signedValue();
            return true;
        }
    }
    if (inst->opcode() == Opcode::Sub && rightConst &&
        affineIvOffset(inst->operand(0), iv, offset, depth + 1)) {
        offset -= rightConst->signedValue();
        return true;
    }
    return false;
}

Function* calleeOf(Instruction* call) {
    if (!call || call->opcode() != Opcode::Call || call->numOperands() < 1) return nullptr;
    return dynamic_cast<Function*>(call->operand(0));
}

bool quietLoopCall(Instruction* call) {
    Function* callee = calleeOf(call);
    if (!callee) return false;
    const std::string& name = callee->name();
    return name == "cm_panic" || name == "cm_function_enter" || name == "cm_cancel_enter" ||
           name == "cm_safepoint" || name == "cm_poll_address" || name == "cm_gc_point" ||
           name == "cm_exc_pending" || name == "cm_exc_pending_fast" || name == "cm_exc_trace" ||
           name == "cm_task_join_implicit" || name == "cm_gc_stack_dirty";
}

bool blockCallsPanic(BasicBlock* bb) {
    if (!bb) return false;
    for (Instruction* inst : bb->instructions()) {
        Function* callee = calleeOf(inst);
        if (callee && callee->name() == "cm_panic") return true;
    }
    return false;
}

bool reachesPanic(BasicBlock* bb, int depth) {
    if (!bb || depth < 0) return false;
    if (blockCallsPanic(bb)) return true;
    Instruction* term = terminatorOf(bb);
    if (!term || term->opcode() != Opcode::Br || term->successors().size() != 1) return false;
    return reachesPanic(term->successors()[0], depth - 1);
}

void dropPhiIncoming(BasicBlock* bb, BasicBlock* pred) {
    if (!bb || !pred) return;
    std::vector<Instruction*> phis;
    for (Instruction* inst : bb->instructions()) {
        if (inst->opcode() != Opcode::Phi) break;
        phis.push_back(inst);
    }
    for (Instruction* phi : phis) {
        std::vector<Value*> values;
        std::vector<BasicBlock*> preds;
        for (unsigned i = 0; i < phi->incomingBlocks().size(); ++i) {
            if (phi->incomingBlocks()[i] == pred) continue;
            values.push_back(phi->operand(i));
            preds.push_back(phi->incomingBlocks()[i]);
        }
        if (preds.size() == phi->incomingBlocks().size()) continue;
        if (preds.empty()) {
            if (phi->useEmpty()) eraseInst(bb, phi);
            continue;
        }
        auto* next = new Instruction(Opcode::Phi, phi->type(),
                                     static_cast<unsigned>(preds.size()));
        next->attachSide(&bb->parent()->sideTable());
        for (unsigned i = 0; i < preds.size(); ++i) {
            next->setOperand(i, values[i]);
            next->addIncoming(preds[i]);
        }
        bb->insertBefore(phi, next);
        phi->replaceAllUsesWith(next);
        eraseInst(bb, phi);
    }
}

void forceBranch(Module& module, Function& fn, BasicBlock* bb, BasicBlock* dest) {
    Instruction* term = terminatorOf(bb);
    if (!term || term->opcode() != Opcode::CondBr || term->successors().size() != 2) return;
    BasicBlock* drop = term->successors()[0] == dest ? term->successors()[1] : term->successors()[0];
    replaceTerminator(bb, makeBr(module, fn, dest));
    if (drop && drop != dest) dropPhiIncoming(drop, bb);
}

bool liveBoundCheck(Instruction* cmp) {
    if (!cmp) return false;
    for (cminus::ir::Use* use = cmp->useBegin(); use; use = use->next()) {
        auto* user = dynamic_cast<Instruction*>(use->user());
        if (!user || user->opcode() != Opcode::CondBr || user->numOperands() < 1) continue;
        if (user->operand(0) != cmp) continue;
        if (dynamic_cast<ConstantInt*>(user->operand(0))) continue;
        return true;
    }
    return false;
}

bool blockStoresI64(BasicBlock* bb) {
    if (!bb) return false;
    for (Instruction* inst : bb->instructions()) {
        if (inst->opcode() != Opcode::Store || inst->numOperands() < 1) continue;
        Type* ty = inst->operand(0) ? inst->operand(0)->type() : nullptr;
        if (ty && ty->isInt() && ty->bits() == 64) return true;
    }
    return false;
}

Value* materialize(Module& module, Function& fn, BasicBlock* pre, Value* v,
                   const std::unordered_set<BasicBlock*>& loop) {
    if (!v) return nullptr;
    if (!definedInLoop(v, loop)) return v;
    auto* inst = dynamic_cast<Instruction*>(v);
    if (!inst) return nullptr;
    if (inst->opcode() == Opcode::Phi) {
        Value* outside = nullptr;
        for (unsigned i = 0; i < inst->incomingBlocks().size(); ++i) {
            BasicBlock* pred = inst->incomingBlocks()[i];
            if (pred && loop.count(pred)) continue;
            if (outside) return nullptr;
            outside = inst->operand(i);
        }
        if (!outside) return nullptr;
        return materialize(module, fn, pre, outside, loop);
    }
    if (inst->opcode() == Opcode::Load && inst->numOperands() >= 1) {
        Value* ptr = materialize(module, fn, pre, inst->operand(0), loop);
        if (!ptr) return nullptr;
        auto* load = new Instruction(Opcode::Load, inst->type(), 1);
        load->setOperand(0, ptr);
        load->setAlign(inst->align());
        return insertBeforeTerm(fn, pre, load);
    }
    if ((inst->opcode() == Opcode::ZExt || inst->opcode() == Opcode::SExt ||
         inst->opcode() == Opcode::Trunc || inst->opcode() == Opcode::BitCast ||
         inst->opcode() == Opcode::AddrSpaceCast) &&
        inst->numOperands() >= 1) {
        Value* src = materialize(module, fn, pre, inst->operand(0), loop);
        if (!src) return nullptr;
        auto* cast = new Instruction(inst->opcode(), inst->type(), 1);
        cast->setOperand(0, src);
        return insertBeforeTerm(fn, pre, cast);
    }
    if (inst->opcode() == Opcode::GetElementPtr && inst->numOperands() >= 1) {
        auto* gep = new Instruction(Opcode::GetElementPtr, inst->type(), inst->numOperands());
        gep->setSourceElementType(inst->sourceElementType());
        gep->flags() = inst->flags();
        for (unsigned i = 0; i < inst->numOperands(); ++i) {
            Value* op = materialize(module, fn, pre, inst->operand(i), loop);
            if (!op) {
                gep->dropAllReferences();
                delete gep;
                return nullptr;
            }
            gep->setOperand(i, op);
        }
        return insertBeforeTerm(fn, pre, gep);
    }
    if ((inst->opcode() == Opcode::And || inst->opcode() == Opcode::Or ||
         inst->opcode() == Opcode::Add || inst->opcode() == Opcode::Select) &&
        inst->numOperands() >= 2) {
        auto* next = new Instruction(inst->opcode(), inst->type(), inst->numOperands());
        for (unsigned i = 0; i < inst->numOperands(); ++i) {
            Value* op = materialize(module, fn, pre, inst->operand(i), loop);
            if (!op) {
                next->dropAllReferences();
                delete next;
                return nullptr;
            }
            next->setOperand(i, op);
        }
        return insertBeforeTerm(fn, pre, next);
    }
    if (inst->opcode() == Opcode::ICmp && inst->numOperands() >= 2) {
        Value* left = materialize(module, fn, pre, inst->operand(0), loop);
        Value* right = materialize(module, fn, pre, inst->operand(1), loop);
        if (!left || !right) return nullptr;
        auto* cmp = new Instruction(Opcode::ICmp, inst->type(), 2);
        cmp->setIpred(inst->ipred());
        cmp->setOperand(0, left);
        cmp->setOperand(1, right);
        return insertBeforeTerm(fn, pre, cmp);
    }
    return nullptr;
}

Value* asI64(Module& module, Function& fn, BasicBlock* pre, Value* v) {
    if (!v || !v->type() || !v->type()->isInt()) return nullptr;
    if (v->type()->bits() == 64) return v;
    if (v->type()->bits() > 64) return nullptr;
    auto* ext = new Instruction(Opcode::ZExt, module.context().intTy(64), 1);
    ext->setOperand(0, v);
    return insertBeforeTerm(fn, pre, ext);
}

struct LoopShape {
    BasicBlock* header = nullptr;
    BasicBlock* latch = nullptr;
    BasicBlock* preheader = nullptr;
    Instruction* iv = nullptr;
    Value* bound = nullptr;
    int64_t start = 0;
    int64_t minOffset = 0;
    int64_t maxOffset = 0;
    std::unordered_set<BasicBlock*> blocks;
};

bool matchCountedLoop(Function& fn, BasicBlock* header, BasicBlock* latch, LoopShape& shape) {
    (void)fn;
    collectLoop(header, latch, shape.blocks, 96);
    if (shape.blocks.size() < 2 || shape.blocks.size() > 96) return false;
    shape.header = header;
    shape.latch = latch;
    shape.preheader = uniquePreheader(header, shape.blocks);
    if (!shape.preheader) return false;

    unsigned insts = 0;
    for (BasicBlock* bb : shape.blocks) {
        for (Instruction* inst : bb->instructions()) {
            ++insts;
            if (inst->opcode() == Opcode::Call && !quietLoopCall(inst)) return false;
        }
    }
    if (insts > 1024) return false;

    Instruction* iv = nullptr;
    for (Instruction* inst : header->instructions()) {
        if (inst->opcode() != Opcode::Phi) break;
        if (!inst->type() || !inst->type()->isInt()) continue;
        Value* fromPre = incomingFrom(inst, shape.preheader);
        Value* fromLatch = incomingFrom(inst, latch);
        auto* step = dynamic_cast<Instruction*>(fromLatch);
        if (!asInt(fromPre) || !step) continue;
        shape.start = asInt(fromPre)->signedValue();
        if (step->opcode() != Opcode::Add) continue;
        if (!((step->operand(0) == inst && asInt(step->operand(1)) &&
               asInt(step->operand(1))->value() == 1) ||
              (step->operand(1) == inst && asInt(step->operand(0)) &&
               asInt(step->operand(0))->value() == 1)))
            continue;
        if (iv) return false;
        iv = inst;
    }
    if (!iv) return false;
    shape.iv = iv;

    Instruction* headerTerm = terminatorOf(header);
    Instruction* latchTerm = terminatorOf(latch);
    Instruction* branch = nullptr;
    if (latchTerm && latchTerm->opcode() == Opcode::CondBr) branch = latchTerm;
    else if (headerTerm && headerTerm->opcode() == Opcode::CondBr) branch = headerTerm;
    if (!branch || branch->numOperands() < 1) return false;
    auto* cmp = dynamic_cast<Instruction*>(branch->operand(0));
    if (!cmp || cmp->opcode() != Opcode::ICmp) return false;
    Value* left = cmp->operand(0);
    Value* right = cmp->operand(1);
    IPred pred = cmp->ipred();
    Value* bound = nullptr;
    if (left == iv) bound = right;
    else if (right == iv) {
        bound = left;
        if (pred == IPred::SGT) pred = IPred::SLT;
        else if (pred == IPred::UGT) pred = IPred::ULT;
        else return false;
    } else {
        return false;
    }
    if (pred != IPred::SLT && pred != IPred::ULT) return false;
    if (!bound || !bound->type() || bound->type()->key() != iv->type()->key()) return false;
    if (definedInLoop(bound, shape.blocks)) return false;
    shape.bound = bound;
    return true;
}

bool cloneLoop(Module& module, Function& fn, const LoopShape& shape,
               std::unordered_map<BasicBlock*, BasicBlock*>& blockMap,
               std::unordered_map<Value*, Value*>& valueMap) {
    std::vector<BasicBlock*> order;
    for (BasicBlock* bb : fn.blocks())
        if (shape.blocks.count(bb)) order.push_back(bb);
    unsigned seq = 0;
    const unsigned tag = nextCloneSerial();
    for (BasicBlock* bb : order)
        blockMap[bb] = fn.addBlock("arr.fast." + std::to_string(tag) + "." + std::to_string(++seq));
    for (BasicBlock* bb : order) {
        BasicBlock* clone = blockMap[bb];
        for (Instruction* inst : bb->instructions()) {
            Instruction* copy = inst->clone();
            copy->attachSide(&fn.sideTable());
            if (inst->opcode() == Opcode::Phi) {
                for (BasicBlock* in : inst->incomingBlocks()) copy->addIncoming(in);
            } else if (cminus::ir::isTerminator(inst->opcode())) {
                for (BasicBlock* succ : inst->successors()) {
                    auto it = blockMap.find(succ);
                    copy->addSuccessor(it == blockMap.end() ? succ : it->second);
                }
            }
            clone->append(copy);
            valueMap[inst] = copy;
        }
    }
    for (BasicBlock* bb : order) {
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
    (void)module;
    return true;
}

BasicBlock* homeOf(Function& fn, Instruction* inst) {
    if (!inst) return nullptr;
    if (inst->parent() && inst->parent()->parent() == &fn) return inst->parent();
    for (BasicBlock* bb : fn.blocks())
        for (Instruction* item : bb->instructions())
            if (item == inst) return bb;
    return nullptr;
}

void closeEscapingValues(Function& fn, const LoopShape& shape,
                         const std::unordered_map<BasicBlock*, BasicBlock*>& blockMap,
                         const std::unordered_map<Value*, Value*>& valueMap) {
    std::unordered_set<BasicBlock*> cloneLoop;
    for (BasicBlock* bb : shape.blocks) cloneLoop.insert(blockMap.find(bb)->second);
    std::unordered_set<BasicBlock*> exits;
    for (BasicBlock* bb : shape.blocks) {
        Instruction* term = terminatorOf(bb);
        if (!term) continue;
        for (BasicBlock* succ : term->successors())
            if (succ && !shape.blocks.count(succ) && !reachesPanic(succ, 3))
                exits.insert(succ);
    }
    if (exits.size() != 1) return;
    BasicBlock* exit = *exits.begin();
    for (BasicBlock* pred : exit->predecessors()) {
        if (!shape.blocks.count(pred) && !cloneLoop.count(pred)) return;
    }

    std::vector<Instruction*> escaping;
    for (BasicBlock* bb : shape.blocks) {
        for (Instruction* inst : bb->instructions()) {
            if (!cminus::ir::hasResultValue(*inst)) continue;
            bool outside = false;
            for (cminus::ir::Use* use = inst->useBegin(); use; use = use->next()) {
                auto* user = dynamic_cast<Instruction*>(use->user());
                if (!user) { outside = true; break; }
                BasicBlock* home = homeOf(fn, user);
                if (!home || (!shape.blocks.count(home) && !cloneLoop.count(home))) {
                    outside = true;
                    break;
                }
            }
            if (outside) escaping.push_back(inst);
        }
    }
    for (Instruction* inst : escaping) {
        auto* closed = new Instruction(Opcode::Phi, inst->type(),
                                       static_cast<unsigned>(exit->predecessors().size()));
        closed->attachSide(&fn.sideTable());
        unsigned at = 0;
        for (BasicBlock* pred : exit->predecessors()) {
            Value* incoming = inst;
            if (cloneLoop.count(pred)) {
                auto it = valueMap.find(inst);
                if (it != valueMap.end()) incoming = it->second;
            }
            closed->setOperand(at, incoming);
            closed->addIncoming(pred);
            ++at;
        }
        if (exit->instructions().empty()) exit->append(closed);
        else exit->insertBefore(exit->instructions().front(), closed);
        std::vector<cminus::ir::Use*> uses;
        for (cminus::ir::Use* use = inst->useBegin(); use; use = use->next()) uses.push_back(use);
        for (cminus::ir::Use* use : uses) {
            auto* user = dynamic_cast<Instruction*>(use->user());
            if (!user || user == closed) continue;
            BasicBlock* home = homeOf(fn, user);
            if (home && (shape.blocks.count(home) || cloneLoop.count(home))) continue;
            for (unsigned i = 0; i < user->numOperands(); ++i)
                if (user->operand(i) == inst) user->setOperand(i, closed);
        }
    }
}

void addExitIncoming(Function& fn, const LoopShape& shape,
                     const std::unordered_map<BasicBlock*, BasicBlock*>& blockMap,
                     const std::unordered_map<Value*, Value*>& valueMap) {
    std::unordered_set<BasicBlock*> exits;
    for (BasicBlock* bb : shape.blocks) {
        Instruction* term = terminatorOf(bb);
        if (!term) continue;
        for (BasicBlock* succ : term->successors())
            if (succ && !shape.blocks.count(succ)) exits.insert(succ);
    }
    for (BasicBlock* exit : exits) {
        std::vector<Instruction*> phis;
        for (Instruction* inst : exit->instructions()) {
            if (inst->opcode() != Opcode::Phi) break;
            phis.push_back(inst);
        }
        for (Instruction* old : phis) {
            unsigned extra = 0;
            for (BasicBlock* bb : shape.blocks) {
                Instruction* term = terminatorOf(bb);
                if (!term) continue;
                bool hits = false;
                for (BasicBlock* succ : term->successors())
                    if (succ == exit) hits = true;
                if (hits && incomingFrom(old, bb)) ++extra;
            }
            if (!extra) continue;
            auto* next = new Instruction(Opcode::Phi, old->type(), old->numOperands() + extra);
            next->attachSide(&fn.sideTable());
            unsigned at = 0;
            for (unsigned i = 0; i < old->numOperands(); ++i) {
                next->setOperand(at, old->operand(i));
                next->addIncoming(old->incomingBlocks()[i]);
                ++at;
            }
            for (BasicBlock* bb : shape.blocks) {
                Instruction* term = terminatorOf(bb);
                if (!term) continue;
                bool hits = false;
                for (BasicBlock* succ : term->successors())
                    if (succ == exit) hits = true;
                if (!hits) continue;
                Value* fromOrig = incomingFrom(old, bb);
                if (!fromOrig) continue;
                Value* fromClone = fromOrig;
                auto it = valueMap.find(fromOrig);
                if (it != valueMap.end()) fromClone = it->second;
                next->setOperand(at, fromClone);
                next->addIncoming(blockMap.find(bb)->second);
                ++at;
            }
            exit->insertBefore(old, next);
            old->replaceAllUsesWith(next);
            eraseInst(exit, old);
        }
    }
}

bool rewriteFastChecks(Module& module, const LoopShape& shape,
                       const std::unordered_map<BasicBlock*, BasicBlock*>& blockMap,
                       Instruction* cloneIv) {
    std::unordered_set<BasicBlock*> cloneLoop;
    for (BasicBlock* bb : shape.blocks) cloneLoop.insert(blockMap.find(bb)->second);
    bool changed = false;
    for (BasicBlock* bb : shape.blocks) {
        BasicBlock* clone = blockMap.find(bb)->second;
        Instruction* term = terminatorOf(clone);
        if (!term || term->opcode() != Opcode::CondBr || term->successors().size() != 2)
            continue;
        auto* cmp = dynamic_cast<Instruction*>(term->operand(0));
        if (!cmp || cmp->opcode() != Opcode::ICmp) continue;
        BasicBlock* s0 = term->successors()[0];
        BasicBlock* s1 = term->successors()[1];
        const bool p0 = reachesPanic(s0, 3);
        const bool p1 = reachesPanic(s1, 3);
        if (p0 != p1) {
            forceBranch(module, *clone->parent(), clone, p1 ? s0 : s1);
            changed = true;
            continue;
        }
        // 环出口也会拿归纳变量做比较，不能当成扩 length 的检查改掉。
        if (!cloneLoop.count(s0) || !cloneLoop.count(s1)) continue;
        int64_t ignored = 0;
        if (!affineIvOffset(cmp->operand(0), cloneIv, ignored) &&
            !affineIvOffset(cmp->operand(1), cloneIv, ignored))
            continue;
        if (cmp->ipred() != IPred::ULT && cmp->ipred() != IPred::ULE) continue;
        const bool store0 = blockStoresI64(s0) ||
                            (terminatorOf(s0) && terminatorOf(s0)->opcode() == Opcode::Br &&
                             terminatorOf(s0)->successors().size() == 1 &&
                             blockStoresI64(terminatorOf(s0)->successors()[0]));
        const bool store1 = blockStoresI64(s1) ||
                            (terminatorOf(s1) && terminatorOf(s1)->opcode() == Opcode::Br &&
                             terminatorOf(s1)->successors().size() == 1 &&
                             blockStoresI64(terminatorOf(s1)->successors()[0]));
        if (store0 == store1) continue;
        forceBranch(module, *clone->parent(), clone, store1 ? s0 : s1);
        changed = true;
    }
    return changed;
}

bool versionLoop(Module& module, Function& fn, const LoopShape& shape) {
    std::vector<Value*> limits;
    Value* arrayPtr = nullptr;
    for (BasicBlock* bb : shape.blocks) {
        for (Instruction* inst : bb->instructions()) {
            Instruction* cmp = inst;
            if (inst->opcode() == Opcode::CondBr && inst->numOperands() >= 1)
                cmp = dynamic_cast<Instruction*>(inst->operand(0));
            if (!cmp || cmp->opcode() != Opcode::ICmp) continue;
            if (cmp->ipred() == IPred::NE && cmp->operand(0) && cmp->operand(0)->type() &&
                cmp->operand(0)->type()->isPtr() &&
                dynamic_cast<ConstantPointerNull*>(cmp->operand(1)) &&
                (cmp == inst ? liveBoundCheck(cmp) : true)) {
                if (!arrayPtr) arrayPtr = cmp->operand(0);
            }
            if (cmp != inst) continue;
            if (inst->ipred() != IPred::ULT && inst->ipred() != IPred::ULE) continue;
            if (!liveBoundCheck(inst)) continue;
            Value* index = nullptr;
            Value* limit = nullptr;
            int64_t offset = 0;
            if (affineIvOffset(inst->operand(0), shape.iv, offset)) {
                index = inst->operand(0);
                limit = inst->operand(1);
            } else if (affineIvOffset(inst->operand(1), shape.iv, offset)) {
                index = inst->operand(1);
                limit = inst->operand(0);
            }
            if (!index || !limit || !limit->type() || !limit->type()->isInt()) continue;
            // 常量上界多半是环自己的计数终点，不是可增长数组的容量/长度检查。
            if (dynamic_cast<ConstantInt*>(limit)) continue;
            bool seen = false;
            for (Value* old : limits)
                if (old == limit) seen = true;
            if (!seen) limits.push_back(limit);
        }
    }
    // 长度检查可能已经被提前消掉，环里只剩空引用检查。这时仍可按数组指针做版本化。
    if (limits.empty() && !arrayPtr) return false;
    bool sawElem = false;
    int64_t minOffset = 0;
    int64_t maxOffset = 0;
    for (BasicBlock* bb : shape.blocks) {
        for (Instruction* inst : bb->instructions()) {
            if (inst->opcode() != Opcode::Load && inst->opcode() != Opcode::Store) continue;
            Type* ty = inst->opcode() == Opcode::Load
                           ? inst->type()
                           : (inst->operand(0) ? inst->operand(0)->type() : nullptr);
            if (ty && ty->isInt() && ty->bits() == 8) return false;
            if (!ty || !ty->isInt() || ty->bits() != 32) continue;
            Value* ptr = inst->opcode() == Opcode::Load ? inst->operand(0) : inst->operand(1);
            auto* gep = dynamic_cast<Instruction*>(ptr);
            if (!gep || gep->opcode() != Opcode::GetElementPtr || gep->numOperands() < 2)
                continue;
            int64_t offset = 0;
            if (affineIvOffset(gep->operand(gep->numOperands() - 1), shape.iv, offset)) {
                sawElem = true;
                if (offset < minOffset) minOffset = offset;
                if (offset > maxOffset) maxOffset = offset;
            }
        }
    }
    if (!sawElem) return false;
    std::unordered_set<BasicBlock*> normalExits;
    for (BasicBlock* bb : shape.blocks) {
        Instruction* term = terminatorOf(bb);
        if (!term) continue;
        for (BasicBlock* succ : term->successors())
            if (succ && !shape.blocks.count(succ) && !reachesPanic(succ, 3))
                normalExits.insert(succ);
    }
    if (normalExits.size() != 1) return false;

    BasicBlock* pre = shape.preheader;
    if (shape.start + minOffset < 0) return false;
    Value* bound64 = asI64(module, fn, pre, shape.bound);
    if (!bound64) return false;
    if (maxOffset > 0) {
        auto* shifted = new Instruction(Opcode::Add, bound64->type(), 2);
        shifted->setOperand(0, bound64);
        shifted->setOperand(1, module.context().getInt(bound64->type(),
                                                       static_cast<uint64_t>(maxOffset)));
        bound64 = insertBeforeTerm(fn, pre, shifted);
    }
    Value* guard = nullptr;
    auto andGuard = [&](Value* bit) {
        if (!guard) {
            guard = bit;
            return;
        }
        auto* both = new Instruction(Opcode::And, module.context().intTy(1), 2);
        both->setOperand(0, guard);
        both->setOperand(1, bit);
        guard = insertBeforeTerm(fn, pre, both);
    };
    if (arrayPtr) {
        Value* livePtr = materialize(module, fn, pre, arrayPtr, shape.blocks);
        if (!livePtr) return false;
        auto* notNull = new Instruction(Opcode::ICmp, module.context().intTy(1), 2);
        notNull->setIpred(IPred::NE);
        notNull->setOperand(0, livePtr);
        notNull->setOperand(1, module.context().getNull(livePtr->type()));
        andGuard(insertBeforeTerm(fn, pre, notNull));
    }
    for (Value* limit : limits) {
        Value* live = materialize(module, fn, pre, limit, shape.blocks);
        if (!live) return false;
        Value* live64 = asI64(module, fn, pre, live);
        if (!live64) return false;
        auto* ok = new Instruction(Opcode::ICmp, module.context().intTy(1), 2);
        ok->setIpred(IPred::ULE);
        ok->setOperand(0, bound64);
        ok->setOperand(1, live64);
        andGuard(insertBeforeTerm(fn, pre, ok));
    }
    if (!guard) return false;

    std::unordered_map<BasicBlock*, BasicBlock*> blockMap;
    std::unordered_map<Value*, Value*> valueMap;
    if (!cloneLoop(module, fn, shape, blockMap, valueMap)) return false;

    BasicBlock* guardBB = fn.addBlock("arr.guard." + std::to_string(nextCloneSerial()));
    BasicBlock* fastPre = fn.addBlock("arr.pre." + std::to_string(nextCloneSerial()));
    replaceTerminator(pre, makeBr(module, fn, guardBB));
    guardBB->append(makeCondBr(module, fn, guard, fastPre, shape.header));
    fastPre->append(makeBr(module, fn, blockMap[shape.header]));

    for (Instruction* inst : shape.header->instructions()) {
        if (inst->opcode() != Opcode::Phi) break;
        for (unsigned i = 0; i < inst->incomingBlocks().size(); ++i) {
            if (inst->incomingBlocks()[i] == pre) inst->setIncomingBlock(i, guardBB);
        }
    }
    BasicBlock* cloneHeader = blockMap[shape.header];
    for (Instruction* inst : cloneHeader->instructions()) {
        if (inst->opcode() != Opcode::Phi) break;
        for (unsigned i = 0; i < inst->incomingBlocks().size(); ++i) {
            if (inst->incomingBlocks()[i] == pre) inst->setIncomingBlock(i, fastPre);
        }
    }

    addExitIncoming(fn, shape, blockMap, valueMap);
    rebuildCFG(fn);
    closeEscapingValues(fn, shape, blockMap, valueMap);

    Instruction* cloneIv = dynamic_cast<Instruction*>(valueMap[shape.iv]);
    if (!cloneIv) return false;
    rewriteFastChecks(module, shape, blockMap, cloneIv);
    rebuildCFG(fn);
    return true;
}

bool versionFunction(Module& module, Function& fn) {
    rebuildCFG(fn);
    DomTree tree;
    if (!buildDomTree(fn, tree)) return false;
    std::vector<std::pair<BasicBlock*, BasicBlock*>> loops;
    for (BasicBlock* latch : fn.blocks()) {
        Instruction* term = terminatorOf(latch);
        if (!term) continue;
        for (BasicBlock* header : term->successors()) {
            // 只有 header 支配 latch 的边才是自然回边。把每条 CFG 边都当回边，
            // 会从目标块反向收完整张图，大函数上变成边数乘块数。
            if (dominates(tree, header, latch)) loops.push_back({header, latch});
        }
    }
    for (const auto& item : loops) {
        LoopShape shape;
        if (!matchCountedLoop(fn, item.first, item.second, shape)) continue;
        if (!versionLoop(module, fn, shape)) continue;
        return true;
    }
    return false;
}

} // namespace

void runArrayLoopChecks(cminus::ir::Module& module) {
    for (const auto& fn : module.functions()) {
        if (!fn || fn->isDeclaration()) continue;
        for (unsigned n = 0; n < 8; ++n)
            if (!versionFunction(module, *fn)) break;
    }
    rebuildCFG(module);
}

} // namespace backend

#include "DeepOptimize.h"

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

using cminus::ir::Argument;
using cminus::ir::BasicBlock;
using cminus::ir::ConstantInt;
using cminus::ir::Function;
using cminus::ir::Instruction;
using cminus::ir::Module;
using cminus::ir::Opcode;
using cminus::ir::Type;
using cminus::ir::Value;
using cminus::ir::rebuildCFG;

Function* asFunction(Value* v) { return dynamic_cast<Function*>(v); }

bool isRuntimeHelperName(const std::string& name) {
    return name == "cm_function_enter" || name == "cm_cancel_enter" ||
           name == "cm_frame_push" || name == "cm_frame_pop" ||
           name == "cm_exc_pending" || name == "cm_exc_trace" ||
           name == "cm_gc_stack_dirty" || name == "cm_panic";
}

bool isSkippedOnInline(const std::string& name) {
    // 内联后由调用方承担入口/帧；取消门与 pending 探测随 enter 一起去掉。
    return name == "cm_function_enter" || name == "cm_cancel_enter" ||
           name == "cm_frame_push" || name == "cm_frame_pop";
}

bool isExcProtocolName(const std::string& name) {
    return name == "cm_exc_pending" || name == "cm_exc_trace";
}

bool isHeapRuntimeName(const std::string& name) {
    return name == "cm_alloc" || name == "cm_alloc_array" || name == "cm_store_ref" ||
           name == "cm_new";
}

bool isCallNamed(Instruction* call, const char* name) {
    if (!call || call->opcode() != Opcode::Call || call->numOperands() < 1) return false;
    auto* fn = asFunction(call->operand(0));
    return fn && fn->name() == name;
}

// 纯算术叶：除入口/帧/异常探测协议外无任何调用（无 panic/dirty/alloc）。
// 内联时可安全剥掉 callee 体内的 pending，以及 caller 在 Call 后的探测。
bool isPureMathLeaf(Function* fn) {
    if (!fn || fn->isDeclaration()) return false;
    unsigned blocks = 0;
    for (BasicBlock* bb : fn->blocks()) {
        ++blocks;
        if (blocks > 64) return false;
        for (Instruction* inst : bb->instructions()) {
            if (inst->opcode() != Opcode::Call) continue;
            auto* target = asFunction(inst->operand(0));
            if (!target) return false;
            const std::string& name = target->name();
            if (isSkippedOnInline(name) || isExcProtocolName(name)) continue;
            return false;
        }
    }
    return blocks > 0;
}

bool isSkippedOnInlineCall(Instruction* call, bool pureMathCallee) {
    if (!call || call->opcode() != Opcode::Call || call->numOperands() < 1) return false;
    auto* fn = asFunction(call->operand(0));
    if (!fn) return false;
    if (isSkippedOnInline(fn->name())) return true;
    // 纯算术叶：enter 后的 pending/trace 随入口一起去掉，避免热循环里每轮探测。
    return pureMathCallee && isExcProtocolName(fn->name());
}

// 硬禁止：声明、递归、堆分配、非运行时用户调用、协程入口等。
// 多块「纯计算叶」允许（AES 轮函数等）。
bool hardBan(Function* callee) {
    if (!callee || callee->isDeclaration()) return true;
    unsigned blocks = 0;
    for (BasicBlock* bb : callee->blocks()) {
        ++blocks;
        if (blocks > 512) return true; // 防御：异常膨胀的 CFG
        for (Instruction* inst : bb->instructions()) {
            if (inst->opcode() != Opcode::Call) continue;
            auto* target = asFunction(inst->operand(0));
            if (!target) return true; // 间接调用
            if (target == callee) return true;
            const std::string& name = target->name();
            if (isRuntimeHelperName(name)) continue;
            if (isHeapRuntimeName(name)) return true;
            if (name.find("cm_go") == 0 || name.find("cm_await") == 0 ||
                name.find("async") != std::string::npos) return true;
            // 其它模块内函数：不允许（避免递归爆炸与 defer 等）
            if (!target->isDeclaration() || name.rfind("cm$", 0) == 0) return true;
            // 外部声明且非运行时白名单
            return true;
        }
    }
    return blocks == 0;
}

bool isComputeLeaf(Function* fn) {
    if (hardBan(fn)) return false;
    return true; // hardBan 已要求无用户调用、无堆分配
}

unsigned functionCost(Function* callee) {
    const bool pure = isPureMathLeaf(callee);
    unsigned cost = 0;
    for (BasicBlock* bb : callee->blocks()) {
        for (Instruction* inst : bb->instructions()) {
            if (inst->opcode() == Opcode::Alloca) continue;
            if (isSkippedOnInlineCall(inst, pure)) continue;
            if (inst->opcode() == Opcode::Ret) continue;
            ++cost;
        }
    }
    return cost;
}

unsigned callSiteCount(Module& module, Function* callee) {
    unsigned n = 0;
    for (const auto& fn : module.functions()) {
        if (fn->isDeclaration()) continue;
        for (BasicBlock* bb : fn->blocks()) {
            for (Instruction* inst : bb->instructions()) {
                if (inst->opcode() != Opcode::Call || inst->numOperands() < 1) continue;
                if (inst->operand(0) == callee) ++n;
            }
        }
    }
    return n;
}

unsigned blockCount(Function* fn) {
    unsigned n = 0;
    for (BasicBlock* bb : fn->blocks()) { (void)bb; ++n; }
    return n;
}

// 深度 Threshold：单块仍 128/256；多块纯计算叶抬到 4096（AES 轮 ~1400）。
unsigned deepThreshold(Module& module, Function* callee) {
    const unsigned blocks = blockCount(callee);
    if (blocks > 1) return 4096;
    if (callSiteCount(module, callee) == 1) return 256;
    return 128;
}

bool shouldInline(Module& module, Function* callee) {
    if (hardBan(callee)) return false;
    return functionCost(callee) < deepThreshold(module, callee);
}

Value* remapValue(Value* v, const std::unordered_map<Value*, Value*>& map) {
    if (!v) return nullptr;
    auto it = map.find(v);
    return it == map.end() ? v : it->second;
}

BasicBlock* remapBlock(BasicBlock* bb,
                       const std::unordered_map<BasicBlock*, BasicBlock*>& blocks) {
    if (!bb) return nullptr;
    auto it = blocks.find(bb);
    return it == blocks.end() ? bb : it->second;
}

void copyTerminatorEdges(Instruction* from, Instruction* to,
                         const std::unordered_map<BasicBlock*, BasicBlock*>& blocks) {
    to->clearSuccessors();
    for (BasicBlock* s : from->successors())
        to->addSuccessor(remapBlock(s, blocks));
    if (from->opcode() == Opcode::Switch) {
        // caseValues 在 clone 时未拷贝到独立容器之外——Instruction::clone 拷贝 imm，
        // Switch 的 cases 在 side table。补拷贝。
        for (int64_t c : from->caseValues()) to->addCase(c);
    }
    if (from->opcode() == Opcode::Phi) {
        for (BasicBlock* in : from->incomingBlocks())
            to->addIncoming(remapBlock(in, blocks));
    }
}

Instruction* makeBr(Module& module, Function* caller, BasicBlock* target) {
    auto* br = new Instruction(Opcode::Br, module.context().voidTy(), 0);
    br->attachSide(&caller->sideTable());
    br->addSuccessor(target);
    return br;
}

using cminus::ir::ConstantPointerNull;
using cminus::ir::IPred;

// 剥掉 emitExcCheck 形态：pending → icmp ne null → condbr take, cont
// 改为 br cont。用于内联无抛叶后去掉 Call 站点残留探测。
bool stripExcCheckStartingAt(Module& module, Function* caller, BasicBlock* bb,
                             Instruction* first) {
    if (!bb || !first || !isCallNamed(first, "cm_exc_pending")) return false;
    const auto& insts = bb->instructions();
    size_t i = 0;
    for (; i < insts.size(); ++i) {
        if (insts[i] == first) break;
    }
    if (i + 2 >= insts.size()) return false;
    Instruction* pending = insts[i];
    Instruction* cmp = insts[i + 1];
    Instruction* cbr = insts[i + 2];
    if (cmp->opcode() != Opcode::ICmp || cmp->ipred() != IPred::NE) return false;
    if (cmp->numOperands() < 2 || cmp->operand(0) != pending) return false;
    if (!dynamic_cast<ConstantPointerNull*>(cmp->operand(1))) return false;
    if (cbr->opcode() != Opcode::CondBr || cbr->numOperands() < 1) return false;
    if (cbr->operand(0) != cmp || cbr->successors().size() != 2) return false;
    BasicBlock* cont = cbr->successors()[1];
    Instruction* plain = makeBr(module, caller, cont);
    bb->insertBefore(cbr, plain);
    cbr->dropAllReferences();
    bb->erase(cbr);
    cmp->dropAllReferences();
    bb->erase(cmp);
    pending->dropAllReferences();
    bb->erase(pending);
    return true;
}

void stripCallerPostCallExcCheck(Module& module, Function* caller, BasicBlock* bb,
                                 Instruction* afterCall) {
    if (!afterCall) return;
    // 允许前面夹着内联产生的 ret load（多块内联续块首条）。
    Instruction* cursor = afterCall;
    if (cursor->opcode() == Opcode::Load) {
        const auto& insts = bb->instructions();
        for (size_t i = 0; i + 1 < insts.size(); ++i) {
            if (insts[i] == cursor) {
                cursor = insts[i + 1];
                break;
            }
        }
    }
    stripExcCheckStartingAt(module, caller, bb, cursor);
}

// 单块快路径（原逻辑）。
bool inlineSingleBlock(Module& module, Function* caller, BasicBlock* callBB,
                       Instruction* call, Function* callee) {
    const bool pure = isPureMathLeaf(callee);
    Instruction* afterCall = nullptr;
    {
        const auto& insts = callBB->instructions();
        for (size_t i = 0; i + 1 < insts.size(); ++i) {
            if (insts[i] == call) {
                afterCall = insts[i + 1];
                break;
            }
        }
    }
    BasicBlock* entry = callee->entry();
    std::unordered_map<Value*, Value*> map;
    for (unsigned i = 0; i < callee->argumentCount(); ++i) {
        if (i + 1 >= call->numOperands()) return false;
        map[callee->argument(i)] = call->operand(i + 1);
    }
    BasicBlock* callerEntry = caller->entry();
    Value* retVal = nullptr;
    for (Instruction* inst : entry->instructions()) {
        if (isSkippedOnInlineCall(inst, pure)) {
            // 跳过的定义仍可能被后续指令引用，必须映射到安全占位值。
            if (inst->type() && !inst->type()->isVoid()) {
                if (inst->type()->isPtr())
                    map[inst] = module.context().getNull(inst->type());
                else
                    map[inst] = module.context().getUndef(inst->type());
            }
            continue;
        }
        if (inst->opcode() == Opcode::Ret) {
            if (inst->numOperands() > 0) retVal = remapValue(inst->operand(0), map);
            continue;
        }
        Instruction* copy = inst->clone();
        copy->attachSide(&caller->sideTable());
        for (unsigned i = 0; i < copy->numOperands(); ++i)
            copy->setOperand(i, remapValue(copy->operand(i), map));
        if (copy->opcode() == Opcode::Alloca) {
            if (callerEntry) callerEntry->insertBeforeFirstNonAlloca(copy);
            else callBB->insertBefore(call, copy);
        } else {
            callBB->insertBefore(call, copy);
        }
        map[inst] = copy;
    }
    if (retVal) {
        retVal = remapValue(retVal, map);
        call->replaceAllUsesWith(retVal);
    }
    call->dropAllReferences();
    callBB->erase(call);
    stripCallerPostCallExcCheck(module, caller, callBB, afterCall);
    return true;
}

// 多块：拆分 call 点，克隆 callee CFG，Ret → 跳到续块。
bool inlineMultiBlock(Module& module, Function* caller, BasicBlock* callBB,
                      Instruction* call, Function* callee) {
    static unsigned inlineSeq = 0;
    const unsigned seq = ++inlineSeq;
    const bool pure = isPureMathLeaf(callee);

    // 1) 续块：搬移 call 之后的指令
    BasicBlock* contBB = caller->addBlock("inl.cont." + std::to_string(seq));
    Instruction* contHead = nullptr;
    {
        std::vector<Instruction*> tail;
        bool seen = false;
        for (Instruction* inst : callBB->instructions()) {
            if (seen) tail.push_back(inst);
            if (inst == call) seen = true;
        }
        if (!tail.empty()) contHead = tail.front();
        for (Instruction* inst : tail) callBB->transferTo(contBB, inst);
    }

    // 2) 为每个 callee 块建克隆块
    std::unordered_map<BasicBlock*, BasicBlock*> blockMap;
    unsigned bi = 0;
    for (BasicBlock* bb : callee->blocks()) {
        blockMap[bb] = caller->addBlock("inl." + std::to_string(seq) + "." + std::to_string(bi++));
    }
    BasicBlock* calleeEntry = blockMap[callee->entry()];

    // 3) call 前块末尾跳进入口克隆（先去掉 call，再挂 Br）
    std::unordered_map<Value*, Value*> valueMap;
    for (unsigned i = 0; i < callee->argumentCount(); ++i) {
        if (i + 1 >= call->numOperands()) return false;
        valueMap[callee->argument(i)] = call->operand(i + 1);
    }

    // 返回值：单值用临时 alloca 在入口，Ret 时 store，续块 load。
    // void 调用无此槽。
    Instruction* retSlot = nullptr;
    Type* retTy = call->type();
    const bool hasRet = retTy && !retTy->isVoid();
    if (hasRet) {
        retSlot = new Instruction(Opcode::Alloca, module.context().ptrTy(/*addr*/2), 0);
        retSlot->setSourceElementType(retTy);
        retSlot->setImm(1);
        retSlot->attachSide(&caller->sideTable());
        if (caller->entry()) caller->entry()->insertBeforeFirstNonAlloca(retSlot);
        else callBB->insertBefore(call, retSlot);
    }

    // 先收集再删 call（续块已搬完，call 仍在 callBB 末尾附近）
    Value* callResult = call;
    // 挂 Br 到入口
    Instruction* brIn = makeBr(module, caller, calleeEntry);
    callBB->insertBefore(call, brIn);

    // 4) 两遍克隆：先建指令与 valueMap（操作数暂留原值），再统一 remap。
    //    单遍会在块序非支配序时把尚未克隆的定义留成 callee 原指令，
    //    SelectionDAG 就会对 %tN 报「不支持的常量种类」。
    BasicBlock* callerEntry = caller->entry();
    std::vector<std::pair<Instruction*, BasicBlock*>> rets; // (原 Ret, 目标克隆块)
    for (BasicBlock* srcBB : callee->blocks()) {
        BasicBlock* dstBB = blockMap[srcBB];
        for (Instruction* inst : srcBB->instructions()) {
            if (isSkippedOnInlineCall(inst, pure)) {
                if (inst->type() && !inst->type()->isVoid()) {
                    if (inst->type()->isPtr())
                        valueMap[inst] = module.context().getNull(inst->type());
                    else
                        valueMap[inst] = module.context().getUndef(inst->type());
                }
                continue;
            }

            if (inst->opcode() == Opcode::Ret) {
                rets.push_back({inst, dstBB});
                continue;
            }

            Instruction* copy = inst->clone();
            copy->attachSide(&caller->sideTable());
            if (inst->opcode() == Opcode::Alloca) {
                if (callerEntry) callerEntry->insertBeforeFirstNonAlloca(copy);
                else dstBB->append(copy);
            } else {
                dstBB->append(copy);
            }
            valueMap[inst] = copy;
        }
    }

    // 5) remapping 操作数、终结边、Phi 入边
    for (BasicBlock* srcBB : callee->blocks()) {
        for (Instruction* inst : srcBB->instructions()) {
            auto it = valueMap.find(inst);
            if (it == valueMap.end()) continue;
            auto* copy = dynamic_cast<Instruction*>(it->second);
            if (!copy) continue; // null/undef 占位
            for (unsigned i = 0; i < copy->numOperands(); ++i)
                copy->setOperand(i, remapValue(copy->operand(i), valueMap));
            if (cminus::ir::isTerminator(copy->opcode()) || copy->opcode() == Opcode::Phi)
                copyTerminatorEdges(inst, copy, blockMap);
        }
    }

    // 6) Ret → store 返回值（如有）+ br 续块
    for (size_t ri = 0; ri < rets.size(); ++ri) {
        Instruction* ret = rets[ri].first;
        BasicBlock* dstBB = rets[ri].second;
        if (hasRet && ret->numOperands() > 0 && retSlot) {
            Value* rv = remapValue(ret->operand(0), valueMap);
            auto* st = new Instruction(Opcode::Store, module.context().voidTy(), 2);
            st->attachSide(&caller->sideTable());
            st->setOperand(0, rv);
            st->setOperand(1, retSlot);
            dstBB->append(st);
        }
        dstBB->append(makeBr(module, caller, contBB));
    }

    // 无终结器的块（被剥光）补跳转
    for (BasicBlock* srcBB : callee->blocks()) {
        BasicBlock* dstBB = blockMap[srcBB];
        if (dstBB->empty() || !cminus::ir::isTerminator(dstBB->instructions().back()->opcode()))
            dstBB->append(makeBr(module, caller, contBB));
    }

    Instruction* retLoad = nullptr;
    if (hasRet && retSlot) {
        retLoad = new Instruction(Opcode::Load, retTy, 1);
        retLoad->attachSide(&caller->sideTable());
        retLoad->setOperand(0, retSlot);
        // 插到续块最前
        if (contBB->empty()) contBB->append(retLoad);
        else {
            // 没有 insertBefore first 通用 API：先 append 再靠顺序——
            // 续块原指令已在，需要插到最前非 alloca。
            contBB->insertBeforeFirstNonAlloca(retLoad);
        }
        callResult->replaceAllUsesWith(retLoad);
    }

    call->dropAllReferences();
    callBB->erase(call);
    // Call 后的 pending 探测已迁到续块首（可能在 ret load 之后）。
    Instruction* stripAt = retLoad ? retLoad : contHead;
    stripCallerPostCallExcCheck(module, caller, contBB, stripAt);
    return true;
}

bool inlineCall(Module& module, Function* caller, BasicBlock* callBB, Instruction* call) {
    auto* callee = asFunction(call->operand(0));
    if (!shouldInline(module, callee)) return false;
    if (!callee->entry()) return false;
    if (blockCount(callee) <= 1)
        return inlineSingleBlock(module, caller, callBB, call, callee);
    return inlineMultiBlock(module, caller, callBB, call, callee);
}

bool inlineModule(Module& module) {
    bool changed = false;
    for (unsigned round = 0; round < 6; ++round) {
        bool roundChanged = false;
        struct Site { Function* caller; BasicBlock* bb; Instruction* call; };
        std::vector<Site> sites;
        for (const auto& fn : module.functions()) {
            if (fn->isDeclaration()) continue;
            for (BasicBlock* bb : fn->blocks()) {
                for (Instruction* inst : bb->instructions()) {
                    if (inst->opcode() != Opcode::Call || inst->numOperands() < 1) continue;
                    auto* callee = asFunction(inst->operand(0));
                    if (!callee || callee->isDeclaration()) continue;
                    if (callee == fn.get()) continue;
                    sites.push_back({fn.get(), bb, inst});
                }
            }
        }
        for (const Site& site : sites) {
            bool alive = false;
            for (Instruction* inst : site.bb->instructions()) {
                if (inst == site.call) { alive = true; break; }
            }
            if (!alive) continue;
            if (inlineCall(module, site.caller, site.bb, site.call))
                roundChanged = true;
        }
        if (roundChanged) {
            rebuildCFG(module);
            changed = true;
        } else break;
    }
    return changed;
}

// B: 纯计算叶去掉 cm_function_enter；纯算术叶再去掉 pending/trace。
bool omitLeafEnters(Module& module) {
    bool changed = false;
    Value* nullPtr = module.context().getNull(module.context().ptrTy());
    for (const auto& fn : module.functions()) {
        if (fn->isDeclaration() || !isComputeLeaf(fn.get())) continue;
        const bool pure = isPureMathLeaf(fn.get());
        std::vector<Instruction*> deadCalls;
        for (BasicBlock* bb : fn->blocks()) {
            for (Instruction* inst : bb->instructions()) {
                if (inst->opcode() != Opcode::Call || inst->numOperands() < 1) continue;
                auto* target = asFunction(inst->operand(0));
                if (!target) continue;
                const std::string& name = target->name();
                if (name == "cm_function_enter" || name == "cm_cancel_enter")
                    deadCalls.push_back(inst);
                else if (pure && isExcProtocolName(name))
                    deadCalls.push_back(inst);
            }
        }
        for (Instruction* call : deadCalls) {
            if (call->type() && !call->type()->isVoid()) {
                if (call->type()->isPtr()) call->replaceAllUsesWith(nullPtr);
                else call->replaceAllUsesWith(module.context().getUndef(call->type()));
            }
            call->dropAllReferences();
            for (BasicBlock* bb : fn->blocks()) {
                for (Instruction* inst : bb->instructions()) {
                    if (inst == call) {
                        bb->erase(call);
                        changed = true;
                        break;
                    }
                }
            }
        }
    }
    return changed;
}

ConstantInt* asConstInt(Value* v) { return dynamic_cast<ConstantInt*>(v); }

Value* foldBinary(Module& module, Opcode op, Value* lhs, Value* rhs, Type* ty) {
    auto* cl = asConstInt(lhs);
    auto* cr = asConstInt(rhs);
    if (!cl || !cr || !ty || !ty->isInt()) return nullptr;
    const unsigned bits = ty->bits();
    const uint64_t mask = bits >= 64 ? ~uint64_t{0} : ((uint64_t{1} << bits) - 1);
    const uint64_t a = cl->value() & mask;
    const uint64_t b = cr->value() & mask;
    uint64_t r = 0;
    switch (op) {
        case Opcode::Add: r = (a + b) & mask; break;
        case Opcode::Sub: r = (a - b) & mask; break;
        case Opcode::Mul: r = (a * b) & mask; break;
        case Opcode::And: r = a & b; break;
        case Opcode::Or:  r = a | b; break;
        case Opcode::Xor: r = a ^ b; break;
        case Opcode::Shl: r = (b >= bits) ? 0 : ((a << (b & 63)) & mask); break;
        case Opcode::LShr: r = (b >= bits) ? 0 : (a >> (b & 63)); break;
        case Opcode::AShr: {
            if (b >= bits) {
                r = (a & (uint64_t{1} << (bits - 1))) ? mask : 0;
            } else {
                int64_t s = cl->signedValue();
                r = static_cast<uint64_t>(s >> (b & 63)) & mask;
            }
            break;
        }
        default: return nullptr;
    }
    return module.context().getInt(ty, r);
}

Value* foldCast(Module& module, Opcode op, Value* src, Type* ty) {
    auto* c = asConstInt(src);
    if (!c || !ty || !ty->isInt() || !src->type() || !src->type()->isInt()) return nullptr;
    const unsigned toBits = ty->bits();
    const uint64_t toMask = toBits >= 64 ? ~uint64_t{0} : ((uint64_t{1} << toBits) - 1);
    uint64_t v = c->value();
    switch (op) {
        case Opcode::Trunc:
        case Opcode::ZExt:
            return module.context().getInt(ty, v & toMask);
        case Opcode::SExt: {
            const unsigned fromBits = src->type()->bits();
            int64_t s = c->signedValue();
            if (fromBits < 64) {
                const uint64_t sign = uint64_t{1} << (fromBits - 1);
                const uint64_t m = (uint64_t{1} << fromBits) - 1;
                uint64_t u = v & m;
                s = (u & sign) ? static_cast<int64_t>(u | ~m) : static_cast<int64_t>(u);
            }
            return module.context().getInt(ty, static_cast<uint64_t>(s) & toMask);
        }
        default: return nullptr;
    }
}

bool simplifyFunction(Module& module, Function& fn) {
    bool changed = false;
    for (BasicBlock* bb : fn.blocks()) {
        std::unordered_map<Value*, Value*> slotValue;
        std::vector<Instruction*> dead;
        std::vector<std::pair<Instruction*, BasicBlock*>> constBr; // CondBr → 目标
        for (Instruction* inst : bb->instructions()) {
            if (inst->opcode() == Opcode::Store && inst->numOperands() >= 2) {
                Value* ptr = inst->operand(1);
                auto* def = dynamic_cast<Instruction*>(ptr);
                if (def && def->opcode() == Opcode::Alloca) slotValue[ptr] = inst->operand(0);
                else slotValue.clear();
                continue;
            }
            if (inst->opcode() == Opcode::Load && inst->numOperands() >= 1) {
                auto it = slotValue.find(inst->operand(0));
                if (it != slotValue.end() && it->second) {
                    inst->replaceAllUsesWith(it->second);
                    dead.push_back(inst);
                    changed = true;
                }
                continue;
            }
            if (inst->opcode() == Opcode::Call || inst->opcode() == Opcode::Alloca) continue;
            if (cminus::ir::isBinaryOp(inst->opcode()) && inst->numOperands() >= 2) {
                if (Value* folded = foldBinary(module, inst->opcode(),
                                              inst->operand(0), inst->operand(1),
                                              inst->type())) {
                    inst->replaceAllUsesWith(folded);
                    dead.push_back(inst);
                    changed = true;
                }
                continue;
            }
            if (cminus::ir::isCast(inst->opcode()) && inst->numOperands() >= 1) {
                if (Value* folded = foldCast(module, inst->opcode(),
                                             inst->operand(0), inst->type())) {
                    inst->replaceAllUsesWith(folded);
                    dead.push_back(inst);
                    changed = true;
                }
                continue;
            }
            // pending→null 后：icmp ne null, null → false
            if (inst->opcode() == Opcode::ICmp && inst->ipred() == IPred::NE &&
                inst->numOperands() >= 2) {
                auto* a = dynamic_cast<ConstantPointerNull*>(inst->operand(0));
                auto* b = dynamic_cast<ConstantPointerNull*>(inst->operand(1));
                if (a && b && inst->type() && inst->type()->isInt()) {
                    inst->replaceAllUsesWith(module.context().getInt(inst->type(), 0));
                    dead.push_back(inst);
                    changed = true;
                }
                continue;
            }
            if (inst->opcode() == Opcode::CondBr && inst->numOperands() >= 1 &&
                inst->successors().size() == 2) {
                auto* c = asConstInt(inst->operand(0));
                if (c) {
                    BasicBlock* dest =
                        c->value() ? inst->successors()[0] : inst->successors()[1];
                    constBr.push_back({inst, dest});
                    changed = true;
                }
            }
        }
        for (Instruction* inst : dead) {
            inst->dropAllReferences();
            bb->erase(inst);
        }
        for (size_t i = 0; i < constBr.size(); ++i) {
            Instruction* cbr = constBr[i].first;
            BasicBlock* dest = constBr[i].second;
            bool alive = false;
            for (Instruction* live : bb->instructions()) {
                if (live == cbr) {
                    alive = true;
                    break;
                }
            }
            if (!alive) continue;
            Instruction* plain = makeBr(module, &fn, dest);
            bb->insertBefore(cbr, plain);
            cbr->dropAllReferences();
            bb->erase(cbr);
        }
    }
    return changed;
}

bool simplifyModule(Module& module) {
    bool changed = false;
    for (unsigned round = 0; round < 4; ++round) {
        bool roundChanged = false;
        for (const auto& fn : module.functions()) {
            if (fn->isDeclaration()) continue;
            if (simplifyFunction(module, *fn)) roundChanged = true;
        }
        if (!roundChanged) break;
        changed = true;
    }
    return changed;
}

} // namespace

void runDeepOptimize(cminus::ir::Module& module) {
    inlineModule(module);
    omitLeafEnters(module);
    simplifyModule(module);
    rebuildCFG(module);
}

} // namespace backend

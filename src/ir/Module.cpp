// Module.cpp：基本块、函数、模块的构造与 .ll 文本输出。
#include "Module.h"
#include "DebugInfo.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <unordered_set>
#include <unordered_map>

namespace cminus {
namespace ir {
namespace {

// 只有 br/condbr/switch 有后继。其余指令调用 successors() 只是拿一张共享空表，
// 但大模块里这是每条指令一次函数调用 —— 实测占 verify 时间的一成。
bool mayHaveSuccessors(Opcode op) {
    return op == Opcode::Br || op == Opcode::CondBr || op == Opcode::Switch;
}

} // 结束匿名命名空间

std::string escapeString(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 2);
    for (unsigned char c : s) {
        if (c == '"' || c == '\\' || c < 0x20 || c == 0x7f) {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\%02X", c);
            out += buf;
        } else {
            out += static_cast<char>(c);
        }
    }
    return out;
}

std::string formatLocalName(const std::string& name) {
    const auto bare = [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               c == '-' || c == '$' || c == '.' || c == '_';
    };
    if (!name.empty() && bare(name.front()) &&
        std::all_of(name.begin() + 1, name.end(), [&](unsigned char c) {
            return bare(c) || (c >= '0' && c <= '9');
        })) return name;
    return '"' + escapeString(name) + '"';
}

void GlobalValue::appendTo(Sink& s) const {
    const auto name = escapeString(name_);
    s.put('@');
    s.put('"');
    s.put(name.data(), name.size());
    s.put('"');
}

// ---------------------------------------------------------------------------
// BasicBlock：插入辅助在头文件内联，删除在这里实现。
// ---------------------------------------------------------------------------

namespace {

// 从列表中摘除，返回原下标；不存在时返回 size_t(-1)。
size_t takeOut(std::vector<Instruction*>& v, Instruction* inst) {
    auto it = std::find(v.begin(), v.end(), inst);
    if (it == v.end()) return static_cast<size_t>(-1);
    const size_t pos = static_cast<size_t>(it - v.begin());
    v.erase(it);
    return pos;
}

} // 结束匿名命名空间

bool BasicBlock::detach(Instruction* inst) {
    const size_t pos = takeOut(insts_, inst);
    if (pos == static_cast<size_t>(-1)) return false;
    if (pos < allocaPrefix_) --allocaPrefix_;
    // 名字属于函数，跟着块一起归还：指令重新插入任何块（包括另一个函数）
    // 时都会拿到目标函数里的新编号。不清掉的话，跨函数搬移会与目标函数
    // 已有的 %tN 撞车（LLVM 报 multiple definition of local value）。
    if (inst) {
        inst->setNameId(0);
        inst->setParent(nullptr);
    }
    // 归还所有权：从拥有列表摘除但不销毁。
    if (ownedInsts_) {
        for (auto it = ownedInsts_->begin(); it != ownedInsts_->end(); ++it) {
            if (it->get() == inst) {
                it->release();
                ownedInsts_->erase(it);
                break;
            }
        }
    }
    return true;
}

void BasicBlock::transferTo(BasicBlock* dest, Instruction* inst) {
    if (!dest || !inst || dest == this) return;
    bool owned = false;
    if (ownedInsts_) {
        for (const auto& p : *ownedInsts_) {
            if (p.get() == inst) { owned = true; break; }
        }
    }
    if (!detach(inst)) return;
    if (owned) dest->append(inst);
    else dest->appendArena(inst);
}

void BasicBlock::moveBeforeTerminator(BasicBlock* dest, Instruction* inst) {
    if (!dest || !inst || dest == this) return;
    bool owned = false;
    if (ownedInsts_) {
        for (const auto& p : *ownedInsts_) {
            if (p.get() == inst) { owned = true; break; }
        }
    }
    if (!detach(inst)) return;
    if (owned) dest->insertBeforeTerminator(inst);
    else dest->insertBeforeTerminatorArena(inst);
}

void BasicBlock::erase(Instruction* inst) {
#ifndef NDEBUG
    // 删除仍有使用者的值是优化器的典型错误：会静默把使用者的操作数置空，
    // 之后再打印/校验才暴露。在这里直接拦住，便于定位。
    if (inst && !inst->useEmpty()) {
        std::fprintf(stderr, "c-- IR: 删除仍被使用的指令 (%s)\n", opcodeName(inst->opcode()));
        std::abort();
    }
#endif
    if (ownedInsts_) {
        for (auto it = ownedInsts_->begin(); it != ownedInsts_->end(); ++it) {
            if (it->get() == inst) {
                const size_t pos = takeOut(insts_, inst);
                if (pos != static_cast<size_t>(-1) && pos < allocaPrefix_) --allocaPrefix_;
                ownedInsts_->erase(it);   // unique_ptr 析构
                return;
            }
        }
    }
    // 不属于本块（Arena 指令）：只摘除，避免误释放。
    detach(inst);
}

void BasicBlock::eraseArena(Instruction* inst) {
    // Arena 指令的内存属于 Generator 的整块分配器，不能在这里 delete。
    // 只从块里摘除；对象由 Arena 在模块析构时统一 ~Instruction()。
    detach(inst);
}

void BasicBlock::nameIfNeeded(Instruction* inst) {
    if (!inst || inst->hasName() || !hasResultValue(*inst)) return;
    if (parent_) inst->setNameId(parent_->nextTempName());
}

// ---------------------------------------------------------------------------
// Function
// ---------------------------------------------------------------------------

BasicBlock* Function::addBlock(const std::string& label) {
    blocks_.push_back(std::unique_ptr<BasicBlock>(new BasicBlock(label, this)));
    return blocks_.back().get();
}

bool Function::removeBlock(BasicBlock* bb) {
    if (!bb || bb == entry()) return false;
    for (auto it = blocks_.begin(); it != blocks_.end(); ++it) {
        if (it->get() != bb) continue;
        blocks_.erase(it);
        return true;
    }
    return false;
}

Argument* Function::addArgument(Type* t) {
    const unsigned index = static_cast<unsigned>(args_.size());
    args_.push_back(std::unique_ptr<Argument>(new Argument(t, this, index)));
    // 形参统一叫 %a0、%a1……，避免未命名值与块的编号互相干扰。
    char buf[16];
    const char* p = renderUInt(index, buf + sizeof(buf));
    std::string name = "a";
    name.append(p, static_cast<size_t>(buf + sizeof(buf) - p));
    args_.back()->setName(name);
    return args_.back().get();
}

// ---------------------------------------------------------------------------
// Module
// ---------------------------------------------------------------------------

Module::Module(Context& ctx, DataLayout layout, const std::string& sourceFile)
    : ctx_(ctx), layout_(layout), sourceFile_(sourceFile), triple_(layout.triple()) {}

Function* Module::addFunction(Type* fnType, const std::string& name, bool isDeclaration) {
    // 函数本身作为操作数时是 opaque ptr，签名单独存。
    Type* ptr = ctx_.ptrTy(0);
    functions_.push_back(std::unique_ptr<Function>(new Function(ptr, fnType, name, isDeclaration)));
    Function* f = functions_.back().get();
    f->setParent(this);
    return f;
}

GlobalVariable* Module::addGlobal(Type* valueType, const std::string& name, bool isConstant) {
    Type* ptr = ctx_.ptrTy(0);
    globals_.push_back(std::unique_ptr<GlobalVariable>(
        new GlobalVariable(ptr, valueType, name, isConstant)));
    globals_.back()->setParent(this);
    return globals_.back().get();
}

unsigned Module::debugFileId(const std::string& path) {
    auto it = debugFileIds_.find(path);
    if (it != debugFileIds_.end()) return it->second;
    // 编号从 1 开始：0 在 Instruction::debugFile() 里表示「没有位置」。
    const unsigned id = static_cast<unsigned>(debugFiles_.size()) + 1;
    debugFiles_.push_back(path);
    debugFileIds_.emplace(path, id);
    return id;
}

void rebuildCFG(Function& fn) {
    for (BasicBlock* bb : fn.blocks()) bb->clearPredecessors();
    // 先把所有边收进来（可能重复，例如 condbr 两个目标相同），
    // 再对每个块去重。避免逐边 O(前驱数) 的线性查找。
    for (BasicBlock* bb : fn.blocks()) {
        for (Instruction* inst : bb->instructions()) {
            if (!mayHaveSuccessors(inst->opcode())) continue;
            for (BasicBlock* succ : inst->successors()) {
                if (succ) succ->addPredecessor(bb);
            }
        }
    }
    for (BasicBlock* bb : fn.blocks()) bb->finishPredecessors();
}

void rebuildCFG(Module& m) {
    for (const std::unique_ptr<Function>& fn : m.functions()) rebuildCFG(*fn);
}

namespace {

// 以 std::string 指针作键的哈希与比较：避免为了查重而拷贝字符串。
struct NameHashPtr {
    size_t operator()(const std::string* s) const { return std::hash<std::string>()(*s); }
};
struct NameEqPtr {
    bool operator()(const std::string* a, const std::string* b) const { return *a == *b; }
};

// 入边表：后继块 → 按前驱排序的 (前驱块, 边数)。
using InEdgeMap =
    std::unordered_map<const BasicBlock*, std::vector<std::pair<const BasicBlock*, size_t>>>;

// 支配 + SSA 检查。只处理多基本块函数：单块函数没有分支，
// 生成器按序发射已保证「先定义后使用」，完整校验交给 LLVM verifier。
// 不可达块里的死代码（例如 return 之后残留的语句）不参与检查。
bool verifyDominance(Function& fn, std::string& error) {
    const BlockList blocks = fn.blocks();
    const size_t B = blocks.size();
    if (B <= 1) return true;

    std::unordered_map<const BasicBlock*, size_t> blockIndex;
    blockIndex.reserve(B * 2);
    for (size_t i = 0; i < B; ++i) blockIndex[blocks[i]] = i;

    auto fail = [&error](const std::string& msg) {
        error = msg;
        return false;
    };

    // 后继表（下标化）。可达性、逆后序、支配树共用它。
    std::vector<std::vector<size_t>> succ(B);
    for (size_t i = 0; i < B; ++i) {
        for (Instruction* inst : blocks[i]->instructions()) {
            if (!mayHaveSuccessors(inst->opcode())) continue;
            for (BasicBlock* s : inst->successors()) {
                auto it = blockIndex.find(s);
                if (it == blockIndex.end()) continue;
                succ[i].push_back(it->second);
            }
        }
    }

    const size_t none = static_cast<size_t>(-1);

    // 可达性 + 逆后序：用显式栈，块数上万时递归会打穿原生栈。
    std::vector<char> reachable(B, 0);
    std::vector<size_t> rpo;
    rpo.reserve(B);
    {
        std::vector<std::pair<size_t, size_t>> work;   // (块, 已展开的后继数)
        work.emplace_back(0, 0);
        reachable[0] = 1;
        while (!work.empty()) {
            const size_t bi = work.back().first;
            const size_t next = work.back().second;
            if (next < succ[bi].size()) {
                work.back().second = next + 1;
                const size_t nx = succ[bi][next];
                if (!reachable[nx]) {
                    reachable[nx] = 1;
                    work.emplace_back(nx, 0);
                }
            } else {
                rpo.push_back(bi);          // 后序
                work.pop_back();
            }
        }
        std::reverse(rpo.begin(), rpo.end());
    }
    std::vector<size_t> rpoIndex(B, none);
    for (size_t i = 0; i < rpo.size(); ++i) rpoIndex[rpo[i]] = i;

    // 支配关系：Cooper-Harvey-Kennedy 迭代支配树。
    //
    // 早先用「每块一个 B 位位图」：查询 O(1)，但空间是 O(B²/64)。
    // 单函数 1 万块要 12.5 MB、10 万块要 1.25 GB —— 校验本不该吃内存，
    // 而 switch 密集的生成代码正好能到这个量级。
    // 现在支配树与欧拉区间都是 O(B)，查询仍是 O(1)（祖先区间判断）。
    std::vector<size_t> idom(B, none);
    idom[0] = 0;
    auto intersect = [&](size_t a, size_t b) {
        // 沿支配树往上走到相遇。逆后序编号小的在上层。
        while (a != b) {
            while (rpoIndex[a] > rpoIndex[b]) a = idom[a];
            while (rpoIndex[b] > rpoIndex[a]) b = idom[b];
        }
        return a;
    };
    {
        // 收敛轮数上限：算法本身每轮至少固定一个块，B 轮必然收敛。
        size_t rounds = 0;
        bool changed = true;
        while (changed) {
            if (++rounds > B + 2)
                return fail("支配关系计算未收敛（CFG 可能畸形）: " + fn.name());
            changed = false;
            for (size_t ri = 1; ri < rpo.size(); ++ri) {
                const size_t b = rpo[ri];
                size_t newIdom = none;
                for (BasicBlock* p : blocks[b]->predecessors()) {
                    auto it = blockIndex.find(p);
                    if (it == blockIndex.end()) return fail("基本块前驱不属于本函数");
                    const size_t pb = it->second;
                    if (!reachable[pb] || idom[pb] == none) continue;   // 还没算出来
                    newIdom = (newIdom == none) ? pb : intersect(newIdom, pb);
                }
                if (newIdom != none && idom[b] != newIdom) {
                    idom[b] = newIdom;
                    changed = true;
                }
            }
        }
    }

    // 欧拉区间：子树 = 连续区间，于是 a 支配 b 等价于「b 落在 a 的区间内」。
    std::vector<std::vector<size_t>> children(B);
    for (size_t ri = 1; ri < rpo.size(); ++ri) {
        const size_t b = rpo[ri];
        if (idom[b] != none) children[idom[b]].push_back(b);
    }
    std::vector<size_t> tin(B, 0), tout(B, 0);
    {
        size_t clock = 0;
        std::vector<std::pair<size_t, size_t>> work;
        tin[0] = clock++;
        work.emplace_back(0, 0);
        while (!work.empty()) {
            const size_t bi = work.back().first;
            const size_t next = work.back().second;
            if (next < children[bi].size()) {
                work.back().second = next + 1;
                const size_t c = children[bi][next];
                tin[c] = clock++;
                work.emplace_back(c, 0);
            } else {
                tout[bi] = clock;
                work.pop_back();
            }
        }
    }

    auto dominates = [&](size_t defBlock, size_t useBlock) {
        if (defBlock >= B || useBlock >= B) return false;
        if (!reachable[defBlock] || !reachable[useBlock]) return false;
        return tin[defBlock] <= tin[useBlock] && tout[useBlock] <= tout[defBlock];
    };

    // 定义位置：每条有结果值的指令。
    struct Def { size_t block; size_t index; };
    std::unordered_map<const Instruction*, Def> defs;
    size_t instCount = 0;
    for (size_t i = 0; i < B; ++i) instCount += blocks[i]->instructions().size();
    defs.reserve(instCount);
    for (size_t i = 0; i < B; ++i) {
        if (!reachable[i]) continue;
        const auto& insts = blocks[i]->instructions();
        for (size_t k = 0; k < insts.size(); ++k) {
            Instruction* in = insts[k];
            if (in->type() && !in->type()->isVoid() && !isTerminator(in->opcode()))
                defs[in] = Def{i, k};
        }
    }

    for (size_t i = 0; i < B; ++i) {
        if (!reachable[i]) continue;
        const auto& insts = blocks[i]->instructions();
        for (size_t k = 0; k < insts.size(); ++k) {
            Instruction* in = insts[k];
            const bool isPhi = in->opcode() == Opcode::Phi;
            for (unsigned o = 0; o < in->numOperands(); ++o) {
                Value* v = in->operand(o);
                if (!v || !v->isInstruction()) continue;   // 常量、形参不参与支配检查
                const auto* di = static_cast<const Instruction*>(v);
                auto it = defs.find(di);
                if (it == defs.end())
                    return fail("操作数来自其它函数或不可达块: " + di->print());
                const size_t db = it->second.block;
                const size_t dk = it->second.index;
                if (isPhi) {
                    if (o >= in->incomingBlocks().size()) continue;   // 形状错误另报
                    auto pit = blockIndex.find(in->incomingBlocks()[o]);
                    if (pit == blockIndex.end()) return fail("phi 前驱不属于本函数");
                    const size_t pb = pit->second;
                    if (db != pb && !dominates(db, pb))
                        return fail("phi 操作数未支配对应前驱: " + di->print());
                } else if (db == i) {
                    if (dk >= k) return fail("同一基本块内使用先于定义: " + di->print());
                } else if (!dominates(db, i)) {
                    return fail("定义未支配使用: " + di->print());
                }
            }
        }
    }
    return true;
}

} // 结束匿名命名空间

namespace {

// 单个函数的校验状态。
//
// 把「形参/标签/指令归属/入边表/单块顺序检查」这些跨步骤共用的状态收进
// 一个对象，各检查项就能各自成函数，而不用串一长串出参。
// 原来这些全在一个 400 行的 verifyModule 里，六个关注点互相穿插。
struct FunctionCheck {
    Module& m;
    Function& fn;
    Type* fnType = nullptr;
    std::string& error;

    FunctionCheck(Module& mod, Function& f, std::string& err)
        : m(mod), fn(f), error(err) {}

    bool fail(const std::string& msg) {
        error = msg;
        return false;
    }

    // --- 指令归属 ---
    // 单块函数（占绝对多数）用地址区间做快速判断：该函数所有指令都来自
    // 同一批分配，引用落在 [lo, hi] 之外就一定是外来的。多块函数才建集合。
    bool multiBlock = false;
    std::unordered_set<const Instruction*> ownedInsts;
    const Instruction* ownerLo = nullptr;
    const Instruction* ownerHi = nullptr;
    bool owns(const Instruction* inst) const {
        return multiBlock ? ownedInsts.count(inst) != 0
                          : (inst >= ownerLo && inst <= ownerHi);
    }

    // --- 入边表（phi 校验用） ---
    InEdgeMap inEdges;

    // --- 单块函数的「先定义后使用」 ---
    // 小函数用栈上的线性表，大函数用集合，所有单块函数都校验定义顺序。
    static constexpr size_t kSmallFnInsts = 256;
    bool checkOrder = false;
    bool smallFn = false;
    const Value* smallDefined[kSmallFnInsts] = {};
    size_t smallCount = 0;
    std::unordered_set<const Value*> largeDefined;

    bool checkHeader();
    bool collectEdges();
    bool collectOwnership();
    bool checkOperands(BasicBlock* bb, const Instruction* inst);
    bool checkShapeAndType(BasicBlock* bb, Instruction* inst);
    bool checkPhiEdges(BasicBlock* bb, const Instruction* inst);
    bool checkBlocks();
    bool checkNames();
    bool checkSideTables();
    bool run();
};

// 形参个数、块标签唯一性、块数非空。
bool FunctionCheck::checkHeader() {
    if (fn.blocks().empty()) return fail("函数 " + fn.name() + " 没有基本块");

    // 形参个数必须与签名一致。打印器在不等时会给缺的形参伪造一个 %a{i}
    // 的名字，产物随之变成「引用了未定义的形参」，而这条路径在 LLVM
    // verifier 之外，必须在自己的 verifier 里拦住。
    if (fnType && fn.argumentCount() != static_cast<unsigned>(fnType->params().size()))
        return fail("函数 " + fn.name() + " 的形参个数(" +
                    std::to_string(fn.argumentCount()) + ")与签名(" +
                    std::to_string(fnType->params().size()) + ")不一致");

    if (!fn.blocks()[0]->predecessors().empty())
        return fail("函数入口块不能有前驱: " + fn.name());

    std::unordered_set<std::string> localNames;
    for (unsigned i = 0; i < fn.argumentCount(); ++i) {
        const Argument* arg = fn.argument(i);
        if (fnType && (!arg->type() || arg->type()->key() != fnType->params()[i]->key()))
            return fail("函数形参类型与签名不一致: " + fn.name());
        if (!localNames.insert(arg->name().empty() ? std::to_string(i) : arg->name()).second)
            return fail("函数形参名称重复: " + fn.name());
    }
    bool mayCollideWithTemp = false;
    for (BasicBlock* bb : fn.blocks()) {
        if (!bb || !localNames.insert(bb->label()).second)
            return fail("函数包含空基本块或重复的局部名称: " + fn.name());
    }
    for (const auto& name : localNames)
        if (!name.empty() && name[0] == 't') { mayCollideWithTemp = true; break; }
    if (mayCollideWithTemp) {
        for (BasicBlock* bb : fn.blocks())
            for (Instruction* inst : bb->instructions())
                if (inst && inst->nameId() && localNames.count("t" + std::to_string(inst->nameId())))
                    return fail("指令结果与形参或块标签重名: " + fn.name());
    }
    return true;
}

// 按「边」统计入边：同一前驱可能有多条边（switch 多个 case 跳到同一块、
// condbr 两支相同）。LLVM 的 phi 是每条边一个入边，不是每个前驱块一个。
//
// 表示成「后继 → 按前驱排序的 (前驱, 边数) 列表」：先把所有边收进一个
// 扁平 vector，整体排序后做游程统计。原来是 unordered_map<后继,
// map<前驱, 计数>>，每条边一次节点分配；边数与指令数同量级时，
// 这些分配是校验阶段的主要常数开销。单块函数不可能有 phi，直接跳过。
bool FunctionCheck::collectEdges() {
    if (!multiBlock) return true;
    std::vector<std::pair<const BasicBlock*, const BasicBlock*>> edges;
    for (BasicBlock* p : fn.blocks()) {
        for (Instruction* inst : p->instructions()) {
            if (!mayHaveSuccessors(inst->opcode())) continue;
            for (BasicBlock* s : inst->successors())
                if (s) edges.emplace_back(s, p);
        }
    }
    std::sort(edges.begin(), edges.end(), [](const auto& a, const auto& b) {
        if (a.first != b.first) return a.first < b.first;
        return a.second < b.second;
    });
    for (size_t i = 0; i < edges.size();) {
        size_t j = i + 1;
        while (j < edges.size() && edges[j] == edges[i]) ++j;
        inEdges[edges[i].first].emplace_back(edges[i].second, j - i);
        i = j;
    }
    return true;
}

// 指令归属：同一指令只能出现在一个块里，引用也只能指向本函数内的指令。
// detach/插入写错时最典型的结果就是同一条指令被两个块引用或悬空引用，
// LLVM 会报「multiple definition of local value」。
bool FunctionCheck::collectOwnership() {
    if (multiBlock) {
        size_t total = 0;
        for (BasicBlock* bb : fn.blocks()) total += bb->instructions().size();
        ownedInsts.reserve(total * 2 + 16);
    }

    const size_t blockCount = fn.blocks().size();
    const size_t singleBlockInsts =
        (!multiBlock && blockCount == 1) ? fn.blocks()[0]->instructions().size() : 0;
    checkOrder = !multiBlock && blockCount == 1;
    smallFn = checkOrder && singleBlockInsts <= kSmallFnInsts;
    if (checkOrder && !smallFn) largeDefined.reserve(singleBlockInsts * 2 + 8);

    // 一趟完成归属记录与块内查重：
    //   - 多块函数：插集合，重复插入即「同一指令出现在两个块里」；
    //   - 单块函数：记地址区间（供操作数归属判断）+ 查相邻重复。
    // 以前单块函数要额外再走一遍查重，13M 指令的单函数就是多 1300 万次迭代。
    for (BasicBlock* bb : fn.blocks()) {
        if (!bb) return fail("函数 " + fn.name() + " 包含空基本块");
        const auto& insts = bb->instructions();
        for (size_t i = 0; i < insts.size(); ++i) {
            Instruction* inst = insts[i];
            if (!inst) continue;
            if (multiBlock) {
                if (!ownedInsts.insert(inst).second)
                    return fail(std::string("指令同时出现在多个基本块（或同一块内重复）: ") +
                                bb->label() + " 的 " + opcodeName(inst->opcode()));
            } else {
                // 单块函数：记下地址范围，供操作数归属判断。
                if (ownerLo == nullptr || inst < ownerLo) ownerLo = inst;
                if (ownerHi == nullptr || inst > ownerHi) ownerHi = inst;
                if (i > 0 && inst == insts[i - 1])
                    return fail(std::string("指令在同一基本块内重复: ") +
                                bb->label() + " 的 " + opcodeName(inst->opcode()));
            }
        }
    }
    return true;
}

// 操作数为空、归属错误、单块函数里先使用后定义。
bool FunctionCheck::checkOperands(BasicBlock* bb, const Instruction* inst) {
    for (unsigned j = 0; j < inst->numOperands(); ++j) {
        Value* v = inst->operand(j);
        if (!v) return fail("基本块 " + bb->label() + " 中指令操作数为空");
        if (v->isGlobalValue() && static_cast<const GlobalValue*>(v)->parent() != &m)
            return fail("操作数引用了其它模块的全局符号: " + fn.name());
        if (v->isArgument()) {
            const auto* arg = static_cast<const Argument*>(v);
            if (arg->parent() != &fn || arg->index() >= fn.argumentCount() ||
                fn.argument(arg->index()) != arg)
                return fail("操作数不是本函数登记的形参: " + fn.name());
        }
        // 指令类操作数必须属于本函数：指向被 detach 出去、或属于别的函数的
        // 指令，都是「使用了未定义的值」。
        if (v->isInstruction()) {
            const auto* dep = static_cast<const Instruction*>(v);
            if (!owns(dep))
                return fail(std::string("操作数不属于本函数的任何基本块: ") +
                            opcodeName(dep->opcode()));
        }
        // 归属确认之后再看顺序：被 detach 出去的指令既不属于本块、也不在
        // 已定义集合里，先报「不属于」更准确。
        // 单块函数：操作数必须在当前指令之前已经定义。
        // 多块函数的支配关系由 verifyDominance 负责。
        if (checkOrder && v->isInstruction()) {
            bool defined = false;
            if (smallFn) {
                for (size_t k = 0; k < smallCount; ++k)
                    if (smallDefined[k] == v) { defined = true; break; }
            } else {
                defined = largeDefined.count(v) != 0;
            }
            if (!defined)
                return fail(std::string("同一基本块内使用先于定义: ") +
                            opcodeName(static_cast<const Instruction*>(v)->opcode()) +
                            " 于 " + bb->label());
        }
    }
    return true;
}

// 每种指令的**局部**检查：操作数个数、操作数类型、结果类型、跳转目标归属。
//
// 边界约定（读代码时按这三条判断该看哪个函数）：
//   - 本函数：只看这一条指令自己的字段，不看它和其它指令/块的关系。
//   - checkPhiEdges：phi 与「实际控制流边」的对应关系（跨块）。
//   - checkBlocks：块级形状（块非空、phi 集中在块首、终结指令恰好一条且在尾）。
//   - checkOperands：操作数为空、操作数归属、单块函数的先定义后使用。
bool validAlignment(unsigned align) {
    return !align || (align & (align - 1)) == 0;
}

bool FunctionCheck::checkShapeAndType(BasicBlock* bb, Instruction* inst) {
    const Opcode op = inst->opcode();
    if (!validAlignment(inst->align())) return fail("指令对齐值必须为二的幂");

    switch (op) {
        case Opcode::Br:
            if (inst->numOperands() != 0 || inst->successors().size() != 1)
                return fail("br 的操作数或后继数量不正确");
            break;
        case Opcode::CondBr:
            if (inst->numOperands() != 1 || inst->successors().size() != 2)
                return fail("condbr 的操作数或后继数量不正确");
            if (!inst->operand(0)->type()->isInt() || inst->operand(0)->type()->bits() != 1)
                return fail("condbr 的条件必须是 i1");
            break;
        case Opcode::Switch:
            if (inst->numOperands() != 1)
                return fail("switch 缺少判定值");
            if (!inst->operand(0)->type()->isInt())
                return fail("switch 判定值必须是整数");
            if (inst->successors().size() != inst->caseValues().size() + 1)
                return fail("switch 的 case/default 后继数量不正确");
            {
                // 先拷一份再排序比较。case 个数通常个位到几十，
                // 一趟排序比逐个插入 std::set（每次一个节点分配）便宜得多。
                std::vector<uint64_t> cases;
                cases.reserve(inst->caseValues().size());
                const unsigned bits = inst->operand(0)->type()->bits();
                const uint64_t mask = bits < 64 ? (uint64_t{1} << bits) - 1 : ~uint64_t{0};
                for (int64_t v : inst->caseValues()) cases.push_back(static_cast<uint64_t>(v) & mask);
                std::sort(cases.begin(), cases.end());
                for (size_t k = 1; k < cases.size(); ++k)
                    if (cases[k] == cases[k - 1])
                        return fail("switch 包含重复 case 常量");
            }
            break;
        case Opcode::Ret:
            if (inst->numOperands() > 1)
                return fail("ret 操作数数量不正确");
            if (fnType && inst->numOperands() == 0 && !fnType->returnType()->isVoid())
                return fail("非 void 函数 ret 缺少返回值");
            if (fnType && inst->numOperands() == 1 &&
                inst->operand(0)->type()->key() != fnType->returnType()->key())
                return fail("ret 返回值类型与函数类型不匹配");
            break;
        case Opcode::Alloca:
            if (inst->numOperands() != 0 || !inst->sourceElementType())
                return fail("alloca 缺少源元素类型或操作数形状不正确");
            // 元素个数必须是正整数：负数在 LLVM 里是 UB（按无符号解释会
            // 分配天文数字），0 则分配零字节、随后任何访问都是越界写。
            // 两者都必须在生成阶段拦住。构造函数的默认值是 1（见
            // Instruction::imm() 的说明），所以这里只兜住手写错的情况。
            if (inst->imm() <= 0)
                return fail("alloca 的元素数量必须为正: " + std::to_string(inst->imm()) +
                            " 于 " + bb->label());
            break;
        case Opcode::Phi:
            if (inst->numOperands() == 0)
                return fail("phi 至少需要一个入边");
            if (inst->incomingBlocks().size() != inst->numOperands())
                return fail("phi 入边数量与操作数数量不匹配");
            for (unsigned k = 0; k < inst->numOperands(); ++k) {
                if (!inst->operand(k)->type() ||
                    inst->operand(k)->type()->key() != inst->type()->key())
                    return fail("phi 操作数类型与结果类型不匹配");
            }
            break;
        case Opcode::Call:
            if (inst->numOperands() < 1)
                return fail("call 缺少被调用者");
            break;
        case Opcode::GetElementPtr:
            if (inst->numOperands() < 1 || !inst->sourceElementType())
                return fail("GEP 缺少基址或源元素类型");
            if (!inst->operand(0)->type()->isPtr())
                return fail("GEP 基址必须是指针");
            {
                Type* element = inst->sourceElementType();
                for (unsigned k = 1; k < inst->numOperands(); ++k) {
                    Value* index = inst->operand(k);
                    if (!index->type()->isInt()) return fail("GEP 索引必须是整数");
                    if (k == 1) continue;
                    if (element->isArray()) {
                        element = element->element();
                    } else if (element->isStruct() || element->kind() == TypeKind::Var) {
                        const auto* field = dynamic_cast<const ConstantInt*>(index);
                        const bool isVar = element->kind() == TypeKind::Var;
                        const size_t size = isVar ? 2 : element->fields().size();
                        if (!field || index->type()->bits() != 32 || field->value() >= size)
                            return fail("GEP 结构体字段索引无效");
                        element = isVar ? m.context().intTy(64) : element->fields()[field->value()];
                    } else {
                        return fail("GEP 无法继续索引标量类型");
                    }
                }
            }
            break;
        case Opcode::Load:
            if (inst->numOperands() != 1)
                return fail("load 操作数数量不正确");
            if (!inst->operand(0)->type()->isPtr())
                return fail("load 基址必须是指针");
            break;
        case Opcode::Store:
            if (inst->numOperands() != 2)
                return fail("store 操作数数量不正确");
            if (!inst->operand(1)->type()->isPtr())
                return fail("store 地址必须是指针");
            break;
        case Opcode::ICmp:
        case Opcode::FCmp:
            if (inst->numOperands() != 2)
                return fail("比较指令操作数数量不正确");
            break;
        default:
            if (!isVariadic(op)) {
                unsigned fixed = fixedOperandCount(op);
                if (fixed && inst->numOperands() != fixed)
                    return fail("定长指令操作数数量不正确");
            }
            break;
    }

    if (isBinaryOp(op) && inst->numOperands() == 2) {
        Type* lhs = inst->operand(0)->type();
        Type* rhs = inst->operand(1)->type();
        if (!lhs || !rhs || lhs->key() != rhs->key())
            return fail("二元运算操作数类型不匹配: " + (lhs ? lhs->key() : "?") + " vs " + (rhs ? rhs->key() : "?"));
        const bool floating = op >= Opcode::FAdd && op <= Opcode::FDiv;
        if (floating ? !lhs->isFloat() : !lhs->isIntOrIntVector())
            return fail("二元运算的操作码与操作数类型不匹配");
        if (!floating && lhs->isVector() &&
            op != Opcode::Add && op != Opcode::Sub &&
            op != Opcode::And && op != Opcode::Or && op != Opcode::Xor)
            return fail("向量二元运算目前只支持 add/sub/and/or/xor");
        if (inst->type() && lhs->key() != inst->type()->key())
            return fail("二元运算结果类型不匹配");
    }

    if ((op == Opcode::Trunc || op == Opcode::ZExt || op == Opcode::SExt) &&
        inst->numOperands() == 1) {
        const Type* from = inst->operand(0)->type();
        const Type* to = inst->type();
        if (!from || !to || !from->isInt() || !to->isInt() ||
            (op == Opcode::Trunc ? from->bits() <= to->bits() : from->bits() >= to->bits()))
            return fail("整数截断或扩展的位宽方向不正确");
    }

    if (op == Opcode::ICmp && inst->numOperands() == 2) {
        const Type* lt = inst->operand(0)->type();
        const Type* rt = inst->operand(1)->type();
        // LLVM 允许 icmp 比较整数或指针，两者都必须与对方同型。
        if (!(lt->isInt() || lt->isPtr()) || lt->key() != rt->key())
            return fail("icmp 操作数类型不匹配: " + lt->key() + " vs " + rt->key());
        if (!inst->type()->isInt() || inst->type()->bits() != 1)
            return fail("icmp 结果必须是 i1");
    }

    if (op == Opcode::FCmp && inst->numOperands() == 2) {
        if (!inst->operand(0)->type()->isFloat() ||
            inst->operand(0)->type()->key() != inst->operand(1)->type()->key())
            return fail("fcmp 操作数类型不匹配: " + inst->operand(0)->type()->key() + " vs " + inst->operand(1)->type()->key());
        if (!inst->type()->isInt() || inst->type()->bits() != 1)
            return fail("fcmp 结果必须是 i1");
    }

    if (op == Opcode::Select && inst->numOperands() == 3) {
        if (!inst->operand(0)->type()->isInt() || inst->operand(0)->type()->bits() != 1)
            return fail("select 条件必须是 i1");
        if (inst->operand(1)->type()->key() != inst->operand(2)->type()->key())
            return fail("select 两个候选值类型不匹配");
        if (!inst->type() || inst->type()->key() != inst->operand(1)->type()->key())
            return fail("select 结果类型与候选值不匹配");
    }

    if (op == Opcode::ExtractElement && inst->numOperands() == 2) {
        Type* vec = inst->operand(0)->type();
        Type* idx = inst->operand(1)->type();
        if (!vec || !vec->isVector() || !inst->type() ||
            inst->type()->key() != vec->element()->key())
            return fail("extractelement 的向量或结果类型不正确");
        if (!idx || !idx->isInt())
            return fail("extractelement 下标必须是整数");
    }

    if (op == Opcode::InsertElement && inst->numOperands() == 3) {
        Type* vec = inst->operand(0)->type();
        Type* elt = inst->operand(1)->type();
        Type* idx = inst->operand(2)->type();
        if (!vec || !vec->isVector() || !inst->type() || inst->type()->key() != vec->key())
            return fail("insertelement 的向量类型不正确");
        if (!elt || elt->key() != vec->element()->key())
            return fail("insertelement 的元素类型不正确");
        if (!idx || !idx->isInt())
            return fail("insertelement 下标必须是整数");
    }

    if (op == Opcode::ShuffleVector && inst->numOperands() == 3) {
        Type* a = inst->operand(0)->type();
        Type* b = inst->operand(1)->type();
        Type* mask = inst->operand(2)->type();
        if (!a || !a->isVector() || !b || b->key() != a->key() ||
            !inst->type() || inst->type()->key() != a->key())
            return fail("shufflevector 的向量类型不正确");
        if (!mask || !mask->isVector() || !mask->element()->isInt() ||
            mask->element()->bits() != 32 || mask->count() != a->count())
            return fail("shufflevector 的掩码类型不正确");
    }

    if (op == Opcode::Call && inst->numOperands() >= 1) {
        Value* target = inst->operand(0);
        if (!target)
            return fail("call 的被调用者为空");
        if (!target->type() || !target->type()->isPtr())
            return fail("call 的被调用者必须是指针（直接调用取 @函数，间接调用取自函数指针）");
        if (target->isFunction()) {
            // 直接调用：签名在 Function 里，逐项比对。
            const auto* callee = static_cast<const Function*>(target);
            if (Type* calleeType = m.fnTypeOf(callee)) {
                const auto& params = calleeType->params();
                if (params.size() != inst->numOperands() - 1)
                    return fail("call 参数数量与函数类型不匹配");
                if (calleeType->returnType()->key() != inst->type()->key())
                    return fail("call 返回类型与函数类型不匹配");
                for (size_t k = 0; k < params.size(); ++k) {
                    const std::string& want = params[k]->key();
                    if (!inst->operand(k + 1)->type())
                        return fail("call 的实参类型未知");
                    const std::string& got = inst->operand(k + 1)->type()->key();
                    if (want != got)
                        return fail("call 参数类型与函数类型不匹配: " + callee->name() +
                                    " 第 " + std::to_string(k) + " 个参数 期望 " + want +
                                    " 实际 " + got + "（函数 " + fn.name() +
                                    " 块 " + bb->label() + "）");
                }
            }
        } else {
            // 间接调用（函数指针）。opaque pointer 不携带签名，这里只能查
            // 与签名无关的约束：
            //   - 被调用者必须是指针（上面已查）；
            //   - 每个实参都必须有类型（类型未知说明值本身有问题）；
            //   - 结果类型不能是函数类型或数组。
            // 参数个数/参数类型/返回类型需要函数签名才能校验 —— 那需要给
            // Call 显式记录被调用者的函数类型（与 alloca 的 srcElem_ 同理）。
            // 这是已知缺口，见 document/impl/ir.md 的校验表。
            for (unsigned k = 1; k < inst->numOperands(); ++k) {
                if (!inst->operand(k) || !inst->operand(k)->type())
                    return fail("间接调用的实参类型未知");
            }
            if (!inst->type() || inst->type()->isFunction() || inst->type()->isArray())
                return fail("间接调用的结果类型不合法");
        }
    }

    if (mayHaveSuccessors(op)) {
        for (BasicBlock* succ : inst->successors()) {
            if (!succ) return fail("终结指令包含空后继");
            // 跨函数跳转在 LLVM IR 里不成立，必须在生成阶段就拦住。
            if (succ->parent() != &fn)
                return fail("跳转目标不属于当前函数: " + succ->label());
        }
    }
    return true;
}

// phi 的入边必须与「实际的控制流边」一一对应。
bool FunctionCheck::checkPhiEdges(BasicBlock* bb, const Instruction* inst) {
    // 入边按前驱排序后线性扫描，不再每条 phi 建两张 std::map
    // （每次节点分配 + O(log n) 比较）。phi 密集的 IR 上这是
    // 校验阶段最容易被放大的常数开销。
    const auto nIn = inst->incomingBlocks().size();
    std::vector<std::pair<const BasicBlock*, Value*>> entries;
    entries.reserve(nIn);
    for (unsigned k = 0; k < nIn; ++k) {
        BasicBlock* pred = inst->incomingBlocks()[k];
        if (!pred) return fail("phi 包含空前驱块");
        entries.emplace_back(pred, inst->operand(k));
    }
    std::sort(entries.begin(), entries.end(),
              [](const auto& x, const auto& y) { return x.first < y.first; });
    // 同一前驱的多条入边值必须相同。
    for (size_t k = 1; k < entries.size(); ++k) {
        if (entries[k].first == entries[k - 1].first &&
            entries[k].second != entries[k - 1].second)
            return fail("phi 同一前驱的多个入边值不同: " + entries[k].first->label());
    }
    const auto it = inEdges.find(bb);
    if (it == inEdges.end())
        return fail("phi 位于没有前驱的基本块: " + bb->label());
    // 逐前驱比对「phi 已有入边数」与「该前驱的边数」。
    size_t distinct = 0;
    for (size_t k = 0; k < entries.size();) {
        size_t j = k + 1;
        while (j < entries.size() && entries[j].first == entries[k].first) ++j;
        const auto& preds = it->second;
        const auto e = std::lower_bound(
            preds.begin(), preds.end(), entries[k].first,
            [](const auto& kv, const BasicBlock* key) { return kv.first < key; });
        if (e == preds.end() || e->first != entries[k].first)
            return fail("phi 入边不属于当前基本块的边");
        if (e->second != j - k)
            return fail("phi 入边数量与基本块入边数量不匹配: " + bb->label());
        ++distinct;
        k = j;
    }
    if (distinct != it->second.size())
        return fail("phi 缺少某个前驱的入边: " + bb->label());
    return true;
}

// 逐块、逐指令走一遍：块形状、phi 位置、终结指令、操作数、指令语义。
bool FunctionCheck::checkBlocks() {
    for (BasicBlock* bb : fn.blocks()) {
        if (bb->instructions().empty())
            return fail("基本块 " + bb->label() + " 没有终结指令");

        unsigned terminators = 0;
        bool sawNonPhi = false;
        for (size_t i = 0; i < bb->instructions().size(); ++i) {
            Instruction* inst = bb->instructions()[i];
            if (!inst) return fail("基本块 " + bb->label() + " 包含空指令");

            const Opcode op = inst->opcode();
            // phi 必须集中在块首，中间不能夹杂其它指令（LLVM 硬性要求）。
            if (op != Opcode::Phi) sawNonPhi = true;
            else if (sawNonPhi)
                return fail("基本块 " + bb->label() + " 的 phi 不在块首");
            if (isTerminator(op)) {
                ++terminators;
                if (i + 1 != bb->instructions().size())
                    return fail("基本块 " + bb->label() + " 的终结指令后还有指令");
            }

            if (!checkOperands(bb, inst)) return false;
            if (!checkShapeAndType(bb, inst)) return false;
            if (op == Opcode::Phi && !checkPhiEdges(bb, inst)) return false;

            // 本条指令的结果从下一条起可用。
            if (checkOrder && inst->type() && !inst->type()->isVoid()) {
                if (smallFn) {
                    if (smallCount < kSmallFnInsts) smallDefined[smallCount++] = inst;
                } else {
                    largeDefined.insert(inst);
                }
            }
        }

        if (terminators != 1)
            return fail("基本块 " + bb->label() + " 的终结指令数量不是 1");
    }
    return true;
}

// 结果名 %tN 的唯一性。
//
// 编号由 BasicBlock::nameIfNeeded 在入块时从 Function 的计数器递增分配，
// 正常情况下天然唯一。两个口子会破坏它：
//   1. 指令被 detach 后插进另一个函数（旧编号沿用到新函数）；
//   2. 调用方手工 setNameId 写了重复值。
// 两者都会产出 LLVM 拒绝的 IR（multiple definition of local value），
// 而这类错误在 verifier 之外无法兜底，所以在这里查。
//
// 用位图而不是 set：编号范围是 [1, tempCounter_]，且实际编号数不超过指令数，
// 位图是 O(编号数/8) 字节、每指令一次位测试，比哈希插入便宜得多。
// 编号空间异常大（几乎是病态输入）时退化为只查「不超过函数计数器」，
// 保留 O(1) 上界检查而不为它分配巨量内存。
bool FunctionCheck::checkNames() {
    constexpr unsigned kMaxNameBitmap = 16u << 20;   // 2 MiB 位图
    const unsigned limit = fn.tempNameCount();

    if (limit == 0) {
        // 计数器为 0 说明没有任何指令拿过编号；此时若有指令带名字就是外来户。
        for (BasicBlock* bb : fn.blocks()) {
            for (Instruction* inst : bb->instructions()) {
                if (inst && inst->nameId() != 0)
                    return fail("指令的结果名不属于本函数: %t" +
                                std::to_string(inst->nameId()) + " 于 " + bb->label());
            }
        }
        return true;
    }

    if (limit > kMaxNameBitmap) {
        for (BasicBlock* bb : fn.blocks()) {
            for (Instruction* inst : bb->instructions()) {
                if (inst && inst->nameId() > limit)
                    return fail("指令的结果名超出本函数编号范围: %t" +
                                std::to_string(inst->nameId()) + " 于 " + bb->label());
            }
        }
        return true;
    }

    // 绝大多数函数只有几十条指令，位图不超过 4 个 uint64。
    // 用栈上定长数组避开每函数一次 vector 分配：300k 小函数的场景里
    // 那是 300k 次小分配（实测 build 阶段 +2.2%）。
    constexpr unsigned kStackWords = 4;                    // 256 个编号
    constexpr unsigned kStackLimit = kStackWords * 64;
    uint64_t stackBits[kStackWords] = {};
    std::vector<uint64_t> heapBits;
    uint64_t* bits = stackBits;
    if (limit >= kStackLimit) {
        heapBits.assign((limit + 63) / 64 + 1, 0);
        bits = heapBits.data();
    }

    for (BasicBlock* bb : fn.blocks()) {
        for (Instruction* inst : bb->instructions()) {
            if (!inst) continue;
            const unsigned id = inst->nameId();
            if (id == 0) continue;
            if (id > limit)
                return fail("指令的结果名超出本函数编号范围: %t" + std::to_string(id) +
                            " 于 " + bb->label());
            uint64_t& word = bits[id >> 6];
            const uint64_t bit = 1ull << (id & 63);
            if (word & bit)
                return fail("重复的结果名 %t" + std::to_string(id) + " 于 " + bb->label());
            word |= bit;
        }
    }
    return true;
}

// 指令绑定的 side table 必须是本函数的。
//
// side 表存放后继/switch case/phi 入边，由 Function 持有，指令只存下标。
// 指令从一个函数搬进另一个函数时，detach() 只摘块、不解除这个绑定，
// 于是 successors() 会继续读旧函数的表 —— 读到的可能是别的指令的后继，
// 也可能在旧函数先析构时变成悬垂。
bool FunctionCheck::checkSideTables() {
    std::vector<Instruction::SideInfo>* own = &fn.sideTable();
    for (BasicBlock* bb : fn.blocks()) {
        for (Instruction* inst : bb->instructions()) {
            if (!inst) continue;
            // 只查「绑定到某张函数表」的指令。手写 IR 的指令自持 SideInfo
            // （sideTable() 为空），本来就不属于任何函数，是合法的。
            const std::vector<Instruction::SideInfo>* bound = inst->sideTable();
            if (bound && bound != own)
                return fail(std::string("指令的后继/分支数据绑定在别的函数上: ") +
                            opcodeName(inst->opcode()) + " 于 " + bb->label());
        }
    }
    return true;
}

bool FunctionCheck::run() {
    multiBlock = fn.blocks().size() > 1;
    fnType = m.fnTypeOf(&fn);
    if (!checkHeader()) return false;
    if (!collectEdges()) return false;
    if (!collectOwnership()) return false;
    if (!checkBlocks()) return false;
    if (!checkNames()) return false;
    if (!checkSideTables()) return false;
    // 支配与 SSA 关系是跨块性质，单独一份实现。
    return verifyDominance(fn, error);
}

// 同一模块里一个符号最多只能有一条定义。重复的 declare 与
// declare + define 并存都是合法的，只有两条 define 会被 LLVM 拒绝。
// 键用 const std::string*：函数名已经存在 Function 里，不再拷贝。
bool checkUniqueDefinitions(Module& m, std::string& error) {
    std::unordered_set<const std::string*, NameHashPtr, NameEqPtr> definedNames;
    definedNames.reserve(m.functions().size() * 2 + 16);
    for (const std::unique_ptr<Function>& fn : m.functions()) {
        if (fn->isDeclaration()) continue;
        if (!definedNames.insert(&fn->name()).second) {
            error = "重复定义的函数: " + fn->name();
            return false;
        }
    }
    return true;
}

} // 结束匿名命名空间

bool verifyModule(Module& m, std::string& error) {
    rebuildCFG(m);
    if (!checkUniqueDefinitions(m, error)) return false;
    for (const auto& global : m.globals()) {
        if (!validAlignment(global->align())) {
            error = "全局变量对齐值必须为二的幂: " + global->name();
            return false;
        }
        if (const auto* init = global->initializer()) {
            if (!init->type() || init->type()->key() != global->valueType()->key()) {
                error = "全局变量初始值类型不匹配: " + global->name();
                return false;
            }
        }
    }
    for (const std::unique_ptr<Function>& fn : m.functions()) {
        if (fn->isDeclaration()) continue;
        FunctionCheck check(m, *fn, error);
        if (!check.run()) return false;
    }
    return true;
}

namespace {

// 纯追加写入器：整条打印路径不再经过 ostream 的格式化器与 sentry
// （每条指令一次 sentry 在大模块上是可观开销）。
// 输出到磁盘时按 1 MB 分段 flush，避免把整份文本驻留内存。
class Writer : public Sink {
public:
    static const size_t kFlushBytes = 1u << 20;

    // 字符串目标：直接写进调用方的字符串，全程不产生第二份副本。
    explicit Writer(std::string& out) : out_(&out) {}
    // 流目标：内部 1 MB 分段缓冲，边生成边落盘，避免整份文本驻留。
    explicit Writer(std::ostream& os) : os_(&os) { buf_.reserve(kFlushBytes + (1u << 16)); }

    ~Writer() override { flushAll(); }

    // Sink 接口。调试元数据整段走这里，必须经过同样的分段 flush，
    // 否则它会绕过 1 MB 上限、把近 1 GB 的元数据全留在内存里。
    void put(const char* p, size_t n) override {
        buf().append(p, n);
        maybeFlush();
    }

    // 字面量用模板按编译期长度追加，省掉每次 strlen —— 与 Buf 的接口保持一致。
    template <size_t N>
    Writer& operator<<(const char (&v)[N]) { put(v, N - 1); return *this; }
    Writer& operator<<(const char* v) { put(v, std::strlen(v)); return *this; }
    Writer& operator<<(const std::string& v) { put(v.data(), v.size()); return *this; }
    Writer& operator<<(char v) { put(&v, 1); return *this; }
    Writer& operator<<(unsigned v) { appendUInt(buf(), v); return *this; }
    Writer& operator<<(size_t v) { appendUInt(buf(), v); return *this; }

    // 指令打印直接复用这份缓冲，避免每条指令一次临时字符串。
    std::string& buf() { return out_ ? *out_ : buf_; }

    void flushAll() {
        if (os_ && !buf_.empty()) {
            os_->write(buf_.data(), static_cast<std::streamsize>(buf_.size()));
            buf_.clear();
        }
    }

private:
    void maybeFlush() {
        if (os_ && buf_.size() >= kFlushBytes) flushAll();
    }

    std::string buf_;
    std::string* out_ = nullptr;
    std::ostream* os_ = nullptr;
};

// noundef 只适用于一等标量（整数/浮点/指针）。给 void 或聚合类型加会
// 被 LLVM 判为 "Attribute 'noundef' applied to incompatible type"。
const char* noundefPrefix(const Type* t) {
    if (!t) return "";
    if (t->isInt() || t->isFloat() || t->isPtr()) return "noundef ";
    return "";
}

// 文件头注释与 target 三件套。
void appendHeader(Module& m, Writer& w) {
    w << "; generated by c-- (LLVM-compatible IR)\n";
    // 分片输出而不是拼成一整个临时字符串：`a + b + c` 会为每处拼接
    // 各产生一次 std::string 分配，而 Writer 本身就是 Sink，可以逐段写。
    w << "source_filename = \"";
    w << escapeString(m.sourceFile());
    w << "\"\n";
    w << "target datalayout = \"";
    w << m.layout().string();
    w << "\"\n";
    w << "target triple = \"";
    w << m.triple();
    w << "\"\n";
    w << "\n";
}

// 具名类型：只打印有 body 的结构体。类型唯一化保证同名只出现一次。
void appendNamedTypes(Module& m, Writer& w) {
    for (Type* t : m.context().namedTypes()) {
        w << t->toString();
        if (t->isOpaqueStruct()) {
            w << " = type opaque\n";
        } else {
            w << " = type ";
            w << t->structBody();
            w << "\n";
        }
    }
    if (!m.context().namedTypes().empty()) w << "\n";
}

void appendGlobals(Module& m, Writer& w) {
    for (const std::unique_ptr<GlobalVariable>& g : m.globals()) {
        std::string& b = w.buf();
        b += '@';
        b += '"';
        b += escapeString(g->name());
        b += "\" = ";
        b += g->isReadOnlyGlobal() ? "constant " : "global ";
        b += g->valueType()->toString();
        b += ' ';
        if (g->initializer()) g->initializer()->appendTo(b);
        else b += "zeroinitializer";
        if (g->align()) {
            b += ", align ";
            appendUInt(b, g->align());
        }
        b += '\n';
    }
    if (!m.globals().empty()) w << "\n";
}

// 一个函数的 define/declare 行与函数体。
// definedIndex 只在带调试信息时用到，由调用方维护并回传。
void appendFunction(Module& m, Writer& w, const std::unique_ptr<Function>& f,
                    DebugInfo& dbg, size_t& definedIndex) {
    Type* fnType = m.fnTypeOf(f.get());
    if (!fnType) return;

    const bool emitSubprogram = dbg.enabled() && !f->isDeclaration();
    const unsigned scopeId = emitSubprogram ? dbg.subprogramId(definedIndex) : 0;

    std::string& b = w.buf();
    // 符号名一律加引号：C-- 的模块分隔符 $ 与重载签名的 ( ) , 都在
    // LLVM 的普通标识符字符集之外，不加引号会产出非法 IR。
    b += f->isDeclaration() ? "declare " : "define ";
    // noundef 只对一等标量类型合法：void 返回值加它会直接被 LLVM 拒绝。
    b += noundefPrefix(fnType->returnType());
    b += fnType->returnType()->toString();
    b += " @\"";
    b += escapeString(f->name());
    b += "\"(";
    const std::vector<Type*>& params = fnType->params();
    for (size_t i = 0; i < params.size(); ++i) {
        if (i) b += ", ";
        // 名字要和 Argument::print() 一致，否则指令里引用的是未定义值。
        b += params[i]->toString();
        const char* pfx = noundefPrefix(params[i]);
        if (*pfx) { b += ' '; b += pfx; }

        if (i < f->argumentCount()) f->argument(i)->appendTo(b);
        else { b += "%a"; appendUInt(b, i); }
    }
    b += ") #0";

    if (emitSubprogram) {
        b.append(" !dbg !", 7);
        appendUInt(b, scopeId);
        ++definedIndex;
    } else if (!f->isDeclaration()) {
        ++definedIndex;
    }

    if (f->isDeclaration()) {
        b += "\n\n";
        return;
    }

    b += " {\n";
    for (BasicBlock* bb : f->blocks()) {
        b += bb->formattedLabel();
        b += ":\n";
        for (Instruction* inst : bb->instructions()) {
            const bool hasResult = hasResultValue(*inst);
            // 显式给长度：b += "字面量" 每次都调 strlen，内层循环
            // 里这是两百万次以上的调用。
            b.append("  ", 2);
            if (hasResult) {
                // 直接写进 Writer（它本身就是 Sink），省掉
                // appendTo(std::string&) 里每指令一次的 StringSink 临时对象。
                inst->appendTo(w);
                b.append(" = ", 3);
            }
            inst->appendInstructionText(b);
            if (emitSubprogram && inst->hasDebugLoc()) {
                const unsigned locId = dbg.location(inst->debugLine(), inst->debugCol(), scopeId);
                b.append(", !dbg !", 8);
                appendUInt(b, locId);
            }
            b += '\n';
            // 上面的追加都没有经过 Writer::operator<<，不会触发分段 flush。
            // 不在这里补一次，整个函数体（大模块上超过 1 GB）都会驻留内存，
            // 外加一路翻倍扩容的 memmove。b 引用的是缓冲对象，flush 里的
            // clear() 不会让它失效。
            if (b.size() >= Writer::kFlushBytes) w.flushAll();
        }
    }
    b += "}\n\n";
}

void appendModule(Module& m, Writer& w) {
    if (m.verifyOnPrint()) {
        std::string verifyError;
        if (!verifyModule(m, verifyError))
            throw std::invalid_argument("无效 IR 模块: " + verifyError);
    }

    DebugInfo dbg(m);
    appendHeader(m, w);
    appendNamedTypes(m, w);
    appendGlobals(m, w);

    size_t definedIndex = 0;
    for (const std::unique_ptr<Function>& f : m.functions())
        appendFunction(m, w, f, dbg, definedIndex);

    // 属性组 #0：函数定义与调用点共用。
    // 只声明 nounwind：C-- 的异常通过运行时 pending 值表达，不走 LLVM unwinding。
    // 不加 willreturn —— 语言允许无限循环的函数，声称一定会返回是不成立的。
    if (!m.functions().empty()) {
        w << "\n";
        w << "attributes #0 = { nounwind }\n";
    }

    if (dbg.enabled()) {
        w << "\n";
        dbg.appendTo(m, w);
    }
}

} // 结束匿名命名空间

void printModule(Module& m, std::ostream& os) {
    Writer w(os);
    appendModule(m, w);
}

std::string printModule(Module& m) {
    // 预留输出缓冲：.ll 每条指令大约 40~80 字节，按 64 估算可以把
    // 大模块的多次扩容与整块 memmove 全部省掉。
    size_t instCount = 0;
    for (const auto& f : m.functions()) {
        for (BasicBlock* bb : f->blocks()) instCount += bb->instructions().size();
    }
    // 文本大小 ≈ 指令数 × 120 + 函数数 × 320：
    // 前者是指令文本与 !dbg 引用，后者是函数头与 DISubprogram。
    // 函数体很短时第二项占大头，只按指令数估会低估一半以上，
    // 触发翻倍扩容并整块 memmove（实测是打印阶段最大的单笔开销）。
    // 预留偏大只占虚拟内存，被写入的页才会占用物理内存。
    std::string out;
    out.reserve(instCount * 120 + m.functions().size() * 320 + 4096);
    Writer w(out);
    appendModule(m, w);
    return out;
}

} // 结束命名空间 ir
} // 结束命名空间 cminus

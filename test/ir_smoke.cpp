// ir_smoke.cpp：src/ir 的最小集成测试。
//
// 手工构造几段 IR，打印成 .ll，再由外部脚本交给 clang/llvm-as 验证。
// 覆盖：函数与形参、算术（含 nsw）、控制流（br + phi）、switch、
// 聚合类型（string / var）、GEP、函数调用、浮点常量、全局变量、具名结构体。
#include "../src/ir/Module.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace cminus::ir;

namespace {

// int add(int a, int b) { return a + b; }
void buildAdd(Context& ctx, Module& mod) {
    Type* i32 = ctx.intTy(32);
    Type* fnTy = ctx.fnTy(i32, {i32, i32});
    Function* fn = mod.addFunction(fnTy, "add");
    Argument* a = fn->addArgument(i32);
    Argument* b = fn->addArgument(i32);

    BasicBlock* entry = fn->addBlock("entry");
    Instruction* add = new Instruction(Opcode::Add, i32, 2);
    add->setOperand(0, a);
    add->setOperand(1, b);
    add->flags().nsw = true;      // 有符号溢出是未定义行为
    entry->append(add);

    Instruction* ret = new Instruction(Opcode::Ret, ctx.voidTy(), 1);
    ret->setOperand(0, add);
    entry->append(ret);
}

// int max(int a, int b) { return a > b ? a : b; }  —— br + phi
void buildMax(Context& ctx, Module& mod) {
    Type* i32 = ctx.intTy(32);
    Type* fnTy = ctx.fnTy(i32, {i32, i32});
    Function* fn = mod.addFunction(fnTy, "max");
    Argument* a = fn->addArgument(i32);
    Argument* b = fn->addArgument(i32);

    BasicBlock* entry = fn->addBlock("entry");
    BasicBlock* thenBb = fn->addBlock("then");
    BasicBlock* elseBb = fn->addBlock("else");
    BasicBlock* join = fn->addBlock("join");

    Instruction* cmp = new Instruction(Opcode::ICmp, ctx.intTy(1), 2);
    cmp->setOperand(0, a);
    cmp->setOperand(1, b);
    cmp->setIpred(IPred::SGT);
    entry->append(cmp);

    Instruction* br = new Instruction(Opcode::CondBr, ctx.voidTy(), 1);
    br->setOperand(0, cmp);
    br->addSuccessor(thenBb);
    br->addSuccessor(elseBb);
    entry->append(br);

    Instruction* br1 = new Instruction(Opcode::Br, ctx.voidTy(), 0);
    br1->addSuccessor(join);
    thenBb->append(br1);

    Instruction* br2 = new Instruction(Opcode::Br, ctx.voidTy(), 0);
    br2->addSuccessor(join);
    elseBb->append(br2);

    Instruction* phi = new Instruction(Opcode::Phi, i32, 2);
    phi->setOperand(0, a);
    phi->setOperand(1, b);
    phi->addIncoming(thenBb);
    phi->addIncoming(elseBb);
    join->append(phi);

    Instruction* ret = new Instruction(Opcode::Ret, ctx.voidTy(), 1);
    ret->setOperand(0, phi);
    join->append(ret);
}

// int sw(int x)  —— switch，含 default
void buildSwitch(Context& ctx, Module& mod) {
    Type* i32 = ctx.intTy(32);
    Type* fnTy = ctx.fnTy(i32, {i32});
    Function* fn = mod.addFunction(fnTy, "sw");
    Argument* x = fn->addArgument(i32);

    BasicBlock* entry = fn->addBlock("entry");
    BasicBlock* zero = fn->addBlock("zero");
    BasicBlock* one = fn->addBlock("one");
    BasicBlock* def = fn->addBlock("default");

    Instruction* sw = new Instruction(Opcode::Switch, ctx.voidTy(), 1);
    sw->setOperand(0, x);
    sw->addSuccessor(zero);
    sw->addSuccessor(one);
    sw->addSuccessor(def);
    sw->addCase(0);
    sw->addCase(1);
    entry->append(sw);

    auto retConst = [&](BasicBlock* bb, int64_t v) {
        Instruction* r = new Instruction(Opcode::Ret, ctx.voidTy(), 1);
        r->setOperand(0, ctx.getInt(i32, static_cast<uint64_t>(v)));
        bb->append(r);
    };
    retConst(zero, 10);
    retConst(one, 11);
    retConst(def, 0);
}

// 聚合：string = { ptr, i64 }，用 GEP 取长度
void buildStringLen(Context& ctx, Module& mod) {
    Type* i64 = ctx.intTy(64);
    Type* ptr = ctx.ptrTy(0);
    Type* strTy = ctx.structTy({ptr, i64});

    Type* fnTy = ctx.fnTy(i64, {strTy});
    Function* fn = mod.addFunction(fnTy, "str_len_byval");
    Argument* s = fn->addArgument(strTy);

    BasicBlock* entry = fn->addBlock("entry");

    // 把按值传入的结构体存到栈槽，再 GEP 取字段 1。
    Type* slotTy = ctx.ptrTy(2);   // 语言栈帧
    Instruction* slot = new Instruction(Opcode::Alloca, slotTy, 0);
    slot->setSourceElementType(strTy);
    slot->setImm(1);
    slot->setAlign(8);
    entry->append(slot);

    Instruction* store = new Instruction(Opcode::Store, ctx.voidTy(), 2);
    store->setOperand(0, s);
    store->setOperand(1, slot);
    store->setAlign(8);
    entry->append(store);

    // getelementptr %str, ptr %slot, i32 0, i32 1
    Instruction* gep = new Instruction(Opcode::GetElementPtr, slotTy, 3);
    gep->setSourceElementType(strTy);
    gep->setOperand(0, slot);
    gep->setOperand(1, ctx.getInt(ctx.intTy(32), 0));
    gep->setOperand(2, ctx.getInt(ctx.intTy(32), 1));
    gep->flags().inbounds = true;
    entry->append(gep);

    Instruction* load = new Instruction(Opcode::Load, i64, 1);
    load->setOperand(0, gep);
    load->setAlign(8);
    entry->append(load);

    Instruction* ret = new Instruction(Opcode::Ret, ctx.voidTy(), 1);
    ret->setOperand(0, load);
    entry->append(ret);
}

// 调用 + var 聚合：int use_var(var v) { return call @sum(bits of v) }
void buildCallAndVar(Context& ctx, Module& mod) {
    Type* i64 = ctx.intTy(64);
    Type* var = ctx.varTy();

    // 声明外部函数 i64 @cm_var_to_int(i64, i64)
    Type* calleeTy = ctx.fnTy(i64, {i64, i64});
    Function* callee = mod.addFunction(calleeTy, "cm_var_to_int", true);

    Type* fnTy = ctx.fnTy(i64, {var});
    Function* fn = mod.addFunction(fnTy, "var_to_int");
    Argument* v = fn->addArgument(var);

    BasicBlock* entry = fn->addBlock("entry");

    // 把 var 拆成两个 i64 传给运行时（var 整体是 {i64,i64}）。
    Instruction* meta = new Instruction(Opcode::ExtractValue, i64, 1);
    meta->setOperand(0, v);
    meta->setImm(0);
    entry->append(meta);

    Instruction* payload = new Instruction(Opcode::ExtractValue, i64, 1);
    payload->setOperand(0, v);
    payload->setImm(1);
    entry->append(payload);

    Instruction* call = new Instruction(Opcode::Call, i64, 3);
    call->setOperand(0, callee);
    call->setOperand(1, meta);
    call->setOperand(2, payload);
    entry->append(call);

    Instruction* ret = new Instruction(Opcode::Ret, ctx.voidTy(), 1);
    ret->setOperand(0, call);
    entry->append(ret);
}

// float/double 常量：float 的十六进制常量必须按 double 位型写 16 位。
void buildFloatConsts(Context& ctx, Module& mod) {
    Type* f = ctx.floatTy(32);
    Type* d = ctx.floatTy(64);

    Function* one = mod.addFunction(ctx.fnTy(f, {}), "one_f");
    BasicBlock* b1 = one->addBlock("entry");
    Instruction* r1 = new Instruction(Opcode::Ret, ctx.voidTy(), 1);
    r1->setOperand(0, ctx.getFpBits(f, 0x3F800000ull));   // 1.0f
    b1->append(r1);

    Function* half = mod.addFunction(ctx.fnTy(d, {}), "half_d");
    BasicBlock* b2 = half->addBlock("entry");
    Instruction* r2 = new Instruction(Opcode::Ret, ctx.voidTy(), 1);
    r2->setOperand(0, ctx.getFpBits(d, 0x3FE0000000000000ull)); // 0.5
    b2->append(r2);
}

// @counter = global i64 0, align 8
void buildGlobal(Context& ctx, Module& mod) {
    Type* i64 = ctx.intTy(64);
    GlobalVariable* g = mod.addGlobal(i64, "counter", false);
    g->setInitializer(ctx.getZero(i64));
    g->setAlign(8);
}

// 具名结构体的定义和引用都需要正确转义。
void buildNamedStruct(Context& ctx, Module& mod) {
    Type* i64 = ctx.intTy(64);
    Type* i32 = ctx.intTy(32);
    Type* pair = ctx.namedStructTy("two words");
    ctx.setStructBody(pair, {i64, i64});

    Function* fn = mod.addFunction(ctx.fnTy(i64, {}), "pair_first");
    BasicBlock* bb = fn->addBlock("entry");

    Type* slotTy = ctx.ptrTy(2);
    Instruction* slot = new Instruction(Opcode::Alloca, slotTy, 0);
    slot->setSourceElementType(pair);
    slot->setImm(1);
    slot->setAlign(8);
    bb->append(slot);

    Instruction* gep = new Instruction(Opcode::GetElementPtr, slotTy, 3);
    gep->setSourceElementType(pair);
    gep->setOperand(0, slot);
    gep->setOperand(1, ctx.getInt(i32, 0));
    gep->setOperand(2, ctx.getInt(i32, 0));
    gep->flags().inbounds = true;
    bb->append(gep);

    Instruction* st = new Instruction(Opcode::Store, ctx.voidTy(), 2);
    st->setOperand(0, ctx.getInt(i64, 7));
    st->setOperand(1, gep);
    st->setAlign(8);
    bb->append(st);

    Instruction* ld = new Instruction(Opcode::Load, i64, 1);
    ld->setOperand(0, gep);
    ld->setAlign(8);
    bb->append(ld);

    Instruction* ret = new Instruction(Opcode::Ret, ctx.voidTy(), 1);
    ret->setOperand(0, ld);
    bb->append(ret);
}

// 所有权与编辑 API：删除、克隆、dropAllReferences 必须安全且不留悬垂引用。
// 这些操作是后续优化 pass 的基础，先在这里锁住语义。
void buildEditOps(Context& ctx, Module& mod) {
    Type* i32 = ctx.intTy(32);
    Function* fn = mod.addFunction(ctx.fnTy(i32, {}), "edit_ops");
    BasicBlock* bb = fn->addBlock("entry");

    Instruction* a = new Instruction(Opcode::Add, i32, 2);
    a->setOperand(0, ctx.getInt(i32, 1));
    a->setOperand(1, ctx.getInt(i32, 2));
    bb->append(a);

    // clone 必须复制操作数与结果类型，但不共享控制流数据。
    Instruction* copy = a->clone();
    if (copy->opcode() != a->opcode() || copy->numOperands() != 2 ||
        copy->operand(0) != a->operand(0) || copy->type() != a->type()) {
        std::fprintf(stderr, "clone regression\n");
        std::exit(1);
    }
    delete copy;

    Instruction* b = new Instruction(Opcode::Mul, i32, 2);
    b->setOperand(0, a);
    b->setOperand(1, ctx.getInt(i32, 3));
    bb->append(b);

    // 删除仍被使用的指令在 debug 构建会中止，所以先做标准前置步骤。
    a->replaceAllUsesWith(ctx.getInt(i32, 0));
    if (!a->useEmpty()) {
        std::fprintf(stderr, "RAUW 之后仍存在使用者\n");
        std::exit(1);
    }
    bb->erase(a);

    // dropAllReferences 之后该指令不再引用任何值；随后可以安全删除。
    b->dropAllReferences();
    if (b->operand(0) != nullptr || b->operand(1) != nullptr) {
        std::fprintf(stderr, "dropAllReferences 未清空操作数\n");
        std::exit(1);
    }
    if (!b->useEmpty()) {
        std::fprintf(stderr, "dropAllReferences 之后仍存在使用者\n");
        std::exit(1);
    }
    bb->erase(b);

    Instruction* ret = new Instruction(Opcode::Ret, ctx.voidTy(), 1);
    ret->setOperand(0, ctx.getInt(i32, 0));
    bb->append(ret);
}

// verifier 必须拦住的非法 IR。每条都单独造一个模块，确认 verifyModule 报错。
// 这些形状一旦漏检，产出的 .ll 会被 LLVM 直接拒绝，属于最晚才暴露的那类问题。
bool rejectsInvalidIR() {
    bool ok = true;
    auto expectReject = [&ok](Module& m, const char* what) {
        std::string err;
        if (verifyModule(m, err)) {
            std::fprintf(stderr, "verifier 未拦截: %s\n", what);
            ok = false;
        }
    };

    {
        Context ctx; Module mod(ctx, DataLayout::x86_64(), "foreign-argument");
        Type* i32 = ctx.intTy(32);
        Type* sig = ctx.fnTy(i32, {i32});
        Function* first = mod.addFunction(sig, "first");
        Argument* foreign = first->addArgument(i32);
        Function* second = mod.addFunction(sig, "second");
        second->addArgument(i32);
        Instruction* ret = new Instruction(Opcode::Ret, ctx.voidTy(), 1);
        ret->setOperand(0, foreign);
        second->addBlock("entry")->append(ret);
        expectReject(mod, "跨函数引用形参");
    }

    {
        Context ctx; Module mod(ctx, DataLayout::x86_64(), "large-single-block");
        Type* i32 = ctx.intTy(32);
        BasicBlock* entry = mod.addFunction(ctx.fnTy(i32, {}), "large")->addBlock("entry");
        auto appendAdd = [&] {
            auto* inst = new Instruction(Opcode::Add, i32, 2);
            inst->setOperand(0, ctx.getInt(i32, 1));
            inst->setOperand(1, ctx.getInt(i32, 2));
            entry->append(inst);
            return inst;
        };
        Instruction* first = appendAdd();
        Instruction* last = first;
        for (size_t i = 1; i < 65536; ++i) last = appendAdd();
        auto* ret = new Instruction(Opcode::Ret, ctx.voidTy(), 1);
        ret->setOperand(0, last);
        entry->append(ret);
        std::string error;
        if (!verifyModule(mod, error)) {
            std::fprintf(stderr, "verifier 拒绝合法的大单块函数: %s\n", error.c_str());
            ok = false;
        }
        first->setOperand(0, last);
        expectReject(mod, "大单块函数中使用先于定义");
    }

    // 1) 重复定义的函数名
    {
        Context ctx; Module mod(ctx, DataLayout::x86_64(), "dup-fn");
        Type* i32 = ctx.intTy(32);
        for (int i = 0; i < 2; ++i) {
            Function* f = mod.addFunction(ctx.fnTy(i32, {}), "same");
            BasicBlock* b = f->addBlock("e");
            Instruction* r = new Instruction(Opcode::Ret, ctx.voidTy(), 1);
            r->setOperand(0, ctx.getInt(i32, static_cast<uint64_t>(i)));
            b->append(r);
        }
        expectReject(mod, "重复定义的函数名");
    }

    // 2) 同一函数内重复的块标签
    {
        Context ctx; Module mod(ctx, DataLayout::x86_64(), "dup-label");
        Type* i32 = ctx.intTy(32);
        Function* f = mod.addFunction(ctx.fnTy(i32, {}), "f");
        BasicBlock* a = f->addBlock("e");
        BasicBlock* b = f->addBlock("e");
        Instruction* br = new Instruction(Opcode::Br, ctx.voidTy(), 0);
        br->addSuccessor(b);
        a->append(br);
        Instruction* r = new Instruction(Opcode::Ret, ctx.voidTy(), 1);
        r->setOperand(0, ctx.getInt(i32, 0));
        b->append(r);
        expectReject(mod, "重复的块标签");
    }

    // 3) 跳转目标属于别的函数
    {
        Context ctx; Module mod(ctx, DataLayout::x86_64(), "cross-fn");
        Type* i32 = ctx.intTy(32);
        Function* f1 = mod.addFunction(ctx.fnTy(i32, {}), "f1");
        Function* f2 = mod.addFunction(ctx.fnTy(i32, {}), "f2");
        BasicBlock* a = f1->addBlock("e");
        BasicBlock* b = f2->addBlock("e");
        Instruction* br = new Instruction(Opcode::Br, ctx.voidTy(), 0);
        br->addSuccessor(b);
        a->append(br);
        Instruction* r = new Instruction(Opcode::Ret, ctx.voidTy(), 1);
        r->setOperand(0, ctx.getInt(i32, 0));
        b->append(r);
        expectReject(mod, "跨函数跳转");
    }

    // 4) alloca 元素数量为负
    {
        Context ctx; Module mod(ctx, DataLayout::x86_64(), "alloc-neg");
        Type* i32 = ctx.intTy(32);
        Function* f = mod.addFunction(ctx.fnTy(i32, {}), "f");
        BasicBlock* b = f->addBlock("e");
        Instruction* al = new Instruction(Opcode::Alloca, ctx.ptrTy(2), 0);
        al->setSourceElementType(i32);
        al->setImm(-1);
        b->append(al);
        Instruction* r = new Instruction(Opcode::Ret, ctx.voidTy(), 1);
        r->setOperand(0, ctx.getInt(i32, 0));
        b->append(r);
        expectReject(mod, "alloca 负数量");
    }

    // 7b) alloca 元素个数为 0 也必须拒绝：零字节分配，随后任何访问都是越界写。
    //     构造函数的默认值是 1（按 opcode 区分），这里显式改回 0 模拟手写错误。
    {
        Context ctx; Module mod(ctx, DataLayout::x86_64(), "alloca-zero");
        Type* i32 = ctx.intTy(32);
        Function* f = mod.addFunction(ctx.fnTy(i32, {}), "f");
        BasicBlock* e = f->addBlock("e");
        Instruction* al = new Instruction(Opcode::Alloca, ctx.ptrTy(2), 0);
        al->setSourceElementType(i32);
        al->setImm(0);
        e->append(al);
        Instruction* r = new Instruction(Opcode::Ret, ctx.voidTy(), 1);
        r->setOperand(0, ctx.getInt(i32, 0));
        e->append(r);
        expectReject(mod, "alloca 零数量");
    }

    // 7c) 默认 imm 必须按 opcode 区分：Alloca 为 1，ExtractValue 为 0。
    //     统一按 0 初始化会让忘设 imm 的 alloca 静默变成零字节分配。
    {
        Instruction* al = new Instruction(Opcode::Alloca, nullptr, 0);
        Instruction* ev = new Instruction(Opcode::ExtractValue, nullptr, 1);
        if (al->imm() != 1) {
            std::fprintf(stderr, "Alloca 默认 imm 应为 1，实际 %lld\n", (long long)al->imm());
            ok = false;
        }
        if (ev->imm() != 0) {
            std::fprintf(stderr, "ExtractValue 默认 imm 应为 0，实际 %lld\n", (long long)ev->imm());
            ok = false;
        }
        delete al;
        delete ev;
    }

    // 5) 同一指令出现在两个块（detach/插入写错时的典型结果）
    {
        Context ctx; Module mod(ctx, DataLayout::x86_64(), "dup-inst");
        Type* i32 = ctx.intTy(32);
        Function* f = mod.addFunction(ctx.fnTy(i32, {}), "f");
        BasicBlock* a = f->addBlock("a");
        BasicBlock* b = f->addBlock("b");
        Instruction* add = new Instruction(Opcode::Add, i32, 2);
        add->setOperand(0, ctx.getInt(i32, 1));
        add->setOperand(1, ctx.getInt(i32, 2));
        a->appendArena(add);
        b->appendArena(add);            // 同一指针进了两个块
        Instruction* r = new Instruction(Opcode::Ret, ctx.voidTy(), 1);
        r->setOperand(0, add);
        b->append(r);
        Instruction* br = new Instruction(Opcode::Br, ctx.voidTy(), 0);
        br->addSuccessor(b);
        a->append(br);
        expectReject(mod, "指令出现在多个块");
        // appendArena 不接管所有权（这里没有 Arena），测试结束前自己释放，
        // 否则 ASan 会把测试代码的泄漏当成产品缺陷。
        a->detach(add);
        b->detach(add);
        delete add;
    }

    // 6) 操作数指向被 detach 出去的指令
    {
        Context ctx; Module mod(ctx, DataLayout::x86_64(), "dangling");
        Type* i32 = ctx.intTy(32);
        Function* f = mod.addFunction(ctx.fnTy(i32, {}), "f");
        BasicBlock* b = f->addBlock("e");
        Instruction* add = new Instruction(Opcode::Add, i32, 2);
        add->setOperand(0, ctx.getInt(i32, 1));
        add->setOperand(1, ctx.getInt(i32, 2));
        b->append(add);
        Instruction* r = new Instruction(Opcode::Ret, ctx.voidTy(), 1);
        r->setOperand(0, add);
        b->append(r);
        b->detach(add);                 // 摘除后 ret 仍引用它
        expectReject(mod, "操作数指向已摘除的指令");
        delete add;                     // detach 后所有权回到调用方
    }

    // 7) 单块函数内使用先于定义
    {
        Context ctx; Module mod(ctx, DataLayout::x86_64(), "use-before-def");
        Type* i32 = ctx.intTy(32);
        Function* f = mod.addFunction(ctx.fnTy(i32, {}), "f");
        BasicBlock* b = f->addBlock("e");
        // 先塞入一条引用「后面才定义」的指令。
        Instruction* later = new Instruction(Opcode::Add, i32, 2);
        Instruction* first = new Instruction(Opcode::Add, i32, 2);
        first->setOperand(0, later);
        first->setOperand(1, ctx.getInt(i32, 1));
        b->append(first);
        later->setOperand(0, ctx.getInt(i32, 1));
        later->setOperand(1, ctx.getInt(i32, 1));
        b->append(later);
        Instruction* r = new Instruction(Opcode::Ret, ctx.voidTy(), 1);
        r->setOperand(0, later);
        b->append(r);
        expectReject(mod, "同块内先使用后定义");
    }

    // 8) phi 不在块首
    {
        Context ctx; Module mod(ctx, DataLayout::x86_64(), "phi-pos");
        Type* i32 = ctx.intTy(32);
        Function* f = mod.addFunction(ctx.fnTy(i32, {}), "f");
        BasicBlock* e = f->addBlock("e");
        BasicBlock* x = f->addBlock("x");
        Instruction* c = new Instruction(Opcode::ICmp, ctx.intTy(1), 2);
        c->setOperand(0, ctx.getInt(i32, 1));
        c->setOperand(1, ctx.getInt(i32, 2));
        c->setIpred(IPred::SLT);
        e->append(c);
        Instruction* br = new Instruction(Opcode::CondBr, ctx.voidTy(), 1);
        br->setOperand(0, c);
        br->addSuccessor(x);
        br->addSuccessor(x);
        e->append(br);
        Instruction* add = new Instruction(Opcode::Add, i32, 2);
        add->setOperand(0, ctx.getInt(i32, 1));
        add->setOperand(1, ctx.getInt(i32, 1));
        x->append(add);
        Instruction* phi = new Instruction(Opcode::Phi, i32, 2);
        phi->setOperand(0, ctx.getInt(i32, 7));
        phi->setOperand(1, ctx.getInt(i32, 7));
        phi->addIncoming(e);
        phi->addIncoming(e);
        x->append(phi);
        Instruction* r = new Instruction(Opcode::Ret, ctx.voidTy(), 1);
        r->setOperand(0, phi);
        x->append(r);
        expectReject(mod, "phi 不在块首");
    }

    // 9) 跨块定义未支配使用。
    //    e: %v = add 1, 1 ; condbr %c, a, b
    //    a: br c
    //    b: ret %v      <- %v 在 b 的路径上不支配 b（a->c 也到 c，但 b 只从 e 来，
    //                      这里构造的是 e->a->b 与 e->b 两条路径，%v 只在 a 里定义）
    {
        Context ctx; Module mod(ctx, DataLayout::x86_64(), "dom-use");
        Type* i32 = ctx.intTy(32);
        Function* f = mod.addFunction(ctx.fnTy(i32, {}), "f");
        BasicBlock* e = f->addBlock("e");
        BasicBlock* a = f->addBlock("a");
        BasicBlock* b = f->addBlock("b");
        Instruction* c = new Instruction(Opcode::ICmp, ctx.intTy(1), 2);
        c->setOperand(0, ctx.getInt(i32, 1));
        c->setOperand(1, ctx.getInt(i32, 2));
        c->setIpred(IPred::SLT);
        e->append(c);
        Instruction* br = new Instruction(Opcode::CondBr, ctx.voidTy(), 1);
        br->setOperand(0, c);
        br->addSuccessor(a);
        br->addSuccessor(b);
        e->append(br);
        // %v 只在 a 里定义，b 里却用它。
        Instruction* v = new Instruction(Opcode::Add, i32, 2);
        v->setOperand(0, ctx.getInt(i32, 1));
        v->setOperand(1, ctx.getInt(i32, 1));
        a->append(v);
        Instruction* ra = new Instruction(Opcode::Ret, ctx.voidTy(), 1);
        ra->setOperand(0, v);
        a->append(ra);
        Instruction* rb = new Instruction(Opcode::Ret, ctx.voidTy(), 1);
        rb->setOperand(0, v);
        b->append(rb);
        expectReject(mod, "跨块定义未支配使用");
    }

    // 10) phi 的入边值未支配对应的前驱块。
    //     e -> a -> x, e -> x；x 的 phi 对前驱 a 用的却是只能在 a 之后定义的值。
    {
        Context ctx; Module mod(ctx, DataLayout::x86_64(), "phi-dom");
        Type* i32 = ctx.intTy(32);
        Function* f = mod.addFunction(ctx.fnTy(i32, {}), "f");
        BasicBlock* e = f->addBlock("e");
        BasicBlock* a = f->addBlock("a");
        BasicBlock* x = f->addBlock("x");
        Instruction* c = new Instruction(Opcode::ICmp, ctx.intTy(1), 2);
        c->setOperand(0, ctx.getInt(i32, 1));
        c->setOperand(1, ctx.getInt(i32, 2));
        c->setIpred(IPred::SLT);
        e->append(c);
        Instruction* br = new Instruction(Opcode::CondBr, ctx.voidTy(), 1);
        br->setOperand(0, c);
        br->addSuccessor(a);
        br->addSuccessor(x);
        e->append(br);
        Instruction* va = new Instruction(Opcode::Add, i32, 2);
        va->setOperand(0, ctx.getInt(i32, 1));
        va->setOperand(1, ctx.getInt(i32, 1));
        a->append(va);
        Instruction* j = new Instruction(Opcode::Br, ctx.voidTy(), 0);
        j->addSuccessor(x);
        a->append(j);
        // phi 在 x 里，前驱 a 的入边值取自 e 里定义的常量没问题；
        // 这里故意让「前驱 a」这一条的入边值来自 a 自己之后才定义的值。
        Instruction* vx = new Instruction(Opcode::Add, i32, 2);
        vx->setOperand(0, ctx.getInt(i32, 1));
        vx->setOperand(1, ctx.getInt(i32, 1));
        x->append(vx);
        Instruction* phi = new Instruction(Opcode::Phi, i32, 2);
        phi->setOperand(0, ctx.getInt(i32, 0));   // 来自 e：合法
        phi->setOperand(1, vx);                    // 来自 a：vx 不支配 a
        phi->addIncoming(e);
        phi->addIncoming(a);
        x->append(phi);
        Instruction* r = new Instruction(Opcode::Ret, ctx.voidTy(), 1);
        r->setOperand(0, phi);
        x->append(r);
        expectReject(mod, "phi 入边值未支配对应前驱");
    }

    // 11) 形参个数与签名不一致（打印器会伪造缺的形参名）。
    {
        Context ctx; Module mod(ctx, DataLayout::x86_64(), "argc");
        Type* i32 = ctx.intTy(32);
        Function* f = mod.addFunction(ctx.fnTy(i32, {i32, i32}), "f");
        f->addArgument(i32);        // 签名两个形参，只加了一个
        BasicBlock* e = f->addBlock("e");
        Instruction* r = new Instruction(Opcode::Ret, ctx.voidTy(), 1);
        r->setOperand(0, ctx.getInt(i32, 0));
        e->append(r);
        expectReject(mod, "形参个数与签名不一致");
    }

    // 12) 手工写入重复的结果名（LLVM 会报 multiple definition of local value）
    {
        Context ctx; Module mod(ctx, DataLayout::x86_64(), "dup-name");
        Type* i32 = ctx.intTy(32);
        Function* f = mod.addFunction(ctx.fnTy(i32, {}), "f");
        BasicBlock* e = f->addBlock("e");
        Instruction* p = new Instruction(Opcode::Add, i32, 2);
        p->setOperand(0, ctx.getInt(i32, 1));
        p->setOperand(1, ctx.getInt(i32, 1));
        e->append(p);
        Instruction* q = new Instruction(Opcode::Sub, i32, 2);
        q->setOperand(0, ctx.getInt(i32, 3));
        q->setOperand(1, ctx.getInt(i32, 1));
        e->append(q);
        q->setNameId(p->nameId());      // 人为制造重名
        Instruction* r = new Instruction(Opcode::Ret, ctx.voidTy(), 1);
        r->setOperand(0, q);
        e->append(r);
        expectReject(mod, "重复的结果名");
    }

    // 14) 指令的后继数据绑定在别的函数上。
    //     side 表存放后继/switch case/phi 入边，由 Function 持有，指令只存下标。
    //     指令搬进另一个函数时 detach() 只摘块、不解除绑定，successors()
    //     会继续读旧函数的表。这里构造「除绑定外一切自洽」的场景：
    //     b 里的 br 绑定到 a 的表，但后继是 b 自己的块。
    {
        Context ctx; Module mod(ctx, DataLayout::x86_64(), "side-fn");
        Type* i32 = ctx.intTy(32);
        Function* fa = mod.addFunction(ctx.fnTy(i32, {}), "a");
        Function* fb = mod.addFunction(ctx.fnTy(i32, {}), "b");
        BasicBlock* ba = fa->addBlock("e");
        BasicBlock* bb = fb->addBlock("e");
        BasicBlock* bj = fb->addBlock("j");
        Instruction* ra = new Instruction(Opcode::Ret, ctx.voidTy(), 1);
        ra->setOperand(0, ctx.getInt(i32, 0));
        ba->append(ra);
        Instruction* br = new Instruction(Opcode::Br, ctx.voidTy(), 0);
        br->attachSide(&fa->sideTable());     // 故意绑到 a
        br->addSuccessor(bj);                  // 后继却在 b
        bb->append(br);
        Instruction* rb = new Instruction(Opcode::Ret, ctx.voidTy(), 1);
        rb->setOperand(0, ctx.getInt(i32, 0));
        bj->append(rb);
        expectReject(mod, "指令的后继数据绑定在别的函数上");
    }

    // 15) 间接调用：被调用者必须是函数指针，实参必须有类型。
    {
        Context ctx; Module mod(ctx, DataLayout::x86_64(), "indirect-bad");
        Type* i32 = ctx.intTy(32);
        Function* f = mod.addFunction(ctx.fnTy(i32, {}), "f");
        BasicBlock* e = f->addBlock("e");
        // 被调用者是整数常量而不是指针。
        Instruction* c = new Instruction(Opcode::Call, i32, 1);
        c->setOperand(0, ctx.getInt(i32, 0));
        e->append(c);
        Instruction* r = new Instruction(Opcode::Ret, ctx.voidTy(), 1);
        r->setOperand(0, c);
        e->append(r);
        expectReject(mod, "间接调用的被调用者不是指针");
    }

    // 16) 间接调用：结果类型不能是数组/函数类型。
    {
        Context ctx; Module mod(ctx, DataLayout::x86_64(), "indirect-ret");
        Type* i32 = ctx.intTy(32);
        Type* arr = ctx.arrayTy(i32, 4);
        Function* f = mod.addFunction(ctx.fnTy(arr, {}), "f");
        BasicBlock* e = f->addBlock("e");
        Instruction* slot = new Instruction(Opcode::Alloca, ctx.ptrTy(2), 0);
        slot->setSourceElementType(i32);
        e->append(slot);
        Instruction* c = new Instruction(Opcode::Call, arr, 1);
        c->setOperand(0, slot);
        e->append(c);
        Instruction* r = new Instruction(Opcode::Ret, ctx.voidTy(), 1);
        r->setOperand(0, ctx.getZero(arr));
        e->append(r);
        expectReject(mod, "间接调用的结果类型不合法");
    }

    // 13) 跨函数搬移指令后，detach 会归还名字，重新插入应拿到新编号而不是撞车。
    //     这条是正面用例：搬移后必须仍然合法。
    {
        Context ctx; Module mod(ctx, DataLayout::x86_64(), "move-fn");
        Type* i32 = ctx.intTy(32);
        Function* fa = mod.addFunction(ctx.fnTy(i32, {}), "a");
        Function* fb = mod.addFunction(ctx.fnTy(i32, {}), "b");
        BasicBlock* ba = fa->addBlock("e");
        BasicBlock* bb = fb->addBlock("e");
        Instruction* x = new Instruction(Opcode::Add, i32, 2);
        x->setOperand(0, ctx.getInt(i32, 1));
        x->setOperand(1, ctx.getInt(i32, 1));
        ba->append(x);
        Instruction* ra = new Instruction(Opcode::Ret, ctx.voidTy(), 1);
        ra->setOperand(0, x);
        ba->append(ra);
        Instruction* y = new Instruction(Opcode::Sub, i32, 2);
        y->setOperand(0, ctx.getInt(i32, 9));
        y->setOperand(1, ctx.getInt(i32, 1));
        bb->append(y);
        Instruction* rb0 = new Instruction(Opcode::Ret, ctx.voidTy(), 1);
        rb0->setOperand(0, y);
        bb->append(rb0);

        bb->detach(y);                 // 名字随 detach 归还
        ba->insertBeforeTerminator(y);  // 在 a 里重新编号
        bb->erase(rb0);
        Instruction* rb = new Instruction(Opcode::Ret, ctx.voidTy(), 1);
        rb->setOperand(0, ctx.getInt(i32, 0));
        bb->append(rb);

        std::string err;
        if (!verifyModule(mod, err)) {
            std::fprintf(stderr, "跨函数搬移被误拒: %s\n", err.c_str());
            ok = false;
        } else if (y->nameId() == 0 || y->nameId() == x->nameId()) {
            std::fprintf(stderr, "跨函数搬移后编号未重新分配: y=%u x=%u\n",
                         y->nameId(), x->nameId());
            ok = false;
        }
    }
    return ok;
}

} // 结束匿名命名空间

int main(int argc, char** argv) {
    Context ctx;
    Module mod(ctx, DataLayout::x86_64(), "smoke.c--");

    buildAdd(ctx, mod);
    buildMax(ctx, mod);
    buildSwitch(ctx, mod);
    buildStringLen(ctx, mod);
    buildCallAndVar(ctx, mod);
    buildFloatConsts(ctx, mod);
    buildGlobal(ctx, mod);
    buildNamedStruct(ctx, mod);
    buildEditOps(ctx, mod);

    // DataLayout 尺寸回归：结构体尾部要补齐到对齐。
    // {i64,i8} 的 alloc size 是 16 字节，[3 x i64] 是 24 字节。
    const auto sizeOf = [&](Type* t) { return mod.layout().sizeInBits(t) / 8; };
    if (sizeOf(ctx.structTy({ctx.intTy(64), ctx.intTy(8)})) != 16 ||
        sizeOf(ctx.arrayTy(ctx.intTy(64), 3)) != 24 ||
        sizeOf(ctx.varTy()) != 16 ||
        sizeOf(ctx.intTy(128)) != 16 ||
        mod.layout().abiAlign(ctx.intTy(128)) != 16) {
        std::fprintf(stderr, "DataLayout size/alignment regression\n");
        return 1;
    }

    std::string verifyError;
    if (!verifyModule(mod, verifyError)) {
        std::fprintf(stderr, "Module verifier failed: %s\n", verifyError.c_str());
        return 1;
    }

    if (!rejectsInvalidIR()) {
        std::fprintf(stderr, "verifier 负向用例失败\n");
        return 1;
    }

    const std::string text = printModule(mod);
    if (argc > 1) {
        std::FILE* f = std::fopen(argv[1], "wb");
        if (!f) return 1;
        std::fwrite(text.data(), 1, text.size(), f);
        std::fclose(f);
        std::printf("wrote %s (%zu bytes)\n", argv[1], text.size());
    } else {
        std::fputs(text.c_str(), stdout);
    }
    return 0;
}

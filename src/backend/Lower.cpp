// IR：中间表示，即编译器在源码与机器指令之间使用的指令形式。
// AST：抽象语法树，用树形结构表示源码中的语句和表达式。
// Lower.cpp：AST 到 IR 的降低实现
// AST -> IR。依赖 Annotate.cpp 写入的类型与符号绑定，不做名称查找。
//
// 值表示见 design/frame-layout.md：标量一个槽，string 两个槽(数据指针, 字节长度)，
// 对象与数组是引用，对象 word 0 是类描述，数组是 {data, length, capacity}。
#include "Lower.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <functional>

#include "../lexer/Lexer.h"
#include "../lexer/Token.h"
#include "../parse/ExprNode.h"
#include "../parse/Helper.h"
#include "../parse/Parser.h"
#include "../parse/Type.h"
#include "../runtime/cabi/runtime_cabi.h"
#include "../runtime/VarValue.h"

using namespace backend::ir;

namespace backend {
namespace {

struct Val {
    Reg a = NoReg;   // 标量值，或字符串的数据指针
    Reg b = NoReg;   // 字符串的字节长度
};

struct ClassLayout {
    ObjectDeclaration* decl = nullptr;
    const ClassLayout* base = nullptr;
    int id = 0;
    int words = 1;                                       // 含 word 0
    std::vector<std::pair<VarDeclarator*, int>> fields;  // 字段及其起始字下标(含基类)
    std::vector<bool> valueWords;
    std::vector<bool> refWords;                          // 每个字是否保存引用
};

// const 变量的写入被静默忽略(赋值、复合赋值、自增减、await 接收都不改变变量)。
// 这里判断一个写入目标是否指向 const 变量或 const 字段。
static bool isConstWriteTarget(ExprNode* e) {
    if (auto v = dynamic_cast<VariableExpr*>(e)) return v->decl && v->decl->isConst;
    if (auto m = dynamic_cast<MemberAccessExpr*>(e)) return m->field && m->field->isConst;
    return false;
}

struct LV {
    enum Kind { Register, Memory, SharedArrayElem, ArrayElem } kind = Register;
    Type type;
    Val val;               // 寄存器
    Reg base = NoReg;      // Memory: 基址
    int64_t offset = 0;
    bool elementMode = false;   // true: 数组元素存储(按元素宽度)，false: 字段/全局(8 字节槽)
    Reg arrReg = NoReg;    // SharedArrayElem/ArrayElem: 数组对象引用
    Reg idxReg = NoReg;    // SharedArrayElem/ArrayElem: 64 位下标
    Token* at = nullptr;   // 诊断位置
};

bool isStr(const Type& t) { return t.isString(); }
bool isRefType(const Type& t) { return t.isClass() || t.isArray(); }

VT vtOf(const Type& t) {
    if (t.isFloat()) return t.kind == TokEnum::type_double ? VT::F64 : VT::F32;
    if (isRefType(t)) return VT::Ref;
    return VT::Int;
}

// 值归一化所用的扩展方式；64 位类型返回 false。
bool extOf(const Type& t, ExtKind& kind) {
    if (t.isWchar()) { kind = ExtKind::Z32; return true; }
    if (!t.isInteger()) return false;
    switch (t.kind) {
        case TokEnum::type_bool:
        case TokEnum::type_uint8: kind = ExtKind::Z8; return true;
        case TokEnum::type_char:
        case TokEnum::type_int8: kind = ExtKind::S8; return true;
        case TokEnum::type_int16: kind = ExtKind::S16; return true;
        case TokEnum::type_uint16: kind = ExtKind::Z16; return true;
        case TokEnum::type_int: kind = ExtKind::S32; return true;
        case TokEnum::type_uint: kind = ExtKind::Z32; return true;
        default: return false;
    }
}

uint32_t elementSize(const Type& t) {
    if (t.isVar()) return 16;
    if (isStr(t)) return 16;
    if (isRefType(t)) return 8;
    if (t.isWchar()) return 4;
    if (t.isFloat()) return t.kind == TokEnum::type_double ? 8 : 4;
    switch (t.kind) {
        case TokEnum::type_bool: case TokEnum::type_char:
        case TokEnum::type_int8: case TokEnum::type_uint8: return 1;
        case TokEnum::type_int16: case TokEnum::type_uint16: return 2;
        case TokEnum::type_int: case TokEnum::type_uint: return 4;
        default: return 8;
    }
}

bool signedLoad(const Type& t) {
    return t.isInteger() && !t.isUnsigned() && !t.isBool();
}

uint32_t decodeFirstCodepoint(const std::string& s) {
    if (s.empty()) return 0;
    unsigned char c = static_cast<unsigned char>(s[0]);
    int extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
    uint32_t cp = extra == 0 ? c : (c & (0x3F >> extra));
    for (int i = 1; i <= extra && i < static_cast<int>(s.size()); ++i)
        cp = (cp << 6) | (static_cast<unsigned char>(s[i]) & 0x3F);
    return cp;
}

class Lowerer {
public:
    bool pollSafepoints = true;
    bool asyncSafepoints = false;
    bool recordingAsync_ = false;
    int asyncSuppression_ = 0;
    int asyncAtomicDepth_ = 0;
    struct AsyncSuppress {
        int& depth; bool active = true;
        explicit AsyncSuppress(int& d) : depth(d) { ++depth; }
        void release() { if (active) { --depth; active = false; } }
        ~AsyncSuppress() { release(); }
    };
    Module mod;

    void run() {
        // 先收集全部类，确定布局与 id。
        for (auto& entry : Helper::pkg) {
            Parser* p = entry.second;
            for (ExprNode* node : p->body)
                if (auto cls = dynamic_cast<ObjectDeclaration*>(node)) classParser_[cls] = p;
            for (auto& c : p->classTable) {
                auto have = classes_.find(c.first);
                if (have != classes_.end() && have->second != c.second) {
                    throw LowerError(p->lexer->filePath, 0, 0, "类名冲突：" + c.first + " 在多个模块里有不同的声明");
                }
                classes_[c.first] = c.second;
            }
        }
        for (ObjectDeclaration* bc : builtinClasses()) {
            classes_[bc->name->value] = bc;
            layoutOf(bc);
        }
        detectAtomicUsage();
        buildDispatch();
        analyzeThrowing();
        bool haveMain = false;
        // 模块按依赖顺序处理：被导入的模块先于导入者，全局变量与静态字段因此先初始化。
        std::vector<Parser*> ordered;
        {
            std::set<Parser*> seen;
            std::function<void(Parser*)> visit = [&](Parser* m) {
                if (!seen.insert(m).second) return;
                for (Parser* dep : m->imports) visit(dep);
                ordered.push_back(m);
            };
            for (auto& entry : Helper::pkg) visit(entry.second);
        }
        for (Parser* modParser : ordered) {
            parser_ = modParser;
            fileName_ = parser_->lexer->filePath;
            for (ExprNode* node : parser_->body) {
                if (auto fnDecl = dynamic_cast<FunctionDeclaration*>(node)) {
                    lowerFunction(fnDecl);
                    if (!fnDecl->owner && fnDecl->name->value == "main") haveMain = true;
                } else if (auto cls = dynamic_cast<ObjectDeclaration*>(node)) {
                    for (ExprNode* member : cls->body) {
                        if (auto m = dynamic_cast<FunctionDeclaration*>(member)) lowerFunction(m);
                        else if (auto v = dynamic_cast<VarDeclarator*>(member))
                            if (v->isStatic) statics_.push_back({v, cls, parser_});
                    }
                } else if (auto v = dynamic_cast<VarDeclarator*>(node)) {
                    globals_.push_back(std::make_pair(v, parser_));
                }
            }
        }
        if (!haveMain) throw LowerError("", 0, 0, "缺少 main 函数");
        lowerInit();
        lowerEntry();
        for (auto& entry : classes_)
            if (classParser_.count(entry.second) && ownsInit(entry.second)) lowerClassInit(entry.second);
        for (FunctionDeclaration* fnDecl : dispatchNeeded_) lowerDispatcher(fnDecl);
        for (size_t i = 0; i < thunks_.size(); ++i) {
            ThunkSpec spec = thunks_[i];
            lowerThunk(spec);
        }
        emitClassData();
    }

private:
    // ------------------------------------------------------------------
    // 状态
    // ------------------------------------------------------------------
    Parser* parser_ = nullptr;
    std::string fileName_;
    std::map<std::string, ObjectDeclaration*> classes_;
    std::map<ObjectDeclaration*, std::unique_ptr<ClassLayout>> layouts_;
    std::vector<std::pair<VarDeclarator*, Parser*>> globals_;
    struct StaticField { VarDeclarator* decl; ObjectDeclaration* cls; Parser* parser; };
    std::vector<StaticField> statics_;
    std::map<ObjectDeclaration*, Parser*> classParser_;      // 声明该类的文件
    // 方法分派：基类方法 -> {子类, 该子类实际使用的实现}，只列出实现与基类方法不同的子类。
    std::map<FunctionDeclaration*, std::vector<std::pair<ObjectDeclaration*, FunctionDeclaration*>>> dispatch_;
    std::set<FunctionDeclaration*> dispatchNeeded_;
    std::set<std::string> globalSyms_;
    std::map<std::string, std::string> strLits_;
    std::map<std::string, bool> dataNames_;
    int locCounter_ = 0;
    int nextClassId_ = 1;

    Function fn_;
    int cur_ = 0;
    int line_ = 0, col_ = 0;
    std::map<VarDeclarator*, Val> locals_;
    std::map<Reg, std::string> literalStrings_;
    std::vector<Val> params_;
    Val thisVal_;
    FunctionDeclaration* curDecl_ = nullptr;
    struct LoopRec { int brk; int cont; size_t depth; };   // depth: 进入循环时的作用域层数
    std::vector<LoopRec> loops_;

    // 异常与清理：作用域栈。
    enum class ScopeKind { Defers, Try, Atomic, AwaitGroup, EntryImplicit };
    struct DeferRec { DeferStatement* stmt; Reg armed; };
    struct Scope {
        ScopeKind kind = ScopeKind::Defers;
        std::vector<DeferRec> defers;
        Reg auxReg = NoReg;      // EntryImplicit: 入口认领标志；AwaitGroup: 组句柄
        int unwindBlock = -1;    // 异常展开时进入的块(按需创建)
        int handler = -1;        // Try：catch 分发块
    };
    std::vector<Scope> scopes_;
    std::map<DeferStatement*, Reg> deferArmed_;
    std::vector<Reg> caught_;    // 当前 catch 块捕获的异常，供 `throw;`
    int fnUnwind_ = -1;          // 函数级展开块：记录调用链后带着待处理异常返回
    bool hasAtomicInProgram_ = false;
    std::set<FunctionDeclaration*> throwing_;   // 可能抛出异常的函数
    std::vector<FunctionDeclaration*> allFns_;

    struct ThunkSpec {
        std::string name, target;
        std::vector<VT> args, rets;
    };
    std::vector<ThunkSpec> thunks_;
    int thunkCounter_ = 0;

    static bool containsAtomic(ExprNode* e) {
        if (!e) return false;
        if (dynamic_cast<AtomicStatement*>(e)) return true;
        if (auto x = dynamic_cast<BlockStatement*>(e)) {
            for (auto* st : x->body) if (containsAtomic(st)) return true;
            return false;
        }
        if (auto x = dynamic_cast<FunctionDeclaration*>(e)) {
            for (auto* st : x->body) if (containsAtomic(st)) return true;
            return false;
        }
        if (auto x = dynamic_cast<ObjectDeclaration*>(e)) {
            for (auto* m : x->body) if (containsAtomic(m)) return true;
            return false;
        }
        if (auto x = dynamic_cast<IfStatement*>(e))
            return containsAtomic(x->thenBranch) || containsAtomic(x->elseBranch);
        if (auto x = dynamic_cast<SwitchStatement*>(e)) {
            for (auto& c : x->cases) if (containsAtomic(c.body)) return true;
        }
        if (auto x = dynamic_cast<WhileStatement*>(e)) return containsAtomic(x->body);
        if (auto x = dynamic_cast<DoWhileStatement*>(e)) return containsAtomic(x->body);
        if (auto x = dynamic_cast<ForStatement*>(e)) return containsAtomic(x->body);
        if (auto x = dynamic_cast<DeferStatement*>(e)) return containsAtomic(x->body);
        if (auto x = dynamic_cast<TryStatement*>(e)) {
            if (containsAtomic(x->body)) return true;
            for (const auto& c : x->catches) if (containsAtomic(c.body)) return true;
        }
        return false;
    }

    void detectAtomicUsage() {
        hasAtomicInProgram_ = false;
        for (auto& entry : Helper::pkg) {
            for (ExprNode* node : entry.second->body) {
                if (containsAtomic(node)) { hasAtomicInProgram_ = true; return; }
            }
        }
    }

    // ------------------------------------------------------------------
    // 可能抛出异常的函数：决定哪些调用点需要在返回后检查待处理异常。
    // 保守分析：函数体里出现 throw、await、循环安全点、运行时错误检查或调用了可能抛出的函数，就算可能抛出。
    // ------------------------------------------------------------------
    bool scan(ExprNode* e) {
        if (!e) return false;
        if (dynamic_cast<ThrowStatement*>(e) || dynamic_cast<AwaitExpr*>(e) ||
            dynamic_cast<AwaitGroupStatement*>(e) || dynamic_cast<AtomicStatement*>(e) ||
            dynamic_cast<WhileStatement*>(e) || dynamic_cast<DoWhileStatement*>(e) ||
            dynamic_cast<ForStatement*>(e))
            return true;
        if (auto x = dynamic_cast<ExpressionStatement*>(e)) return scan(x->expr);
        if (auto x = dynamic_cast<VarDeclarator*>(e)) {
            bool r = scan(x->initExpr);
            if (!x->dimensions.empty()) r = true;
            for (ExprNode* d : x->dimensions) r = scan(d) || r;
            return r;
        }
        if (auto x = dynamic_cast<ReturnStatement*>(e)) return scan(x->value);
        if (auto x = dynamic_cast<IfStatement*>(e))
            return scan(x->condition) | scan(x->thenBranch) | scan(x->elseBranch);
        if (auto x = dynamic_cast<SwitchStatement*>(e)) {
            bool r = scan(x->value);
            for (auto& c : x->cases) r |= scan(c.body);
            return r;
        }
        if (auto x = dynamic_cast<BlockStatement*>(e)) return scanList(x->body);
        if (auto x = dynamic_cast<DeferStatement*>(e)) return true;
        if (auto x = dynamic_cast<TryStatement*>(e)) {
            bool r = scan(x->body);
            for (auto& c : x->catches) r |= scan(c.body);
            return r;
        }
        if (dynamic_cast<GoStatement*>(e)) return true;
        if (auto x = dynamic_cast<CallExpr*>(e)) {
            if (x->target == CallExpr::Target::Method || x->target == CallExpr::Target::Dup) return true;
            bool r = scanCallParts(x);
            if (x->function && !x->function->isBuiltin && isThrowing(x->function)) r = true;
            if (x->function && (x->function->cancellable || x->function->intrinsic)) r = true;
            return r;
        }
        if (auto x = dynamic_cast<VariableExpr*>(e)) {
            if (hasAtomicInProgram_ &&
                (x->binding == VariableExpr::Binding::Global || x->binding == VariableExpr::Binding::Field))
                return true;
            return false;
        }
        if (auto x = dynamic_cast<BinaryExpr*>(e)) {
            TokEnum op = x->opToken->tokenType;
            if (op == TokEnum::DIV || op == TokEnum::MOD || op == TokEnum::DIV_ASS || op == TokEnum::MOD_ASS ||
                op == TokEnum::TILDE || op == TokEnum::TILDE_ASS)
                return true;
            return scan(x->left) | scan(x->right);
        }
        if (auto x = dynamic_cast<UnaryExpr*>(e)) return scan(x->operand);
        if (auto x = dynamic_cast<PostfixExpr*>(e)) return scan(x->left);
        if (dynamic_cast<ArrayAccessExpr*>(e)) return true;
        if (dynamic_cast<ArrayAppendExpr*>(e) || dynamic_cast<ArraySliceExpr*>(e)) return true;
        if (auto x = dynamic_cast<MemberAccessExpr*>(e)) {
            if (x->kind != MemberAccessExpr::Kind::StringLength &&
                x->kind != MemberAccessExpr::Kind::StringByteLength &&
                (x->kind != MemberAccessExpr::Kind::StaticField || hasAtomicInProgram_))
                return true;
            return scan(x->object);
        }
        if (auto x = dynamic_cast<TernaryExpr*>(e)) return scan(x->condition) | scan(x->thenExpr) | scan(x->elseExpr);
        if (auto x = dynamic_cast<ArrayLiteralExpr*>(e)) return scanList(x->elements);
        if (auto x = dynamic_cast<NewExpr*>(e))
            return scanList(x->arguments) | initThrows(x->cls) | (x->ctor && isThrowing(x->ctor));
        if (auto x = dynamic_cast<TypeTestExpr*>(e)) return scan(x->value);
        if (auto x = dynamic_cast<TypeCastExpr*>(e)) {
            if (x->semType.isClass() || (x->expr->semType.isVar() && !x->semType.isVar())) return true;
            return scan(x->expr);
        }
        return false;
    }
    bool scanList(const std::vector<ExprNode*>& list) {
        bool r = false;
        for (ExprNode* e : list) r |= scan(e);
        return r;
    }
    bool scanCallParts(CallExpr* c) {
        if (!c) return false;
        bool r = scanList(c->arguments);
        if (auto m = dynamic_cast<MemberAccessExpr*>(c->callee)) r |= scan(m->object);
        return r;
    }

    // ------------------------------------------------------------------
    // 继承与方法分派
    // ------------------------------------------------------------------
    ObjectDeclaration* baseOf(ObjectDeclaration* c) {
        if (!c || !c->extends) return nullptr;
        auto it = classes_.find(c->extends->value);
        return it == classes_.end() ? nullptr : it->second;
    }

    static FunctionDeclaration* declaredMethod(ObjectDeclaration* c, const std::string& name) {
        for (ExprNode* member : c->body)
            if (auto m = dynamic_cast<FunctionDeclaration*>(member))
                if (!m->isStatic && m->name->value == name) return m;
        return nullptr;
    }

    // 类 c 调用名为 name 的实例方法时实际使用的实现(沿继承链向上找)。
    FunctionDeclaration* implFor(ObjectDeclaration* c, const std::string& name) {
        for (; c; c = baseOf(c))
            if (FunctionDeclaration* m = declaredMethod(c, name)) return m;
        return nullptr;
    }

    // 登记每个实例方法的分派表。重写的签名一致性由语义分析保证。
    void buildDispatch() {
        // 对每个实例方法，列出实现不同于它的后代类。
        for (auto& entry : classes_) {
            ObjectDeclaration* owner = entry.second;
            for (ExprNode* member : owner->body) {
                auto m = dynamic_cast<FunctionDeclaration*>(member);
                if (!m || m->isStatic || m->isBuiltin) continue;
                for (auto& other : classes_) {
                    ObjectDeclaration* d = other.second;
                    bool below = false;
                    for (ObjectDeclaration* a = baseOf(d); a; a = baseOf(a)) if (a == owner) { below = true; break; }
                    if (!below) continue;
                    FunctionDeclaration* impl = implFor(d, m->name->value);
                    if (impl && impl != m) dispatch_[m].push_back(std::make_pair(d, impl));
                }
            }
        }
    }

    bool isThrowing(FunctionDeclaration* f) {
        if (throwing_.count(f)) return true;
        auto it = dispatch_.find(f);
        if (it == dispatch_.end()) return false;
        for (auto& t : it->second) if (throwing_.count(t.second)) return true;
        return false;
    }

    // 类及其基类的字段初始化表达式里是否有可能抛出的调用。
    bool initThrows(ObjectDeclaration* cls) {
        for (; cls; cls = baseOf(cls))
            for (ExprNode* member : cls->body)
                if (auto v = dynamic_cast<VarDeclarator*>(member))
                    if (!v->isStatic && scan(v)) return true;
        return false;
    }

    void analyzeThrowing() {
        for (auto& entry : Helper::pkg) {
            for (ExprNode* node : entry.second->body) {
                if (auto fnDecl = dynamic_cast<FunctionDeclaration*>(node)) {
                    allFns_.push_back(fnDecl);
                } else if (auto cls = dynamic_cast<ObjectDeclaration*>(node)) {
                    for (ExprNode* member : cls->body)
                        if (auto m = dynamic_cast<FunctionDeclaration*>(member)) allFns_.push_back(m);
                }
            }
        }
        for (bool changed = true; changed;) {
            changed = false;
            for (FunctionDeclaration* f : allFns_) {
                if (f->isBuiltin || throwing_.count(f)) continue;
                if (scanList(f->body) || scanList(f->baseInitArgs) ||
                    (f->baseCtor && throwing_.count(f->baseCtor)) ||
                    (f->isConstructor && f->owner && initThrows(f->owner))) {
                    throwing_.insert(f);
                    changed = true;
                }
            }
        }
    }

    // ------------------------------------------------------------------
    // 基本构件
    // ------------------------------------------------------------------
    [[noreturn]] void fail(Token* at, const std::string& msg) {
        throw LowerError(fileName_, at ? at->row : line_, at ? at->col : col_, msg);
    }

    void loc(Token* t) { if (t) { line_ = t->row; col_ = t->col; } }

    Inst& add(Op op) {
        Inst in;
        in.op = op;
        in.line = line_;
        in.col = col_;
        in.asyncSafe = asyncAtomicDepth_ == 0;
        if (asyncSafepoints && recordingAsync_ && !asyncSuppression_)
            in.asyncUnwind = unwindAt(scopes_.size());
        fn_.blocks[cur_].insts.push_back(in);
        return fn_.blocks[cur_].insts.back();
    }

    bool terminated() const {
        const auto& v = fn_.blocks[cur_].insts;
        if (v.empty()) return false;
        Op op = v.back().op;
        return op == Op::Ret || op == Op::Jmp || op == Op::Br || op == Op::Trap;
    }

    void jmp(int target) {
        if (terminated()) return;
        add(Op::Jmp).target0 = target;
    }

    void br(Reg cond, int t, int f) {
        Inst& in = add(Op::Br);
        in.a = cond;
        in.target0 = t;
        in.target1 = f;
    }

    int newBlock() { return fn_.newBlock(); }
    void start(int block) { cur_ = block; }

    Reg newReg(VT t) { return fn_.newReg(t); }

    Reg constInt(int64_t v, VT t = VT::Int) {
        Reg r = newReg(t);
        Inst& in = add(Op::Const);
        in.dst = r;
        in.imm = v;
        return r;
    }

    Reg fconst(double v, VT t) {
        Reg r = newReg(t);
        Inst& in = add(Op::FConst);
        in.dst = r;
        in.type = t;
        if (t == VT::F32) {
            float f = static_cast<float>(v);
            uint32_t bits;
            std::memcpy(&bits, &f, 4);
            in.imm = bits;
        } else {
            uint64_t bits;
            std::memcpy(&bits, &v, 8);
            in.imm = static_cast<int64_t>(bits);
        }
        return r;
    }

    Reg symAddr(const std::string& sym, VT t = VT::Int) {
        Reg r = newReg(t);
        Inst& in = add(Op::SymAddr);
        in.dst = r;
        in.sym = sym;
        return r;
    }

    Reg bin(Op op, Reg a, Reg b, VT t = VT::Int) {
        Reg r = newReg(t);
        Inst& in = add(op);
        in.dst = r;
        in.a = a;
        in.b = b;
        in.type = t;
        return r;
    }

    Reg un(Op op, Reg a, VT t = VT::Int) {
        Reg r = newReg(t);
        Inst& in = add(op);
        in.dst = r;
        in.a = a;
        in.type = t;
        return r;
    }

    Reg cmp(Cond cc, Reg a, Reg b) {
        Reg r = newReg(VT::Int);
        Inst& in = add(Op::Cmp);
        in.dst = r;
        in.a = a;
        in.b = b;
        in.cc = cc;
        return r;
    }

    Reg fcmp(Cond cc, Reg a, Reg b, VT t) {
        Reg r = newReg(VT::Int);
        Inst& in = add(Op::FCmp);
        in.dst = r;
        in.a = a;
        in.b = b;
        in.cc = cc;
        in.type = t;
        return r;
    }

    void mov(Reg dst, Reg src) {
        Inst& in = add(Op::Mov);
        in.dst = dst;
        in.a = src;
        in.type = fn_.regTypes[dst];
    }

    void movVal(const Val& dst, const Val& src) {
        if (dst.a != NoReg && fn_.regTypes[dst.a] == VT::VarMeta) {
            Inst& op = add(Op::VarMove); op.dst=dst.a; op.dst2=dst.b; op.a=src.a; op.b=src.b; return;
        }
        mov(dst.a, src.a);
        if (dst.b != NoReg) mov(dst.b, src.b);
    }

    Reg ext(Reg a, ExtKind kind) {
        Reg r = newReg(VT::Int);
        Inst& in = add(Op::Ext);
        in.dst = r;
        in.a = a;
        in.ext = kind;
        return r;
    }

    Reg normalize(Reg r, const Type& t) {
        ExtKind kind;
        return extOf(t, kind) ? ext(r, kind) : r;
    }

    Reg load(Reg base, int64_t off, VT t, uint8_t size, bool isSigned) {
        Reg r = newReg(t);
        Inst& in = add(Op::Load);
        in.dst = r;
        in.a = base;
        in.imm = off;
        in.size = size;
        in.isSigned = isSigned;
        in.type = t;
        return r;
    }

    void store(Reg base, int64_t off, Reg value, uint8_t size) {
        Inst& in = add(Op::Store);
        in.a = base;
        in.imm = off;
        in.b = value;
        in.size = size;
    }

    Reg loadRef(Reg base, int64_t off) {
        Reg r = newReg(VT::Ref);
        Inst& in = add(Op::LoadRef);
        in.dst = r;
        in.a = base;
        in.imm = off;
        return r;
    }

    void storeRef(Reg base, int64_t off, Reg value) {
        Inst& in = add(Op::StoreRef);
        in.a = base;
        in.imm = off;
        in.b = value;
    }

    Reg addImm(Reg base, int64_t off) {
        if (off == 0) return base;
        return bin(Op::Add, base, constInt(off));
    }

    // 调用运行时函数；返回结果寄存器(最多两个)。
    std::pair<Reg, Reg> callRt(const std::string& sym, const std::vector<Reg>& args,
                               int results = 0, VT t0 = VT::Int) {
        Inst& in = add(Op::Call);
        in.callKind = CallKind::Runtime;
        in.sym = sym;
        in.args = args;
        std::pair<Reg, Reg> out(NoReg, NoReg);
        if (results >= 1) out.first = fn_.newReg(t0);
        // newReg 可能使 in 引用失效(regTypes 与 blocks 是不同容器，这里引用仍然有效)
        fn_.blocks[cur_].insts.back().dst = out.first;
        if (sym == "cm_alloc" || sym == "cm_alloc_array") checkPending();
        return out;
    }

    // 带一个输出 CmStr 的运行时调用：out 指针是紧接着的 SlotAddr。
    Val callRtStr(const std::string& sym, std::vector<Reg> args) {
        Reg addr = allocStackBuf(16);
        args.insert(args.begin(), addr);
        callRt(sym, args);
        Val v;
        v.a = load(addr, 0, VT::Ref, 8, false);
        v.b = load(addr, 8, VT::Int, 8, true);
        return v;
    }

    // ------------------------------------------------------------------
    // 数据：字符串字面量、源码位置、描述符
    // ------------------------------------------------------------------
    std::string addData(DataItem item) {
        std::string name = item.name;
        if (!dataNames_.count(name)) {
            dataNames_[name] = true;
            mod.data.push_back(std::move(item));
        }
        return name;
    }

    std::string stringSym(const std::string& text, bool nulTerminate = false) {
        std::string key = text + (nulTerminate ? std::string("\1z") : std::string("\1n"));
        auto it = strLits_.find(key);
        if (it != strLits_.end()) return it->second;
        DataItem d;
        d.name = "cm$str$" + std::to_string(strLits_.size());
        d.align = 1;
        d.bytes.assign(text.begin(), text.end());
        d.bytes.push_back(0);   // 末尾补 0，便于传给 C
        strLits_[key] = d.name;
        addData(d);
        return strLits_[key];
    }

    // 生成 CmSrcLoc 并返回其地址寄存器。
    Reg locAddr(Token* at) {
        DataItem d;
        d.name = "cm$loc$" + std::to_string(locCounter_++);
        d.align = 8;
        d.bytes.assign(24, 0);
        uint32_t line = at ? at->row : line_, col = at ? at->col : col_;
        std::memcpy(&d.bytes[8], &line, 4);
        std::memcpy(&d.bytes[12], &col, 4);
        DataReloc r0; r0.offset = 0; r0.symbol = stringSym(fileName_, true);
        DataReloc r1; r1.offset = 16; r1.symbol = stringSym(fn_.display, true);
        d.relocs.push_back(r0);
        d.relocs.push_back(r1);
        std::string sym = addData(d);
        return symAddr(sym);
    }

    void panic(int kind, Token* at) {
        Reg l = locAddr(at);
        callRt("cm_panic", {constInt(kind), l});
        jmp(unwindAt(scopes_.size()));
    }

    // 位图描述符：nbits 个字，bits 的每个字节按小端位序。
    std::string descSym(const std::string& name, const std::vector<bool>& words, const std::vector<bool>& values = {}) {
        std::string bitsName = name + "$bits";
        DataItem bits;
        bits.name = bitsName;
        bits.align = 1;
        const size_t bytes = (words.size()+7)/8;
        const bool tagged = std::find(values.begin(),values.end(),true) != values.end();
        bits.bytes.assign(bytes * (tagged ? 2 : 1) + 1,0);
        if (tagged) for (size_t i=0;i<values.size();++i) if (values[i]) bits.bytes[bytes+i/8] |= static_cast<uint8_t>(1u << (i%8));
        for (size_t i = 0; i < words.size(); ++i)
            if (words[i]) bits.bytes[i / 8] |= static_cast<uint8_t>(1u << (i % 8));
        addData(bits);
        DataItem d;
        d.name = name;
        d.align = 8;
        d.bytes.assign(16, 0);
        uint32_t n = static_cast<uint32_t>(words.size());
        std::memcpy(&d.bytes[0], &n, 4);
        if (tagged) d.bytes[4] = 1;
        DataReloc r; r.offset = 8; r.symbol = bitsName;
        d.relocs.push_back(r);
        return addData(d);
    }

    // 数组元素存储的扫描描述符；标量元素返回空串。
    std::string elementDesc(const Type& elem) {
        if (elem.isVar()) return descSym("cm$desc$var", {false,false}, {true,false});
        if (isStr(elem)) return descSym("cm$desc$str", {true, false});
        if (isRefType(elem)) return descSym("cm$desc$ref", {true});
        return "";
    }

    // ------------------------------------------------------------------
    // 类布局
    // ------------------------------------------------------------------
    ObjectDeclaration* classNamed(const std::string& name, Token* at) {
        auto it = classes_.find(name);
        if (it == classes_.end()) fail(at, "未声明的类 " + name);
        return it->second;
    }

    const ClassLayout& layoutOf(ObjectDeclaration* cls) {
        auto it = layouts_.find(cls);
        if (it != layouts_.end()) return *it->second;
        std::unique_ptr<ClassLayout> L(new ClassLayout());
        L->decl = cls;
        L->id = nextClassId_++;
        L->valueWords.push_back(false);
        L->refWords.push_back(false);   // 第 0 个字（对象头），不是引用
        if (cls->extends) {
            const ClassLayout& base = layoutOf(classNamed(cls->extends->value, cls->extends));
            L->base = &base;
            L->fields = base.fields;
            L->words = base.words;
            L->refWords = base.refWords;
            L->valueWords = base.valueWords;
        }
        for (ExprNode* member : cls->body) {
            auto v = dynamic_cast<VarDeclarator*>(member);
            if (!v || v->isStatic) continue;
            Type t = v->semType;
            int width = (t.isVar() || isStr(t)) ? 2 : 1;
            L->fields.push_back(std::make_pair(v, L->words));
            L->words += width;
            L->refWords.push_back(isStr(t) || isRefType(t));
            if (width == 2) L->refWords.push_back(false);
            L->valueWords.resize(L->words,false);
            if (t.isVar()) L->valueWords[L->words-width] = true;
        }
        ClassLayout* raw = L.get();
        layouts_[cls] = std::move(L);
        return *raw;
    }

    int fieldWord(ObjectDeclaration* owner, VarDeclarator* field, Token* at) {
        const ClassLayout& L = layoutOf(owner);
        for (auto& f : L.fields)
            if (f.first == field) return f.second;
        fail(at, "字段不属于该类");
    }

    std::string classInfoSym(ObjectDeclaration* cls) {
        layoutOf(cls);
        return "cm$class$" + cls->name->value;
    }

    void emitClassData() {
        // 新增的类可能在 layoutOf 里被递归建立，先复制一份快照。
        std::vector<ObjectDeclaration*> all;
        for (auto& e : layouts_) all.push_back(e.first);
        for (ObjectDeclaration* cls : all) {
            const ClassLayout& L = layoutOf(cls);
            std::string name = "cm$class$" + cls->name->value;
            std::string layoutName = descSym(name + "$layout", L.refWords,L.valueWords);
            // CmClassInfo 布局：layout(16) base(8) id(4)+填充(4) name(8)
            DataItem d;
            d.name = name;
            d.align = 8;
            d.exported = true;
            d.bytes.assign(40, 0);
            uint32_t n = static_cast<uint32_t>(L.refWords.size());
            std::memcpy(&d.bytes[0], &n, 4);
            if (std::find(L.valueWords.begin(),L.valueWords.end(),true) != L.valueWords.end()) d.bytes[4] = 1;
            DataReloc bitsReloc; bitsReloc.offset = 8; bitsReloc.symbol = layoutName + "$bits";
            d.relocs.push_back(bitsReloc);
            if (L.base) {
                DataReloc baseReloc; baseReloc.offset = 16;
                baseReloc.symbol = "cm$class$" + L.base->decl->name->value;
                d.relocs.push_back(baseReloc);
            }
            uint32_t id = static_cast<uint32_t>(L.id);
            std::memcpy(&d.bytes[24], &id, 4);
            DataReloc nameReloc; nameReloc.offset = 32; nameReloc.symbol = stringSym(cls->name->value, true);
            d.relocs.push_back(nameReloc);
            if (dataNames_.count(name)) {
                for (auto& item : mod.data) if (item.name == name) { item = d; break; }
            } else {
                addData(d);
            }
        }
    }

    // ------------------------------------------------------------------
    // 类型与值
    // ------------------------------------------------------------------
    Val newVal(const Type& t) {
        Val v;
        if (t.isVar()) { v.a = newReg(VT::VarMeta); v.b = newReg(VT::Int); }
        else if (isStr(t)) { v.a = newReg(VT::Ref); v.b = newReg(VT::Int); }
        else v.a = newReg(vtOf(t));
        return v;
    }

    Val zeroVal(const Type& t) {
        Val v = newVal(t);
        if (t.isVar()) {
            mov(v.a,constInt(0)); mov(v.b,constInt(0));
        } else if (isStr(t)) {
            Inst& i1 = add(Op::Const); i1.dst = v.a; i1.imm = 0;
            Inst& i2 = add(Op::Const); i2.dst = v.b; i2.imm = 0;
        } else if (t.isFloat()) {
            Reg c = fconst(0.0, vtOf(t));
            mov(v.a, c);
        } else {
            Inst& i1 = add(Op::Const); i1.dst = v.a; i1.imm = 0;
        }
        return v;
    }

    // 转成 0/1 的条件值。
    Reg truth(const Val& v, const Type& t) {
        if (isStr(t)) return cmp(Cond::Ne, v.b, constInt(0));
        if (t.isFloat()) return fcmp(Cond::Ne, v.a, fconst(0.0, vtOf(t)), vtOf(t));
        return cmp(Cond::Ne, v.a, constInt(0));
    }

    // 浮点转整数：截断后的值必须落在目标整数范围内；NaN 与无穷大同样非法。
    // 合法条件等价于 lo < v < hi(开区间)，其中 lo = 最小值 - 1、hi = 最大值 + 1。
    // 有符号 64 位的下界 -2^63 - 1 不能精确表示，改用闭区间 v >= -2^63。
    void checkFloatToInt(const Val& v, const Type& from, const Type& to, Token* at) {
        VT ft = vtOf(from);
        int bits = to.integerBits();
        bool uns = to.isUnsigned();
        double hi = std::ldexp(1.0, uns ? bits : bits - 1);
        double lo = uns ? -1.0 : -std::ldexp(1.0, bits - 1) - 1.0;
        bool loInclusive = false;
        if (!uns && bits == 64) {
            lo = -std::ldexp(1.0, 63);
            loInclusive = true;
        } else if (ft == VT::F32 && static_cast<double>(static_cast<float>(lo)) != lo) {
            // float 无法精确表示 -2^(b-1)-1，此时 float 在该量级的间隔大于 1，闭区间等价。
            lo = -std::ldexp(1.0, bits - 1);
            loInclusive = true;
        }
        int hiB = newBlock(), okB = newBlock(), badB = newBlock();
        br(fcmp(loInclusive ? Cond::SGe : Cond::SGt, v.a, fconst(lo, ft), ft), hiB, badB);
        start(hiB);
        br(fcmp(Cond::SLt, v.a, fconst(hi, ft), ft), okB, badB);
        start(badB);
        panic(CM_ERR_BAD_CONVERSION, at);
        start(okB);
    }

    static int varTag(const Type& t) {
        switch (t.kind) {
            case TokEnum::type_bool: return CM_VAR_BOOL;
            case TokEnum::type_char: return CM_VAR_CHAR;
            case TokEnum::type_wchar: return CM_VAR_WCHAR;
            case TokEnum::type_int8: return CM_VAR_I8;
            case TokEnum::type_uint8: return CM_VAR_U8;
            case TokEnum::type_int16: return CM_VAR_I16;
            case TokEnum::type_uint16: return CM_VAR_U16;
            case TokEnum::type_int: return CM_VAR_I32;
            case TokEnum::type_uint: return CM_VAR_U32;
            case TokEnum::type_int64: return CM_VAR_I64;
            case TokEnum::type_uint64: return CM_VAR_U64;
            case TokEnum::type_float: return CM_VAR_F32;
            case TokEnum::type_double: return CM_VAR_F64;
            case TokEnum::type_string: return CM_VAR_STRING;
            default: return CM_VAR_NULL;
        }
    }

    Val convert(const Val& v, const Type& from, const Type& to, Token* at = nullptr) {
        if (from == to) return v;
        if (from.isNull()) return zeroVal(to);
        if (to.isVar()) {
            Val out = zeroVal(to);
            if (from.isString()) {
                auto literal = literalStrings_.find(v.a);
                if (literal != literalStrings_.end()) {
                    const std::string& text = literal->second;
                    if (text.size() <= 14) {
                        auto encoded = runtime::value::Value::shortString(text.data(),text.size());
                        movVal(out,{constInt(static_cast<int64_t>(encoded.meta)),constInt(static_cast<int64_t>(encoded.payload))});
                    } else {
                        DataItem descriptor;
                        std::string bytes = stringSym(text);
                        descriptor.name = bytes + "$var";
                        descriptor.align = 8;
                        descriptor.bytes.assign(16,0);
                        uint64_t length = text.size();
                        std::memcpy(descriptor.bytes.data()+8,&length,8);
                        DataReloc data; data.offset=0; data.symbol=bytes;
                        descriptor.relocs.push_back(data);
                        Reg object = symAddr(addData(descriptor),VT::Ref);
                        uint64_t meta = CM_VAR_STRING | (uint64_t(runtime::value::Representation::Reference)<<8);
                        movVal(out,{constInt(static_cast<int64_t>(meta)),object});
                    }
                    return out;
                }
                Reg buf = allocStackBuf(16);
                callRt("cm_var_box_string",{buf,v.a,v.b});
                movVal(out,loadBufVal(buf,to,false));
                checkPending();
            } else {
                mov(out.a,constInt(varTag(from)));
                if (from.kind == TokEnum::type_float) mov(out.b,ext(v.a,ExtKind::Z32));
                else mov(out.b,v.a);
            }
            return out;
        }
        if (from.isVar()) {
            int ok = newBlock(), bad = newBlock();
            br(cmp(Cond::Eq,bin(Op::And,v.a,constInt(255)),constInt(varTag(to))),ok,bad);
            start(bad); panic(CM_ERR_VAR_TYPE,at); start(ok);
            Val out = newVal(to);
            if (to.isString()) {
                Reg buf = allocStackBuf(16);
                callRt("cm_var_unbox_string",{buf,v.a,v.b,locAddr(at)});
                movVal(out,loadBufVal(buf,to,false)); checkPending();
            }
            else mov(out.a,v.b);
            return out;
        }
        if (isStr(to) || isStr(from)) return v;   // 语义分析已保证兼容
        if (to.isBool() && !from.isBool() && from.isNumeric()) {
            Val r;
            r.a = truth(v, from);
            return r;
        }
        Val r;
        if (to.isFloat()) {
            VT dt = vtOf(to);
            if (from.isFloat()) {
                if (vtOf(from) == dt) return v;
                r.a = newReg(dt);
                Inst& in = add(Op::CvtF2F);
                in.dst = r.a; in.a = v.a; in.type = dt; in.srcType = vtOf(from);
                return r;
            }
            r.a = newReg(dt);
            Inst& in = add(from.isUnsigned() && from.integerBits() == 64 ? Op::CvtUI2F : Op::CvtSI2F);
            in.dst = r.a; in.a = v.a; in.type = dt;
            return r;
        }
        if (from.isFloat()) {
            checkFloatToInt(v, from, to, at);
            VT ft = vtOf(from);
            auto f2si = [&](Reg x) {
                Reg i = newReg(VT::Int);
                Inst& in = add(Op::CvtF2SI);
                in.dst = i; in.a = x; in.srcType = ft;
                return i;
            };
            if (to.isUnsigned() && to.integerBits() == 64) {
                // uint64 的上半段(2^63 .. 2^64)：先减 2^63 再按有符号转换，结果加回 2^63。
                Reg res = newReg(VT::Int);
                int hiB = newBlock(), loB = newBlock(), joinB = newBlock();
                br(fcmp(Cond::SGe, v.a, fconst(9223372036854775808.0, ft), ft), hiB, loB);
                start(hiB);
                Reg shifted = f2si(bin(Op::FSub, v.a, fconst(9223372036854775808.0, ft), ft));
                mov(res, bin(Op::Add, shifted, constInt(INT64_MIN)));
                jmp(joinB);
                start(loB);
                mov(res, f2si(v.a));
                jmp(joinB);
                start(joinB);
                r.a = res;
                return r;
            }
            r.a = normalize(f2si(v.a), to);
            return r;
        }
        if (from.isChar() && to.isWchar()) {
            // 单字节转 wchar：ASCII 保留，其余为 U+0000。
            Reg neg = cmp(Cond::SLt, v.a, constInt(0));
            Reg mask = bin(Op::Sub, neg, constInt(1));
            r.a = bin(Op::And, v.a, mask);
            return r;
        }
        if (to.isWchar() && from.isInteger()) {
            // 整数转 wchar：必须是合法 Unicode 标量(0..0x10FFFF 且不是代理项)，否则抛出可捕获的运行时错误。
            int chk2 = newBlock(), okB = newBlock(), badB = newBlock();
            br(cmp(Cond::ULe, v.a, constInt(0x10FFFF)), chk2, badB);
            start(chk2);
            Reg d = bin(Op::Sub, v.a, constInt(0xD800));
            br(cmp(Cond::UGt, d, constInt(0x7FF)), okB, badB);
            start(badB);
            panic(CM_ERR_BAD_SCALAR, at);
            start(okB);
            r.a = normalize(v.a, to);
            return r;
        }
        if ((from.isInteger() || from.isWchar()) && (to.isInteger() || to.isWchar())) {
            r.a = normalize(v.a, to);
            return r;
        }
        if (to.isClass() && from.isClass() && to.name != from.name && !isUpcast(from, to)) {
            // 向下转换：运行时检查。
            ObjectDeclaration* target = classNamed(to.name, at);
            Reg l = locAddr(at);
            Reg info = symAddr(classInfoSym(target));
            auto res = callRt("cm_cast_check", {v.a, info, l}, 1, VT::Ref);
            checkPending();
            r.a = res.first;
            return r;
        }
        return v;   // 引用的向上转换、同类数组等不改变表示
    }

    bool isUpcast(const Type& from, const Type& to) {
        auto it = classes_.find(from.name);
        ObjectDeclaration* c = it == classes_.end() ? nullptr : it->second;
        while (c && c->extends) {
            if (c->extends->value == to.name) return true;
            auto n = classes_.find(c->extends->value);
            c = n == classes_.end() ? nullptr : n->second;
        }
        return false;
    }

    // ------------------------------------------------------------------
    // 数组
    // ------------------------------------------------------------------
    void nullCheck(Reg ref, Token* at) {
        int ok = newBlock(), bad = newBlock();
        br(cmp(Cond::Ne, ref, constInt(0)), ok, bad);
        start(bad);
        panic(CM_ERR_NULL_REF, at);
        start(ok);
    }

    // 为 arrType 分配容量为 cap、长度为 0 的数组对象。
    Reg allocArray(const Type& arrType, Reg cap) {
        Type elem = arrType.element();
        std::string desc = descSym("cm$desc$array", {true, false, false});
        Reg descAddr = symAddr(desc);
        auto obj = callRt("cm_alloc", {constInt(24), descAddr}, 1, VT::Ref);
        Reg elemDesc = elementDesc(elem).empty() ? constInt(0) : symAddr(elementDesc(elem));
        auto data = callRt("cm_alloc_array", {constInt(elementSize(elem)), cap, elemDesc}, 1, VT::Ref);
        storeRef(obj.first, 0, data.first);
        store(obj.first, 8, constInt(0), 8);
        store(obj.first, 16, cap, 8);
        return obj.first;
    }

    // 元素地址：data + idx * size，idx 已通过边界检查。
    Reg elementAddr(Reg arr, Reg idx, const Type& elem) {
        Reg data = loadRef(arr, 0);
        Reg offset = bin(Op::Mul, idx, constInt(elementSize(elem)));
        return bin(Op::Add, data, offset);
    }

    // 声明容量：数字字面量，省略时默认 32；初始化元素放不下时按翻倍扩容。
    static int64_t declaredCapacity(const std::vector<ExprNode*>& dims, size_t level, size_t initCount) {
        uint64_t cap = 32;
        if (level < dims.size() && dims[level]) {
            if (auto* dl = dynamic_cast<LiteralExpr*>(dims[level])) {
                uint64_t n = 0;
                if (parseIntegerLiteralValue(dl->token, n) && n > 0) cap = n;
            }
        }
        while (cap < initCount) cap *= 2;
        return static_cast<int64_t>(cap);
    }

    // 对数组类型 arrType 递归创建。dims 是声明里各维的容量字面量(可为空指针)，lit 是可选的初始化列表。
    // 新数组长度为 0，只有初始化列表里的元素计入长度；多维数组不预先创建内层数组。
    Reg makeArray(const Type& arrType, const std::vector<ExprNode*>& dims, size_t level,
                  ArrayLiteralExpr* lit, Token* at) {
        Type elem = arrType.element();
        size_t n = lit ? lit->elements.size() : 0;
        Reg arr = allocArray(arrType, constInt(declaredCapacity(dims, level, n)));
        if (lit) {
            for (size_t i = 0; i < n; ++i) {
                ExprNode* el = lit->elements[i];
                Reg idx = constInt(static_cast<int64_t>(i));
                if (elem.isArray()) {
                    Reg sub;
                    if (auto subLit = dynamic_cast<ArrayLiteralExpr*>(el))
                        sub = makeArray(elem, dims, level + 1, subLit, at);
                    else
                        sub = convert(lowerExpr(el), el->semType, elem, at).a;
                    Reg addr = elementAddr(arr, idx, elem);
                    storeRef(addr, 0, sub);
                } else {
                    Val v = convert(lowerExpr(el), el->semType, elem, at);
                    Reg addr = elementAddr(arr, idx, elem);
                    storeElement(addr, elem, v, true);
                }
            }
            store(arr, 8, constInt(static_cast<int64_t>(n)), 8);
        }
        return arr;
    }

    // ------------------------------------------------------------------
    // 内存读写：Memory 左值
    // ------------------------------------------------------------------
    Val memLoad(Reg base, int64_t off, const Type& t, bool elementMode) {
        Val v;
        if (t.isVar()) {
            Reg buf = allocStackBuf(16);
            callRt("cm_var_load",{buf,addImm(base,off)});
            v = loadBufVal(buf,t,elementMode); checkPending();
        } else if (isStr(t)) {
            v.a = loadRef(base, off);
            v.b = load(base, off + 8, VT::Int, 8, true);
        } else if (isRefType(t)) {
            v.a = loadRef(base, off);
        } else if (t.isFloat()) {
            VT vt = vtOf(t);
            v.a = load(base, off, vt, vt == VT::F32 ? 4 : 8, false);
        } else if (elementMode) {
            v.a = load(base, off, VT::Int, static_cast<uint8_t>(elementSize(t)), signedLoad(t));
        } else {
            v.a = load(base, off, VT::Int, 8, true);
        }
        return v;
    }

    void memStore(Reg base, int64_t off, const Val& v, const Type& t, bool elementMode) {
        if (t.isVar()) {
            callRt("cm_var_store",{addImm(base,off),v.a,v.b}); checkPending();
        } else if (isStr(t)) {
            storeRef(base, off, v.a);
            store(base, off + 8, v.b, 8);
        } else if (isRefType(t)) {
            storeRef(base, off, v.a);
        } else if (t.isFloat()) {
            VT vt = vtOf(t);
            store(base, off, v.a, vt == VT::F32 ? 4 : 8);
        } else if (elementMode) {
            store(base, off, v.a, static_cast<uint8_t>(elementSize(t)));
        } else {
            store(base, off, v.a, 8);
        }
    }

    void storeElement(Reg addr, const Type& elem, const Val& v, bool) {
        memStore(addr, 0, v, elem, true);
    }

    // ------------------------------------------------------------------
    // 左值
    // ------------------------------------------------------------------
    LV lowerLValue(ExprNode* e) {
        LV lv;
        lv.type = e->semType;
        if (auto v = dynamic_cast<VariableExpr*>(e)) {
            loc(v->token);
            switch (v->binding) {
                case VariableExpr::Binding::Local:
                    lv.kind = LV::Register;
                    lv.val = localVal(v->decl, v->token);
                    return lv;
                case VariableExpr::Binding::Param:
                    lv.kind = LV::Register;
                    lv.val = params_.at(static_cast<size_t>(v->paramIndex));
                    return lv;
                case VariableExpr::Binding::Global:
                    lv.kind = LV::Memory;
                    lv.base = symAddr(globalSym(v->decl));
                    lv.at = v->token;
                    return lv;
                case VariableExpr::Binding::Field: {
                    if (v->decl->isStatic) {
                        lv.kind = LV::Memory;
                        lv.base = symAddr(staticSym(v->decl));
                        lv.at = v->token;
                        return lv;
                    }
                    if (thisVal_.a == NoReg || (curDecl_ && curDecl_->isStatic))
                        fail(v->token, "静态方法中不能直接使用实例字段");
                    ObjectDeclaration* owner = declaringClass(curDecl_->owner, v->decl);
                    lv.kind = LV::Memory;
                    lv.base = thisVal_.a;
                    lv.offset = 8 * fieldWord(owner, v->decl, v->token);
                    lv.at = v->token;
                    return lv;
                }
                default:
                    fail(v->token, "不能赋值给 " + v->token->value);
            }
        }
        if (auto m = dynamic_cast<MemberAccessExpr*>(e)) {
            loc(m->memberName);
            if (m->kind == MemberAccessExpr::Kind::StaticField && m->field) {
                lv.kind = LV::Memory;
                lv.base = symAddr(staticSym(m->field));
                lv.at = m->memberName;
                return lv;
            }
            if (m->kind != MemberAccessExpr::Kind::Field || !m->field)
                fail(m->memberName, "不能赋值给 " + m->memberName->value);
            Val obj = lowerExpr(m->object);
            nullCheck(obj.a, m->memberName);
            lv.kind = LV::Memory;
            lv.base = obj.a;
            lv.offset = 8 * fieldWord(m->owner, m->field, m->memberName);
            lv.at = m->memberName;
            return lv;
        }
        if (auto a = dynamic_cast<ArrayAccessExpr*>(e)) {
            Type arrT = a->array->semType;
            if (!arrT.isArray()) fail(nullptr, "不能按下标赋值");
            Val arr = lowerExpr(a->array);
            Val idx = lowerExpr(a->index);
            Reg i = convert(idx, a->index->semType, Type::integer64()).a;
            lv.kind = hasAtomicInProgram_ ? LV::SharedArrayElem : LV::ArrayElem;
            lv.arrReg = arr.a;
            lv.idxReg = i;
            lv.at = a->bracket;
            return lv;
        }
        fail(nullptr, "赋值左侧不是可写位置");
    }

    ObjectDeclaration* declaringClass(ObjectDeclaration* start, VarDeclarator* field) {
        ObjectDeclaration* c = start;
        while (c) {
            for (ExprNode* m : c->body) if (m == field) return c;
            if (!c->extends) break;
            auto it = classes_.find(c->extends->value);
            c = it == classes_.end() ? nullptr : it->second;
        }
        fail(nullptr, "找不到字段所属的类");
    }

    static int sharedRefKind(const Type& t) {
        if (t.isVar()) return 3;
        if (isStr(t)) return 2;
        if (isRefType(t)) return 1;
        return 0;
    }

    static uint32_t sharedSlotSize(const Type& t, bool elementMode) {
        if (t.isVar()) return 16;
        if (isStr(t)) return 16;
        if (isRefType(t)) return 8;
        if (t.isFloat()) return vtOf(t) == VT::F32 ? 4 : 8;
        if (elementMode) return elementSize(t);
        return 8;
    }

    Reg allocStackBuf(uint32_t bytes) {
        int slot = fn_.newSlot(bytes < 8 ? 8 : bytes);
        // Runtime-call stack checks can move this frame after SlotAddr.
        // Publish the address as a pointer so stack relocation updates it;
        // the heap scanner ignores pointers into language stacks.
        Reg addr = newReg(VT::Ref);
        Inst& sa = add(Op::SlotAddr);
        sa.dst = addr;
        sa.imm = slot;
        return addr;
    }

    Val loadBufVal(Reg bufAddr, const Type& t, bool elementMode) {
        // Native output buffers are not frame-map roots. Publish the complete
        // value before allowing GC or scheduling at a generated instruction.
        AsyncSuppress atomic(asyncAtomicDepth_);
        Val v;
        if (t.isVar()) {
            v = newVal(t);
            Reg meta = load(bufAddr,0,VT::Int,8,false);
            Reg payload = load(bufAddr,8,VT::Int,8,false);
            movVal(v,{meta,payload});
        } else if (isStr(t)) {
            v.a = load(bufAddr, 0, VT::Ref, 8, false);
            v.b = load(bufAddr, 8, VT::Int, 8, true);
        } else if (isRefType(t)) {
            v.a = load(bufAddr, 0, VT::Ref, 8, false);
        } else if (t.isFloat()) {
            VT vt = vtOf(t);
            v.a = load(bufAddr, 0, vt, vt == VT::F32 ? 4 : 8, false);
        } else if (elementMode) {
            v.a = load(bufAddr, 0, VT::Int, static_cast<uint8_t>(elementSize(t)), signedLoad(t));
        } else {
            v.a = load(bufAddr, 0, VT::Int, 8, true);
        }
        return v;
    }

    void storeBufVal(Reg bufAddr, const Val& v, const Type& t, bool elementMode) {
        if (t.isVar()) {
            store(bufAddr,0,v.a,8); store(bufAddr,8,v.b,8);
        } else if (isStr(t)) {
            store(bufAddr, 0, v.a, 8);
            store(bufAddr, 8, v.b, 8);
        } else if (isRefType(t)) {
            store(bufAddr, 0, v.a, 8);
        } else if (t.isFloat()) {
            VT vt = vtOf(t);
            store(bufAddr, 0, v.a, vt == VT::F32 ? 4 : 8);
        } else if (elementMode) {
            store(bufAddr, 0, v.a, static_cast<uint8_t>(elementSize(t)));
        } else {
            store(bufAddr, 0, v.a, 8);
        }
    }

    Val sharedArrayElemLoad(Reg arr, Reg idx, const Type& elem, Token* at) {
        uint32_t sz = sharedSlotSize(elem, true);
        int rk = sharedRefKind(elem);
        Reg buf = allocStackBuf(sz);
        callRt("cm_shared_array_read", {arr, idx, buf, constInt(sz), constInt(rk), locAddr(at)});
        Val result = loadBufVal(buf,elem,true);
        checkPending(); return result;
    }

    void sharedArrayElemStore(Reg arr, Reg idx, const Val& v, const Type& elem, Token* at) {
        uint32_t sz = sharedSlotSize(elem, true);
        int rk = sharedRefKind(elem);
        Reg buf = allocStackBuf(sz);
        storeBufVal(buf, v, elem, true);
        callRt("cm_shared_array_write", {arr, idx, buf, constInt(sz), constInt(rk), locAddr(at)});
        checkPending();
    }

    Val readLV(const LV& lv) {
        if (lv.kind == LV::Register) return lv.val;
        if (lv.kind == LV::SharedArrayElem) {
            return sharedArrayElemLoad(lv.arrReg, lv.idxReg, lv.type, lv.at);
        }
        if (lv.kind == LV::ArrayElem) {
            // 下标不小于长度时读到元素类型的零值；数据地址在读取时才取，扩容后不会用旧地址。
            nullCheck(lv.arrReg, lv.at);
            Reg len = load(lv.arrReg, 8, VT::Int, 8, false);
            Val result = newVal(lv.type);
            int in = newBlock(), out = newBlock(), done = newBlock();
            br(cmp(Cond::ULt, lv.idxReg, len), in, out);
            start(in);
            Reg addr = elementAddr(lv.arrReg, lv.idxReg, lv.type);
            movVal(result, memLoad(addr, 0, lv.type, true));
            jmp(done);
            start(out);
            movVal(result, zeroVal(lv.type));
            jmp(done);
            start(done);
            return result;
        }
        if (hasAtomicInProgram_) {
            uint32_t sz = sharedSlotSize(lv.type, lv.elementMode);
            int rk = sharedRefKind(lv.type);
            Reg buf = allocStackBuf(sz);
            Reg addr = addImm(lv.base, lv.offset);
            callRt("cm_shared_read", {addr, buf, constInt(sz), constInt(rk)});
            Val result = loadBufVal(buf,lv.type,lv.elementMode);
            checkPending(); return result;
        }
        return memLoad(lv.base, lv.offset, lv.type, lv.elementMode);
    }

    void writeLV(const LV& lv, const Val& v) {
        if (lv.kind == LV::Register) { movVal(lv.val, v); return; }
        if (lv.kind == LV::SharedArrayElem) {
            sharedArrayElemStore(lv.arrReg, lv.idxReg, v, lv.type, lv.at);
            return;
        }
        if (lv.kind == LV::ArrayElem) {
            // 写入必须在容量以内；写到长度及之后会把长度扩到 idx + 1。
            nullCheck(lv.arrReg, lv.at);
            Reg cap = load(lv.arrReg, 16, VT::Int, 8, false);
            int ok = newBlock(), bad = newBlock();
            br(cmp(Cond::ULt, lv.idxReg, cap), ok, bad);
            start(bad);
            panic(CM_ERR_BOUNDS, lv.at);
            start(ok);
            Reg len = load(lv.arrReg, 8, VT::Int, 8, false);
            int grow = newBlock(), put = newBlock();
            br(cmp(Cond::ULt, lv.idxReg, len), put, grow);
            start(grow);
            store(lv.arrReg, 8, bin(Op::Add, lv.idxReg, constInt(1)), 8);
            jmp(put);
            start(put);
            Reg addr = elementAddr(lv.arrReg, lv.idxReg, lv.type);
            memStore(addr, 0, v, lv.type, true);
            return;
        }
        if (hasAtomicInProgram_) {
            uint32_t sz = sharedSlotSize(lv.type, lv.elementMode);
            int rk = sharedRefKind(lv.type);
            Reg buf = allocStackBuf(sz);
            storeBufVal(buf, v, lv.type, lv.elementMode);
            Reg addr = addImm(lv.base, lv.offset);
            callRt("cm_shared_write", {addr, buf, constInt(sz), constInt(rk), locAddr(lv.at)});
            checkPending();
            return;
        }
        memStore(lv.base, lv.offset, v, lv.type, lv.elementMode);
    }

    Val localVal(VarDeclarator* d, Token* at) {
        auto it = locals_.find(d);
        if (it != locals_.end()) return it->second;
        // 变量在声明之前被使用(循环内回到前面的块)：先建立，声明处会复用。
        Val v = newVal(d->semType);
        locals_[d] = v;
        (void)at;
        return v;
    }

    // 类静态字段：和全局变量一样放在数据段，符号名带类名。
    std::string staticSym(VarDeclarator* d) {
        std::string sym = "cm$sf$" + d->owner->name->value + "$" + d->name->value;
        if (!globalSyms_.count(sym)) {
            globalSyms_.insert(sym);
            DataItem item;
            item.name = sym;
            item.writable = true;
            item.align = 8;
            item.bytes.assign((d->semType.isVar() || isStr(d->semType)) ? 16 : 8, 0);
            item.exported = true;
            addData(item);
        }
        return sym;
    }

    std::string globalSym(VarDeclarator* d) {
        std::string sym = "cm$g$" + (d->module.empty() ? std::string() : d->module + "$") + d->name->value;
        if (!globalSyms_.count(sym)) {
            globalSyms_.insert(sym);
            DataItem item;
            item.name = sym;
            item.writable = true;
            item.align = 8;
            item.bytes.assign((d->semType.isVar() || isStr(d->semType)) ? 16 : 8, 0);
            item.exported = true;
            addData(item);
        }
        return sym;
    }

    // ------------------------------------------------------------------
    // 表达式
    // ------------------------------------------------------------------
    Val lowerExpr(ExprNode* e) {
        if (auto x = dynamic_cast<TypeTestExpr*>(e)) {
            Val v = lowerExpr(x->value);
            Reg kind = x->value->semType.isVar() ? bin(Op::And,v.a,constInt(255)) : v.a;
            return {cmp(Cond::Eq,kind,constInt(x->target->tokenType == TokEnum::NULL_VALUE ? CM_VAR_NULL : varTag(Type::fromToken(x->target))))};
        }
        if (auto x = dynamic_cast<LiteralExpr*>(e)) return lowerLiteral(x);
        if (auto x = dynamic_cast<VariableExpr*>(e)) return lowerVariable(x);
        if (auto x = dynamic_cast<BinaryExpr*>(e)) return lowerBinary(x);
        if (auto x = dynamic_cast<UnaryExpr*>(e)) return lowerUnary(x);
        if (auto x = dynamic_cast<PostfixExpr*>(e)) return lowerPostfix(x);
        if (auto x = dynamic_cast<CallExpr*>(e)) return lowerCall(x);
        if (auto x = dynamic_cast<ArrayAccessExpr*>(e)) return lowerIndex(x);
        if (auto x = dynamic_cast<ArraySliceExpr*>(e)) return lowerSlice(x);
        if (dynamic_cast<ArrayAppendExpr*>(e)) fail(nullptr, "追加写法 a[] 只能作为赋值左侧");
        if (auto x = dynamic_cast<MemberAccessExpr*>(e)) return lowerMember(x);
        if (auto x = dynamic_cast<TernaryExpr*>(e)) return lowerTernary(x);
        if (auto x = dynamic_cast<NewExpr*>(e)) return lowerNew(x);
        if (auto x = dynamic_cast<AwaitExpr*>(e)) return lowerAwait(x);
        if (auto x = dynamic_cast<TypeCastExpr*>(e)) {
            loc(x->typeToken);
            Val v = lowerExpr(x->expr);
            return convert(v, x->expr->semType, x->semType, x->typeToken);
        }
        if (auto x = dynamic_cast<ArrayLiteralExpr*>(e)) {
            Val v;
            v.a = makeArray(x->semType, {}, 0, x, nullptr);
            return v;
        }
        fail(nullptr, "尚不支持的表达式");
    }

    Val lowerLiteral(LiteralExpr* x) {
        loc(x->token);
        Token* t = x->token;
        const Type& type = x->semType;
        Val v;
        switch (t->tokenType) {
            case TokEnum::NULL_VALUE: return zeroVal(type);
            case TokEnum::STR_STRING: {
                v.a = symAddr(stringSym(t->value), VT::Ref);
                v.b = constInt(static_cast<int64_t>(t->value.size()));
                literalStrings_[v.a] = t->value;
                return v;
            }
            case TokEnum::CHAR:
                v.a = constInt(t->value.empty() ? 0 : static_cast<int8_t>(t->value[0]));
                return v;
            case TokEnum::WCHAR:
                v.a = constInt(decodeFirstCodepoint(t->value));
                return v;
            case TokEnum::NUM_DOUBLE:
                v.a = fconst(std::stod(t->value), VT::F64);
                return v;
            default: {
                uint64_t value = 0;
                parseIntegerLiteralValue(t, value);
                v.a = constInt(static_cast<int64_t>(value));
                (void)type;
                return v;
            }
        }
    }

    Val lowerVariable(VariableExpr* x) {
        loc(x->token);
        switch (x->binding) {
            case VariableExpr::Binding::This: {
                if (thisVal_.a == NoReg) fail(x->token, "this 只能用在实例方法中");
                return thisVal_;
            }
            case VariableExpr::Binding::BoolLiteral: {
                Val v;
                v.a = constInt(x->boolValue ? 1 : 0);
                return v;
            }
            default:
                return readLV(lowerLValue(x));
        }
    }

    Val lowerMember(MemberAccessExpr* x) {
        loc(x->memberName);
        Val v;
        switch (x->kind) {
            case MemberAccessExpr::Kind::ArrayLength:
            case MemberAccessExpr::Kind::ArrayCapacity: {
                Val arr = lowerExpr(x->object);
                if (hasAtomicInProgram_) {
                    int isCap = x->kind == MemberAccessExpr::Kind::ArrayCapacity ? 1 : 0;
                    v.a = callRt("cm_shared_array_len", {arr.a, constInt(isCap), locAddr(x->memberName)}, 1, VT::Int).first;
                    checkPending();
                    return v;
                }
                nullCheck(arr.a, x->memberName);
                int64_t off = x->kind == MemberAccessExpr::Kind::ArrayLength ? 8 : 16;
                v.a = load(arr.a, off, VT::Int, 8, true);
                return v;
            }
            case MemberAccessExpr::Kind::StringByteLength: {
                Val s = lowerExpr(x->object);
                v.a = s.b;
                return v;
            }
            case MemberAccessExpr::Kind::StringLength: {
                Val s = lowerExpr(x->object);
                v.a = callRt("cm_str_length", {s.a, s.b}, 1).first;
                return normalizeVal(v, Type::integer());
            }
            case MemberAccessExpr::Kind::Field:
            case MemberAccessExpr::Kind::StaticField:
                return readLV(lowerLValue(x));
            default:
                fail(x->memberName, "无法解析的成员访问");
        }
    }

    Val normalizeVal(Val v, const Type& t) {
        v.a = normalize(v.a, t);
        return v;
    }

    Val lowerIndex(ArrayAccessExpr* x) {
        Type arrT = x->array->semType;
        if (arrT.isString()) {
            Val s = lowerExpr(x->array);
            Val i = lowerExpr(x->index);
            Reg idx = convert(i, x->index->semType, Type::integer64()).a;
            Val v;
            v.a = callRt("cm_str_at", {s.a, s.b, idx}, 1).first;
            v.a = normalize(v.a, Type::wideChar());
            return v;
        }
        return readLV(lowerLValue(x));
    }

    // 切片端点转成 64 位有符号数；省略的起点为 0，省略的终点取最大值(运行时截到长度)。
    Reg sliceBound(ExprNode* e, int64_t fallback) {
        if (!e) return constInt(fallback);
        return convert(lowerExpr(e), e->semType, Type::integer64()).a;
    }

    Val lowerSlice(ArraySliceExpr* x) {
        Val arr = lowerExpr(x->array);
        Reg lo = sliceBound(x->lo, 0);
        Reg hi = sliceBound(x->hi, INT64_MAX);
        loc(x->bracket);
        if (x->array->semType.isString()) {
            // 字符串切片：按码点取得与原字符串共享缓冲的新字符串值。
            return callRtStr("cm_str_slice", {arr.a, arr.b, lo, hi});
        }
        nullCheck(arr.a, x->bracket);
        std::vector<Reg> extra = arrayRtArgs(x->array->semType);
        Val v;
        v.a = callRt("cm_array_slice", {arr.a, lo, hi, extra[0], extra[1], extra[2]}, 1, VT::Ref).first;
        checkPending();
        return v;
    }

    // 语法：a[] = value，追加元素到数组
    Val lowerAppend(BinaryExpr* x, ArrayAppendExpr* ap) {
        Type elem = x->left->semType;
        Val arr = lowerExpr(ap->array);
        Val r = convert(lowerExpr(x->right), x->right->semType, elem);
        loc(ap->bracket);
        nullCheck(arr.a, ap->bracket);
        uint32_t sz = sharedSlotSize(elem, true);
        Reg buf = allocStackBuf(sz);
        storeBufVal(buf, r, elem, true);
        std::string desc = elementDesc(elem);
        Reg elemDesc = desc.empty() ? constInt(0) : symAddr(desc);
        callRt("cm_array_append", {arr.a, buf, constInt(sz), constInt(sharedRefKind(elem)), elemDesc, locAddr(ap->bracket)});
        checkPending();
        return r;
    }

    // a[lo:hi] = {...}：两边元素数量必须相同。
    Val lowerSliceAssign(BinaryExpr* x, ArraySliceExpr* sl) {
        Val dst = lowerExpr(sl->array);
        Reg lo = sliceBound(sl->lo, 0);
        Reg hi = sliceBound(sl->hi, INT64_MAX);
        Val src = lowerExpr(x->right);
        loc(sl->bracket);
        nullCheck(dst.a, sl->bracket);
        nullCheck(src.a, sl->bracket);
        std::vector<Reg> extra = arrayRtArgs(sl->array->semType);
        callRt("cm_array_slice_assign", {dst.a, lo, hi, src.a, extra[0], extra[1]});
        checkPending();
        return src;
    }

    Val lowerNew(NewExpr* x) {
        loc(x->constructorName);
        // 与类同名的方法是构造方法：实参先求值，对象创建并完成字段初始化后调用它。
        std::vector<Reg> ctorArgs;
        if (x->ctor) {
            for (size_t i = 0; i < x->arguments.size(); ++i) {
                Type pt = x->ctor->paramType(i);
                Val av = convert(lowerExpr(x->arguments[i]), x->arguments[i]->semType, pt, x->constructorName);
                appendArgs(ctorArgs, av, pt);
            }
            loc(x->constructorName);
        }
        ObjectDeclaration* cls = classNamed(x->constructorName->value, x->constructorName);
        const ClassLayout& L = layoutOf(cls);
        Reg info = symAddr(classInfoSym(cls));
        auto obj = callRt("cm_alloc", {constInt(8 * L.words), info}, 1, VT::Ref);
        Reg info2 = symAddr(classInfoSym(cls));
        store(obj.first, 0, info2, 8);
        Val v;
        v.a = obj.first;
        // 构造函数负责先调用基类构造、再初始化本类字段。没有构造函数时只跑字段初始化链。
        if (x->ctor) {
            callCtor(v.a, x->ctor, ctorArgs);
        } else {
            initFieldChain(v.a, cls);
            if (!x->arguments.empty()) {
                // 异常类的隐式构造：唯一的参数是 message。
                ObjectDeclaration* base = classNamed("Exception", x->constructorName);
                VarDeclarator* message = base->varTable["message"];
                Val text = convert(lowerExpr(x->arguments[0]), x->arguments[0]->semType, Type::str());
                memStore(v.a, 8 * fieldWord(base, message, x->constructorName), text, Type::str(), false);
            }
        }
        return v;
    }

    Val lowerTernary(TernaryExpr* x) {
        Type rt = x->semType;
        Val result = newVal(rt);
        int thenB = newBlock(), elseB = newBlock(), join = newBlock();
        condBranch(x->condition, thenB, elseB);
        start(thenB);
        movVal(result, convert(lowerExpr(x->thenExpr), x->thenExpr->semType, rt));
        jmp(join);
        start(elseB);
        movVal(result, convert(lowerExpr(x->elseExpr), x->elseExpr->semType, rt));
        jmp(join);
        start(join);
        return result;
    }

    // ---- 条件 ---------------------------------------------------------
    void condBranch(ExprNode* e, int t, int f) {
        if (auto u = dynamic_cast<UnaryExpr*>(e)) {
            if (u->opToken->tokenType == TokEnum::NOT) {
                condBranch(u->operand, f, t);
                return;
            }
        }
        if (auto b = dynamic_cast<BinaryExpr*>(e)) {
            if (b->opToken->tokenType == TokEnum::AND_AND) {
                int mid = newBlock();
                condBranch(b->left, mid, f);
                start(mid);
                condBranch(b->right, t, f);
                return;
            }
            if (b->opToken->tokenType == TokEnum::OR_OR) {
                int mid = newBlock();
                condBranch(b->left, t, mid);
                start(mid);
                condBranch(b->right, t, f);
                return;
            }
        }
        Val v = lowerExpr(e);
        br(truth(v, e->semType), t, f);
    }

    // ---- 二元 ---------------------------------------------------------
    Val lowerBinary(BinaryExpr* x) {
        Token* opTok = x->opToken;
        loc(opTok);
        TokEnum op = opTok->tokenType;
        if (Token::getAssignment(opTok)) return lowerAssign(x);
        if (op == TokEnum::AND_AND || op == TokEnum::OR_OR) {
            Val result;
            result.a = newReg(VT::Int);
            int tB = newBlock(), fB = newBlock(), join = newBlock();
            condBranch(x, tB, fB);
            start(tB);
            mov(result.a, constInt(1));
            jmp(join);
            start(fB);
            mov(result.a, constInt(0));
            jmp(join);
            start(join);
            return result;
        }
        if (op == TokEnum::TILDE) return lowerConcat(x);

        Type lt = x->left->semType, rt = x->right->semType;
        Val l = lowerExpr(x->left);
        Val r = lowerExpr(x->right);
        loc(opTok);

        if (op == TokEnum::EQ || op == TokEnum::NOT_EQ || op == TokEnum::LT || op == TokEnum::GT ||
            op == TokEnum::LE || op == TokEnum::GE)
            return lowerCompare(op, l, lt, r, rt);

        Type ct = x->semType;
        if (op == TokEnum::SH_L || op == TokEnum::SH_R) {
            Val a = convert(l, lt, ct);
            Reg amount = convert(r, rt, Type::integer64()).a;
            Op o = op == TokEnum::SH_L ? Op::Shl : (ct.isUnsigned() ? Op::LShr : Op::AShr);
            Val v;
            v.a = normalize(bin(o, a.a, amount), ct);
            return v;
        }
        Val a = convert(l, lt, ct), b = convert(r, rt, ct);
        return arith(op, a, b, ct);
    }

    Val arith(TokEnum op, const Val& a, const Val& b, const Type& ct) {
        Val v;
        if (ct.isFloat()) {
            VT vt = vtOf(ct);
            Op o;
            switch (op) {
                case TokEnum::ADD: case TokEnum::ADD_ASS: o = Op::FAdd; break;
                case TokEnum::MIN: case TokEnum::MIN_ASS: o = Op::FSub; break;
                case TokEnum::MUL: case TokEnum::MUL_ASS: o = Op::FMul; break;
                case TokEnum::DIV: case TokEnum::DIV_ASS: o = Op::FDiv; break;
                default: fail(nullptr, "浮点不支持该运算");
            }
            if (o == Op::FDiv) {
                // 除数为 +0 或 -0 时结果统一为 +0(含 0/0、NaN/0)，这是语言对 IEEE 除法的明确例外。
                Reg isZero = fcmp(Cond::Eq, b.a, fconst(0.0, vt), vt);
                Reg result = newReg(vt);
                int zeroB = newBlock(), divB = newBlock(), joinB = newBlock();
                br(isZero, zeroB, divB);
                start(zeroB);
                mov(result, fconst(0.0, vt));
                jmp(joinB);
                start(divB);
                mov(result, bin(o, a.a, b.a, vt));
                jmp(joinB);
                start(joinB);
                v.a = result;
                return v;
            }
            v.a = bin(o, a.a, b.a, vt);
            return v;
        }
        bool u = ct.isUnsigned();
        Op o;
        switch (op) {
            case TokEnum::ADD: case TokEnum::ADD_ASS: o = Op::Add; break;
            case TokEnum::MIN: case TokEnum::MIN_ASS: o = Op::Sub; break;
            case TokEnum::MUL: case TokEnum::MUL_ASS: o = Op::Mul; break;
            case TokEnum::DIV: case TokEnum::DIV_ASS: o = u ? Op::UDiv : Op::SDiv; break;
            case TokEnum::MOD: case TokEnum::MOD_ASS: o = u ? Op::URem : Op::SRem; break;
            case TokEnum::AND: case TokEnum::AND_ASS: o = Op::And; break;
            case TokEnum::OR: case TokEnum::OR_ASS: o = Op::Or; break;
            case TokEnum::XOR: case TokEnum::XOR_ASS: o = Op::Xor; break;
            default: fail(nullptr, "不支持的二元运算");
        }
        v.a = normalize(bin(o, a.a, b.a), ct);
        return v;
    }

    Val lowerCompare(TokEnum op, const Val& l, const Type& lt, const Val& r, const Type& rt) {
        Val v;
        if (lt.isString() && rt.isString()) {
            if (op == TokEnum::EQ || op == TokEnum::NOT_EQ) {
                Reg eq = callRt("cm_str_eq", {l.a, l.b, r.a, r.b}, 1).first;
                eq = ext(eq, ExtKind::S32);
                v.a = op == TokEnum::EQ ? cmp(Cond::Ne, eq, constInt(0)) : cmp(Cond::Eq, eq, constInt(0));
                return v;
            }
            Reg c = ext(callRt("cm_str_cmp", {l.a, l.b, r.a, r.b}, 1).first, ExtKind::S32);
            v.a = cmp(condFor(op, false), c, constInt(0));
            return v;
        }
        if (isRefType(lt) || isRefType(rt)) {
            v.a = cmp(op == TokEnum::EQ ? Cond::Eq : Cond::Ne, l.a, r.a);
            return v;
        }
        if (lt.isFloat() || rt.isFloat()) {
            Type ct = usualArithmetic(lt, rt);
            Val a = convert(l, lt, ct), b = convert(r, rt, ct);
            v.a = fcmp(condFor(op, false), a.a, b.a, vtOf(ct));
            return v;
        }
        bool u = false;
        if (lt.isNumeric() && rt.isNumeric()) u = usualArithmetic(lt, rt).isUnsigned();
        Type ct = (lt.isNumeric() && rt.isNumeric()) ? usualArithmetic(lt, rt) : Type::integer64();
        Val a = (lt.isNumeric() && rt.isNumeric()) ? convert(l, lt, ct) : l;
        Val b = (lt.isNumeric() && rt.isNumeric()) ? convert(r, rt, ct) : r;
        v.a = cmp(condFor(op, u), a.a, b.a);
        return v;
    }

    Cond condFor(TokEnum op, bool unsignedCmp) {
        switch (op) {
            case TokEnum::EQ: return Cond::Eq;
            case TokEnum::NOT_EQ: return Cond::Ne;
            case TokEnum::LT: return unsignedCmp ? Cond::ULt : Cond::SLt;
            case TokEnum::LE: return unsignedCmp ? Cond::ULe : Cond::SLe;
            case TokEnum::GT: return unsignedCmp ? Cond::UGt : Cond::SGt;
            default: return unsignedCmp ? Cond::UGe : Cond::SGe;
        }
    }

    // ---- 字符串拼接 ---------------------------------------------------
    Val pieceToString(const Val& v, const Type& t) {
        if (t.isString()) return v;
        if (t.isBool()) return callRtStr("cm_str_from_bool", {v.a});
        if (t.isWchar()) return callRtStr("cm_str_from_wchar", {v.a});
        if (t.isFloat()) {
            Val d = convert(v, t, Type::floating64());
            return callRtStr("cm_str_from_f64", {d.a});
        }
        if (t.isUnsigned() && t.integerBits() == 64) return callRtStr("cm_str_from_u64", {v.a});
        return callRtStr("cm_str_from_i64", {v.a});
    }

    Val concat(const Val& l, const Type& lt, const Val& r, const Type& rt) {
        Val a = pieceToString(l, lt);
        Val b = pieceToString(r, rt);
        return callRtStr("cm_str_concat", {a.a, a.b, b.a, b.b});
    }

    // 数组描述符(对象本身 {data, length, capacity})与元素描述符，供运行时的数组函数使用。
    std::vector<Reg> arrayRtArgs(const Type& arrType) {
        Type elem = arrType.element();
        std::string elemDesc = elementDesc(elem);
        Reg elemReg = elemDesc.empty() ? constInt(0) : symAddr(elemDesc);
        Reg arrReg = symAddr(descSym("cm$desc$array", {true, false, false}));
        return {constInt(elementSize(elem)), elemReg, arrReg};
    }

    Reg arrayConcat(Reg left, Reg right, const Type& arrType, Token* at) {
        nullCheck(left, at);
        nullCheck(right, at);
        std::vector<Reg> extra = arrayRtArgs(arrType);
        Reg out = callRt("cm_array_concat", {left, right, extra[0], extra[1], extra[2]}, 1, VT::Ref).first;
        if (hasAtomicInProgram_) checkPending();
        return out;
    }

    Val lowerConcat(BinaryExpr* x) {
        if (x->left->semType.isArray() || x->right->semType.isArray()) {
            Val l = lowerExpr(x->left);
            Val r = lowerExpr(x->right);
            loc(x->opToken);
            Val v;
            v.a = arrayConcat(l.a, r.a, x->left->semType, x->opToken);
            return v;
        }
        Val l = lowerExpr(x->left);
        Val r = lowerExpr(x->right);
        return concat(l, x->left->semType, r, x->right->semType);
    }

    // ---- 赋值 ---------------------------------------------------------
    // 写入 const 变量：不改变变量，右侧仍然求值(保留副作用)，表达式结果是变量当前值。
    Val lowerConstWrite(ExprNode* target, ExprNode* rhs) {
        LV lv = lowerLValue(target);
        Val cur = readLV(lv);
        Val saved = newVal(lv.type);
        movVal(saved, cur);
        if (rhs) lowerExpr(rhs);
        return saved;
    }

    Val lowerAssign(BinaryExpr* x) {
        TokEnum op = x->opToken->tokenType;
        Type lt = x->left->semType, rt = x->right->semType;
        if (auto ap = dynamic_cast<ArrayAppendExpr*>(x->left)) return lowerAppend(x, ap);
        if (auto sl = dynamic_cast<ArraySliceExpr*>(x->left)) return lowerSliceAssign(x, sl);
        if (isConstWriteTarget(x->left)) return lowerConstWrite(x->left, x->right);
        if (op == TokEnum::ASSIGN) {
            // 先求值右侧再确定左侧位置不符合从左到右，这里先左后右。
            LV lv = lowerLValue(x->left);
            Val r = convert(lowerExpr(x->right), rt, lt);
            writeLV(lv, r);
            return r;
        }
        LV lv = lowerLValue(x->left);
        Val cur = readLV(lv);
        Val r = lowerExpr(x->right);
        loc(x->opToken);
        Val result;
        if (op == TokEnum::TILDE_ASS) {
            if (lt.isArray()) result.a = arrayConcat(cur.a, r.a, lt, x->opToken);
            else result = concat(cur, lt, r, rt);
        } else if (op == TokEnum::SHL_ASS || op == TokEnum::SHR_ASS) {
            Type pt = integerPromote(lt);
            Val a = convert(cur, lt, pt);
            Reg amount = convert(r, rt, Type::integer64()).a;
            Op o = op == TokEnum::SHL_ASS ? Op::Shl : (pt.isUnsigned() ? Op::LShr : Op::AShr);
            Val shifted;
            shifted.a = normalize(bin(o, a.a, amount), pt);
            result = convert(shifted, pt, lt);
        } else {
            Type ct = usualArithmetic(lt, rt);
            Val a = convert(cur, lt, ct), b = convert(r, rt, ct);
            result = convert(arith(op, a, b, ct), ct, lt);
        }
        writeLV(lv, result);
        return result;
    }

    // ---- 一元 / 后缀 --------------------------------------------------
    Val lowerUnary(UnaryExpr* x) {
        loc(x->opToken);
        TokEnum op = x->opToken->tokenType;
        if (op == TokEnum::ADD_ADD || op == TokEnum::MIN_MIN) return incdec(x->operand, op == TokEnum::ADD_ADD, true);
        Type t = x->semType;
        if (op == TokEnum::MIN) {
            if (auto lit = dynamic_cast<LiteralExpr*>(x->operand)) {
                if (lit->token->tokenType != TokEnum::NUM_DOUBLE && lit->token->tokenType != TokEnum::CHAR &&
                    lit->token->tokenType != TokEnum::WCHAR && lit->token->tokenType != TokEnum::STR_STRING) {
                    uint64_t mag = 0;
                    parseIntegerLiteralValue(lit->token, mag);
                    Val v;
                    v.a = constInt(static_cast<int64_t>(0 - mag));
                    return v;
                }
            }
        }
        Val operand = lowerExpr(x->operand);
        Type ot = x->operand->semType;
        Val v;
        switch (op) {
            case TokEnum::NOT:
                v.a = cmp(Cond::Eq, truth(operand, ot), constInt(0));
                return v;
            case TokEnum::TILDE: {
                Val a = convert(operand, ot, t);
                v.a = normalize(un(Op::Not, a.a), t);
                return v;
            }
            case TokEnum::ADD:
                return convert(operand, ot, t);
            case TokEnum::MIN: {
                Val a = convert(operand, ot, t);
                if (t.isFloat()) v.a = un(Op::FNeg, a.a, vtOf(t));
                else v.a = normalize(un(Op::Neg, a.a), t);
                return v;
            }
            default:
                fail(x->opToken, "尚不支持的一元运算");
        }
    }

    Val lowerPostfix(PostfixExpr* x) {
        loc(x->opToken);
        return incdec(x->left, x->opToken->tokenType == TokEnum::ADD_ADD, false);
    }

    Val incdec(ExprNode* target, bool increment, bool prefix) {
        if (isConstWriteTarget(target)) return lowerConstWrite(target, nullptr);
        LV lv = lowerLValue(target);
        Type t = lv.type;
        Val old = readLV(lv);
        // 保存旧值：后缀形式的结果是更新前的值，需要拷贝出来。
        Val saved = old;
        if (!prefix) {
            saved = newVal(t);
            movVal(saved, old);
        }
        Val updated;
        if (t.isFloat()) {
            VT vt = vtOf(t);
            Reg one = fconst(1.0, vt);
            updated.a = bin(increment ? Op::FAdd : Op::FSub, old.a, one, vt);
        } else {
            Type pt = integerPromote(t);
            Reg raw = bin(increment ? Op::Add : Op::Sub, old.a, constInt(1));
            updated.a = normalize(raw, pt);
            updated = convert(updated, pt, t);
        }
        writeLV(lv, updated);
        return prefix ? updated : saved;
    }

    // ---- 调用 ---------------------------------------------------------
    void appendArgs(std::vector<Reg>& out, const Val& v, const Type& t) {
        out.push_back(v.a);
        if (isStr(t) || t.isVar()) out.push_back(v.b);
    }

    // 求值调用的接收者与实参，得到按语言约定展开的寄存器序列。
    std::vector<Reg> evalCallArgs(CallExpr* c, FunctionDeclaration*& fnDecl) {
        loc(c->parenToken);
        fnDecl = c->function;
        if (!fnDecl) fail(c->parenToken, "无法解析被调用的函数");

        std::vector<Reg> args;
        size_t argBase = 0;
        if (c->target == CallExpr::Target::Method) {
            auto* member = static_cast<MemberAccessExpr*>(c->callee);
            Val recv = lowerExpr(member->object);
            nullCheck(recv.a, member->memberName);
            args.push_back(recv.a);
        } else if (c->target == CallExpr::Target::Ufcs) {
            auto* member = static_cast<MemberAccessExpr*>(c->callee);
            Val recv = lowerExpr(member->object);
            Type pt = fnDecl->paramType(0);
            appendArgs(args, convert(recv, member->object->semType, pt), pt);
            argBase = 1;
        }
        for (size_t i = 0; i < c->arguments.size(); ++i) {
            Type pt = fnDecl->paramType(i + argBase);
            Val v = convert(lowerExpr(c->arguments[i]), c->arguments[i]->semType, pt, c->parenToken);
            appendArgs(args, v, pt);
        }
        loc(c->parenToken);
        return args;
    }

    Val lowerDup(CallExpr* c) {
        loc(c->parenToken);
        auto* member = static_cast<MemberAccessExpr*>(c->callee);
        Val recv = lowerExpr(member->object);
        const Type& t = member->object->semType;
        loc(c->parenToken);
        if (t.isString()) return callRtStr("cm_str_dup", {recv.a, recv.b});
        nullCheck(recv.a, member->memberName);
        std::vector<Reg> extra = arrayRtArgs(t);
        Val v;
        v.a = callRt("cm_array_dup", {recv.a, extra[0], extra[1], extra[2]}, 1, VT::Ref).first;
        if (hasAtomicInProgram_) checkPending();
        return v;
    }

    // 调用实际使用的符号：重写过的实例方法经分派函数进入，其余直接调用。
    std::string callTarget(CallExpr* c, FunctionDeclaration* fnDecl) {
        if (c->target == CallExpr::Target::Method && !fnDecl->isStatic) {
            auto it = dispatch_.find(fnDecl);
            if (it != dispatch_.end() && !it->second.empty()) {
                dispatchNeeded_.insert(fnDecl);
                return symbolOf(fnDecl) + "$v";
            }
        }
        return symbolOf(fnDecl);
    }

    Val lowerCall(CallExpr* c) {
        if (c->target == CallExpr::Target::Dup) return lowerDup(c);
        FunctionDeclaration* fnDecl = nullptr;
        std::vector<Reg> args = evalCallArgs(c, fnDecl);

        if (fnDecl->isBuiltin && fnDecl->intrinsic) {
            if (std::string(fnDecl->intrinsic) == "cm_canceller_cancel") {
                callRt("cm_canceller_cancel", {args[0], locAddr(c->parenToken)});
                checkPending();
                return Val();
            }
            // 内部函数：参数按语言约定展开(字符串是 data,length)，直接调用运行时入口。
            Type ret = fnDecl->resultType();
            Val v;
            if (isStr(ret)) {
                v = callRtStr(fnDecl->intrinsic, args);
            } else if (ret.isVoid()) {
                callRt(fnDecl->intrinsic, args);
            } else {
                // 数组等引用返回值必须进入 GC 帧位图；异常检查也可能触发调度。
                v.a = callRt(fnDecl->intrinsic, args, 1, isRefType(ret) ? VT::Ref : VT::Int).first;
            }
            checkPendingCall(c->parenToken);
            return v;
        }
        if (fnDecl->isBuiltin) {
            // println / print：参数是 (data, length)。
            callRt("cm_print_str", {args[0], args[1]});
            if (fnDecl->name->value == "println") callRt("cm_print_nl", {});
            return Val();
        }

        Type ret = fnDecl->resultType();
        Inst& call = add(Op::Call);
        call.callKind = CallKind::Language;
        call.sym = callTarget(c, fnDecl);
        call.args = args;
        Val v;
        if (!ret.isVoid()) {
            v = newVal(ret);
            Inst& ref = fn_.blocks[cur_].insts.back();
            ref.dst = v.a;
            ref.dst2 = v.b;
        }
        if (isThrowing(fnDecl)) {
            Token* at = c->parenToken;
            if (auto var = dynamic_cast<VariableExpr*>(c->callee)) at = var->token;
            else if (auto m = dynamic_cast<MemberAccessExpr*>(c->callee)) at = m->memberName;
            checkPendingCall(at);
        }
        return v;
    }

    std::string symbolOf(FunctionDeclaration* d) {
        if (d->owner && d->isConstructor && d->owner->ctors.size() > 1) {
            // 重载的构造方法按参数签名区分符号。
            std::string sig;
            for (size_t i = 0; i < d->paramOrder.size(); ++i) sig += (i ? "," : "") + d->paramType(i).toString();
            return "cm$" + d->owner->name->value + "$" + d->name->value + "$(" + sig + ")";
        }
        if (d->owner) return "cm$" + d->owner->name->value + "$" + d->name->value;
        // 模块里的函数带模块前缀，私有辅助函数不会和别的文件里的同名函数冲突。
        if (!d->module.empty()) return "cm$" + d->module + "$" + d->name->value;
        return "cm$" + d->name->value;
    }

    // ------------------------------------------------------------------
    // 语句
    // ------------------------------------------------------------------
    void lowerStmt(ExprNode* s) {
        struct Record {
            bool& flag; bool previous;
            explicit Record(bool& f) : flag(f), previous(f) { flag = true; }
            ~Record() { flag = previous; }
        } record(recordingAsync_);
        if (auto x = dynamic_cast<ExpressionStatement*>(s)) {
            lowerExpr(x->expr);
        } else if (auto x = dynamic_cast<VarDeclarator*>(s)) {
            lowerLocalDecl(x);
        } else if (auto x = dynamic_cast<ReturnStatement*>(s)) {
            lowerReturn(x);
        } else if (auto x = dynamic_cast<IfStatement*>(s)) {
            int thenB = newBlock(), elseB = newBlock(), join = newBlock();
            condBranch(x->condition, thenB, x->elseBranch ? elseB : join);
            start(thenB);
            lowerBlock(x->thenBranch);
            jmp(join);
            if (x->elseBranch) {
                start(elseB);
                lowerBlock(x->elseBranch);
                jmp(join);
            }
            start(join);
        } else if (auto x = dynamic_cast<SwitchStatement*>(s)) {
            lowerSwitch(x);
        } else if (auto x = dynamic_cast<WhileStatement*>(s)) {
            int head = newBlock(), body = newBlock(), done = newBlock();
            jmp(head);
            start(head);
            safepoint();
            condBranch(x->condition, body, done);
            start(body);
            loops_.push_back({done, head, scopes_.size()});
            lowerBlock(x->body);
            loops_.pop_back();
            jmp(head);
            start(done);
        } else if (auto x = dynamic_cast<DoWhileStatement*>(s)) {
            int body = newBlock(), test = newBlock(), done = newBlock();
            jmp(body);
            start(body);
            loops_.push_back({done, test, scopes_.size()});
            lowerBlock(x->body);
            loops_.pop_back();
            jmp(test);
            start(test);
            safepoint();
            condBranch(x->condition, body, done);
            start(done);
        } else if (auto x = dynamic_cast<ForStatement*>(s)) {
            lowerFor(x);
        } else if (auto x = dynamic_cast<JumpStatement*>(s)) {
            if (loops_.empty()) fail(x->token, "循环外的跳转");
            auto target = loops_.rbegin();
            if (!x->isBreak()) while (target != loops_.rend() && target->cont < 0) ++target;
            if (target == loops_.rend()) fail(x->token,"continue 没有外层循环");
            LoopRec lp = *target;
            AsyncSuppress suppress(asyncSuppression_);
            exitScopes(lp.depth);
            jmp(x->isBreak() ? lp.brk : lp.cont);
            start(newBlock());
        } else if (auto x = dynamic_cast<BlockStatement*>(s)) {
            lowerBlock(x);
        } else if (auto x = dynamic_cast<ThrowStatement*>(s)) {
            lowerThrow(x);
        } else if (auto x = dynamic_cast<TryStatement*>(s)) {
            lowerTry(x);
        } else if (auto x = dynamic_cast<DeferStatement*>(s)) {
            auto it = deferArmed_.find(x);
            if (it == deferArmed_.end()) fail(x->token, "defer 只能出现在块内");
            mov(it->second, constInt(1));
            for (auto rit = scopes_.rbegin(); rit != scopes_.rend(); ++rit) {
                if (rit->kind == ScopeKind::Defers) { rit->defers.push_back({x, it->second}); break; }
            }
        } else if (auto x = dynamic_cast<GoStatement*>(s)) {
            lowerGo(x);
        } else if (auto x = dynamic_cast<AwaitGroupStatement*>(s)) {
            lowerAwaitGroup(x);
        } else if (auto x = dynamic_cast<AtomicStatement*>(s)) {
            lowerAtomic(x);
        } else if (dynamic_cast<EmptyStatement*>(s)) {
            // 空语句
        } else {
            fail(nullptr, "尚不支持的语句");
        }
    }

    void safepoint() {
        if (asyncSafepoints) return;
        if (!pollSafepoints) {
            callRt("cm_safepoint", {});
            checkPending();
            return;
        }
        Reg requested = newReg(VT::Int);
        add(Op::Poll).dst = requested;
        int slow = newBlock(), done = newBlock();
        br(requested, slow, done);
        start(slow);
        callRt("cm_safepoint", {});
        checkPending();
        jmp(done);
        start(done);
    }

    void lowerBlock(BlockStatement* b) {
        if (!b) return;
        lowerStatements(b->body, false);
    }

    // 一串语句构成一个作用域；其中直接出现 defer 时，建立清理层。
    // isFnTop 为 true 时：若本函数顶层有 defer，则按规范“任务入口退出时先收束隐式组，再执行入口作用域的 defer”，
    // 在顶层 Defers 作用域内部嵌套一层 EntryImplicit 作用域。
    void lowerStatements(const std::vector<ExprNode*>& body, bool isFnTop = false) {
        bool hasDefer = false;
        for (ExprNode* st : body)
            if (dynamic_cast<DeferStatement*>(st)) hasDefer = true;
        if (!hasDefer) {
            for (ExprNode* st : body) lowerStmt(st);
            return;
        }
        Scope sc;
        sc.kind = ScopeKind::Defers;
        scopes_.push_back(sc);
        size_t deferIdx = scopes_.size() - 1;
        for (ExprNode* st : body) {
            if (auto d = dynamic_cast<DeferStatement*>(st)) {
                Reg armed = newReg(VT::Int);
                mov(armed, constInt(0));
                deferArmed_[d] = armed;
            }
        }
        size_t entryIdx = static_cast<size_t>(-1);
        if (isFnTop) {
            Reg claimed = callRt("cm_task_claim_entry", {}, 1, VT::Int).first;
            Scope esc;
            esc.kind = ScopeKind::EntryImplicit;
            esc.auxReg = claimed;
            scopes_.push_back(esc);
            entryIdx = scopes_.size() - 1;
        }
        for (ExprNode* st : body) lowerStmt(st);
        if (isFnTop) {
            emitEntryImplicitJoin(entryIdx, true);
            emitUnwindBlock(entryIdx);
            scopes_.pop_back();
        }
        emitScopeDefers(deferIdx, true);
        emitUnwindBlock(deferIdx);
        scopes_.pop_back();
    }

    // ---- 异常与清理 ---------------------------------------------------
    // 当前位置发生异常时应跳转的块。
    int unwindAt(size_t depth) {
        if (depth == 0) {
            if (fnUnwind_ < 0) fnUnwind_ = newBlock();
            return fnUnwind_;
        }
        Scope& sc = scopes_[depth - 1];
        if (sc.kind == ScopeKind::Try) return sc.handler;
        if (sc.unwindBlock < 0) sc.unwindBlock = newBlock();
        return sc.unwindBlock;
    }

    void checkPendingAt(size_t depth) {
        Reg p = callRt("cm_exc_pending", {}, 1, VT::Int).first;
        int cont = newBlock();
        br(p, unwindAt(depth), cont);
        start(cont);
    }

    // 调用返回后检查是否有异常正在展开。
    void checkPending() {
        checkPendingAt(scopes_.size());
    }

    // 语言函数调用返回后的检查：异常经过本调用时，在本函数记录这一层的调用位置。
    void checkPendingCall(Token* at) {
        Reg p = callRt("cm_exc_pending", {}, 1, VT::Int).first;
        int traceB = newBlock(), cont = newBlock();
        br(p, traceB, cont);
        start(traceB);
        callRt("cm_exc_trace", {locAddr(at)});
        jmp(unwindAt(scopes_.size()));
        start(cont);
    }

    void emitEntryImplicitJoin(size_t idx, bool checkAfter) {
        AsyncSuppress suppress(asyncSuppression_);
        Reg claimed = scopes_[idx].auxReg;
        int doJoin = newBlock(), done = newBlock();
        br(ext(claimed, ExtKind::S32), doJoin, done);
        start(doJoin);
        mov(claimed, constInt(0));
        callRt("cm_task_join_implicit", {});
        jmp(done);
        start(done);
        if (checkAfter) checkPendingAt(idx);
    }

    // 运行 scopes_[idx] 中已登记的 defer(按登记的相反顺序)。
    // 每条 defer 在 cm_defer_enter / cm_defer_leave 保护区内执行，自身抛出的异常被拦截并按优先级合并。
    void emitScopeDefers(size_t idx, bool checkAfter) {
        AsyncSuppress suppress(asyncSuppression_);
        std::vector<Scope> tail;
        for (size_t i = idx + 1; i < scopes_.size(); ++i) tail.push_back(std::move(scopes_[i]));
        scopes_.resize(idx + 1);
        std::vector<DeferRec> list = scopes_[idx].defers;
        for (size_t i = list.size(); i-- > 0;) {
            int run = newBlock(), skip = newBlock();
            br(list[i].armed, run, skip);
            start(run);
            mov(list[i].armed, constInt(0));
            callRt("cm_defer_enter", {});
            int deferCatch = newBlock(), deferLeave = newBlock();
            Scope guard;
            guard.kind = ScopeKind::Try;
            guard.handler = deferCatch;
            scopes_.push_back(guard);
            lowerBlock(list[i].stmt->body);
            scopes_.pop_back();
            jmp(deferLeave);
            start(deferCatch);
            jmp(deferLeave);
            start(deferLeave);
            callRt("cm_defer_leave", {});
            jmp(skip);
            start(skip);
        }
        for (Scope& t : tail) scopes_.push_back(std::move(t));
        if (checkAfter) checkPendingAt(idx);
    }

    // 离开 scopes_[downTo..] 全部层(return / break / continue)：由内到外执行清理。
    void exitScopes(size_t downTo) {
        for (size_t i = scopes_.size(); i-- > downTo;) {
            switch (scopes_[i].kind) {
                case ScopeKind::Defers:
                    emitScopeDefers(i, true);
                    break;
                case ScopeKind::Atomic:
                    callRt("cm_atomic_leave", {});
                    break;
                case ScopeKind::EntryImplicit:
                    emitEntryImplicitJoin(i, true);
                    break;
                case ScopeKind::AwaitGroup:
                    callRt("cm_group_abort", {scopes_[i].auxReg});
                    break;
                case ScopeKind::Try:
                    break;
            }
        }
    }

    // 异常展开入口：执行本层清理并将待处理异常交给外层。
    void emitUnwindBlock(size_t idx) {
        AsyncSuppress suppress(asyncSuppression_);
        if (scopes_[idx].unwindBlock < 0) return;
        int saveCur = cur_;
        cur_ = scopes_[idx].unwindBlock;
        switch (scopes_[idx].kind) {
            case ScopeKind::Defers:
                emitScopeDefers(idx, false);
                break;
            case ScopeKind::Atomic:
                callRt("cm_atomic_leave", {});
                break;
            case ScopeKind::EntryImplicit:
                emitEntryImplicitJoin(idx, false);
                break;
            case ScopeKind::AwaitGroup:
                callRt("cm_group_abort", {scopes_[idx].auxReg});
                break;
            case ScopeKind::Try:
                break;
        }
        jmp(unwindAt(idx));
        cur_ = saveCur;
    }

    void lowerThrow(ThrowStatement* x) {
        loc(x->token);
        if (x->value) {
            Val e = lowerExpr(x->value);
            Reg l = locAddr(x->token);
            callRt("cm_throw", {e.a, l});
        } else {
            if (caught_.empty()) fail(x->token, "`throw;` 只能写在 catch 块中");
            callRt("cm_exc_restore", {caught_.back()});
        }
        jmp(unwindAt(scopes_.size()));
        start(newBlock());
    }

    void lowerTry(TryStatement* t) {
        loc(t->token);
        int handler = newBlock(), after = newBlock();
        Scope sc;
        sc.kind = ScopeKind::Try;
        sc.handler = handler;
        scopes_.push_back(sc);
        lowerBlock(t->body);
        scopes_.pop_back();
        jmp(after);

        start(handler);
        Reg e = callRt("cm_exc_take", {}, 1, VT::Ref).first;
        for (CatchClause& c : t->catches) {
            ObjectDeclaration* cls = classNamed(c.type->value, c.type);
            int body = newBlock(), next = newBlock();
            Reg info = symAddr(classInfoSym(cls));
            Reg m = callRt("cm_catch_match", {e, info}, 1, VT::Int).first;
            br(ext(m, ExtKind::Z32), body, next);
            start(body);
            callRt("cm_exc_caught", {});
            Val var = localVal(c.var, c.name);
            mov(var.a, e);
            Reg saved = newReg(VT::Ref);
            mov(saved, e);
            caught_.push_back(saved);
            lowerBlock(c.body);
            caught_.pop_back();
            jmp(after);
            start(next);
        }
        // 没有匹配的分支：放回异常，继续向外展开。
        callRt("cm_exc_restore", {e});
        jmp(unwindAt(scopes_.size()));
        start(after);
    }

    // ---- 协程、结构化 await 与 atomic ----------------------------------
    static std::vector<VT> retVTs(const Type& ret) {
        std::vector<VT> out;
        if (ret.isVoid()) return out;
        if (ret.isVar()) { out = {VT::VarMeta,VT::Int}; }
        else if (isStr(ret)) { out.push_back(VT::Ref); out.push_back(VT::Int); }
        else out.push_back(vtOf(ret));
        return out;
    }

    void storeWord(Reg base, int64_t off, Reg v) {
        switch (fn_.regTypes[v]) {
            case VT::Ref: storeRef(base, off, v); break;
            case VT::F32: store(base, off, v, 4); break;
            default: store(base, off, v, 8); break;
        }
    }

    Reg loadWord(Reg base, int64_t off, VT t) {
        switch (t) {
            case VT::Ref: return loadRef(base, off);
            case VT::VarMeta: return load(base,off,VT::VarMeta,8,false);
            case VT::F32: return load(base, off, VT::F32, 4, false);
            case VT::F64: return load(base, off, VT::F64, 8, false);
            default: return load(base, off, VT::Int, 8, true);
        }
    }

    struct PreparedLaunch {
        std::string thunkName;
        Reg obj = NoReg;
        size_t resultWord = 0;
        Type retType;
        std::vector<VT> rets;
    };

    PreparedLaunch prepareLaunch(CallExpr* c) {
        FunctionDeclaration* fnDecl = nullptr;
        std::vector<Reg> args = evalCallArgs(c, fnDecl);
        if (fnDecl->isBuiltin) fail(c->parenToken, "不能对内建函数使用 go / await");
        ThunkSpec spec;
        spec.name = "cm$go$" + std::to_string(thunkCounter_++);
        spec.target = callTarget(c, fnDecl);
        std::vector<bool> refs, values;
        for (Reg r : args) {
            values.push_back(fn_.regTypes[r] == VT::VarMeta);
            spec.args.push_back(fn_.regTypes[r]);
            refs.push_back(fn_.regTypes[r] == VT::Ref);
        }
        Type retType = fnDecl->resultType();
        spec.rets = retVTs(retType);
        for (VT t : spec.rets) { refs.push_back(t == VT::Ref); values.push_back(t == VT::VarMeta); }
        if (refs.empty()) refs.push_back(false);
        Reg desc = symAddr(descSym(spec.name + "$desc", refs,values));
        Reg size = constInt(8 * static_cast<int64_t>(refs.size()));
        Reg obj = callRt("cm_alloc", {size, desc}, 1, VT::Ref).first;
        for (size_t i = 0; i < args.size(); ++i) {
            if (spec.args[i] == VT::VarMeta) {
                callRt("cm_var_store",{addImm(obj,8*static_cast<int64_t>(i)),args[i],args[i+1]}); ++i;
            } else storeWord(obj,8*static_cast<int64_t>(i),args[i]);
        }
        PreparedLaunch out{spec.name, obj, args.size(), retType, spec.rets};
        thunks_.push_back(std::move(spec));
        return out;
    }

    struct Launch { Reg handle; Reg obj; size_t resultWord; std::vector<VT> rets; };
    Launch launch(CallExpr* c, bool singleAwait, Token* createdAt) {
        PreparedLaunch prep = prepareLaunch(c);
        Reg fnAddr = symAddr(prep.thunkName);
        const char* rtSym = singleAwait ? "cm_go_awaited" : "cm_go";
        Reg handle = callRt(rtSym, {fnAddr, prep.obj, locAddr(createdAt)}, 1, VT::Int).first;
        return Launch{handle, prep.obj, prep.resultWord, prep.rets};
    }

    void lowerGo(GoStatement* x) {
        loc(x->token);
        auto* c = dynamic_cast<CallExpr*>(x->call);
        if (!c) fail(x->token, "go 后面必须是调用");
        Launch l = launch(c, false, x->token);
        callRt("cm_task_release", {l.handle});
        checkPendingCall(x->token);
    }

    Val lowerAwait(AwaitExpr* x) {
        loc(x->token);
        auto* c = dynamic_cast<CallExpr*>(x->call);
        if (!c) fail(x->token, "await 后面必须是调用");
        Launch l = launch(c, true, x->token);
        callRt("cm_await", {l.handle});
        callRt("cm_task_release", {l.handle});
        checkPendingCall(x->token);
        Val v;
        if (l.rets.empty()) return v;
        v.a = loadWord(l.obj, 8 * static_cast<int64_t>(l.resultWord), l.rets[0]);
        if (l.rets.size() > 1) v.b = loadWord(l.obj, 8 * static_cast<int64_t>(l.resultWord + 1), l.rets[1]);
        return v;
    }

    void lowerAwaitGroup(AwaitGroupStatement* x) {
        AsyncSuppress setup(asyncSuppression_);
        loc(x->token);
        Reg cancReg = x->canceller ? lowerExpr(x->canceller).a : constInt(1);
        loc(x->token);
        Reg group = callRt("cm_group_begin", {cancReg, locAddr(x->token)}, 1, VT::Int).first;
        checkPending();

        Scope gsc;
        gsc.kind = ScopeKind::AwaitGroup;
        gsc.auxReg = group;
        scopes_.push_back(gsc);
        size_t groupScopeIdx = scopes_.size() - 1;
        setup.release();

        struct EntrySlot {
            Reg objReg = NoReg;
            size_t resultWord = 0;
            Type retType;
            std::vector<VT> rets;
            Val converted;
            bool hasTarget = false;
        };
        std::vector<EntrySlot> slots(x->entries.size());
        bool anyTarget = false;

        for (size_t i = 0; i < x->entries.size(); ++i) {
            const AwaitEntry& entry = x->entries[i];
            slots[i].objReg = newReg(VT::Ref);
            mov(slots[i].objReg, constInt(0, VT::Ref));
            slots[i].hasTarget = entry.target != nullptr;
            if (slots[i].hasTarget) {
                anyTarget = true;
                slots[i].converted = zeroVal(entry.target->semType);
            }

            int spawnB = newBlock(), nextB = newBlock();
            Reg stopped = callRt("cm_group_check", {group}, 1, VT::Int).first;
            br(ext(stopped, ExtKind::S32), nextB, spawnB);
            start(spawnB);
            loc(entry.goToken);
            auto* callExpr = dynamic_cast<CallExpr*>(entry.call);
            if (!callExpr) fail(entry.goToken, "await 清单条目必须是调用");
            PreparedLaunch prep = prepareLaunch(callExpr);
            slots[i].resultWord = prep.resultWord;
            slots[i].retType = prep.retType;
            slots[i].rets = prep.rets;
            mov(slots[i].objReg, prep.obj);
            Reg fnAddr = symAddr(prep.thunkName);
            callRt("cm_group_go", {group, fnAddr, slots[i].objReg, locAddr(entry.goToken)});
            checkPendingCall(entry.goToken);
            jmp(nextB);
            start(nextB);
        }

        callRt("cm_group_wait", {group});
        checkPending();

        if (anyTarget) {
            int convB = newBlock(), commitB = newBlock();
            Reg stopped = callRt("cm_group_check", {group}, 1, VT::Int).first;
            br(ext(stopped, ExtKind::S32), commitB, convB);
            start(convB);
            for (size_t i = 0; i < x->entries.size(); ++i) {
                if (!slots[i].hasTarget) continue;
                const AwaitEntry& entry = x->entries[i];
                Val raw;
                raw.a = loadWord(slots[i].objReg, 8 * static_cast<int64_t>(slots[i].resultWord), slots[i].rets[0]);
                if (slots[i].rets.size() > 1)
                    raw.b = loadWord(slots[i].objReg, 8 * static_cast<int64_t>(slots[i].resultWord + 1), slots[i].rets[1]);
                Val conv = convert(raw, slots[i].retType, entry.target->semType, entry.targetToken);
                movVal(slots[i].converted, conv);
            }
            jmp(commitB);
            start(commitB);
        }

        AsyncSuppress commit(asyncSuppression_);
        emitUnwindBlock(groupScopeIdx);
        scopes_.pop_back();

        loc(x->token);
        callRt("cm_group_commit", {group, locAddr(x->token)});
        checkPending();

        for (size_t i = 0; i < x->entries.size(); ++i) {
            if (!slots[i].hasTarget) continue;
            if (isConstWriteTarget(x->entries[i].target)) continue;  // const 变量：结果被丢弃
            LV lv = lowerLValue(x->entries[i].target);
            writeLV(lv, slots[i].converted);
        }
    }

    Reg lowerAtomicPathObject(ExprNode* e) {
        if (auto* v = dynamic_cast<VariableExpr*>(e)) {
            loc(v->token);
            switch (v->binding) {
                case VariableExpr::Binding::This: {
                    Reg r = callRt("cm_atomic_check_obj", {thisVal_.a, locAddr(v->token)}, 1, VT::Ref).first;
                    checkPending();
                    return r;
                }
                case VariableExpr::Binding::Local:
                case VariableExpr::Binding::Param: {
                    Val lv = lowerVariable(v);
                    Reg r = callRt("cm_atomic_check_obj", {lv.a, locAddr(v->token)}, 1, VT::Ref).first;
                    checkPending();
                    return r;
                }
                case VariableExpr::Binding::Global: {
                    Reg sa = symAddr(globalSym(v->decl));
                    Reg r = callRt("cm_atomic_load_path", {sa, locAddr(v->token)}, 1, VT::Ref).first;
                    checkPending();
                    return r;
                }
                case VariableExpr::Binding::Field: {
                    if (v->decl->isStatic) {
                        Reg sa = symAddr(staticSym(v->decl));
                        Reg r = callRt("cm_atomic_load_path", {sa, locAddr(v->token)}, 1, VT::Ref).first;
                        checkPending();
                        return r;
                    }
                    Reg self = callRt("cm_atomic_check_obj", {thisVal_.a, locAddr(v->token)}, 1, VT::Ref).first;
                    checkPending();
                    ObjectDeclaration* owner = declaringClass(curDecl_->owner, v->decl);
                    Reg sa = addImm(self, 8 * fieldWord(owner, v->decl, v->token));
                    Reg r = callRt("cm_atomic_load_path", {sa, locAddr(v->token)}, 1, VT::Ref).first;
                    checkPending();
                    return r;
                }
                default:
                    fail(v->token, "非法的 atomic 目标路径");
            }
        }
        if (auto* m = dynamic_cast<MemberAccessExpr*>(e)) {
            loc(m->memberName);
            if (m->kind == MemberAccessExpr::Kind::StaticField && m->field) {
                Reg sa = symAddr(staticSym(m->field));
                Reg r = callRt("cm_atomic_load_path", {sa, locAddr(m->memberName)}, 1, VT::Ref).first;
                checkPending();
                return r;
            }
            Reg baseObj = lowerAtomicPathObject(m->object);
            Reg sa = addImm(baseObj, 8 * fieldWord(m->owner, m->field, m->memberName));
            Reg r = callRt("cm_atomic_load_path", {sa, locAddr(m->memberName)}, 1, VT::Ref).first;
            checkPending();
            return r;
        }
        fail(nullptr, "非法的 atomic 目标路径");
    }

    void lowerAtomicTarget(ExprNode* target) {
        if (auto* v = dynamic_cast<VariableExpr*>(target)) {
            loc(v->token);
            switch (v->binding) {
                case VariableExpr::Binding::Local:
                case VariableExpr::Binding::Param:
                    if (v->semType.isArray()) {
                        Val arr = lowerVariable(v);
                        callRt("cm_atomic_target_array", {arr.a, locAddr(v->token)});
                        checkPending();
                    }
                    return;
                case VariableExpr::Binding::Global: {
                    Reg sa = symAddr(globalSym(v->decl));
                    if (v->semType.isArray()) {
                        callRt("cm_atomic_target_array_slot", {sa, locAddr(v->token)});
                        checkPending();
                    } else {
                        uint32_t sz = sharedSlotSize(v->semType, false);
                        callRt("cm_atomic_target_scalar", {sa, constInt(sz)});
                    }
                    return;
                }
                case VariableExpr::Binding::Field: {
                    if (v->decl->isStatic) {
                        Reg sa = symAddr(staticSym(v->decl));
                        if (v->semType.isArray()) {
                            callRt("cm_atomic_target_array_slot", {sa, locAddr(v->token)});
                            checkPending();
                        } else {
                            uint32_t sz = sharedSlotSize(v->semType, false);
                            callRt("cm_atomic_target_scalar", {sa, constInt(sz)});
                        }
                        return;
                    }
                    Reg self = callRt("cm_atomic_check_obj", {thisVal_.a, locAddr(v->token)}, 1, VT::Ref).first;
                    checkPending();
                    ObjectDeclaration* owner = declaringClass(curDecl_->owner, v->decl);
                    Reg sa = addImm(self, 8 * fieldWord(owner, v->decl, v->token));
                    if (v->semType.isArray()) {
                        callRt("cm_atomic_target_array_slot", {sa, locAddr(v->token)});
                        checkPending();
                    } else {
                        uint32_t sz = sharedSlotSize(v->semType, false);
                        callRt("cm_atomic_target_scalar", {sa, constInt(sz)});
                    }
                    return;
                }
                default:
                    fail(v->token, "非法的 atomic 目标");
            }
        }
        if (auto* m = dynamic_cast<MemberAccessExpr*>(target)) {
            loc(m->memberName);
            if (m->kind == MemberAccessExpr::Kind::StaticField && m->field) {
                Reg sa = symAddr(staticSym(m->field));
                if (m->semType.isArray()) {
                    callRt("cm_atomic_target_array_slot", {sa, locAddr(m->memberName)});
                    checkPending();
                } else {
                    uint32_t sz = sharedSlotSize(m->semType, false);
                    callRt("cm_atomic_target_scalar", {sa, constInt(sz)});
                }
                return;
            }
            Reg baseObj = lowerAtomicPathObject(m->object);
            Reg sa = addImm(baseObj, 8 * fieldWord(m->owner, m->field, m->memberName));
            if (m->semType.isArray()) {
                callRt("cm_atomic_target_array_slot", {sa, locAddr(m->memberName)});
                checkPending();
            } else {
                uint32_t sz = sharedSlotSize(m->semType, false);
                callRt("cm_atomic_target_scalar", {sa, constInt(sz)});
            }
            return;
        }
        fail(nullptr, "非法的 atomic 目标");
    }

    void lowerAtomic(AtomicStatement* x) {
        AsyncSuppress setup(asyncSuppression_);
        loc(x->token);
        int retryB = newBlock(), bodyB = newBlock();
        jmp(retryB);
        start(retryB);
        callRt("cm_atomic_begin", {});
        for (ExprNode* t : x->targets) {
            lowerAtomicTarget(t);
        }
        loc(x->token);
        Reg entered = callRt("cm_atomic_enter", {locAddr(x->token)}, 1, VT::Int).first;
        checkPending();
        br(cmp(Cond::Eq, ext(entered, ExtKind::S32), constInt(0)), retryB, bodyB);

        start(bodyB);
        Scope asc;
        asc.kind = ScopeKind::Atomic;
        scopes_.push_back(asc);
        size_t atomicIdx = scopes_.size() - 1;
        setup.release();
        lowerBlock(x->body);
        AsyncSuppress teardown(asyncSuppression_);
        callRt("cm_atomic_leave", {});
        emitUnwindBlock(atomicIdx);
        scopes_.pop_back();
    }

    void lowerThunk(const ThunkSpec& spec) {
        beginFunction(spec.name, "<task>");
        Reg obj = fn_.newReg(VT::Ref);
        fn_.paramCount = 1;
        std::vector<Reg> args;
        for (size_t i = 0; i < spec.args.size(); ++i) args.push_back(loadWord(obj, 8 * static_cast<int64_t>(i), spec.args[i]));
        std::vector<Reg> results;
        for (VT t : spec.rets) results.push_back(newReg(t));
        Inst& call = add(Op::Call);
        call.callKind = CallKind::Language;
        call.sym = spec.target;
        call.args = args;
        if (results.size() > 0) call.dst = results[0];
        if (results.size() > 1) call.dst2 = results[1];
        for (size_t i = 0; i < results.size(); ++i) {
            int64_t off = 8*static_cast<int64_t>(spec.args.size()+i);
            if (spec.rets[i] == VT::VarMeta) {
                callRt("cm_var_store",{addImm(obj,off),results[i],results[i+1]}); ++i;
            } else storeWord(obj,off,results[i]);
        }
        add(Op::Ret);
        finishFunction();
    }

    void lowerFor(ForStatement* f) {
        if (f->isRange) {
            Type arrT = f->rangeExpr->semType;
            Val arr = lowerExpr(f->rangeExpr);
            Reg len = NoReg;
            if (hasAtomicInProgram_) {
                len = callRt("cm_shared_array_len", {arr.a, constInt(0), locAddr(f->rangeName)}, 1, VT::Int).first;
                checkPending();
            } else {
                nullCheck(arr.a, f->rangeName);
                len = load(arr.a, 8, VT::Int, 8, true);
            }
            Reg i = newReg(VT::Int);
            mov(i, constInt(0));
            Val var = localVal(f->rangeVar, f->rangeName);
            Type varT = f->rangeVar->semType;
            int head = newBlock(), body = newBlock(), step = newBlock(), done = newBlock();
            jmp(head);
            start(head);
            safepoint();
            br(cmp(Cond::SLt, i, len), body, done);
            start(body);
            if (hasAtomicInProgram_) {
                Val elemVal = sharedArrayElemLoad(arr.a, i, arrT.element(), f->rangeName);
                movVal(var, convert(elemVal, arrT.element(), varT));
            } else {
                Reg addr = elementAddr(arr.a, i, arrT.element());
                movVal(var, convert(memLoad(addr, 0, arrT.element(), true), arrT.element(), varT));
            }
            loops_.push_back({done, step, scopes_.size()});
            lowerBlock(f->body);
            loops_.pop_back();
            jmp(step);
            start(step);
            mov(i, bin(Op::Add, i, constInt(1)));
            jmp(head);
            start(done);
            return;
        }
        for (ExprNode* item : f->init) {
            if (auto d = dynamic_cast<VarDeclarator*>(item)) lowerLocalDecl(d);
            else lowerExpr(item);
        }
        int head = newBlock(), body = newBlock(), step = newBlock(), done = newBlock();
        jmp(head);
        start(head);
        safepoint();
        if (f->condition) condBranch(f->condition, body, done);
        else jmp(body);
        start(body);
        loops_.push_back({done, step, scopes_.size()});
        lowerBlock(f->body);
        loops_.pop_back();
        jmp(step);
        start(step);
        for (ExprNode* item : f->update) lowerExpr(item);
        jmp(head);
        start(done);
    }

    void switchRanges(Reg value, const std::vector<std::pair<uint64_t,uint64_t>>& rs,
                      size_t begin, size_t end, bool unsign, int yes, int no) {
        if (begin == end) { jmp(no); return; }
        size_t mid = begin + (end - begin) / 2;
        auto r = rs[mid];
        int left = begin == mid ? no : newBlock();
        int right = mid + 1 == end ? no : newBlock();
        int checkHigh = newBlock();
        br(cmp(unsign ? Cond::ULt : Cond::SLt, value, constInt(static_cast<int64_t>(r.first))),left,checkHigh);
        start(checkHigh);
        br(cmp(unsign ? Cond::ULe : Cond::SLe,value,constInt(static_cast<int64_t>(r.second))),yes,right);
        if (begin != mid) { start(left); switchRanges(value,rs,begin,mid,unsign,yes,no); }
        if (mid + 1 != end) { start(right); switchRanges(value,rs,mid+1,end,unsign,yes,no); }
    }

    void lowerSwitch(SwitchStatement* x) {
        loc(x->token);
        const Type& type = x->value->semType;
        // Snapshot before branch bodies can modify the original variable.
        Val value = newVal(type); movVal(value,lowerExpr(x->value));
        int done = newBlock(), otherwise = done;
        std::vector<int> bodies;
        for (auto& c : x->cases) {
            bodies.push_back(newBlock());
            if (c.isDefault) otherwise = bodies.back();
        }
        for (size_t i=0; i<x->cases.size(); ++i) {
            auto& c = x->cases[i];
            for (auto& m : c.matches) {
                int next = newBlock();
                if (type.isString()) {
                    Reg eq = ext(callRt("cm_str_eq",{value.a,value.b,symAddr(stringSym(m.stringValue),VT::Ref),
                        constInt(static_cast<int64_t>(m.stringValue.size()))},1).first,ExtKind::S32);
                    br(cmp(Cond::Ne,eq,constInt(0)),bodies[i],next);
                } else {
                    switchRanges(value.a,m.ranges,0,m.ranges.size(),type.isUnsigned() || type.isWchar(),bodies[i],next);
                }
                start(next);
            }
        }
        jmp(otherwise);
        loops_.push_back({done,-1,scopes_.size()});
        for (size_t i=0; i<x->cases.size(); ++i) {
            start(bodies[i]); lowerBlock(x->cases[i].body); jmp(done);
        }
        loops_.pop_back();
        start(done);
    }

    void lowerLocalDecl(VarDeclarator* d) {
        loc(d->name);
        Type t = d->semType;
        Val v = localVal(d, d->name);
        if (!d->dimensions.empty()) {
            auto* lit = dynamic_cast<ArrayLiteralExpr*>(d->initExpr);
            if (d->initExpr && !lit) {
                movVal(v, convert(lowerExpr(d->initExpr), d->initExpr->semType, t, d->name));
            } else {
                mov(v.a, makeArray(t, d->dimensions, 0, lit, d->name));
            }
        } else if (d->initExpr) {
            if (auto lit = dynamic_cast<ArrayLiteralExpr*>(d->initExpr)) {
                std::vector<ExprNode*> none;
                mov(v.a, makeArray(t, none, 0, lit, d->name));
            } else {
                movVal(v, convert(lowerExpr(d->initExpr), d->initExpr->semType, t, d->name));
            }
        } else {
            movVal(v, zeroVal(t));
        }
    }

    void lowerReturn(ReturnStatement* r) {
        Type ret = curDecl_->resultType();
        if (r->value && !ret.isVoid()) {
            Val v = convert(lowerExpr(r->value), r->value->semType, ret);
            if (!scopes_.empty()) {
                // 先求值再清理：返回值拷贝出来，避免 defer 修改变量后影响它。
                Val copy = newVal(ret);
                movVal(copy, v);
                v = copy;
                AsyncSuppress suppress(asyncSuppression_);
                exitScopes(0);
            }
            Inst& inst = add(Op::Ret);
            inst.a = v.a;
            inst.b = v.b;
        } else {
            exitScopes(0);
            add(Op::Ret);
        }
        start(newBlock());
    }

    // ------------------------------------------------------------------
    // 函数
    // ------------------------------------------------------------------
    void beginFunction(const std::string& name, const std::string& display) {
        fn_ = Function();
        fn_.name = name;
        fn_.display = display;
        cur_ = fn_.newBlock();
        locals_.clear();
        literalStrings_.clear();
        params_.clear();
        thisVal_ = Val();
        loops_.clear();
        scopes_.clear();
        deferArmed_.clear();
        caught_.clear();
        fnUnwind_ = -1;
        curDecl_ = nullptr;
    }

    void finishFunction() {
        // 异常离开本函数时，调用链已在各调用点记录；这里直接带着待处理异常返回(返回值无意义)。
        for (Block& b : fn_.blocks) {
            if (!b.insts.empty()) {
                Op op = b.insts.back().op;
                if (op == Op::Ret || op == Op::Jmp || op == Op::Br || op == Op::Trap) continue;
            }
            cur_ = b.id;
            // 缺少 return 的非 void 函数返回零；先生成零值，再放 Ret。
            Reg z0 = NoReg, z1 = NoReg;
            if (!fn_.returns.empty()) z0 = constInt(0, fn_.returns[0]);
            if (fn_.returns.size() > 1) z1 = constInt(0, fn_.returns[1]);
            Inst& r = add(Op::Ret);
            r.a = z0;
            r.b = z1;
        }
        mod.functions.push_back(fn_);
    }

    void lowerFunction(FunctionDeclaration* d) {
        if (d->isBuiltin) return;
        beginFunction(symbolOf(d), d->owner ? d->owner->name->value + "." + d->name->value : d->name->value);
        curDecl_ = d;
        loc(d->name);
        if (d->owner && !d->isStatic) {
            thisVal_.a = fn_.newReg(VT::Ref);
        }
        for (size_t pi = 0; pi < d->paramOrder.size(); ++pi) {
            Type t = d->paramType(pi);
            Val v;
            if (t.isVar()) { v.a=fn_.newReg(VT::VarMeta); v.b=fn_.newReg(VT::Int); }
            else if (isStr(t)) { v.a = fn_.newReg(VT::Ref); v.b = fn_.newReg(VT::Int); }
            else v.a = fn_.newReg(vtOf(t));
            params_.push_back(v);
        }
        fn_.paramCount = static_cast<int>(fn_.regTypes.size());
        if (d->isConstructor) emitCtorPrelude(d);
        Type ret = d->resultType();
        if (!ret.isVoid()) {
            if (ret.isVar()) fn_.returns = {VT::VarMeta,VT::Int};
            else if (isStr(ret)) { fn_.returns.push_back(VT::Ref); fn_.returns.push_back(VT::Int); }
            else fn_.returns.push_back(vtOf(ret));
        }
        lowerStatements(d->body, true);
        finishFunction();
    }

    // 全局变量与类静态字段初始化：登记根并按源码顺序求值初始化表达式。
    void initStorage(VarDeclarator* d, const std::string& sym) {
        Type t = d->semType;
        loc(d->name);
        if (t.isVar() || isStr(t) || isRefType(t)) {
            Reg addr = symAddr(sym);
            callRt(t.isVar() ? "cm_var_root_register" : "cm_root_register", {addr});
        }
        if (!d->initExpr && d->dimensions.empty()) return;
        Val v = declValue(d);
        Reg addr = symAddr(sym);
        memStore(addr, 0, v, t, false);
    }

    void lowerInit() {
        beginFunction("cm$init", "<init>");
        for (auto& g : globals_) {
            parser_ = g.second;
            fileName_ = parser_->lexer->filePath;
            initStorage(g.first, globalSym(g.first));
        }
        for (StaticField& sf : statics_) {
            parser_ = sf.parser;
            fileName_ = parser_->lexer->filePath;
            initStorage(sf.decl, staticSym(sf.decl));
        }
        add(Op::Ret);
        finishFunction();
    }

    // 带初始化或数组维度的声明的初始值(全局变量、静态字段、实例字段共用)。
    Val declValue(VarDeclarator* d) {
        Type t = d->semType;
        Val v;
        if (!d->dimensions.empty()) {
            auto* lit = dynamic_cast<ArrayLiteralExpr*>(d->initExpr);
            if (d->initExpr && !lit) return convert(lowerExpr(d->initExpr), d->initExpr->semType, t, d->name);
            v.a = makeArray(t, d->dimensions, 0, lit, d->name);
            return v;
        }
        if (auto lit = dynamic_cast<ArrayLiteralExpr*>(d->initExpr)) {
            std::vector<ExprNode*> none;
            v.a = makeArray(t, none, 0, lit, d->name);
            return v;
        }
        return convert(lowerExpr(d->initExpr), d->initExpr->semType, t, d->name);
    }

    // ---- 实例字段初始化 -----------------------------------------------
    static bool hasFieldInit(VarDeclarator* v) {
        return !v->isStatic && (v->initExpr || !v->dimensions.empty());
    }
    bool ownsInit(ObjectDeclaration* cls) {
        for (ExprNode* member : cls->body)
            if (auto v = dynamic_cast<VarDeclarator*>(member))
                if (hasFieldInit(v)) return true;
        return false;
    }
    bool ownsInitChain(ObjectDeclaration* cls) {
        for (; cls; cls = baseOf(cls)) if (ownsInit(cls)) return true;
        return false;
    }
    std::string classInitSym(ObjectDeclaration* cls) { return "cm$init$" + cls->name->value; }

    // 调用构造函数。args 已经按参数类型转换并展开，不含 this。
    void callCtor(Reg self, FunctionDeclaration* ctor, const std::vector<Reg>& args) {
        std::vector<Reg> all = {self};
        all.insert(all.end(), args.begin(), args.end());
        Inst& call = add(Op::Call);
        call.callKind = CallKind::Language;
        call.sym = symbolOf(ctor);
        call.args = all;
        if (isThrowing(ctor) || (ctor->owner && initThrows(ctor->owner))) checkPending();
    }

    // 没有构造函数的类：先完成基类部分，再执行本类字段初始化。
    void initFieldChain(Reg self, ObjectDeclaration* cls) {
        if (cls->implicitBaseCtor) {
            callCtor(self, cls->implicitBaseCtor, std::vector<Reg>{});
        } else if (ObjectDeclaration* base = baseOf(cls)) {
            initFieldChain(self, base);
        }
        if (ownsInit(cls)) {
            Inst& call = add(Op::Call);
            call.callKind = CallKind::Language;
            call.sym = classInitSym(cls);
            call.args = {self};
            if (initThrows(cls)) checkPending();
        }
    }

    // 构造函数开头：先基类构造(或基类字段链)，再本类字段，然后才是函数体。
    void emitCtorPrelude(FunctionDeclaration* d) {
        ObjectDeclaration* cls = d->owner;
        ObjectDeclaration* base = baseOf(cls);
        if (d->baseCtor) {
            std::vector<Reg> args;
            for (size_t i = 0; i < d->baseInitArgs.size(); ++i) {
                Type pt = d->baseCtor->paramType(i);
                ExprNode* arg = d->baseInitArgs[i];
                Val av = convert(lowerExpr(arg), arg->semType, pt, d->baseInitType);
                appendArgs(args, av, pt);
            }
            callCtor(thisVal_.a, d->baseCtor, args);
        } else if (base) {
            initFieldChain(thisVal_.a, base);
        }
        if (ownsInit(cls)) {
            Inst& call = add(Op::Call);
            call.callKind = CallKind::Language;
            call.sym = classInitSym(cls);
            call.args = {thisVal_.a};
            if (initThrows(cls)) checkPending();
        }
    }

    // cm$init$<类>(this)：只初始化本类字段。基类部分由构造函数或 initFieldChain 先完成。
    void lowerClassInit(ObjectDeclaration* cls) {
        parser_ = classParser_[cls];
        fileName_ = parser_->lexer->filePath;
        beginFunction(classInitSym(cls), cls->name->value + ".<init>");
        Token* retTok = new Token(0, 0, 0, TokEnum::type_void, "void");
        Token* nameTok = new Token(cls->name->row, cls->name->col, 0, TokEnum::IDENTIFIER, "<init>");
        FunctionDeclaration* synthetic = new FunctionDeclaration(cls, retTok, nameTok, false);
        synthetic->owner = cls;
        curDecl_ = synthetic;
        thisVal_.a = fn_.newReg(VT::Ref);
        fn_.paramCount = 1;
        for (ExprNode* member : cls->body) {
            auto v = dynamic_cast<VarDeclarator*>(member);
            if (!v || !hasFieldInit(v)) continue;
            loc(v->name);
            Val value = declValue(v);
            memStore(thisVal_.a, 8 * fieldWord(cls, v, v->name), value, v->semType, false);
            if (v->initExpr && scan(v->initExpr)) checkPending();
        }
        finishFunction();
    }

    // 初始化函数由链上最近的、自己有初始化的类提供。
    ObjectDeclaration* initOwner(ObjectDeclaration* cls) {
        for (; cls; cls = baseOf(cls)) if (ownsInit(cls)) return cls;
        return nullptr;
    }

    // ---- 方法分派 -------------------------------------------------------
    // cm$<类>$<方法>$v：按接收者的实际类调用对应实现，参数与返回值原样传递。
    void lowerDispatcher(FunctionDeclaration* fnDecl) {
        beginFunction(symbolOf(fnDecl) + "$v", "<dispatch>");
        std::vector<Reg> args;
        Reg self = fn_.newReg(VT::Ref);
        args.push_back(self);
        for (size_t pi = 0; pi < fnDecl->paramOrder.size(); ++pi) {
            Type t = fnDecl->paramType(pi);
            if (t.isVar()) { args.push_back(fn_.newReg(VT::VarMeta)); args.push_back(fn_.newReg(VT::Int)); }
            else if (isStr(t)) { args.push_back(fn_.newReg(VT::Ref)); args.push_back(fn_.newReg(VT::Int)); }
            else args.push_back(fn_.newReg(vtOf(t)));
        }
        fn_.paramCount = static_cast<int>(fn_.regTypes.size());
        Type ret = fnDecl->resultType();
        if (!ret.isVoid()) {
            if (ret.isVar()) fn_.returns = {VT::VarMeta,VT::Int};
            else if (isStr(ret)) { fn_.returns.push_back(VT::Ref); fn_.returns.push_back(VT::Int); }
            else fn_.returns.push_back(vtOf(ret));
        }
        auto forward = [&](FunctionDeclaration* target) {
            Reg r0 = fn_.returns.size() > 0 ? newReg(fn_.returns[0]) : NoReg;
            Reg r1 = fn_.returns.size() > 1 ? newReg(fn_.returns[1]) : NoReg;
            Inst& call = add(Op::Call);
            call.callKind = CallKind::Language;
            call.sym = symbolOf(target);
            call.args = args;
            call.dst = r0;
            call.dst2 = r1;
            Inst& done = add(Op::Ret);
            done.a = r0;
            done.b = r1;
        };
        Reg info = load(self, 0, VT::Int, 8, false);
        for (auto& entry : dispatch_[fnDecl]) {
            Reg classInfo = symAddr(classInfoSym(entry.first));
            int hit = newBlock(), next = newBlock();
            br(cmp(Cond::Eq, info, classInfo), hit, next);
            start(hit);
            forward(entry.second);
            start(next);
        }
        forward(fnDecl);
        finishFunction();
    }

    void lowerEntry() {
        beginFunction("cm_main", "main");
        fn_.returns.push_back(VT::Int);
        {
            ObjectDeclaration* rtCls = classNamed("RuntimeError", nullptr);
            ObjectDeclaration* caCls = classNamed("CancelledError", nullptr);
            ObjectDeclaration* toCls = classNamed("TimeoutError", nullptr);
            callRt("cm_rt_set_exceptions", {
                symAddr(classInfoSym(rtCls)),
                symAddr(classInfoSym(caCls)),
                symAddr(classInfoSym(toCls))
            });
        }
        {
            Inst& call = add(Op::Call);
            call.callKind = CallKind::Language;
            call.sym = "cm$init";
        }
        // 全局初始化失败：不再进入 main，待处理异常由运行时报告。
        {
            Reg p = callRt("cm_exc_pending", {}, 1, VT::Int).first;
            int failed = newBlock(), go = newBlock();
            br(p, failed, go);
            start(failed);
            Reg one = constInt(1);
            Inst& r = add(Op::Ret);
            r.a = one;
            start(go);
        }
        Reg result = newReg(VT::Int);
        {
            Inst& call = add(Op::Call);
            call.callKind = CallKind::Language;
            call.sym = "cm$main";
            call.dst = result;
        }
        Inst& ret = add(Op::Ret);
        ret.a = result;
        mod.functions.push_back(fn_);
    }
};

} // 结束匿名命名空间

ir::Module lowerProgram(bool pollSafepoints, bool asyncSafepoints) {
    Lowerer lowerer;
    lowerer.pollSafepoints = pollSafepoints;
    lowerer.asyncSafepoints = asyncSafepoints;
    lowerer.mod.asyncRequired = asyncSafepoints;
    lowerer.run();
    return std::move(lowerer.mod);
}

} // 结束 backend 命名空间

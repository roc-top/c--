// Generator.cpp：把前端 AST 降级成 src/ir 的 LLVM 兼容 IR。
//
// 覆盖范围（与 document/impl/ir.md 的类型映射一致）：
//   - 数值类型 char / int8..64 / uint8..64 / wchar / float / double / bool
//   - string（{ ptr, i64 }）与字符串拼接、比较、切片、长度
//   - 任意维数组 T[][]...（AS1 指针 → { data, len, cap } 对象；多维的每个元素
//     本身又是数组引用，每层独立管理容量），含切片赋值与 `a[lo:hi] = 源`
//   - 函数（跨模块、递归、多参数、重载）、全局变量、类（字段布局、构造、方法、继承、
//     虚分派、静态成员、类型测试与向下转换）
//   - var：标量/string/数组引用/类实例/动态对象；动态对象字面量与 keys/remove
//   - 控制流：block / if / while / do-while / for / range-for（数组/string/lo..hi）/
//     switch / break / continue / return
//   - throw/try/catch/defer（待处理槽 + 清理链）、go/await/并发清单
//
// atomic：整程序含 atomic 时，全局/字段/数组走 cm_shared_*；块入口走
// cm_atomic_begin/load_path/target_*/enter，退出（含异常）走 cm_atomic_leave。
// 部分 var 形状（把函数返回的 var 当结构体值直接存取）还依赖后端支持聚合值。
//
// 约定：
//   - 局部变量和形参统一在 entry 块建 alloca（addrspace(2)），不做 phi；
//   - 运行时 C ABI 调用边界用 addrspacecast：语言栈(AS2) → 默认地址空间(AS0)；
//   - 数组对象与数据放在 AS1（托管堆），由运行时 cm_alloc / cm_alloc_array 分配；
//   - 字符串仍是 AS0 数据（运行时字符串辅助函数的内部堆）。
#include "Generator.h"

#include "../lexer/Lexer.h"
#include "../parse/ExprNode.h"
#include "../parse/Helper.h"
#include "../parse/Parser.h"

#include "../ir/Instruction.h"
#include "../ir/Module.h"
#include "../ir/Type.h"
#include "../ir/Value.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <chrono>
#include <limits>
#include <iostream>
#include <unordered_map>
#include <unordered_set>
#include <ostream>
#include <sstream>
#ifndef _WIN32
#include <sys/resource.h>
#endif

void dumpModuleStats(cminus::ir::Module& m);

void dumpModuleStats(cminus::ir::Module& m) {
    size_t functions = m.functions().size();
    size_t blocks = 0;
    size_t instructions = 0;
    for (const auto& fn : m.functions()) {
        for (cminus::ir::BasicBlock* bb : fn->blocks()) {
            ++blocks;
            instructions += bb->instructions().size();
        }
    }
    std::cerr << "[CM_IR_STATS] functions=" << functions
              << " blocks=" << blocks
              << " instructions=" << instructions
              << " globals=" << m.globals().size() << "\n";
}

#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace irgen {
namespace {

namespace lir = cminus::ir;

using Inst = lir::Instruction;

// 进程峰值常驻内存（MiB）。
static size_t peakRssMiB() {
#ifndef _WIN32
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) != 0) return 0;
#ifdef __APPLE__
    return static_cast<size_t>(ru.ru_maxrss) / (1024 * 1024); // macOS 是字节
#else
    return static_cast<size_t>(ru.ru_maxrss) / 1024;          // Linux 是 KiB
#endif
#else
    return 0;
#endif
}

// CM_IR_TIME 下的分阶段报告：耗时 + 进程峰值内存。
// 峰值是单调的，所以相邻两行之差就是该阶段新增的内存。
struct PhaseReport {
    const bool on = std::getenv("CM_IR_TIME") != nullptr;
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();

    void mark(const char* what) {
        if (!on) return;
        const double ms = std::chrono::duration<double, std::milli>(
                              std::chrono::steady_clock::now() - t0).count();
        std::cerr << "[ir] " << what << "=" << static_cast<long>(ms)
                  << "ms 峰值内存=" << peakRssMiB() << "MiB\n";
        t0 = std::chrono::steady_clock::now();
    }
};

// 运行时的错误码，与 src/runtime/cabi/runtime_cabi.h 一致。
enum {
    CM_ERR_BOUNDS = 1,
    CM_ERR_NULL_REF = 3,
    CM_ERR_BAD_CAST = 5,
    CM_ERR_BAD_CONVERSION = 7,
    CM_ERR_BAD_SCALAR = 8,
    CM_ERR_VAR_TYPE = 9,
};

bool isStr(const Type& t) { return t.isString(); }
bool isArr(const Type& t) { return t.isArray(); }
bool isRef(const Type& t) { return t.isClass() || t.isArray() || t.isFunction(); }

bool unsignedCompare(const Type& t) { return t.isUnsigned() || t.isWchar(); }

// 数组元素的字节宽度。与旧后端 elementSize 保持一致（字符串 16 字节 = 指针 + 长度）。
uint32_t elementSize(const Type& t) {
    if (t.isVar()) return 16;
    if (isStr(t)) return 16;
    if (isRef(t) || t.isCptr() || t.isFunction()) return 8;
    if (t.isWchar()) return 4;
    if (t.isFloat()) return t.kind == TokEnum::type_double ? 8 : 4;
    switch (t.kind) {
        case TokEnum::type_bool:
        case TokEnum::type_char:
        case TokEnum::type_int8:
        case TokEnum::type_uint8:
            return 1;
        case TokEnum::type_int16:
        case TokEnum::type_uint16:
            return 2;
        case TokEnum::type_int:
        case TokEnum::type_uint:
            return 4;
        default:
            return 8;
    }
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

// 生成的 IR 符号前缀与几个固定名字。集中在这里，避免同一串字面量
// 散落在几十处（改一次命名规则要翻遍整个文件，也容易漏改）。
namespace sym {
// 所有用户可见符号的公共前缀。模块分隔符与重载签名都在 LLVM 的普通标识符
// 字符集之外，所以用到这些名字的地方一律加引号输出。
constexpr const char* kPrefix = "cm$";
constexpr const char* kMethodSep = "$";
// 字符串常量、全局变量与函数的分段前缀。
constexpr const char* kStringPrefix = "cm$str$";
constexpr const char* kGlobalPrefix = "cm$g$";
// 运行时辅助函数统一以 cm_ 开头（与 src/runtime/cabi 的导出名一致）。
// 进程入口：语言层入口是 cm$main，C 运行时看到的入口是 cm_main。
constexpr const char* kUserEntry = "cm$main";
constexpr const char* kEntryWrapper = "cm_main";
// 全局变量初始化函数（等价于 LLVM 挂在 llvm.global_ctors 上的函数）。
constexpr const char* kGlobalInit = "cminus.global_init";
} // 结束命名空间 sym

// 把标识符编码成合法的 LLVM 名字片段：ASCII 字母数字与 . _ $ 保留，其余字节写成 $XX。
std::string mangleIdent(const std::string& name) {
    std::string out;
    out.reserve(name.size());
    static const char* hex = "0123456789ABCDEF";
    for (unsigned char c : name) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '$';
        if (ok) {
            out += static_cast<char>(c);
        } else {
            out += '$';
            out += hex[c >> 4];
            out += hex[c & 0xF];
        }
    }
    return out;
}

// const 变量的写入会被静默忽略（与旧后端一致）。
bool isConstWriteTarget(ExprNode* e) {
    if (auto v = as<VariableExpr>(e)) return v->decl && v->decl->isConst;
    if (auto m = as<MemberAccessExpr>(e)) return m->field && m->field->isConst;
    return false;
}

class Generator {
public:
    explicit Generator(int debugInfo, LoopSafepoints loops = {});

    std::string run();
    void run(std::ostream& os);
    void build();
    lir::Module* module() { return mod_.get(); }

private:
    // ------------------------------------------------------------------
    // 状态
    // ------------------------------------------------------------------
    lir::Context ctx_;
    lir::DataLayout layout_;
    std::unique_ptr<lir::Module> mod_;

    // 指令的块式分配器：一次申请一大块，按需切分。
    // 这样 76 万条指令只有几十次 malloc，省掉每条 16~32 字节的分配头，
    // 也大幅改善遍历时的缓存局部性。
    struct InstArena {
        struct Chunk {
            std::unique_ptr<char[]> data;
            size_t used = 0;
            size_t cap = 0;
        };
        std::vector<Chunk> chunks;

        ~InstArena() { clear(); }

        static constexpr size_t kAlign = alignof(Inst);
        static size_t alignUp(size_t n) { return (n + kAlign - 1) & ~(kAlign - 1); }

        void* alloc(size_t n) {
            n = alignUp(n);
            if (chunks.empty() || chunks.back().used + n > chunks.back().cap) {
                Chunk c;
                c.cap = 1 << 20;                     // 1 MiB 一块
                if (c.cap < n) c.cap = n;
                c.data.reset(new char[c.cap]);
                chunks.push_back(std::move(c));
            }
            Chunk& c = chunks.back();
            void* p = c.data.get() + c.used;
            c.used += n;
            return p;
        }

        // 逆序结束所有指令。每条指令的大小可以由它自己的操作数个数反推
        // （指令头 + n 个 Use，按 Inst 对齐），所以不需要另外维护一张
        // 「所有指令指针」的表 —— 那张表在千万级指令上是 8 B/条，
        // 上百 MB，而且每次 push_back 都可能触发扩容搬运。
        void clear() {
            const size_t instBytes = alignUp(sizeof(Inst));
            for (auto it = chunks.rbegin(); it != chunks.rend(); ++it) {
                size_t off = 0;
                while (off < it->used) {
                    auto* inst = reinterpret_cast<Inst*>(it->data.get() + off);
                    const size_t bytes = alignUp(instBytes + inst->numOperands() * sizeof(lir::Use));
                    inst->~Instruction();
                    off += bytes;
                }
            }
            chunks.clear();
        }
    };
    InstArena arena_;

    // 指令与它的操作数区一次性分配：整条 IR 只需一次 malloc，
    // 而不是「指令一次 + new Use[n] 一次」。Use 地址仍然稳定（构造后不再扩容）。
    Inst* makeInst(lir::Opcode op, lir::Type* rt, unsigned numOperands) {
        const size_t align = alignof(Inst);
        const size_t instBytes = (sizeof(Inst) + align - 1) & ~(align - 1);
        char* mem = static_cast<char*>(arena_.alloc(instBytes + numOperands * sizeof(lir::Use)));
        lir::Use* uses = numOperands
            ? reinterpret_cast<lir::Use*>(mem + instBytes)
            : nullptr;
        for (unsigned i = 0; i < numOperands; ++i) new (uses + i) lir::Use();
        auto* inst = new (mem) Inst(op, rt, numOperands, uses);
        if (curFn_) inst->attachSide(&curFn_->sideTable());
        applyDebugLoc(inst);
        return inst;
    }

    // ---- 调试信息 ----
    // 当前正在降级的源码位置。语句/表达式入口更新它，makeInst 采样一次，
    // 这样每条指令都带上自己的 !dbg 位置。
    Loc curLoc_{};
    unsigned curFnDbgFile_ = 0;
    unsigned curFnDbgLine_ = 0;
    // 位置解析缓存：locate() 要做二分查找 + 线性找 Lexer，
    // 同一处源码会被连续多条指令复用，缓存能摊掉绝大部分开销。
    bool locCacheValid_ = false;
    const char* locCacheText_ = nullptr;
    uint32_t locCacheLen_ = 0;
    unsigned locCacheFile_ = 0;
    unsigned locCacheLine_ = 0;
    unsigned locCacheCol_ = 0;

    void applyDebugLoc(Inst* inst) {
        if (!debugOn_ || !inst) return;
        if (!curLoc_.text) {
            // 没有当前节点：退回函数起始行。
            if (curFnDbgFile_ && curFnDbgLine_)
                inst->setDebugLoc(curFnDbgFile_, static_cast<int>(curFnDbgLine_), 1);
            return;
        }
        if (!locCacheValid_ || locCacheText_ != curLoc_.text || locCacheLen_ != curLoc_.length) {
            // 这里不查路径字符串：直接拿 Lexer 的编号 + 二分定位。
            Lexer* lx = lexerFor(curLoc_.text);
            int row = 0, col = 0;
            if (lx) lx->positionOf(curLoc_.text, row, col);
            locCacheText_ = curLoc_.text;
            locCacheLen_ = curLoc_.length;
            locCacheValid_ = true;
            locCacheFile_ = debugFileIdOfLexer(lx);
            locCacheLine_ = static_cast<unsigned>(row < 0 ? 0 : row);
            locCacheCol_ = static_cast<unsigned>(col < 0 ? 0 : col);
        }
        // 解析失败（合成位置不属于任何 Lexer）时同样退回函数起始行：
        // 带调试信息的函数里，任何一条没有 !dbg 的指令都会让 LLVM
        // 判定整份调试信息无效并丢弃。
        if (locCacheFile_ && locCacheLine_)
            inst->setDebugLoc(locCacheFile_, static_cast<int>(locCacheLine_), static_cast<int>(locCacheCol_));
        else if (curFnDbgFile_ && curFnDbgLine_)
            inst->setDebugLoc(curFnDbgFile_, static_cast<int>(curFnDbgLine_), 1);
    }

    // 把源码位置写到函数上，供打印时生成 DISubprogram。
    void setFunctionDebugLoc(lir::Function* f, Loc l) {
        if (!debugOn_ || !f) return;
        Lexer* lx = l.text ? lexerFor(l.text) : nullptr;
        int row = 0, col = 0;
        if (lx) lx->positionOf(l.text, row, col);
        unsigned id = debugFileIdOfLexer(lx);
        // 位置解析失败时退回模块入口文件，至少让 DISubprogram 有合法 scope，
        // 不因为缺文件让整份调试信息被丢弃。
        if (!id && !mod_->sourceFile().empty()) id = mod_->debugFileId(mod_->sourceFile());
        if (!id) return;
        f->setDebugLoc(id, row > 0 ? row : 1);
    }

    // 进入一条语句/表达式时更新位置。RAII 保存上一层，出作用域自动恢复，
    // 避免兄弟节点的位置串到父节点后续生成的指令上。
    struct LocScope {
        Generator& g;
        Loc saved;
        explicit LocScope(Generator& gen, Loc l) : g(gen), saved(gen.curLoc_) {
            if (l) g.curLoc_ = l;
        }
        ~LocScope() { g.curLoc_ = saved; }
    };

    lir::Function* curFn_ = nullptr;
    // 是否采集指令的源码位置。与 Module 的调试信息开关同一来源：
    // CM_NO_DEBUG_INFO 一处控制，否则会出现「关了元数据但还在为每条指令
    // 解析行列」这种白付开销（位置解析正是生成阶段最贵的一步）。
    bool debugOn_ = false;
    LoopSafepoints loopSafepoints_{};
    FunctionDeclaration* curDecl_ = nullptr;
    FunctionDeclaration* stdStringCopyTo_ = nullptr;
    FunctionDeclaration* stdArrayCopyRange_ = nullptr;
    // 当前正在降级的类作用域。字段初始化器没有对应的 FunctionDeclaration，
    // 裸字段名（`int c = a + b;` 里的 a、b）要靠它解析到正确的类。
    ObjectDeclaration* curClass_ = nullptr;
    Type curRet_;
    lir::BasicBlock* entry_ = nullptr;
    lir::BasicBlock* cur_ = nullptr;
    int blockCounter_ = 0;
    // 函数内每种运行时错误共用的 panic 块。每进入一个新函数要清空。
    // 键是 (错误种类, 块地址)：两个指针合成一个键，不需要给 pair 写 hash。
    std::map<std::pair<uint32_t, lir::BasicBlock*>, lir::BasicBlock*> panicBlocks_;
    bool insidePanic_ = false;
    // 本路径上已确认非空的变量槽。键是变量的栈槽，不是载入的指针值：
    // 每次读变量都会生成一条新的 load，按指针身份去重不起作用。
    // 写入该槽（storeValue）立即失效；进入新的用户基本块也失效。
    std::unordered_map<lir::Value*, bool> nullCheckedSlots_;
    // 本地对象引用初始化自 new 且本函数内从未改绑时，它的非空性不随基本块变化。
    // nullCheck 按语句块清理 nullCheckedSlots_，这里保留跨循环/分支的静态事实。
    std::unordered_map<VarDeclarator*, bool> localNonNullCache_;
    bool startFromNullCheck_ = false;

    // 每个函数：形参 alloca 与局部变量 alloca；跨函数按声明指针查找。
    //
    // 这些表都是「指针键 → 值」的直接映射，且迭代只用于查找（不依赖顺序），
    // 所以用哈希表而不是 std::map：变量访问、函数调用、this 访问、字段访问
    // 全在热路径上，原来的每次 O(log n) 比较 + 一次节点分配是白付的。
    std::vector<lir::Value*> params_;
    std::unordered_map<VarDeclarator*, lir::Value*> locals_;
    // 定长、不逃逸、标量元素的局部数组：数据与 length 进帧，不经 cm_alloc_array。
    struct StackArray {
        lir::Value* data = nullptr;     // alloca elem, imm = capacity
        lir::Value* length = nullptr;   // alloca i64
        int64_t capacity = 0;
        Type elem;
    };
    std::unordered_map<VarDeclarator*, StackArray> stackArrays_;
    // 局部 class 实例不逃逸时，把实例字段直接放进帧里（标量替换）。
    // 键是该局部变量的 VarDeclarator；字段槽仍是 alloca，引用/var 字段自动进根位图。
    struct StackObject {
        ObjectDeclaration* cls = nullptr;
        std::unordered_map<VarDeclarator*, lir::Value*> fields;
    };
    std::unordered_map<VarDeclarator*, StackObject> stackObjects_;
    // 本函数没有改绑的定长标量数组：缓存 data，按下标直接寻址。
    struct CachedFixedArray {
        lir::Value* dataSlot = nullptr;    // 元素缓冲指针槽，GC 根
        lir::Value* lengthSlot = nullptr;  // 运行期长度；编译期长度时为空
        int64_t capacity = 0;
        Type elem;
    };
    std::unordered_map<VarDeclarator*, CachedFixedArray> cachedFixedArrays_;
    // 本函数没有改绑的可增长标量数组：缓存 data/length/capacity。
    // 追加、改绑和语言调用之后重新装载，因为扩容会换掉 data。
    struct CachedGrowableArray {
        lir::Value* arrSlot = nullptr;
        lir::Value* dataSlot = nullptr;
        lir::Value* lengthSlot = nullptr;
        lir::Value* capacitySlot = nullptr;
        Type elem;
    };
    std::unordered_map<VarDeclarator*, CachedGrowableArray> cachedGrowableArrays_;
    std::unordered_map<VarDeclarator*, lir::GlobalVariable*> globals_;
    std::unordered_map<FunctionDeclaration*, lir::Function*> fnMap_;
    std::unordered_map<FunctionDeclaration*, std::vector<lir::Argument*>> fnArgs_;
    // 实例方法的 this。作为第一个形参传入，函数体里当作普通变量使用。
    std::unordered_map<FunctionDeclaration*, lir::Argument*> thisArg_;
    // 当前函数里 this 的栈槽（没有实例方法时为 nullptr）。
    lir::Value* thisSlot_ = nullptr;
    lir::Value* capturedThis_ = nullptr;
    lir::Value* closureSlot_ = nullptr;
    std::unordered_map<VarDeclarator*, lir::Value*> captureLocal_;
    std::unordered_map<FunctionDeclaration*, std::unordered_map<int, lir::Value*>> captureParam_;
    std::unordered_map<std::string, lir::GlobalVariable*> cellDescs_;
    int lambdaSerial_ = 0;

    // 声明了函数体、需要降级的函数。按模块依赖顺序（被导入者先）。
    std::vector<FunctionDeclaration*> definitions_;

    // 被导入模块里因为用到暂不支持构造（atomic、部分 var 形状）而只生成
    // 声明的函数。它们没有函数体，一旦被调用就会在
    // 链接期变成「未定义符号」。记下来，在调用点给出可读错误，而不是让用户
    // 编译成功后再面对链接器的一行英文。
    std::unordered_map<FunctionDeclaration*, const Node*> bodylessDecls_;

    // 每个类对应的字段初始化函数 `cm$%init$<类>`。基类的先建。
    std::unordered_map<ObjectDeclaration*, lir::Function*> classInits_;

    // 对象布局与 C++ 一致：word 0 放类型描述指针（对应 C++ vptr 的位置），
    // 用户字段从 word 1 开始，按「基类字段在前 + 声明顺序 + 自然对齐」排布。
    //
    // 与 C++ 的唯一差别：C++ 只给多态类加 vptr，这里给**每个类**都加类型字。
    // 原因是两条硬约束：
    //   1. 运行时（runtime_cabi.cpp）已经按「word 0 = CmClassInfo*」构造异常对象
    //      和 Canceller，字段从 word 1 起；只有所有类都带头才能与这个 ABI 对齐。
    //   2. 布局不能依赖「有没有派生类」：否则在另一个模块里新增 class D : C
    //      会悄悄改变 C 的字段偏移，跨模块/增量编译立刻分叉。
    static constexpr unsigned kHeaderWords = 1;

    struct ClassLayout {
        ObjectDeclaration* decl = nullptr;
        std::vector<VarDeclarator*> fields;              // 实例字段，按地址顺序
        std::unordered_map<VarDeclarator*, unsigned> index;   // 字段 -> 结构体下标（已含类型字）
        lir::Type* type = nullptr;                        // 具名结构体
        const ClassLayout* base = nullptr;
    };
    std::unordered_map<ObjectDeclaration*, std::unique_ptr<ClassLayout>> classLayouts_;
    std::unordered_map<ObjectDeclaration*, lir::GlobalVariable*> classInfos_;
    std::unordered_map<std::string, lir::GlobalVariable*> elemDescs_;
    lir::GlobalVariable* arrayObjDesc_ = nullptr;
    unsigned nextClassId_ = 0;
    unsigned elemDescCount_ = 0;

    // 运行时声明按名字查。34 个包装函数在调用点被反复调用（crypto 类程序
    // 几十万次），用哈希表而不是红黑树。
    std::unordered_map<std::string, lir::Function*> rt_;
    // 需要启动期初始化的全局变量（数组等不能在常量里表达的类型）。
    std::vector<VarDeclarator*> pendingGlobals_;
    lir::Function* globalInit_ = nullptr;
    // 每个字符串字面量一次查找，同样用哈希表。
    std::unordered_map<std::string, lir::GlobalVariable*> stringConsts_;
    int stringCounter_ = 0;

    struct LoopRec {
        lir::BasicBlock* brk;
        lir::BasicBlock* cont;   // switch 为 nullptr：continue 穿过它找外层循环
        bool wroteRoots = false; // 本轮循环写过根可见栈槽，回边需要 poll
    };
    std::vector<LoopRec> loops_;

    struct TaskLaunchSpec {
        lir::Function* wrapper = nullptr;
        lir::Type* argType = nullptr;
        lir::GlobalVariable* argDesc = nullptr;
        std::vector<Type> fields;
        int outputIndex = -1;
    };
    std::map<std::pair<FunctionDeclaration*, bool>, TaskLaunchSpec> taskSpecs_;
    uint64_t taskWrapperCount_ = 0;
    uint64_t taskArgDescCount_ = 0;
    // await 清单生成时临时压栈：异常检查先跳到当前清单的 abort 块。
    std::vector<lir::BasicBlock*> groupCleanupTargets_;

    // ------------------------------------------------------------------
    // 清理作用域（defer）
    //
    // defer 的语义是「离开所属块时执行」。作用域栈把「哪些 defer 还没执行」
    // 和「当前在第几层」绑在一起；所有退出路径（正常落到块尾、return、
    // break、continue、throw、运行时错误）都调用同一个 emitDefersDownTo，
    // 在该退出点把 defer 体重新降级一遍。
    //
    // 为什么内联复制而不是共享清理块：共享块需要「这次退出去哪」的运行期
    // 参数，而这个后端没有间接跳转；按退出点复制让每个退出点都从 defer 体
    // 直接落到目标，没有额外跳转，也不存在 break/continue 需要两个不同后继
    // 的分派问题。defer 本身少见，代码膨胀有界，换来的是控制流一眼可读。
    struct ScopeRec {
        std::vector<DeferStatement*> defers;
        int loopIndex = -1;      // >=0：本作用域是 loops_ 中该循环的体
        bool isSwitch = false;   // break 可用，continue 要穿过它
        // atomic 块：退出（return/break/异常/落空）时调用 cm_atomic_leave。
        // defer 不能写在 atomic 里，所以本标志与 defers 不会同时有效。
        bool atomicLeave = false;
        // 异常离开本作用域时的清理块，以及它跳去的下一块。
        // 同一作用域可能对应不同后继（内层 try 接住，或继续向外），后继不同就另建一块。
        lir::BasicBlock* excTarget = nullptr;
        lir::BasicBlock* excSucc = nullptr;
        bool excTargetBuilt = false;
    };
    std::vector<ScopeRec> scopes_;
    // 函数里出现过任何 defer。为 false 时 return/break 走零成本快路径。
    bool hasDefers_ = false;
    // 整程序是否出现过 atomic：有则全局/字段/数组走 cm_shared_*。
    bool hasAtomicInProgram_ = false;
    // 进入 try 体时登记分派块，以及当时的作用域下标。
    // 下标以内（含）才是这次 throw 会离开的范围；更外层要等 catch 没接住才清理。
    struct TryFrame {
        lir::BasicBlock* block = nullptr;
        size_t scopeIndex = 0;
    };
    std::vector<TryFrame> tryDispatch_;
    // 正在执行的 catch 体里，被接管的异常值。`throw;` 重新抛出它，
    // 保留原对象身份与原始调用链。
    std::vector<lir::Value*> catchHeld_;
    // 本函数的「不处理异常」出口：跑完所有 defer 后返回零值，交给调用方。
    lir::BasicBlock* unwindBlock_ = nullptr;
    // 构造清理块时置位，防止清理体里的调用再次产生检查（会跳回自己）。
    bool buildingCleanup_ = false;
    std::unordered_map<std::string, lir::GlobalVariable*> srcLocs_;
    size_t srcLocCount_ = 0;
    // return 值在「先求值、后清理」时的中转槽。
    lir::Value* retSlot_ = nullptr;
    lir::Type* retSlotTy_ = nullptr;

    // ------------------------------------------------------------------
    // 基础工具
    // ------------------------------------------------------------------
    lir::Type* voidTy() { return ctx_.voidTy(); }
    lir::Type* i1Ty() { return ctx_.intTy(1); }
    lir::Type* i8Ty() { return ctx_.intTy(8); }
    lir::Type* i16Ty() { return ctx_.intTy(16); }
    lir::Type* i32Ty() { return ctx_.intTy(32); }
    lir::Type* i64Ty() { return ctx_.intTy(64); }
    lir::Type* f32Ty() { return ctx_.floatTy(32); }
    lir::Type* f64Ty() { return ctx_.floatTy(64); }
    lir::Type* ptr0() { return ctx_.ptrTy(0); }
    lir::Type* ptr1() { return ctx_.ptrTy(1); }
    lir::Type* ptr2() { return ctx_.ptrTy(2); }
    // Data* 必须是 AS1：栈上 string 槽才进 GC 位图 / stackRootSlots_（见 string.md、safepoint.md）。
    lir::Type* stringTy() { return ctx_.structTy({ptr1(), i64Ty()}); }
    lir::Type* arrayObjTy() { return ctx_.structTy({ptr1(), i64Ty(), i64Ty(), i64Ty()}); }

    lir::ConstantInt* ci(lir::Type* t, uint64_t v) { return ctx_.getInt(t, v); }
    lir::ConstantFP* cf64(double d) {
        uint64_t bits;
        std::memcpy(&bits, &d, sizeof(bits));
        return ctx_.getFpBits(f64Ty(), bits);
    }
    lir::Value* nullPtr(lir::Type* t) { return ctx_.getNull(t); }

    // 把语言类型映射成 IR 类型。
    lir::Type* lirType(const Type& t) {
        // 任意维数的数组都是数组对象引用；多维只是元素本身又是数组引用，
        // 每层各自是独立对象，与一维共用同一套 {data, length, capacity} 布局。
        if (t.isCptr()) return ptr0();
        if (t.isArray()) return ptr1();
        if (t.isString()) return stringTy();
        // 类实例在 IR 里是托管堆上的指针，指向按 LLVM 规则布局的具名结构体。
        if (t.isClass() || t.isFunction()) return ptr1();
        if (t.isVar()) return ctx_.varTy();
        if (t.isVoid()) return voidTy();
        if (t.isNull()) return ptr1();
        if (t.isBool()) return i1Ty();
        if (t.isChar()) return i8Ty();
        if (t.isWchar()) return i32Ty();
        if (t.isFloat()) return t.kind == TokEnum::type_double ? f64Ty() : f32Ty();
        switch (t.kind) {
            case TokEnum::type_int8:
            case TokEnum::type_uint8:
                return i8Ty();
            case TokEnum::type_int16:
            case TokEnum::type_uint16:
                return i16Ty();
            case TokEnum::type_int:
            case TokEnum::type_uint:
                return i32Ty();
            case TokEnum::type_int64:
            case TokEnum::type_uint64:
                return i64Ty();
            default:
                throw Error("", 0, 0, "无法映射到 IR 的类型: " + t.toString());
        }
    }

    // 目前所有语言类型都能映射到 IR。留这个函数是为了让「签名可否降级」
    // 的判断集中在一处：以后出现新的不可映射类型只改这里。
    bool typeOk(const Type&) { return true; }

    // ------------------------------------------------------------------
    // 源码位置
    // ------------------------------------------------------------------
    // 借用 Lexer 缓存的行首表做二分查找。原来这里是按字节线性扫描，
    // 一条指令一行代码就是 O(文件大小)，为每条指令填 !dbg 时完全不可行。
    // 最近一次定位用的 Lexer。同一函数的节点几乎都来自同一个文件，
    // 缓存后省掉每次 lexerOwning 的表查找（每条指令一次）。
    Lexer* lastLocLexer_ = nullptr;
    const char* lastLocLo_ = nullptr;
    const char* lastLocHi_ = nullptr;

    // Lexer -> 调试文件编号。用指针作键：既不用拷贝路径字符串，
    // 也不需要对路径做哈希（每条指令定位都会走这里）。
    std::unordered_map<const Lexer*, unsigned> lexerFileId_;
    unsigned debugFileIdOfLexer(const Lexer* lx) {
        if (!lx) return 0;
        auto it = lexerFileId_.find(lx);
        if (it != lexerFileId_.end()) return it->second;
        const unsigned id = mod_->debugFileId(lx->filePath);
        lexerFileId_.emplace(lx, id);
        return id;
    }

    Lexer* lexerFor(const char* text) {
        if (lastLocLexer_ && text >= lastLocLo_ && text < lastLocHi_)
            return lastLocLexer_;
        Lexer* lx = lexerOwning(text);
        if (lx) {
            lastLocLexer_ = lx;
            lastLocLo_ = lx->source.data();
            lastLocHi_ = lastLocLo_ + lx->source.size();
        }
        return lx;
    }

    void locate(Loc l, std::string& file, int& row, int& col) {
        file.clear();
        row = col = 0;
        if (!l.text) return;
        Lexer* lx = lexerFor(l.text);
        if (!lx) return;
        file = lx->filePath;
        // 直接按指针定位：不必先包装成 Token 再解包。
        lx->positionOf(l.text, row, col);
    }

    Error errorAt(const Node* n, const std::string& msg) {
        std::string file;
        int row = 0, col = 0;
        if (n) locate(n->loc(), file, row, col);
        return Error(file, row, col, msg);
    }

    Error errorAt(Loc l, const std::string& msg) {
        std::string file;
        int row = 0, col = 0;
        locate(l, file, row, col);
        return Error(file, row, col, msg);
    }

    // ------------------------------------------------------------------
    // 基本块与指令
    // ------------------------------------------------------------------
    lir::BasicBlock* addBlock(const std::string& stem) {
        return curFn_->addBlock(stem + std::to_string(++blockCounter_));
    }

    void start(lir::BasicBlock* bb) {
        // 判空自身产生的分支块不算「新的用户路径」，否则刚做的判空立刻作废。
        if (!startFromNullCheck_) nullCheckedSlots_.clear();
        startFromNullCheck_ = false;
        cur_ = bb;
    }

    bool terminated(const lir::BasicBlock* bb) const {
        return bb && !bb->empty() && lir::isTerminator(bb->instructions().back()->opcode());
    }

    bool currentTerminated() const { return terminated(cur_); }

    // 当前块已终结（return/break/continue/throw 之后）时，后续语句不可达。
    // 开一个新的空块继续收着它们：这块没有任何前驱，收尾时补 unreachable。
    // 这样做没有跨指令的状态，不可能出现「忘记补终结符」这类问题。
    void ensureLive() {
        if (!cur_) throw Error("", 0, 0, "内部错误: 没有当前基本块");
        if (currentTerminated()) start(addBlock("unreach"));
    }

    // 无操作数的指令（unreachable 等）走这个重载：不需要为一个空 vector
    // 构造临时对象，也不会和下面的 initializer_list 版本产生歧义。
    Inst* emit(lir::Opcode op, lir::Type* rt) {
        ensureLive();
        auto* in = makeInst(op, rt, 0);
        cur_->appendArena(in);
        return in;
    }

    Inst* emit(lir::Opcode op, lir::Type* rt, const std::vector<lir::Value*>& ops) {
        ensureLive();
        auto* in = makeInst(op, rt, static_cast<unsigned>(ops.size()));
        for (unsigned i = 0; i < ops.size(); ++i) in->setOperand(i, ops[i]);
        cur_->appendArena(in);
        return in;
    }

    // 少量操作数的指令直接列在参数里，不再为每次 emit 临时建一个 vector。
    Inst* emit(lir::Opcode op, lir::Type* rt, std::initializer_list<lir::Value*> ops) {
        ensureLive();
        auto* in = makeInst(op, rt, static_cast<unsigned>(ops.size()));
        unsigned i = 0;
        for (lir::Value* v : ops) in->setOperand(i++, v);
        cur_->appendArena(in);
        return in;
    }

    // 当前块已经终结时，这条分支本身不可达（例如 if 分支里已经 return）。
    // 不再为它开一个空的 unreachable 块：守卫子句密集的代码会因此产生
    // 与子句数相同的死块和死 br（1000 个守卫子句 → 1000 个 unreach 块）。
    void jumpTo(lir::BasicBlock* bb) {
        if (currentTerminated()) return;
        ensureLive();
        auto* in = makeInst(lir::Opcode::Br, voidTy(), 0);
        in->addSuccessor(bb);
        cur_->appendArena(in);
    }

    void condBrTo(lir::Value* cond, lir::BasicBlock* yes, lir::BasicBlock* no) {
        if (currentTerminated()) return;
        ensureLive();
        auto* in = makeInst(lir::Opcode::CondBr, voidTy(), 1);
        in->setOperand(0, cond);
        in->addSuccessor(yes);
        in->addSuccessor(no);
        cur_->appendArena(in);
    }

    void unreachable() {
        emit(lir::Opcode::Unreachable, voidTy());
    }

    bool anyDefers() const {
        for (const ScopeRec& scope : scopes_)
            if (!scope.defers.empty() || scope.atomicLeave) return true;
        return false;
    }

    bool scopeNeedsCleanup(const ScopeRec& scope) const {
        return !scope.defers.empty() || scope.atomicLeave;
    }

    lir::Value* retSlot(lir::Type* t) {
        if (!retSlot_) {
            retSlot_ = entryAlloca(t);
            retSlotTy_ = t;
        }
        return retSlot_;
    }

    // CmSrcLoc { const char* file; u32 line; u32 column; const char* function; }
    // 每次出现一个新位置就生成一个只读常量，相同位置复用。
    // 位置只用于诊断（throw 的抛出点、panic 的出错点、逐帧调用链），
    // 不参与控制流，所以按「文件:行:列:函数」去重是安全的。
    lir::GlobalVariable* srcLocGlobal(const Loc& loc) {
        // 行列由 Lexer 反查：源码位置只存了指向源缓冲的指针，不存行列。
        unsigned fileId = curFnDbgFile_;
        unsigned line = 0, column = 0;
        if (loc.text) {
            if (Lexer* lx = lexerFor(loc.text)) {
                int row = 0, col = 0;
                lx->positionOf(loc.text, row, col);
                line = static_cast<unsigned>(row < 0 ? 0 : row);
                column = static_cast<unsigned>(col < 0 ? 0 : col);
                if (unsigned id = debugFileIdOfLexer(lx)) fileId = id;
            }
        }
        std::string file = "<unknown>";
        if (fileId) {
            const auto& files = mod_->debugFiles();
            if (fileId <= files.size()) file = files[fileId - 1];
        }
        if (file.empty()) file = "<unknown>";
        // 诊断按设计显示文件名而不是完整路径（普通源码）。
        const size_t slash = file.find_last_of('/');
        if (slash != std::string::npos)
            file = file.substr(slash + 1);
        const std::string function = curDecl_ ? curDecl_->name().spell() : std::string();
        const std::string key = file + "\x1f" + std::to_string(line) + ":" +
                                std::to_string(column) + ":" + function;
        auto it = srcLocs_.find(key);
        if (it != srcLocs_.end()) return it->second;

        lir::Type* locTy = ctx_.structTy({ptr0(), i32Ty(), i32Ty(), ptr0()});
        lir::GlobalVariable* g = mod_->addGlobal(locTy, "cm$loc$" + std::to_string(++srcLocCount_), true);
        g->setInitializer(ctx_.getAggregate(locTy, {
            stringGlobal(file),
            ci(i32Ty(), line),
            ci(i32Ty(), column),
            function.empty() ? static_cast<lir::Constant*>(ctx_.getNull(ptr0()))
                             : static_cast<lir::Constant*>(stringGlobal(function))}));
        srcLocs_[key] = g;
        return g;
    }

    // 当前位置的描述符；没有位置信息时返回空指针，运行时按 <unknown location> 处理。
    lir::Value* srcLocFor(const Loc& loc) {
        if (!loc.text) return nullPtr(ptr0());
        return srcLocGlobal(loc);
    }

    // 调用表达式的「被调」位置：诊断里应指向 callee 的起点。
    Loc callLocOf(CallExpr* c) {
        if (!c) return Loc{};
        if (c->callee) return c->callee->loc();
        return c->loc();
    }

    lir::Function* pendingFn() { return rtDecl("cm_exc_pending_fast", ptr0(), {}); }
    lir::Function* throwFn() { return rtDecl("cm_throw", voidTy(), {ptr0(), ptr0()}); }
    lir::Function* holdFn() { return rtDecl("cm_exc_hold", ptr0(), {}); }
    lir::Function* releaseFn() { return rtDecl("cm_exc_release", voidTy(), {}); }
    lir::Function* catchMatchFn() { return rtDecl("cm_catch_match", i32Ty(), {ptr0(), ptr0()}); }
    lir::Function* excCaughtFn() { return rtDecl("cm_exc_caught", voidTy(), {}); }
    lir::Function* restoreFn() { return rtDecl("cm_exc_restore", voidTy(), {ptr0()}); }
    lir::Function* traceFn() { return rtDecl("cm_exc_trace", voidTy(), {ptr0()}); }
    lir::Function* goFn() {
        return rtDecl("cm_go", ptr0(), {ptr0(), ptr0(), ptr0()});
    }
    lir::Function* goAwaitedFn() {
        return rtDecl("cm_go_awaited", ptr0(), {ptr0(), ptr0(), ptr0()});
    }
    lir::Function* awaitFn() { return rtDecl("cm_await", i32Ty(), {ptr0()}); }
    lir::Function* awaitCallScalarFn() {
        return rtDecl("cm_await_call_scalar", i64Ty(),
                      {ptr0(), ptr0(), i64Ty(), i64Ty(), i64Ty(), ptr0()});
    }
    lir::Function* taskReleaseFn() { return rtDecl("cm_task_release", voidTy(), {ptr0()}); }
    lir::Function* groupBeginFn() {
        return rtDecl("cm_group_begin", ptr0(), {ptr0(), ptr0()});
    }
    lir::Function* groupCheckFn() { return rtDecl("cm_group_check", i32Ty(), {ptr0()}); }
    lir::Function* groupGoFn() {
        return rtDecl("cm_group_go", voidTy(), {ptr0(), ptr0(), ptr0(), ptr0()});
    }
    lir::Function* groupGoScalarFn() {
        return rtDecl("cm_group_go_scalar", ptr0(), {ptr0(), ptr0(), ptr0(), i64Ty(), ptr0()});
    }
    lir::Function* groupResultScalarFn() {
        return rtDecl("cm_group_result_scalar", i64Ty(), {ptr0(), i64Ty(), i64Ty()});
    }
    lir::Function* groupWaitFn() { return rtDecl("cm_group_wait", voidTy(), {ptr0()}); }
    lir::Function* groupCommitFn() {
        return rtDecl("cm_group_commit", voidTy(), {ptr0(), ptr0()});
    }
    lir::Function* groupAbortFn() { return rtDecl("cm_group_abort", voidTy(), {ptr0()}); }
    lir::Function* joinImplicitFn() { return rtDecl("cm_task_join_implicit", voidTy(), {}); }

    // 函数出口前先收束隐式子任务组，再跑入口 defer（await_group §4）。
    void emitJoinImplicitChildren() {
        callRuntime(joinImplicitFn(), {});
    }

    // 本函数「不处理异常」的出口：跑完所有 defer，返回零值。
    // 调用方在自己的检查点看到 pending，继续向上传；最外层由运行时报告。
    lir::BasicBlock* unwindBlock() {
        if (unwindBlock_) return unwindBlock_;
        lir::BasicBlock* saved = cur_;
        unwindBlock_ = addBlock("unwind");
        cur_ = unwindBlock_;
        // 无 defer 时直接落到这里：仍须先 join 子任务。有 defer 时 join 已在
        // 最外层 cleanup 里做过（cm_task_join_implicit 幂等）。
        emitJoinImplicitChildren();
        // 不在这里跑 defer：异常检查总是先经过「作用域清理链」
        // （currentExcTarget 返回的块），链尾才落到这里。再跑一次会让
        // 同一个 defer 执行两遍。
        ret(zeroVal(curRet_));
        cur_ = saved;
        return unwindBlock_;
    }

    // 作用域 index 的清理块：先跑本层 defer，再跳到 succ。
    // toUnwind 为真表示 succ 是函数的不处理出口，要先收束隐式子任务。
    // lowerBlock 会往 scopes_ 压栈，所以 defer 表先拷出来，写回时再用下标。
    lir::BasicBlock* cleanupFor(size_t index, lir::BasicBlock* succ, bool toUnwind) {
        if (scopes_[index].excTargetBuilt && scopes_[index].excSucc == succ)
            return scopes_[index].excTarget;
        const std::vector<DeferStatement*> defers = scopes_[index].defers;
        const bool atomicLeave = scopes_[index].atomicLeave;
        lir::BasicBlock* saved = cur_;
        lir::BasicBlock* cleanup = addBlock("cleanup");
        cur_ = cleanup;
        bool savedBuilding = buildingCleanup_;
        buildingCleanup_ = true;
        if (toUnwind) emitJoinImplicitChildren();
        // 先释放 atomic，再跑 defer（atomic 内本来就不能登记 defer）。
        if (atomicLeave) callRuntime(atomicLeaveFn(), {});
        for (size_t d = defers.size(); d-- > 0;) {
            callRuntime(deferEnterFn(), {});
            lowerBlock(defers[d]->body);
            ensureLive();
            callRuntime(deferLeaveFn(), {});
        }
        buildingCleanup_ = savedBuilding;
        jumpTo(succ);
        cur_ = saved;
        scopes_[index].excTarget = cleanup;
        scopes_[index].excSucc = succ;
        scopes_[index].excTargetBuilt = true;
        return cleanup;
    }

    // 当前点的异常出口。
    // 只清理这次 throw 真正离开的作用域：有 try 时停在该 try 的下标，
    // 更外层的 defer 要等这个 catch 没接住才跑。内层先于外层。
    lir::BasicBlock* currentExcTarget() {
        const size_t floor = tryDispatch_.empty() ? 0 : tryDispatch_.back().scopeIndex;
        lir::BasicBlock* target = tryDispatch_.empty() ? unwindBlock() : tryDispatch_.back().block;
        const bool baseUnwind = tryDispatch_.empty();
        const size_t n = scopes_.size();
        for (size_t i = floor; i < n; ++i) {
            if (!scopeNeedsCleanup(scopes_[i])) continue;
            const bool toUnwind = baseUnwind && target == unwindBlock_;
            target = cleanupFor(i, target, toUnwind);
        }
        return target;
    }

    // 调用点后的异常检查：pending 非空就跳到当前出口。
    // 这是 E1 不变量的落点——每个可能置位 pending 的调用后面都必须有它。
    void emitPendingBranch(lir::Value* pending) {
        if (buildingCleanup_ || !pending) return;
        lir::BasicBlock* target = !groupCleanupTargets_.empty()
            ? groupCleanupTargets_.back()
            : currentExcTarget();
        lir::Value* nonNull = icmp(lir::IPred::NE, pending, nullPtr(ptr0()));
        lir::BasicBlock* take = addBlock("unwindtrace");
        lir::BasicBlock* cont = addBlock("cont");
        condBrTo(nonNull, take, cont);
        // 异常真的往外走时才记录调用链：一个函数最多记录一次
        // （记录后立刻离开本帧），所以不会出现同一帧多条。
        start(take);
        callRuntime(traceFn(), {srcLocFor(curLoc_)});
        jumpTo(target);
        start(cont);
    }

    void emitExcCheck() {
        if (buildingCleanup_) return;
        emitPendingBranch(callRuntime(pendingFn(), {}));
    }

    // 执行 scopes_[lowest..top] 里的清理：从最内层往外。
    // atomic 先 leave；每个 defer 体前后各一次 enter/leave。
    void emitDefersDownTo(size_t lowest) {
        // 落到函数出口（lowest==0）时先 join 隐式子任务，再跑入口 defer。
        if (lowest == 0) emitJoinImplicitChildren();
        for (size_t i = scopes_.size(); i-- > lowest;) {
            if (scopes_[i].atomicLeave) callRuntime(atomicLeaveFn(), {});
            // 拷贝：lowerBlock 可能往 scopes_ 压栈并触发重新分配。
            const std::vector<DeferStatement*> defers = scopes_[i].defers;
            for (size_t d = defers.size(); d-- > 0;) {
                callRuntime(deferEnterFn(), {});
                lowerBlock(defers[d]->body);
                ensureLive();
                callRuntime(deferLeaveFn(), {});
            }
        }
    }

    void ret(lir::Value* v) {
        ensureLive();
        auto* in = makeInst(lir::Opcode::Ret, voidTy(), v ? 1u : 0u);
        if (v) in->setOperand(0, v);
        cur_->appendArena(in);
    }

    // 函数收尾：给没有终结指令的块补上终结符。
    //   非 void：这些块只可能是「所有分支都 return」之后留下的悬空 join 块
    //   （语义层已保证非 void 函数每条路径都有 return），补 unreachable 而不是 ret 0，
    //   既不谎报返回值，也不会和「漏 return」混淆。
    //   void：补 ret void。
    void terminateRest() {
        for (lir::BasicBlock* bb : curFn_->blocks()) {
            if (terminated(bb)) continue;
            cur_ = bb;
            if (curRet_.isVoid()) ret(nullptr);
            else emit(lir::Opcode::Unreachable, voidTy());
        }
    }

    // 函数体内的 alloca 先收集、收尾时一次性插到入口块首位。
    // 逐个 insert 会把入口块里已有的指令整体后移，局部变量多时是 O(n²)
    // （2 万个局部变量实测 build 阶段 288ms → 65ms）。
    std::vector<Inst*> pendingAllocas_;
    // 持有托管引用 / var 的入口 alloca：写入后必须 cm_gc_stack_dirty（safepoint.md I7）。
    std::unordered_set<lir::Value*> stackRootSlots_;
    // 本函数所有语言栈 alloca 的字节合计。函数体降级完成后回填到入口的
    // cm_function_enter 调用里（那时才知道总和）。
    uint64_t frameBytes_ = 0;
    // 入口 cm_function_enter 调用，实参先放 0 占位，末尾回填。
    Inst* enterCall_ = nullptr;
    // 本段尚未再次发布安全点时，根槽写入只需置脏一次。
    bool stackDirtyArmed_ = false;
    lir::Value* pollAddrSlot_ = nullptr;
    lir::Value* pollSeenSlot_ = nullptr;
    // 溢出槽、出参区、被调用者保存寄存器占的帧空间。irgen 看不到这些
    // （寄存器分配在后端才发生），用一个保守余量盖住：多估只是早一点扩栈，
    // 少估会真溢出。
    static constexpr uint64_t kFrameSlack = 1024;

    static bool isStackRootElement(lir::Type* t) {
        if (!t) return false;
        if (t->isVar()) return true;
        if (t->isPtr() && t->addrSpace() == 1) return true;
        // string = { Data*, len }：整槽写入也是根可见写。
        if (t->isStruct() && t->fields().size() == 2 && t->fields()[0] &&
            t->fields()[0]->isPtr() && t->fields()[0]->addrSpace() == 1)
            return true;
        return false;
    }

    lir::Value* entryAlloca(lir::Type* t) {
        return entryAllocaN(t, 1);
    }

    lir::Value* entryAllocaN(lir::Type* t, int64_t count) {
        if (count <= 0) count = 1;
        auto* a = makeInst(lir::Opcode::Alloca, ptr2(), 0);
        a->setSourceElementType(t);
        a->setImm(count);
        // 多元素 i32/float 缓冲按 16 字节对齐，向量化后的对齐访存才能用 movdqa。
        if (count > 1 && t && ((t->isInt() && t->bits() == 32) || (t->isFloat() && t->bits() == 32)))
            a->setAlign(16);
        else if (t)
            a->setAlign(layout_.abiAlign(t));
        frameBytes_ += layout_.allocSizeBytes(t) * static_cast<uint64_t>(count);
        pendingAllocas_.push_back(a);
        // 多元素缓冲目前只用于定长标量数组；元素不含 AS1，不必进根位图。
        if (count == 1 && isStackRootElement(t)) stackRootSlots_.insert(a);
        return a;
    }

    // 堆分配结果必须在下一次可能触发 GC 的调用之前写入帧根槽。
    // 否则 Mark 开跑时引用只在寄存器/非根 spill 里，对象会被误回收。
    // 槽在函数生命周期内一直持有该引用（保守延长存活，对正确性无害）。
    lir::Value* pinHeapRef(lir::Value* ref) {
        lir::Value* slot = entryAlloca(ref->type());
        storeValue(ref, slot);
        return loadValue(ref->type(), slot);
    }
    lir::Value* pinIfHeapRef(lir::Value* v, const Type& t) {
        if (!v) return v;
        if (isRef(t)) return pinHeapRef(v);
        // string 返回值在下一次可能触发 GC 的调用前必须进帧根槽（string.md）。
        if (t.isString()) {
            lir::Value* slot = entryAlloca(stringTy());
            storeValue(v, slot);
            return loadValue(stringTy(), slot);
        }
        return v;
    }

    // 函数入口的唯一协作点：栈检查（不够就扩栈）、执行门闩、GC 交帧、
    // 让出判据、取消检查。运行时入口 cm_function_enter 把这些串成一次调用。
    //
    // 放在函数体最前面（alloca 之后、任何用户代码之前）。
    // 小帧：体首 enter 在 `sub rsp` 之后仍够用（不触碰未提交页）。
    // 大帧（>256B）：X86FrameLowering 在 probe/`sub rsp` **之前**发
    // cm_stack_check(frameSize)，并把体首 enter 改成 cancel_enter，避免
    // 占帧后再按整帧 need 扩一次（见 document/impl/frame-layout.md）。
    void emitFunctionEnter() {
        enterCall_ = emit(lir::Opcode::Call, ptr0(),
                          {rtDecl("cm_function_enter", ptr0(), {i64Ty()}), ci(i64Ty(), 0)});
        // 入口返回值就是 pending 快照。取消或入口慢路径留下的异常在这里展开。
        emitPendingBranch(enterCall_);
        stackDirtyArmed_ = false;
    }

    void finalizeFunctionEnter() {
        if (!enterCall_) return;
        enterCall_->setOperand(1, ci(i64Ty(), frameBytes_ + kFrameSlack));
        enterCall_ = nullptr;
    }

    void resetFrameAccounting() {
        frameBytes_ = 0;
        enterCall_ = nullptr;
        stackRootSlots_.clear();
        stackDirtyArmed_ = false;
        pollAddrSlot_ = nullptr;
        pollSeenSlot_ = nullptr;
    }

    void emitStackDirty() {
        for (LoopRec& loop : loops_) loop.wroteRoots = true;
        // 异步抢占目标上 GC 用整栈 + 寄存器快照强制交帧；业务代码不再生成
        // cm_gc_stack_dirty。退回到轮询目标时仍保留原来的置脏调用。
        if (loopSafepoints_.asyncPreempt) return;
        if (stackDirtyArmed_) return;
        callRuntime(rtDecl("cm_gc_stack_dirty", voidTy(), {}), {});
        stackDirtyArmed_ = true;
    }

    void noteGcBoundary() { stackDirtyArmed_ = false; }

    void flushAllocas() {
        if (pendingAllocas_.empty()) return;
        entry_->insertAllocasAtFront(pendingAllocas_);
        pendingAllocas_.clear();
    }

    lir::Value* gep(lir::Value* base, lir::Type* srcElem,
                    std::initializer_list<lir::Value*> idx) {
        ensureLive();
        auto* in = makeInst(lir::Opcode::GetElementPtr, ptrAs(base),
                            static_cast<unsigned>(idx.size() + 1));
        in->setOperand(0, base);
        unsigned i = 1;
        for (lir::Value* v : idx) in->setOperand(i++, v);
        in->setSourceElementType(srcElem);
        cur_->appendArena(in);
        return in;
    }

    lir::Type* ptrAs(lir::Value* v) {
        lir::Type* t = v->type();
        if (!t || !t->isPtr()) throw Error("", 0, 0, "内部错误: GEP 基址不是指针");
        return ctx_.ptrTy(t->addrSpace());
    }

    lir::Value* loadValue(lir::Type* t, lir::Value* ptr) {
        Inst* in = emit(lir::Opcode::Load, t, {ptr});
        in->setAlign(layout_.abiAlign(t));
        return in;
    }

    void storeValue(lir::Value* v, lir::Value* ptr) {
        // 写入某个变量槽后，之前「它一定非空」的结论不再成立。
        if (!nullCheckedSlots_.empty()) nullCheckedSlots_.erase(ptr);
        Inst* in = emit(lir::Opcode::Store, voidTy(), {v, ptr});
        in->setAlign(layout_.abiAlign(v->type()));
        // I7：根可见栈槽写入使本代安全点发布失效。
        if (ptr && stackRootSlots_.count(ptr)) emitStackDirty();
    }

    lir::Value* castTo(lir::Opcode op, lir::Value* v, lir::Type* t) {
        return emit(op, t, {v});
    }

    lir::Value* addSpaceCast(lir::Value* v, lir::Type* to) {
        return emit(lir::Opcode::AddrSpaceCast, to, {v});
    }

    lir::Value* binOp(lir::Opcode op, lir::Value* a, lir::Value* b, bool nsw = false) {
        auto* in = emit(op, a->type(), {a, b});
        if (nsw) in->flags().nsw = true;
        return in;
    }

    lir::Value* icmp(lir::IPred p, lir::Value* a, lir::Value* b) {
        auto* in = emit(lir::Opcode::ICmp, i1Ty(), {a, b});
        in->setIpred(p);
        return in;
    }

    lir::Value* fcmp(lir::FPred p, lir::Value* a, lir::Value* b) {
        auto* in = emit(lir::Opcode::FCmp, i1Ty(), {a, b});
        in->setFpred(p);
        return in;
    }

    lir::Value* selectValue(lir::Value* cond, lir::Value* a, lir::Value* b) {
        return emit(lir::Opcode::Select, a->type(), {cond, a, b});
    }

    lir::Value* extractField(lir::Value* agg, unsigned index, lir::Type* fieldTy) {
        auto* in = emit(lir::Opcode::ExtractValue, fieldTy, {agg});
        in->setImm(index);
        return in;
    }

    lir::Value* insertField(lir::Value* agg, lir::Value* v, unsigned index) {
        auto* in = emit(lir::Opcode::InsertValue, agg->type(), {agg, v});
        in->setImm(index);
        return in;
    }

    // ------------------------------------------------------------------
    // 字符串
    // ------------------------------------------------------------------
    lir::Constant* stringConst(const std::string& text) {
        auto it = stringConsts_.find(text);
        if (it != stringConsts_.end()) return it->second;   // 已有：直接复用
        std::vector<lir::Constant*> bytes;
        bytes.reserve(text.size() + 1);
        for (unsigned char c : text) bytes.push_back(ci(i8Ty(), c));
        bytes.push_back(ci(i8Ty(), 0));
        lir::Type* arrTy = ctx_.arrayTy(i8Ty(), text.size() + 1);
        auto* g = mod_->addGlobal(arrTy, std::string(sym::kStringPrefix) + std::to_string(++stringCounter_), true);
        g->setInitializer(ctx_.getAggregate(arrTy, bytes));
        g->setAlign(1);
        stringConsts_[text] = g;
        return g;
    }

    lir::GlobalVariable* stringGlobal(const std::string& text) {
        auto it = stringConsts_.find(text);
        if (it != stringConsts_.end()) return it->second;
        stringConst(text);
        return stringConsts_[text];
    }


    lir::Constant* stringAggregate(const std::string& text) {
        // 设计规定空字符串是 {null, 0}（string.md:146），所有产生空串的路径归一。
        // 若让 "" 指向一个空全局，它就和「空字符串」不是同一个值，
        // 条件判断、与 null 比较、字符串相等都会分叉。
        if (text.empty()) return nullString();
        // 字面量字节在 AS0 只读段；string 槽位型是 AS1。常量聚合里直接放全局地址
        //（位型相同，GC 对非堆地址会丢掉），避免再引入常量 addrspacecast。
        lir::GlobalVariable* g = stringGlobal(text);
        uint64_t n = static_cast<uint64_t>(text.size());
        for (unsigned char c : text) {
            if (c >= 0x80) return ctx_.getAggregate(stringTy(), {g, ci(i64Ty(), n)});
        }
        // 符号位表示整段都是 ASCII：码点数等于字节数，下标不必再扫描。
        return ctx_.getAggregate(stringTy(), {g, ci(i64Ty(), n | 0x8000000000000000ULL)});
    }

    lir::Constant* nullString() {
        return ctx_.getAggregate(stringTy(), {ctx_.getNull(ptr1()), ci(i64Ty(), 0)});
    }

    lir::Value* makeString(lir::Value* data, lir::Value* len) {
        lir::Value* s = ctx_.getUndef(stringTy());
        s = insertField(s, asPtr1(data), 0);
        s = insertField(s, len, 1);
        return s;
    }

    lir::Value* strData(lir::Value* s) { return extractField(s, 0, ptr1()); }
    // C ABI / 运行时网关要的是普通 ptr（AS0）。
    lir::Value* strData0(lir::Value* s) { return asPtr0(strData(s)); }
    // 长度词原样。符号位为 1（或整个词为 0）表示不必扫描码点。
    lir::Value* strRawLen(lir::Value* s) { return extractField(s, 1, i64Ty()); }
    lir::Value* strLen(lir::Value* s) {
        return binOp(lir::Opcode::And, strRawLen(s), ci(i64Ty(), 0x7fffffffffffffffULL));
    }
    lir::Value* strIsAscii(lir::Value* s) {
        return icmp(lir::IPred::SLE, strRawLen(s), ci(i64Ty(), 0));
    }

    // 运行时把字符串写进 CmStr（{data, len}）。缓冲建在语言栈上，调用边界用 addrspacecast。
    lir::Value* strOutBuffer() {
        lir::Value* buf = entryAlloca(stringTy());
        return buf;
    }

    void noteStackRootWrite(lir::Value* ptr) {
        if (ptr && stackRootSlots_.count(ptr)) emitStackDirty();
    }

    lir::Value* loadString(lir::Value* buf) {
        return loadValue(stringTy(), buf);
    }

    // ------------------------------------------------------------------
    // 类型转换与零值
    // ------------------------------------------------------------------
    lir::Value* zeroVal(const Type& t) {
        if (t.isString()) return nullString();
        if (t.isVar()) return ctx_.getZero(ctx_.varTy());
        if (t.isArray()) return nullPtr(ptr1());
        if (t.isNull()) return nullPtr(ptr1());
        if (t.isClass() || t.isFunction()) return nullPtr(ptr1());
        if (t.isVoid()) return nullptr;
        lir::Type* lt = lirType(t);
        if (lt == f32Ty()) return ctx_.getFpBits(f32Ty(), 0);
        if (lt == f64Ty()) return cf64(0.0);
        return ci(lt, 0);
    }

    lir::Value* truth(lir::Value* v, const Type& t) {
        if (t.isVar()) return varTruth(v);
        if (t.isBool()) return v;
        if (t.isString()) {
            // 空字符串按设计是 {null, 0}；用长度判定最稳，
            // 不依赖数据指针是否为空（字面量与拼接结果的 data 来源不同）。
            return icmp(lir::IPred::NE, strLen(v), ci(i64Ty(), 0));
        }
        if (t.isArray() || t.isClass()) {
            return icmp(lir::IPred::NE, v, nullPtr(ptr1()));
        }
        if (t.isNull()) return ci(i1Ty(), 0);
        if (t.isFloat()) {
            // 浮点零值必须是浮点常量：ci() 造的是 ConstantInt，
            // 放进 fcmp 会产生 "integer constant must have integer type"。
            lir::Value* zero = t.kind == TokEnum::type_double ? cf64(0.0)
                                                              : ctx_.getFpBits(f32Ty(), 0);
            return fcmp(lir::FPred::UNE, v, zero);
        }
        return icmp(lir::IPred::NE, v, ci(v->type(), 0));
    }

    bool sameIR(lir::Value* v, const Type& to) {
        return v && v->type() == lirType(to);
    }

    // 整数宽窄转换：窄化 trunc，加宽按来源符号性 sext/zext。
    lir::Value* intCast(lir::Value* v, const Type& from, lir::Type* to) {
        lir::Type* f = v->type();
        const unsigned fb = f->bits(), tb = to->bits();
        if (fb == tb) return v;
        if (tb < fb) return castTo(lir::Opcode::Trunc, v, to);
        const bool srcUnsigned = from.isUnsigned() || from.isWchar() || from.isBool();
        return castTo(srcUnsigned ? lir::Opcode::ZExt : lir::Opcode::SExt, v, to);
    }

    // 整数转 wchar：必须是合法 Unicode 标量，否则走运行时错误（旧语义）。
    lir::Value* checkedWchar(lir::Value* v) {
        lir::Value* ok = icmp(lir::IPred::ULE, v, ci(i32Ty(), 0x10FFFF));
        lir::BasicBlock* chk = addBlock("wchk");
        lir::BasicBlock* good = addBlock("wok");
        lir::BasicBlock* bad = panicBlock(CM_ERR_BAD_SCALAR);
        condBrTo(ok, chk, bad);
        // 代理项 U+D800..U+DFFF 不是标量。
        start(chk);
        lir::Value* d = binOp(lir::Opcode::Sub, v, ci(i32Ty(), 0xD800));
        lir::Value* ok2 = icmp(lir::IPred::UGT, d, ci(i32Ty(), 0x7FF));
        condBrTo(ok2, good, bad);
        start(good);
        return v;
    }

    lir::Value* checkedUnsignedFloatCast(lir::Value* v, lir::Type* target) {
        lir::Type* floatTy = v->type();
        const unsigned targetBits = target->bits();
        lir::Value* zero = floatTy == f32Ty()
            ? ctx_.getFpBits(f32Ty(), 0)
            : cf64(0.0);
        lir::Value* threshold = nullptr;
        if (floatTy == f32Ty()) {
            float bound = std::ldexp(1.0f, static_cast<int>(targetBits));
            uint32_t bits = 0;
            std::memcpy(&bits, &bound, sizeof(bits));
            threshold = ctx_.getFpBits(f32Ty(), bits);
        } else {
            threshold = cf64(std::ldexp(1.0, static_cast<int>(targetBits)));
        }

        lir::Value* nan = fcmp(lir::FPred::UNO, v, v);
        lir::Value* negative = fcmp(lir::FPred::OLT, v, zero);
        lir::Value* tooHigh = fcmp(lir::FPred::OGE, v, threshold);
        lir::Value* badRange = binOp(lir::Opcode::Or, nan, negative);
        badRange = binOp(lir::Opcode::Or, badRange, tooHigh);

        lir::BasicBlock* good = addBlock("fuok");
        lir::BasicBlock* bad = panicBlock(CM_ERR_BAD_CONVERSION);
        condBrTo(badRange, bad, good);
        start(good);
        return castTo(lir::Opcode::FPToUI, v, target);
    }

    static uint64_t varKindTag(const Type& t) {
        // int[] 的 kind 仍是 int。先看维数，否则装箱标签会变成元素种类，载荷却是数组指针。
        // 与 runtime::value::Kind 对齐：Object=15、Array=16；引用表示在 meta 高位置位。
        if (t.isArray()) return 16 | (2ull << 8);
        if (t.isClass()) return 15 | (2ull << 8);
        if (t.isNull()) return 0;
        if (t.isBool()) return 1;
        if (t.isChar()) return 2;
        if (t.isWchar()) return 3;
        if (t.kind == TokEnum::type_int8) return 4;
        if (t.kind == TokEnum::type_uint8) return 5;
        if (t.kind == TokEnum::type_int16) return 6;
        if (t.kind == TokEnum::type_uint16) return 7;
        if (t.kind == TokEnum::type_int) return 8;
        if (t.kind == TokEnum::type_uint) return 9;
        if (t.kind == TokEnum::type_int64) return 10;
        if (t.kind == TokEnum::type_uint64) return 11;
        if (t.kind == TokEnum::type_float) return 12;
        if (t.kind == TokEnum::type_double) return 13;
        if (t.isString()) return 14;
        return UINT64_MAX;
    }

    // 与上面的 Kind 编号对齐：I8..U64 是整数，F32..F64 是浮点。
    static constexpr uint64_t kKindI8 = 4;
    static constexpr uint64_t kKindU64 = 11;
    static constexpr uint64_t kKindF32 = 12;
    static constexpr uint64_t kKindF64 = 13;

    // is integer / is floating / is numeric。0 表示按具体类型比较。
    static int varCategoryName(Loc target) {
        if (!target || target.tokenType() != TokEnum::IDENTIFIER) return 0;
        if (target.spell() == "integer") return 1;
        if (target.spell() == "floating") return 2;
        if (target.spell() == "numeric") return 3;
        return 0;
    }

    lir::Value* varKindBits(lir::Value* tag) {
        return binOp(lir::Opcode::And, tag, ci(i64Ty(), 0xff));
    }

    // 没有装值，或装的是空对象 / 空数组引用。空数组引用仍然是数组，不能当条件。
    lir::Value* varIsNull(lir::Value* v) {
        lir::Value* tag = varTag(v);
        lir::Value* kind = varKindBits(tag);
        lir::Value* payload = varPayload(v);
        lir::Value* bare = icmp(lir::IPred::EQ, tag, ci(i64Ty(), 0));
        lir::Value* object = icmp(lir::IPred::EQ, kind, ci(i64Ty(), 15));
        lir::Value* array = icmp(lir::IPred::EQ, kind, ci(i64Ty(), 16));
        lir::Value* reference = binOp(lir::Opcode::Or, object, array);
        lir::Value* empty = icmp(lir::IPred::EQ, payload, ci(i64Ty(), 0));
        return binOp(lir::Opcode::Or, bare, binOp(lir::Opcode::And, reference, empty));
    }

    lir::Value* varKindBetween(lir::Value* kind, uint64_t lo, uint64_t hi) {
        lir::Value* ge = icmp(lir::IPred::UGE, kind, ci(i64Ty(), lo));
        lir::Value* le = icmp(lir::IPred::ULE, kind, ci(i64Ty(), hi));
        return binOp(lir::Opcode::And, ge, le);
    }

    // var 当条件，和里面那个静态值的规则一样。
    // 整数、bool、char、wchar：非零为真。浮点：±0 为假，NaN 为真。
    // 字符串：空串为假。对象：非空为真。null 为假。数组在运行时报错。
    lir::Value* varTruth(lir::Value* v) {
        lir::Value* slot = entryAlloca(i1Ty());
        lir::Value* tag = varTag(v);
        lir::Value* kind = varKindBits(tag);
        lir::Value* payload = varPayload(v);
        lir::BasicBlock* join = addBlock("vtruth");
        auto finish = [&](lir::Value* bit) {
            storeValue(bit, slot);
            jumpTo(join);
        };
        auto isKind = [&](uint64_t k) {
            return icmp(lir::IPred::EQ, kind, ci(i64Ty(), k));
        };

        lir::BasicBlock* afterArr = addBlock("vtnarr");
        condBrTo(isKind(16), panicBlock(CM_ERR_VAR_TYPE), afterArr);

        start(afterArr);
        lir::BasicBlock* afterNull = addBlock("vtnnull");
        lir::BasicBlock* asNull = addBlock("vtnull");
        condBrTo(isKind(0), asNull, afterNull);
        start(asNull);
        finish(ci(i1Ty(), 0));

        start(afterNull);
        lir::BasicBlock* asStr = addBlock("vtstr");
        lir::BasicBlock* afterStr = addBlock("vtnstr");
        condBrTo(isKind(14), asStr, afterStr);
        start(asStr);
        lir::Value* rep = binOp(lir::Opcode::And,
                                binOp(lir::Opcode::LShr, tag, ci(i64Ty(), 8)),
                                ci(i64Ty(), 0xf));
        lir::BasicBlock* heap = addBlock("vtstrh");
        lir::BasicBlock* inl = addBlock("vtstri");
        condBrTo(icmp(lir::IPred::EQ, rep, ci(i64Ty(), 2)), heap, inl);
        start(heap);
        lir::Value* raw = emit(lir::Opcode::IntToPtr, ptr0(), {payload});
        lir::Value* lenPtr = gep(raw, i8Ty(), {ci(i64Ty(), 8)});
        lir::Value* heapLen = loadValue(i64Ty(), lenPtr);
        finish(icmp(lir::IPred::NE, heapLen, ci(i64Ty(), 0)));
        start(inl);
        lir::Value* shortLen = binOp(lir::Opcode::And,
                                     binOp(lir::Opcode::LShr, tag, ci(i64Ty(), 12)),
                                     ci(i64Ty(), 0xf));
        finish(icmp(lir::IPred::NE, shortLen, ci(i64Ty(), 0)));

        start(afterStr);
        lir::BasicBlock* asObj = addBlock("vtobj");
        lir::BasicBlock* afterObj = addBlock("vtnobj");
        condBrTo(isKind(15), asObj, afterObj);
        start(asObj);
        finish(icmp(lir::IPred::NE, payload, ci(i64Ty(), 0)));

        start(afterObj);
        lir::BasicBlock* asF32 = addBlock("vtf32");
        lir::BasicBlock* afterF32 = addBlock("vtnf32");
        condBrTo(isKind(12), asF32, afterF32);
        start(asF32);
        lir::Value* f32 = castTo(lir::Opcode::BitCast,
                                 castTo(lir::Opcode::Trunc, payload, i32Ty()), f32Ty());
        finish(fcmp(lir::FPred::UNE, f32, ctx_.getFpBits(f32Ty(), 0)));

        start(afterF32);
        lir::BasicBlock* asF64 = addBlock("vtf64");
        lir::BasicBlock* afterF64 = addBlock("vtnf64");
        condBrTo(isKind(13), asF64, afterF64);
        start(asF64);
        lir::Value* f64 = castTo(lir::Opcode::BitCast, payload, f64Ty());
        finish(fcmp(lir::FPred::UNE, f64, cf64(0.0)));

        start(afterF64);
        lir::BasicBlock* asInt = addBlock("vtint");
        condBrTo(varKindBetween(kind, 1, kKindU64), asInt, panicBlock(CM_ERR_VAR_TYPE));
        start(asInt);
        finish(icmp(lir::IPred::NE, payload, ci(i64Ty(), 0)));

        start(join);
        return loadValue(i1Ty(), slot);
    }

    lir::Function* varBoxStringFn() {
        return rtDecl("cm_var_box_string", voidTy(), {ptr0(), ptr0(), i64Ty()});
    }
    lir::Function* varStoreFn() {
        return rtDecl("cm_var_store", voidTy(), {ptr0(), i64Ty(), i64Ty()});
    }
    lir::Function* varStoreNoAtomicFn() {
        return rtDecl("cm_var_store_noatomic", voidTy(), {ptr0(), i64Ty(), i64Ty()});
    }
    lir::Function* varUnboxStringFn() {
        return rtDecl("cm_var_unbox_string", voidTy(), {ptr0(), i64Ty(), i64Ty(), ptr0()});
    }
    lir::Function* dynNewFn() { return rtDecl("cm_dyn_new", ptr0(), {}); }
    lir::Function* dynSetFn() {
        return rtDecl("cm_dyn_set", voidTy(), {ptr0(), ptr0(), i64Ty(), i64Ty(), i64Ty()});
    }
    lir::Function* dynGetFn() {
        return rtDecl("cm_dyn_get", voidTy(), {ptr0(), ptr0(), ptr0(), i64Ty(), ptr0()});
    }
    lir::Function* dynRemoveFn() {
        return rtDecl("cm_dyn_remove", voidTy(), {ptr0(), ptr0(), i64Ty()});
    }
    lir::Function* dynKeysFn() { return rtDecl("cm_dyn_keys", ptr1(), {ptr0()}); }
    lir::Function* dynValuesFn() { return rtDecl("cm_dyn_values", ptr1(), {ptr0()}); }
    lir::Function* varBinopFn() {
        return rtDecl("cm_var_binop", voidTy(),
                      {ptr0(), i64Ty(), i64Ty(), i64Ty(), i64Ty(), i32Ty(), ptr0()});
    }

    lir::Value* dynObjPtr(lir::Value* boxedVar) {
        lir::Value* ok = icmp(lir::IPred::EQ, varTag(boxedVar),
                              ci(i64Ty(), 15ull | (2ull << 8))); // CM_VAR_OBJECT | Reference
        lir::BasicBlock* good = addBlock("dyn");
        condBrTo(ok, good, panicBlock(CM_ERR_VAR_TYPE));
        start(good);
        return emit(lir::Opcode::IntToPtr, ptr0(), {varPayload(boxedVar)});
    }

    lir::Value* boxDynObject(lir::Value* objPtr) {
        lir::Value* result = ctx_.getUndef(ctx_.varTy());
        result = insertField(result, ci(i64Ty(), 15ull | (2ull << 8)), 0);
        result = insertField(result, emit(lir::Opcode::PtrToInt, i64Ty(), {objPtr}), 1);
        return result;
    }

    void dynSetField(lir::Value* obj, lir::Value* keyData, lir::Value* keyLen, lir::Value* boxed) {
        callRuntime(dynSetFn(),
                    {obj, keyData, keyLen, varTag(boxed), varPayload(boxed)});
    }

    lir::Value* dynGetField(lir::Value* obj, lir::Value* keyData, lir::Value* keyLen) {
        lir::Value* buf = entryAlloca(ctx_.varTy());
        callRuntime(dynGetFn(),
                    {addSpaceCast(buf, ptr0()), obj, keyData, keyLen, srcLocFor(curLoc_)});
        noteStackRootWrite(buf);
        return loadValue(ctx_.varTy(), buf);
    }

    lir::Value* boxVar(lir::Value* v, const Type& from) {
        lir::Type* vt = ctx_.varTy();
        lir::Value* result = ctx_.getUndef(vt);
        const uint64_t tag = varKindTag(from);
        if (tag == UINT64_MAX) throw Error("", 0, 0, "var 不支持包装该类型: " + from.toString());
        lir::Value* payload;
        if (from.isNull()) {
            return ctx_.getZero(vt);
        } else if (from.isString()) {
            lir::Value* buf = entryAlloca(vt);
            callRuntime(varBoxStringFn(), {addSpaceCast(buf, ptr0()), strData0(v), strLen(v)});
            noteStackRootWrite(buf);
            return loadValue(vt, buf);
        } else if (from.isClass() || from.isArray()) {
            // 引用载荷：指针零扩展到 i64。
            lir::Value* as0 = addSpaceCast(v, ptr0());
            payload = emit(lir::Opcode::PtrToInt, i64Ty(), {as0});
        } else if (from.isFloat()) {
            // double 的位型已经是 i64，再 ZExt 到 i64 会让 IR 校验失败。
            lir::Value* bits = castTo(lir::Opcode::BitCast, v,
                                      from.kind == TokEnum::type_float ? i32Ty() : i64Ty());
            payload = bits->type() == i64Ty() ? bits : castTo(lir::Opcode::ZExt, bits, i64Ty());
        } else {
            payload = intCast(v, from, i64Ty());
        }
        result = insertField(result, ci(i64Ty(), tag), 0);
        result = insertField(result, payload, 1);
        return result;
    }

    lir::Value* varTag(lir::Value* v) { return extractField(v, 0, i64Ty()); }
    lir::Value* varPayload(lir::Value* v) { return extractField(v, 1, i64Ty()); }

    lir::Value* unboxVar(lir::Value* v, const Type& to) {
        if (to.isString()) {
            lir::Value* buf = strOutBuffer();
            callRuntime(varUnboxStringFn(), {addSpaceCast(buf, ptr0()), varTag(v), varPayload(v), srcLocFor(curLoc_)});
            noteStackRootWrite(buf);
            return loadString(buf);
        }
        lir::Value* tag = varTag(v);
        lir::Value* p = varPayload(v);
        lir::Type* tt = lirType(to);
        // 整数目标：接受任意整数种类（含 var+var 产出的 i64），再截断/扩展到目标宽度。
        if (to.isInteger() || to.isWchar()) {
            lir::Value* kind = varKindBits(tag);
            lir::Value* ok = binOp(
                lir::Opcode::And,
                icmp(lir::IPred::UGE, kind, ci(i64Ty(), 1)),  // Bool
                icmp(lir::IPred::ULE, kind, ci(i64Ty(), kKindU64)));
            lir::BasicBlock* good = addBlock("vint");
            condBrTo(ok, good, panicBlock(CM_ERR_VAR_TYPE));
            start(good);
            return intCast(p, Type::integer64(), tt);
        }
        // 浮点目标：float 与 double 两种标签都可以，再扩展或截断到目标精度。
        if (to.isFloat()) {
            lir::Value* kind = varKindBits(tag);
            lir::BasicBlock* good = addBlock("vflt");
            condBrTo(varKindBetween(kind, kKindF32, kKindF64), good, panicBlock(CM_ERR_VAR_TYPE));
            start(good);
            lir::Value* slot = entryAlloca(tt);
            lir::BasicBlock* as64 = addBlock("vf64");
            lir::BasicBlock* as32 = addBlock("vf32");
            lir::BasicBlock* join = addBlock("vfdone");
            condBrTo(icmp(lir::IPred::EQ, kind, ci(i64Ty(), kKindF64)), as64, as32);
            start(as64);
            lir::Value* f64 = castTo(lir::Opcode::BitCast, p, f64Ty());
            storeValue(tt == f64Ty() ? f64 : castTo(lir::Opcode::FPTrunc, f64, f32Ty()), slot);
            jumpTo(join);
            start(as32);
            lir::Value* f32 = castTo(lir::Opcode::BitCast, castTo(lir::Opcode::Trunc, p, i32Ty()), f32Ty());
            storeValue(tt == f32Ty() ? f32 : castTo(lir::Opcode::FPExt, f32, f64Ty()), slot);
            jumpTo(join);
            start(join);
            return loadValue(tt, slot);
        }
        const uint64_t expect = varKindTag(to);
        lir::Value* ok = icmp(lir::IPred::EQ, tag, ci(i64Ty(), expect));
        lir::BasicBlock* good = addBlock("vok");
        condBrTo(ok, good, panicBlock(CM_ERR_VAR_TYPE));
        start(good);
        if (to.isClass() || to.isArray()) {
            lir::Value* ptr = emit(lir::Opcode::IntToPtr, ptr0(), {p});
            return addSpaceCast(ptr, ptr1());
        }
        return intCast(p, to, tt);
    }

    lir::Value* convert(lir::Value* v, const Type& from, const Type& to) {
        if (!v) return nullptr;
        if (from == to) return v;
        if (to.isVar()) return boxVar(v, from);
        // (bool)var 与 if (var) 用同一套真假，不用低位截断。
        if (to.isBool() && from.isVar()) return truth(v, from);
        if (from.isVar()) return unboxVar(v, to);
        lir::Type* irFrom = v->type();
        lir::Type* irTo = lirType(to);
        // int 和 wchar 都是 i32。位宽相同不能跳过标量检查，否则
        // (wchar)0xD800 这种运行时值会原样留下。
        if (irFrom == irTo && !(to.isWchar() && !from.isWchar())) return v;

        if (from.isNull()) return zeroVal(to);
        if (to.isBool()) return truth(v, from);
        if (from.isBool()) {
            // bool → 整数：0/1 零扩展。
            return castTo(lir::Opcode::ZExt, v, irTo);
        }
        // char → wchar：只有 ASCII（0..127）保留，其余为 U+0000。
        // 用无符号上界判断。i8 的符号位在 32 位比较里经常已经被零扩展，
        // 再写 slt 0 会把 0xFF 当成 255，非 ASCII 字节就漏过去了。
        if (to.isWchar() && from.isChar()) {
            lir::Value* ascii = icmp(lir::IPred::ULE, v, ci(i8Ty(), 127));
            lir::Value* wide = castTo(lir::Opcode::ZExt, v, i32Ty());
            return selectValue(ascii, wide, ci(i32Ty(), 0));
        }
        if (to.isWchar() && from.isInteger()) {
            lir::Value* w = intCast(v, from, i32Ty());
            return checkedWchar(w);
        }
        if (to.isFloat()) {
            if (from.isFloat()) {
                lir::Type* toT = irTo;
                const unsigned fb = irFrom->bits(), tb = toT->bits();
                if (fb == tb) return v;
                return castTo(tb < fb ? lir::Opcode::FPTrunc : lir::Opcode::FPExt, v, toT);
            }
            if (from.isInteger()) {
                bool uns = from.isUnsigned() || from.isWchar();
                return castTo(uns ? lir::Opcode::UIToFP : lir::Opcode::SIToFP, v, irTo);
            }
            throw Error("", 0, 0, "无法转换到浮点: " + from.toString());
        }
        if (from.isFloat()) {
            if (!to.isInteger() && !to.isWchar()) {
                throw Error("", 0, 0, "浮点只能转换成整数: " + to.toString());
            }
            lir::Type* toT = to.isWchar() ? i32Ty() : irTo;
            bool uns = to.isUnsigned() || to.isWchar();
            lir::Value* r = uns
                ? checkedUnsignedFloatCast(v, toT)
                : castTo(lir::Opcode::FPToSI, v, toT);
            if (to.isWchar()) return checkedWchar(r);
            return r;
        }
        if ((from.isInteger() || from.isWchar() || from.isChar()) &&
            (to.isInteger() || to.isWchar())) {
            lir::Type* toT = to.isWchar() ? i32Ty() : irTo;
            lir::Value* r = intCast(v, from, toT);
            if (to.isWchar() && !from.isWchar()) return checkedWchar(r);
            return r;
        }
        if (from.isString() && to.isString()) return v;
        if (isRef(from) && isRef(to)) {
            // 类->类只允许向上转换（显式下转已在 lowerExpr 里拒绝）。
            if (from.isClass() && to.isClass()) {
                ObjectDeclaration* toCls = classOfType(to);
                ObjectDeclaration* fromCls = classOfType(from);
                if (toCls && fromCls && !isBaseOrSame(toCls, fromCls))
                    throw Error("", 0, 0, "不支持隐式向下转换: " +
                                             from.toString() + " -> " + to.toString());
            }
            return v;
        }
        throw Error("", 0, 0, "暂不支持的隐式转换: " + from.toString() + " -> " + to.toString());
    }

    lir::Value* toI64(lir::Value* v, const Type& t) {
        if (t.isFloat()) {
            lir::Value* d = t.kind == TokEnum::type_double ? v : castTo(lir::Opcode::FPExt, v, f64Ty());
            return d;
        }
        if (isStr(t) || isArr(t)) return v;
        if (t.isInteger() || t.isWchar() || t.isChar()) {
            return intCast(v, t, i64Ty());
        }
        return v;
    }

    // ------------------------------------------------------------------
    // 运行时声明
    // ------------------------------------------------------------------
    lir::Function* rtDecl(const std::string& name, lir::Type* ret,
                          const std::vector<lir::Type*>& params) {
        auto it = rt_.find(name);
        if (it != rt_.end()) return it->second;
        lir::Type* ft = ctx_.fnTy(ret, params);
        lir::Function* f = mod_->addFunction(ft, name, true);
        rt_[name] = f;
        return f;
    }

    lir::Function* printStrFn() { return rtDecl("cm_print_str", voidTy(), {ptr0(), i64Ty()}); }
    lir::Function* printNlFn() { return rtDecl("cm_print_nl", voidTy(), {}); }
    lir::Function* strBuildFn() {
        return rtDecl("cm_str_build", voidTy(), {ptr0(), ptr0(), i64Ty(), ptr0()});
    }
    lir::Function* strAppendFn() {
        return rtDecl("cm_str_append", voidTy(), {ptr0(), ptr0(), i64Ty(), ptr0(), i64Ty(), ptr0()});
    }
    lir::Function* strTryAppendFn() {
        return rtDecl("cm_str_try_append", i32Ty(), {ptr0(), ptr0(), i64Ty(), ptr0(), i64Ty()});
    }
    lir::Function* strEqFn() {
        return rtDecl("cm_str_eq", i32Ty(), {ptr0(), i64Ty(), ptr0(), i64Ty()});
    }
    lir::Function* strCmpFn() {
        return rtDecl("cm_str_cmp", i32Ty(), {ptr0(), i64Ty(), ptr0(), i64Ty()});
    }
    lir::Function* strLengthFn() { return rtDecl("cm_str_length", i64Ty(), {ptr0(), i64Ty()}); }
    lir::Function* strAtFn() { return rtDecl("cm_str_at", i32Ty(), {ptr0(), i64Ty(), i64Ty()}); }
    lir::Function* strSliceFn() {
        return rtDecl("cm_str_slice", voidTy(), {ptr0(), ptr0(), i64Ty(), i64Ty(), i64Ty()});
    }
    lir::Function* strDupFn() { return rtDecl("cm_str_dup", voidTy(), {ptr0(), ptr0(), i64Ty()}); }
    lir::Function* strFromI64Fn() { return rtDecl("cm_str_from_i64", voidTy(), {ptr0(), i64Ty()}); }
    lir::Function* strFromU64Fn() { return rtDecl("cm_str_from_u64", voidTy(), {ptr0(), i64Ty()}); }
    lir::Function* strFromF64Fn() { return rtDecl("cm_str_from_f64", voidTy(), {ptr0(), f64Ty()}); }
    lir::Function* strFromBoolFn() { return rtDecl("cm_str_from_bool", voidTy(), {ptr0(), i32Ty()}); }
    lir::Function* strFromWcharFn() { return rtDecl("cm_str_from_wchar", voidTy(), {ptr0(), i32Ty()}); }
    lir::Function* strFromVarFn() {
        return rtDecl("cm_str_from_var", voidTy(), {ptr0(), i64Ty(), i64Ty(), ptr0()});
    }
    lir::Function* allocFn() { return rtDecl("cm_alloc", ptr1(), {i64Ty(), ptr0()}); }
    lir::Function* allocArrayFn() {
        return rtDecl("cm_alloc_array_loc", ptr1(), {i64Ty(), i64Ty(), ptr0(), ptr0()});
    }
    // 堆引用槽写屏障：对象字段 / ArrayObject.data / 引用元素。
    lir::Function* storeRefFn() { return rtDecl("cm_store_ref", voidTy(), {ptr0(), ptr0()}); }
    lir::Function* finalizerAttachFn() {
        return rtDecl("cm_finalizer_attach", voidTy(), {ptr0(), ptr0()});
    }
    lir::Function* rootRegisterFn() {
        return rtDecl("cm_root_register", voidTy(), {ptr0()});
    }
    lir::Function* varRootRegisterFn() {
        return rtDecl("cm_var_root_register", voidTy(), {ptr0()});
    }
    lir::Function* arrayAppendFn() {
        return rtDecl("cm_array_append", voidTy(), {ptr1(), ptr0(), i32Ty(), i32Ty(), ptr0(), ptr0()});
    }
    lir::Function* arraySliceFn() {
        return rtDecl("cm_array_slice", ptr1(), {ptr1(), i64Ty(), i64Ty(), i64Ty(), ptr0(), ptr0()});
    }
    lir::Function* arrayDupFn() {
        return rtDecl("cm_array_dup", ptr1(), {ptr1(), i64Ty(), ptr0(), ptr0()});
    }
    lir::Function* arraySliceAssignFn() {
        return rtDecl("cm_array_slice_assign", voidTy(),
                      {ptr1(), i64Ty(), i64Ty(), ptr1(), i64Ty(), ptr0()});
    }
    lir::Function* arrayConcatFn() {
        return rtDecl("cm_array_concat", ptr1(), {ptr1(), ptr1(), i64Ty(), ptr0(), ptr0()});
    }
    lir::Function* panicFn() { return rtDecl("cm_panic", voidTy(), {i32Ty(), ptr0()}); }
    lir::Function* deferEnterFn() { return rtDecl("cm_defer_enter", voidTy(), {}); }
    lir::Function* deferLeaveFn() { return rtDecl("cm_defer_leave", voidTy(), {}); }
    lir::Function* atomicBeginFn() { return rtDecl("cm_atomic_begin", voidTy(), {}); }
    lir::Function* atomicCheckObjFn() {
        return rtDecl("cm_atomic_check_obj", ptr0(), {ptr0(), ptr0()});
    }
    lir::Function* atomicLoadPathFn() {
        return rtDecl("cm_atomic_load_path", ptr0(), {ptr0(), ptr0()});
    }
    lir::Function* atomicTargetScalarFn() {
        return rtDecl("cm_atomic_target_scalar", voidTy(), {ptr0(), i32Ty()});
    }
    lir::Function* atomicTargetArrayFn() {
        return rtDecl("cm_atomic_target_array", voidTy(), {ptr0(), ptr0()});
    }
    lir::Function* atomicTargetArraySlotFn() {
        return rtDecl("cm_atomic_target_array_slot", voidTy(), {ptr0(), ptr0()});
    }
    lir::Function* atomicEnterFn() { return rtDecl("cm_atomic_enter", i32Ty(), {ptr0()}); }
    lir::Function* atomicLeaveFn() { return rtDecl("cm_atomic_leave", voidTy(), {}); }
    lir::Function* safepointFn() { return rtDecl("cm_safepoint", voidTy(), {}); }

    lir::Function* pollAddressFn() { return rtDecl("cm_poll_address", ptr0(), {}); }

    void insertEntryStore(lir::Value* value, lir::Value* slot) {
        Inst* in = makeInst(lir::Opcode::Store, voidTy(), 2);
        in->setOperand(0, value);
        in->setOperand(1, slot);
        in->setAlign(layout_.abiAlign(value->type()));
        // 入口块在 enter 之后可能已经结束，也可能还接着函数体。
        // 插到第一个非 alloca 处，保证每条路径都先看到空地址和代号 0。
        entry_->insertBeforeFirstNonAllocaArena(in);
    }

    void ensurePollSlots() {
        if (pollAddrSlot_) return;
        pollAddrSlot_ = entryAlloca(ptr0());
        pollSeenSlot_ = entryAlloca(i64Ty());
        // 初始化必须支配所有 poll 点。字符串范围 for 的 ASCII 快路径和
        // 非 ASCII 慢路径是分开的，第一次 emitPollCheck 若落在未执行的
        // 快路径上，慢路径会读到未初始化的地址槽。
        insertEntryStore(ci(i64Ty(), 0), pollSeenSlot_);
        // 入口就取 poll 地址，环里不再为第一次 miss 分支，地址槽也能外提。
        lir::Function* pollFn = pollAddressFn();
        Inst* pollCall = makeInst(lir::Opcode::Call, ptr0(), 1);
        pollCall->setOperand(0, pollFn);
        entry_->insertBeforeFirstNonAllocaArena(pollCall);
        Inst* storeAddr = makeInst(lir::Opcode::Store, voidTy(), 2);
        storeAddr->setOperand(0, pollCall);
        storeAddr->setOperand(1, pollAddrSlot_);
        storeAddr->setAlign(layout_.abiAlign(ptr0()));
        Inst* afterCall = nullptr;
        const auto& entryInsts = entry_->instructions();
        for (size_t i = 0; i < entryInsts.size(); ++i) {
            if (entryInsts[i] == pollCall && i + 1 < entryInsts.size()) {
                afterCall = entryInsts[i + 1];
                break;
            }
        }
        if (afterCall) entry_->insertBeforeArena(afterCall, storeAddr);
        else entry_->appendArena(storeAddr);
    }

    // 循环 poll：代号没变就继续。变化时才进入完整安全点。
    void emitPollCheck() {
        ensurePollSlots();
        lir::Value* addr = loadValue(ptr0(), pollAddrSlot_);
        lir::Value* epoch = loadValue(i64Ty(), addr);
        lir::Value* seen = loadValue(i64Ty(), pollSeenSlot_);
        lir::BasicBlock* slow = addBlock("pollslow");
        lir::BasicBlock* cont = addBlock("pollcont");
        condBrTo(icmp(lir::IPred::NE, epoch, seen), slow, cont);
        start(slow);
        storeValue(epoch, pollSeenSlot_);
        callRuntime(safepointFn(), {});
        noteGcBoundary();
        refreshAllGrowableCaches();
        jumpTo(cont);
        start(cont);
    }

    // 循环头安全点：--safepoints=always 每轮完整检查；poll 只比较代号。
    // 默认不在循环头插点；改过根槽的循环在回边 poll，见 emitLoopBackedgePoll。
    void emitSafepoint() {
        if (!loopSafepoints_.enabled) return;
        if (loopSafepoints_.poll) {
            emitPollCheck();
            return;
        }
        callRuntime(safepointFn(), {});
        noteGcBoundary();
        refreshAllGrowableCaches();
    }

    void emitLoopBackedgePoll() {
        if (loopSafepoints_.enabled || !loopSafepoints_.backedgePoll) return;
        if (loops_.empty()) return;
        if (!loopSafepoints_.allLoopPolls && !loops_.back().wroteRoots) return;
        emitPollCheck();
    }
    lir::Function* sharedReadFn() {
        return rtDecl("cm_shared_read", voidTy(), {ptr0(), ptr0(), i32Ty(), i32Ty()});
    }
    lir::Function* sharedWriteFn() {
        return rtDecl("cm_shared_write", voidTy(), {ptr0(), ptr0(), i32Ty(), i32Ty(), ptr0()});
    }
    lir::Function* sharedArrayLenFn() {
        return rtDecl("cm_shared_array_len", i64Ty(), {ptr0(), i32Ty(), ptr0()});
    }
    lir::Function* sharedArrayReadFn() {
        return rtDecl("cm_shared_array_read", voidTy(),
                      {ptr0(), i64Ty(), ptr0(), i32Ty(), i32Ty(), ptr0()});
    }
    lir::Function* sharedArrayWriteFn() {
        return rtDecl("cm_shared_array_write", voidTy(),
                      {ptr0(), i64Ty(), ptr0(), i32Ty(), i32Ty(), ptr0()});
    }
    lir::Function* isInstanceFn() { return rtDecl("cm_is_instance", i64Ty(), {ptr0(), ptr0()}); }
    lir::Function* castCheckFn() {
        return rtDecl("cm_cast_check", ptr0(), {ptr0(), ptr0(), ptr0()});
    }

    static int sharedRefKind(const Type& t) {
        if (t.isVar()) return 3;
        if (isStr(t)) return 2;
        if (isRef(t)) return 1;
        return 0;
    }

    lir::Value* asPtr0(lir::Value* v) {
        if (!v) return nullPtr(ptr0());
        return v->type() == ptr0() ? v : addSpaceCast(v, ptr0());
    }

    lir::Value* asPtr1(lir::Value* v) {
        if (!v) return nullPtr(ptr1());
        return v->type() == ptr1() ? v : addSpaceCast(v, ptr1());
    }

    // 向引用槽写入。只有堆对象字段、数组元素和全局/静态槽需要写屏障；
    // 已经登记为栈根的槽必须直接存储并走 I7 脏位，否则既多一次运行时
    // 屏障，又会漏掉根脏标记。
    void heapStoreRef(lir::Value* slot, lir::Value* value) {
        if (slot && stackRootSlots_.count(slot)) {
            storeValue(value, slot);
            return;
        }
        callRuntime(storeRefFn(), {asPtr0(slot), asPtr0(value)});
    }

    // var 槽：非语言栈槽必须走 Value 写屏障（Heap::storeValue 会着色旧/新
    // 载荷）。栈槽仍直接写并依赖 I7 脏位在安全点重新扫描。
    void storeVarValue(lir::Value* slot, lir::Value* value) {
        if (slot && stackRootSlots_.count(slot)) {
            storeValue(value, slot);
            return;
        }
        callRuntime(hasAtomicInProgram_ ? varStoreFn() : varStoreNoAtomicFn(),
                    {asPtr0(slot), varTag(value), varPayload(value)});
    }

    // string 值占两个字：第一个 word 是堆引用，必须走指针写屏障；第二个
    // word 是长度，普通存储即可。
    void storeStringValue(lir::Value* slot, lir::Value* value) {
        if (slot && stackRootSlots_.count(slot)) {
            storeValue(value, slot);
            return;
        }
        callRuntime(storeRefFn(), {asPtr0(slot), asPtr0(strData0(value))});
        lir::Value* lenSlot = gep(slot, stringTy(),
                                  {ci(i32Ty(), 0), ci(i32Ty(), 1)});
        storeValue(strLen(value), lenSlot);
    }

    void storeValueTyped(lir::Value* slot, lir::Value* value, const Type& type) {
        if (type.isVar()) {
            storeVarValue(slot, value);
        } else if (isStr(type)) {
            storeStringValue(slot, value);
        } else if (isRef(type) || type.isNull()) {
            heapStoreRef(slot, value);
        } else {
            storeValue(value, slot);
        }
    }

    // 写入对象字段：按字段类型选择引用、string、var 或普通存储。
    void storeField(lir::Value* slot, lir::Value* value, const Type& fieldTy) {
        storeValueTyped(slot, value, fieldTy);
    }

    lir::Value* sharedSlotRead(lir::Value* addr, const Type& t) {
        lir::Type* ty = lirType(t);
        lir::Value* buf = entryAlloca(ty);
        callRuntime(sharedReadFn(), {
            asPtr0(addr), asPtr0(buf), ci(i32Ty(), elementSize(t)), ci(i32Ty(), sharedRefKind(t))});
        noteStackRootWrite(buf);
        return loadValue(ty, buf);
    }

    void sharedSlotWrite(lir::Value* addr, lir::Value* v, const Type& t, Loc at) {
        lir::Value* buf = entryAlloca(lirType(t));
        storeValue(v, buf);
        callRuntime(sharedWriteFn(), {
            asPtr0(addr), asPtr0(buf), ci(i32Ty(), elementSize(t)), ci(i32Ty(), sharedRefKind(t)),
            srcLocFor(at)});
    }

    lir::Value* sharedArrayElemRead(lir::Value* arr, lir::Value* idx, const Type& elem, Loc at) {
        lir::Type* ty = lirType(elem);
        lir::Value* buf = entryAlloca(ty);
        callRuntime(sharedArrayReadFn(), {
            asPtr0(arr), idx, asPtr0(buf), ci(i32Ty(), elementSize(elem)),
            ci(i32Ty(), sharedRefKind(elem)), srcLocFor(at)});
        noteStackRootWrite(buf);
        return loadValue(ty, buf);
    }

    void sharedArrayElemWrite(lir::Value* arr, lir::Value* idx, lir::Value* v,
                              const Type& elem, Loc at) {
        lir::Value* buf = entryAlloca(lirType(elem));
        storeValue(v, buf);
        callRuntime(sharedArrayWriteFn(), {
            asPtr0(arr), idx, asPtr0(buf), ci(i32Ty(), elementSize(elem)),
            ci(i32Ty(), sharedRefKind(elem)), srcLocFor(at)});
    }

    lir::Value* sharedArrayLen(lir::Value* arr, bool isCap, Loc at) {
        return callRuntime(sharedArrayLenFn(), {
            asPtr0(arr), ci(i32Ty(), isCap ? 1 : 0), srcLocFor(at)});
    }

    lir::Value* callRuntime(lir::Function* f, const std::vector<lir::Value*>& args) {
        lir::Type* ret = mod_->fnTypeOf(f)->returnType();
        std::vector<lir::Value*> ops;
        ops.push_back(f);
        for (lir::Value* a : args) ops.push_back(a);
        lir::Value* call = emit(lir::Opcode::Call, ret, ops);
        // 运行时网关可能置位 pending（分配失败、越界、类型转换、取消……）。
        // 少数几个本身就是异常协议一部分的函数除外，否则会自我递归。
        const std::string& name = f->name();
        const bool protocol = name == "cm_exc_pending" || name == "cm_exc_pending_fast" ||
                              name == "cm_exc_hold" ||
                              name == "cm_exc_release" || name == "cm_catch_match" ||
                              name == "cm_exc_caught" || name == "cm_exc_take" ||
                              name == "cm_exc_restore" || name == "cm_exc_trace" ||
                              name == "cm_defer_enter" || name == "cm_defer_leave" ||
                              name == "cm_atomic_leave" ||
                              name == "cm_group_abort" || name == "cm_rt_set_exceptions" ||
                              // join 可能把子任务错误并入 pending；由调用方决定何时检查。
                              name == "cm_task_join_implicit";
        // 这些入口不会写入待处理槽，后面再查一次 pending 是空转。
        const bool quiet = name == "cm_gc_stack_dirty" || name == "cm_gc_point" ||
                           name == "cm_poll_address" || name == "cm_load_ref" ||
                           name == "cm_store_ref" || name == "cm_frame_pop" ||
                           name == "cm_print_i64" || name == "cm_print_u64" ||
                           name == "cm_print_f64" || name == "cm_print_bool" ||
                           name == "cm_print_str" || name == "cm_print_nl" ||
                           name == "cm_runtime_stats" || name == "cm_runtime_stat" ||
                           name == "cm_time_monotonic_ms" || name == "cm_ffi_errno" ||
                           name == "cm_is_instance" || name == "cm_str_eq" ||
                           name == "cm_str_cmp" || name == "cm_str_length" ||
                           name == "cm_text_byte_length" || name == "cm_copy_utf8_bytes" ||
                           name == "cm_str_try_append" || name == "cm_root_register" ||
                           name == "cm_var_root_register";
        if (!protocol && !quiet) emitExcCheck();
        if (name != "cm_gc_stack_dirty" && name != "cm_exc_pending" &&
            name != "cm_exc_pending_fast" && name != "cm_exc_trace" && name != "cm_poll_address")
            noteGcBoundary();
        return call;
    }

    // 运行时把字符串写入 out 参数；返回值为 {ptr, i64}。
    lir::Value* callStrOut(lir::Function* f, const std::vector<lir::Value*>& args) {
        lir::Value* buf = strOutBuffer();
        lir::Value* out = addSpaceCast(buf, ptr0());
        std::vector<lir::Value*> ops;
        ops.push_back(out);
        for (lir::Value* a : args) ops.push_back(a);
        callRuntime(f, ops);
        // C ABI 直接写根槽，不经 storeValue：必须手动 dirty（safepoint.md I7）。
        noteStackRootWrite(buf);
        return loadString(buf);
    }

    // ------------------------------------------------------------------
    // 符号命名（与旧后端一致，另加 ASCII 百分号编码）
    // ------------------------------------------------------------------
    std::string symbolOf(FunctionDeclaration* d) {
        auto withSig = [&](const std::string& base) {
            std::string sig;
            for (size_t i = 0; i < d->nparams; ++i)
                sig += (i ? "," : "") + d->paramType(i).toString();
            return base + "$(" + mangleIdent(sig) + ")";
        };
        auto freeNeedsSig = [&]() {
            const std::string want = d->name().spell().str();
            int n = 0;
            auto countIn = [&](Parser* p) {
                if (!p) return;
                auto it = p->overloads.find(want);
                if (it != p->overloads.end()) n = std::max(n, static_cast<int>(it->second.size()));
            };
            countIn(Helper::contextParser());
            for (auto& e : Helper::pkg) countIn(e.second);
            return n > 1;
        };
        if (d->owner) {
            std::string base = std::string(sym::kPrefix) + mangleIdent(d->owner->name().spell().str()) +
                               sym::kMethodSep + mangleIdent(d->name().spell().str());
            bool sig = d->isConstructor ? d->owner->ctors.size() > 1 : false;
            if (!sig && !d->isConstructor) {
                int n = 0;
                const Text want = d->name().spell();
                for (Node* node : d->owner->body) {
                    if (auto* m = as<FunctionDeclaration>(node))
                        if (m->name().spell() == want) ++n;
                }
                sig = n > 1;
            }
            return sig ? withSig(base) : base;
        }
        std::string base;
        if (!d->module().empty())
            base = std::string(sym::kPrefix) + mangleIdent(d->module()) + sym::kMethodSep +
                   mangleIdent(d->name().spell().str());
        else
            base = std::string(sym::kPrefix) + mangleIdent(d->name().spell().str());
        return freeNeedsSig() ? withSig(base) : base;
    }

    std::string globalSymbol(VarDeclarator* d) {
        std::string name = sym::kGlobalPrefix;
        if (!d->module().empty()) name += mangleIdent(d->module()) + "$";
        // 静态字段用「类名::字段名」限定的符号，否则不同类里的同名字段会撞在一起。
        if (d->isStatic && d->owner) {
            name += mangleIdent(d->owner->name().spell().str()) + "$";
        }
        return name + mangleIdent(d->name().spell().str());
    }

    // ------------------------------------------------------------------
    // 支持范围扫描：给非入口模块决定「降级函数体」还是「只留声明」
    // ------------------------------------------------------------------
    const Node* firstUnsupported(const Node* n) {
        if (!n) return nullptr;
        switch (n->tag) {
            case NodeKind::ImportExpr:
            case NodeKind::EmptyStatement:
            case NodeKind::JumpStatement:
                return nullptr;
            case NodeKind::LiteralExpr:
                return nullptr;
            case NodeKind::VariableExpr:
                return nullptr;
            case NodeKind::BinaryExpr: {
                auto* b = static_cast<const BinaryExpr*>(n);
                if (const Node* bad = firstUnsupported(b->left)) return bad;
                return firstUnsupported(b->right);
            }
            case NodeKind::UnaryExpr:
                return firstUnsupported(static_cast<const UnaryExpr*>(n)->operand);
            case NodeKind::PostfixExpr:
                return firstUnsupported(static_cast<const PostfixExpr*>(n)->left);
            case NodeKind::CallExpr: {
                auto* c = static_cast<const CallExpr*>(n);
                for (ExprNode* a : c->arguments())
                    if (const Node* bad = firstUnsupported(a)) return bad;
                return nullptr;
            }
            case NodeKind::ArrayAccessExpr: {
                auto* a = static_cast<const ArrayAccessExpr*>(n);
                if (const Node* bad = firstUnsupported(a->array)) return bad;
                return firstUnsupported(a->index);
            }
            case NodeKind::ArrayAppendExpr:
                return firstUnsupported(static_cast<const ArrayAppendExpr*>(n)->array);
            case NodeKind::ArraySliceExpr: {
                auto* a = static_cast<const ArraySliceExpr*>(n);
                if (const Node* bad = firstUnsupported(a->array)) return bad;
                if (const Node* bad = firstUnsupported(a->lo)) return bad;
                return firstUnsupported(a->hi);
            }
            case NodeKind::MemberAccessExpr: {
                auto* m = static_cast<const MemberAccessExpr*>(n);
                // 静态字段不需要对象，别去扫 m->object（那是类名，不是表达式）。
                if (m->kind() == MemberAccessExpr::Kind::StaticField) return nullptr;
                return firstUnsupported(m->object);
            }
            case NodeKind::TernaryExpr: {
                auto* t = static_cast<const TernaryExpr*>(n);
                if (const Node* bad = firstUnsupported(t->condition)) return bad;
                if (const Node* bad = firstUnsupported(t->thenExpr)) return bad;
                return firstUnsupported(t->elseExpr);
            }
            case NodeKind::ArrayLiteralExpr: {
                auto* a = static_cast<const ArrayLiteralExpr*>(n);
                for (ExprNode* e : a->elements())
                    if (const Node* bad = firstUnsupported(e)) return bad;
                return nullptr;
            }
            case NodeKind::ObjectLiteralExpr: {
                auto* o = static_cast<const ObjectLiteralExpr*>(n);
                for (uint32_t i = 0; i < o->n; ++i)
                    if (const Node* bad = firstUnsupported(o->fields()[i].value)) return bad;
                return nullptr;
            }
            case NodeKind::TypeCastExpr: {
                auto* c = static_cast<const TypeCastExpr*>(n);
                if (!typeOk(c->semType())) return n;
                return firstUnsupported(c->expr);
            }
            case NodeKind::VarDeclarator: {
                auto* d = static_cast<const VarDeclarator*>(n);
                if (!typeOk(d->semType())) return n;
                return firstUnsupported(d->initExpr);
            }
            case NodeKind::BlockStatement: {
                auto* b = static_cast<const BlockStatement*>(n);
                for (Node* s : b->body)
                    if (const Node* bad = firstUnsupported(s)) return bad;
                return nullptr;
            }
            case NodeKind::ReturnStatement:
                return firstUnsupported(static_cast<const ReturnStatement*>(n)->value);
            case NodeKind::FunctionDeclaration: {
                auto* f = static_cast<const FunctionDeclaration*>(n);
                if (!typeOk(f->resultType())) return n;
                for (size_t i = 0; i < f->nparams; ++i)
                    if (!typeOk(f->paramType(i))) return n;
                for (Node* s : f->body)
                    if (const Node* bad = firstUnsupported(s)) return bad;
                return nullptr;
            }
            case NodeKind::IfStatement: {
                auto* s = static_cast<const IfStatement*>(n);
                if (const Node* bad = firstUnsupported(s->condition)) return bad;
                if (const Node* bad = firstUnsupported(s->thenBranch)) return bad;
                return firstUnsupported(s->elseBranch);
            }
            case NodeKind::SwitchStatement: {
                auto* s = static_cast<const SwitchStatement*>(n);
                if (const Node* bad = firstUnsupported(s->value)) return bad;
                for (const SwitchCase& c : s->cases)
                    if (const Node* bad = firstUnsupported(c.body)) return bad;
                return nullptr;
            }
            case NodeKind::WhileStatement: {
                auto* s = static_cast<const WhileStatement*>(n);
                if (const Node* bad = firstUnsupported(s->condition)) return bad;
                return firstUnsupported(s->body);
            }
            case NodeKind::DoWhileStatement: {
                auto* s = static_cast<const DoWhileStatement*>(n);
                if (const Node* bad = firstUnsupported(s->body)) return bad;
                return firstUnsupported(s->condition);
            }
            case NodeKind::ForStatement: {
                auto* s = static_cast<const ForStatement*>(n);
                for (ExprNode* e : s->inits())
                    if (const Node* bad = firstUnsupported(e)) return bad;
                if (const Node* bad = firstUnsupported(s->condition)) return bad;
                if (const Node* bad = firstUnsupported(s->body)) return bad;
                for (ExprNode* e : s->updates())
                    if (const Node* bad = firstUnsupported(e)) return bad;
                return nullptr;
            }
            case NodeKind::RangeForStatement: {
                auto* s = static_cast<const RangeForStatement*>(n);
                if (!typeOk(s->rangeVar->semType())) return n;
                if (const Node* bad = firstUnsupported(s->rangeExpr)) return bad;
                if (const Node* bad = firstUnsupported(s->rangeHi)) return bad;
                return firstUnsupported(s->body);
            }
            case NodeKind::ObjectDeclaration:
                return nullptr;
            case NodeKind::NewExpr: {
                auto* x = static_cast<const NewExpr*>(n);
                for (ExprNode* a : x->arguments())
                    if (const Node* bad = firstUnsupported(a)) return bad;
                return nullptr;
            }
            case NodeKind::TypeTestExpr: {
                // 类名与 null 现在可以降级；只剩 var 的类型测试不支持。
                auto* t = static_cast<const TypeTestExpr*>(n);
                const bool isNullTarget = t->target().tokenType() == TokEnum::NULL_VALUE;
                const Type target = Type::fromToken(t->target(), 0);
                if (!target.isClass() && !isNullTarget && !target.canBoxVar()) return n;
                if (!typeOk(t->value->semType())) return n;
                return firstUnsupported(t->value);
            }
            case NodeKind::DeferStatement: {
                // defer 已支持：体里出现不支持的构造时，报那个构造。
                auto* d = static_cast<const DeferStatement*>(n);
                for (Node* st : d->body->body)
                    if (const Node* bad = firstUnsupported(st)) return bad;
                return nullptr;
            }
            case NodeKind::TryStatement: {
                auto* t = static_cast<const TryStatement*>(n);
                for (Node* st : t->body->body)
                    if (const Node* bad = firstUnsupported(st)) return bad;
                for (const CatchClause& c : t->catches)
                    for (Node* st : c.body->body)
                        if (const Node* bad = firstUnsupported(st)) return bad;
                return nullptr;
            }
            case NodeKind::ThrowStatement: {
                auto* t = static_cast<const ThrowStatement*>(n);
                return t->value ? firstUnsupported(t->value) : nullptr;
            }
            case NodeKind::GoStatement: {
                auto* g = static_cast<const GoStatement*>(n);
                return firstUnsupported(g->call);
            }
            case NodeKind::AwaitExpr:
                return firstUnsupported(static_cast<const AwaitExpr*>(n)->call);
            case NodeKind::AwaitGroupStatement: {
                auto* a = static_cast<const AwaitGroupStatement*>(n);
                if (a->canceller) if (const Node* bad = firstUnsupported(a->canceller)) return bad;
                for (const AwaitEntry& entry : a->entries)
                    if (const Node* bad = firstUnsupported(entry.call)) return bad;
                return nullptr;
            }
            case NodeKind::AtomicStatement: {
                auto* a = static_cast<const AtomicStatement*>(n);
                for (ExprNode* t : a->targets)
                    if (const Node* bad = firstUnsupported(t)) return bad;
                if (a->body)
                    for (Node* st : a->body->body)
                        if (const Node* bad = firstUnsupported(st)) return bad;
                return nullptr;
            }
            case NodeKind::LambdaExpr: {
                auto* lam = static_cast<const LambdaExpr*>(n);
                return firstUnsupported(lam->fn);
            }
        }
        return n;
    }

    // 只列 irgen 确实不支持的形状。类和 new 已经实现，不要在这里保留旧文案：
    // 那些分支永远不会走到，留着只会误导读代码的人。
    std::string unsupportedReason(const Node* n) {
        if (!n) return "暂不支持的语法";
        switch (n->tag) {
            case NodeKind::TypeTestExpr: return "类型测试（暂不支持 var）";
            case NodeKind::ThrowStatement: return "throw 异常（暂不支持异常）";
            case NodeKind::TryStatement: return "try 异常（暂不支持异常）";
            case NodeKind::DeferStatement: return "defer（暂不支持异常与清理）";
            case NodeKind::GoStatement: return "go 协程降级失败";
            case NodeKind::AwaitExpr: return "await 降级失败";
            case NodeKind::AwaitGroupStatement: return "await 组降级失败";
            case NodeKind::AtomicStatement: return "atomic 降级失败";
            case NodeKind::VarDeclarator: return "var 类型";
            case NodeKind::FunctionDeclaration: return "函数签名含 var";
            default: return "暂不支持的语法";
        }
    }

    bool containsAtomic(const Node* n) {
        if (!n) return false;
        if (n->tag == NodeKind::AtomicStatement) return true;
        switch (n->tag) {
            case NodeKind::BlockStatement:
                for (Node* s : static_cast<const BlockStatement*>(n)->body)
                    if (containsAtomic(s)) return true;
                return false;
            case NodeKind::IfStatement: {
                auto* s = static_cast<const IfStatement*>(n);
                return containsAtomic(s->thenBranch) || containsAtomic(s->elseBranch);
            }
            case NodeKind::WhileStatement:
                return containsAtomic(static_cast<const WhileStatement*>(n)->body);
            case NodeKind::DoWhileStatement:
                return containsAtomic(static_cast<const DoWhileStatement*>(n)->body);
            case NodeKind::ForStatement:
                return containsAtomic(static_cast<const ForStatement*>(n)->body);
            case NodeKind::RangeForStatement:
                return containsAtomic(static_cast<const RangeForStatement*>(n)->body);
            case NodeKind::SwitchStatement: {
                auto* s = static_cast<const SwitchStatement*>(n);
                for (const auto& c : s->cases)
                    if (containsAtomic(c.body)) return true;
                return false;
            }
            case NodeKind::TryStatement: {
                auto* t = static_cast<const TryStatement*>(n);
                if (containsAtomic(t->body)) return true;
                for (const auto& c : t->catches)
                    if (containsAtomic(c.body)) return true;
                return false;
            }
            case NodeKind::DeferStatement:
                return containsAtomic(static_cast<const DeferStatement*>(n)->body);
            case NodeKind::FunctionDeclaration: {
                auto* f = static_cast<const FunctionDeclaration*>(n);
                for (Node* s : f->body)
                    if (containsAtomic(s)) return true;
                return false;
            }
            case NodeKind::ObjectDeclaration: {
                auto* o = static_cast<const ObjectDeclaration*>(n);
                for (Node* m : o->body)
                    if (containsAtomic(m)) return true;
                return false;
            }
            case NodeKind::VarDeclarator:
                return containsAtomic(static_cast<const VarDeclarator*>(n)->initExpr);
            case NodeKind::ReturnStatement:
                return containsAtomic(static_cast<const ReturnStatement*>(n)->value);
            case NodeKind::CallExpr: {
                auto* c = static_cast<const CallExpr*>(n);
                if (containsAtomic(c->callee)) return true;
                for (ExprNode* a : c->arguments())
                    if (containsAtomic(a)) return true;
                return false;
            }
            case NodeKind::LambdaExpr:
                return containsAtomic(static_cast<const LambdaExpr*>(n)->fn);
            default:
                return false;
        }
    }

    void detectAtomicUsage() {
        hasAtomicInProgram_ = false;
        for (auto& entry : Helper::pkg) {
            if (!entry.second) continue;
            for (Node* node : entry.second->body) {
                if (containsAtomic(node) || (as<FunctionDeclaration>(node) && as<FunctionDeclaration>(node)->isExtern)) {
                    hasAtomicInProgram_ = true;
                    return;
                }
            }
        }
    }

    // ------------------------------------------------------------------
    // 全局变量
    // ------------------------------------------------------------------
    // 常量整数求值用的位宽与截断/扩展。wchar 在 IR 里是 32 位。
    static unsigned intWidthOf(const Type& t) {
        if (t.isWchar()) return 32;
        const int w = t.integerBits();
        return w <= 0 ? 64 : static_cast<unsigned>(w);
    }
    // 按类型位宽截断，得到该类型的存储位型。
    static uint64_t truncBits(const Type& t, uint64_t v) {
        const unsigned w = intWidthOf(t);
        return w >= 64 ? v : v & ((1ull << w) - 1);
    }
    // 把存储位型按类型符号性扩展回 64 位：有符号符号扩展，无符号零扩展。
    static uint64_t extendBits(const Type& t, uint64_t v) {
        if (t.isUnsigned()) return truncBits(t, v);
        const unsigned w = intWidthOf(t);
        if (w >= 64) return v;
        const uint64_t sign = 1ull << (w - 1);
        v &= (1ull << w) - 1;
        return (v ^ sign) - sign;
    }
    // 把按位宽保存的整数值还原成数学值再转 double。
    static double intAsDouble(const Type& t, uint64_t v) {
        if (t.isUnsigned()) return static_cast<double>(truncBits(t, v));
        return static_cast<double>(static_cast<int64_t>(extendBits(t, v)));
    }

    // 常量整数求值。每个子表达式先按自己的语义类型截断成存储位型，
    // 运算时再按符号性扩展，规则与运行时代码生成一致（回绕、截断、
    // 移位按位宽、有符号除法向零取整）。const 引用别的 const 时用
    // active 记录正在求值的声明，挡住环形引用。
    bool evalConstInt(ExprNode* e, uint64_t& value) {
        std::vector<const VarDeclarator*> active;
        return evalConstInt(e, value, active);
    }

    bool evalConstInt(ExprNode* e, uint64_t& value, std::vector<const VarDeclarator*>& active) {
        if (!e) return false;
        if (auto* lit = as<LiteralExpr>(e)) {
            switch (lit->tokenType()) {
                case TokEnum::CHAR:
                    value = truncBits(lit->semType(), static_cast<uint64_t>(
                        static_cast<int64_t>(static_cast<int8_t>(lit->spell().empty() ? 0 : lit->spell()[0]))));
                    return true;
                case TokEnum::WCHAR:
                    value = truncBits(lit->semType(), decodeFirstCodepoint(lit->spell()));
                    return true;
                case TokEnum::NUM_DECIMAL:
                case TokEnum::NUM_BINARY:
                case TokEnum::NUM_OCTAL:
                case TokEnum::NUM_HEX: {
                    uint64_t raw = 0;
                    if (!parseIntegerLiteralValue(lit->loc(), raw)) return false;
                    value = truncBits(lit->semType(), raw);
                    return true;
                }
                default:
                    return false;
            }
        }
        if (auto* v = as<VariableExpr>(e)) {
            if (v->binding() == VariableExpr::Binding::BoolLiteral) {
                value = v->boolValue() ? 1 : 0;
                return true;
            }
            // const 全局可以引用前面已经算好的 const 全局（`const int b = a + 1;`）。
            if (!v->decl || !v->decl->isConst || !v->decl->initExpr) return false;
            for (const VarDeclarator* d : active) if (d == v->decl) return false;   // 环形引用
            active.push_back(v->decl);
            const bool ok = evalConstInt(v->decl->initExpr, value, active);
            active.pop_back();
            if (!ok) return false;
            value = truncBits(v->semType(), extendBits(v->decl->initExpr->semType(), value));
            return true;
        }
        if (auto* u = as<UnaryExpr>(e)) {
            uint64_t a = 0;
            if (!evalConstInt(u->operand, a, active)) return false;
            const Type& ot = u->operand->semType();
            const Type& t = u->semType();
            switch (u->opKind()) {
                case TokEnum::MIN: value = truncBits(t, 0 - extendBits(ot, a)); return true;
                case TokEnum::ADD: value = truncBits(t, extendBits(ot, a)); return true;
                case TokEnum::TILDE: value = truncBits(t, ~extendBits(ot, a)); return true;
                case TokEnum::NOT: value = a ? 0 : 1; return true;
                default: return false;
            }
        }
        if (auto* b = as<BinaryExpr>(e)) {
            uint64_t a = 0, c = 0;
            if (!evalConstInt(b->left, a, active) || !evalConstInt(b->right, c, active)) return false;
            const Type& ct = b->semType();
            if (!ct.isInteger()) return false;
            const unsigned w = intWidthOf(ct);
            // 先把两侧按各自类型的符号性扩展，结果再截回运算类型。
            const uint64_t ea = extendBits(b->left->semType(), a);
            const uint64_t ec = extendBits(b->right->semType(), c);
            switch (b->opKind()) {
                case TokEnum::ADD: value = truncBits(ct, ea + ec); return true;
                case TokEnum::MIN: value = truncBits(ct, ea - ec); return true;
                case TokEnum::MUL: value = truncBits(ct, ea * ec); return true;
                case TokEnum::AND: value = truncBits(ct, ea & ec); return true;
                case TokEnum::OR:  value = truncBits(ct, ea | ec); return true;
                case TokEnum::XOR: value = truncBits(ct, ea ^ ec); return true;
                case TokEnum::SH_L:
                    if (ec >= w) return false;   // 前端已拦截，这里只防御
                    value = truncBits(ct, ea << ec);
                    return true;
                case TokEnum::SH_R:
                    if (ec >= w) return false;
                    if (ct.isUnsigned()) value = truncBits(ct, ea >> ec);
                    else value = truncBits(ct, static_cast<uint64_t>(static_cast<int64_t>(ea) >> ec));
                    return true;
                case TokEnum::DIV:
                case TokEnum::MOD: {
                    const bool div = b->opKind() == TokEnum::DIV;
                    if (ct.isUnsigned()) {
                        if (ec == 0) return false;   // 除零交给运行期按保护逻辑算 0
                        value = div ? ea / ec : ea % ec;
                    } else {
                        const int64_t sa = static_cast<int64_t>(ea);
                        const int64_t sc = static_cast<int64_t>(ec);
                        if (sc == 0) return false;
                        // INT_MIN / -1 回绕（避免 C++ 未定义行为），与运行期保护一致。
                        if (sc == -1) value = div ? truncBits(ct, 0 - ea) : 0;
                        else if (div) value = truncBits(ct, static_cast<uint64_t>(sa / sc));
                        else value = truncBits(ct, static_cast<uint64_t>(sa % sc));
                    }
                    return true;
                }
                default: return false;
            }
        }
        return false;
    }

    bool evalConstFp(ExprNode* e, double& value) {
        if (!e) return false;
        if (auto* lit = as<LiteralExpr>(e)) {
            if (lit->tokenType() == TokEnum::NUM_DOUBLE) {
                try {
                    value = std::stod(lit->spell().str());
                } catch (...) {
                    return false;
                }
                return true;
            }
            return false;
        }
        if (auto* u = as<UnaryExpr>(e)) {
            if (u->opKind() == TokEnum::MIN) {
                if (evalConstFp(u->operand, value)) {
                    value = -value;
                    return true;
                }
                uint64_t mag = 0;
                if (evalConstInt(u->operand, mag)) {
                    value = -intAsDouble(u->operand->semType(), mag);
                    return true;
                }
            }
            return false;
        }
        uint64_t iv = 0;
        if (evalConstInt(e, iv)) {
            value = intAsDouble(e->semType(), iv);
            return true;
        }
        return false;
    }

    void initGlobal(VarDeclarator* d, lir::GlobalVariable* g, bool entryModule) {
        const Type& want = d->semType();
        ExprNode* init = d->initExpr;
        // 没有初始化器的数组也要在启动期分配：`int a[8];` 的零值不是空引用，
        // 而要得到长度 8 的定长数组；`int a[];` 得到长度 0 的可增长数组。
        if (!init) {
            if (want.isArray() && !d->dims().empty()) pendingGlobals_.push_back(d);
            return;
        }

        if (want.isString()) {
            if (auto* lit = as<LiteralExpr>(init)) {
                if (lit->tokenType() == TokEnum::STR_STRING) {
                    g->setInitializer(stringAggregate(lit->spell().str()));
                    return;
                }
                if (lit->tokenType() == TokEnum::NULL_VALUE) {
                    g->setInitializer(nullString());
                    return;
                }
            }
            pendingGlobals_.push_back(d);
            return;
        }
        if (want.isBool()) {
            uint64_t v = 0;
            if (evalConstInt(init, v)) {
                g->setInitializer(ci(i1Ty(), v & 1));
                return;
            }
            pendingGlobals_.push_back(d);   // 依赖其他全局或需要运行时求值
            return;
        }
        if (want.isFloat()) {
            double f = 0;
            lir::Type* ft = lirType(want);
            if (evalConstFp(init, f)) {
                if (ft == f32Ty()) {
                    float f32 = static_cast<float>(f);
                    uint32_t bits;
                    std::memcpy(&bits, &f32, sizeof(bits));
                    g->setInitializer(ctx_.getFpBits(f32Ty(), bits));
                } else {
                    g->setInitializer(cf64(f));
                }
                return;
            }
            pendingGlobals_.push_back(d);
            return;
        }
        if (want.isInteger() || want.isWchar() || want.isChar()) {
            uint64_t v = 0;
            if (evalConstInt(init, v)) {
                g->setInitializer(ci(lirType(want), truncBits(want, extendBits(init->semType(), v))));
                return;
            }
            // 依赖其他全局变量（`int doubled = base * 2;`）：值要等运行时算，
            // 按声明顺序在 cm_main 之前执行。
            pendingGlobals_.push_back(d);
            return;
        }
        if (want.isVar()) {
            pendingGlobals_.push_back(d);
            return;
        }
        if (want.isArray()) {
            // 全局数组在 IR 里是 {ptr, len, cap} 结构体，元素要运行时分配，
            // 所以初始化排到 cm_main 的开头执行（LLVM 里的模块构造函数等价物）。
            pendingGlobals_.push_back(d);
            return;
        }
        if (want.isClass()) {
            // `Singleton singleton = new Singleton();`：对象要运行时分配，
            // 与数组同理排到全局初始化函数里执行。
            //
            // 这里曾经是漏的：对象类型不匹配上面任何分支，落到下面的 throw，
            // 而 throw 只在入口模块生效。于是**被导入模块里的对象全局变量
            // 既没有初始化也没有诊断**，运行时读它就是空引用。
            pendingGlobals_.push_back(d);
            return;
        }
        if (entryModule) throw errorAt(init, "全局变量初始化暂不支持: " + want.toString());
    }

    lir::GlobalVariable* ensureGlobal(VarDeclarator* d) {
        auto it = globals_.find(d);
        if (it != globals_.end()) return it->second;
        if (!typeOk(d->semType()))
            throw errorAt(d->name(), "全局变量类型暂不支持: " + d->semType().toString());
        lir::GlobalVariable* g = mod_->addGlobal(lirType(d->semType()), globalSymbol(d), false);
        g->setAlign(8);
        globals_[d] = g;
        return g;
    }

    // ------------------------------------------------------------------
    // 类布局
    // ------------------------------------------------------------------
    // 每个类在 IR 里是一个具名结构体，字段顺序 = 基类字段在前 + 本类声明顺序。
    // 递归解析基类，天然支持任意深度继承。
    const ClassLayout& layoutOf(ObjectDeclaration* cls) {
        auto it = classLayouts_.find(cls);
        if (it != classLayouts_.end()) return *it->second;

        std::unique_ptr<ClassLayout> L(new ClassLayout());
        L->decl = cls;
        if (cls->extends()) {
            // 语义分析已经把基类声明记在节点上；跨模块时类名表里没有这个名字。
            ObjectDeclaration* base = cls->baseClass ? cls->baseClass : classTableFind(cls->extends());
            if (!base) throw errorAt(cls->extends(), "未声明的基类 " + cls->extends().spell());
            L->base = &layoutOf(base);
            L->fields = L->base->fields;
        }
        for (Node* member : cls->body) {
            auto* v = as<VarDeclarator>(member);
            if (!v || v->isStatic) continue;
            L->fields.push_back(v);
        }
        for (size_t i = 0; i < L->fields.size(); ++i)
            L->index[L->fields[i]] = kHeaderWords + static_cast<unsigned>(i);

        // 先登记类型名，再填 body：这样字段里出现自身引用也能工作。
        std::string typeName = "cminus.class." + mangleIdent(cls->name().spell().str());
        lir::Type* named = ctx_.namedStructTy(typeName);
        // word 0 是类描述指针（GC 不追踪）。字段下标整体后移一位。
        std::vector<lir::Type*> fieldTys;
        fieldTys.push_back(ptr0());
        for (VarDeclarator* f : L->fields) fieldTys.push_back(lirType(f->semType()));
        ctx_.setStructBody(named, fieldTys);
        L->type = named;

        ClassLayout* raw = L.get();
        classLayouts_[cls] = std::move(L);
        return *raw;
    }

    // 在类名表里找声明。语义分析已经把类登记进 classTable，这里只按名字取。
    // 按类型名找到类声明。跨模块时基类关系不靠入口解析器的类名表，
    // 由 baseOfClass 走语义分析记下的 baseClass 指针。
    ObjectDeclaration* classOfType(const Type& t) {
        if (!t.isClass()) return nullptr;
        Parser* p = Helper::contextParser();
        if (!p) return nullptr;
        auto it = p->classTable.find(t.name.str());
        return it == p->classTable.end() ? nullptr : it->second;
    }

    // base 是 derived 本身或它的祖先。
    bool isBaseOrSame(ObjectDeclaration* base, ObjectDeclaration* derived) {
        std::unordered_set<ObjectDeclaration*> seen;
        for (ObjectDeclaration* c = derived; c && seen.insert(c).second; c = baseOfClass(c))
            if (c == base) return true;
        return false;
    }

    ObjectDeclaration* classTableFind(Loc name) {
        Parser* p = Helper::contextParser();
        if (!p) return nullptr;
        auto it = p->classTable.find(name.spell());
        return it == p->classTable.end() ? nullptr : it->second;
    }

    // 字段声明挂在哪个类上。用于「裸字段名」场景：从字段声明回溯所属类。
    ObjectDeclaration* enclosingObject(VarDeclarator* field) {
        for (auto& entry : classLayouts_) {
            auto it = entry.second->index.find(field);
            if (it != entry.second->index.end()) return entry.first;
        }
        // 布局还没建立：直接扫一遍类成员。
        Parser* p = Helper::contextParser();
        if (p) {
            for (auto& entry : p->classTable) {
                ObjectDeclaration* cls = entry.second;
                if (cls->varTable.get(field->name().spell()) == field) return cls;
            }
        }
        throw Error("", 0, 0, "无法确定字段所属的类");
    }

    unsigned fieldIndex(ObjectDeclaration* owner, VarDeclarator* field) {
        const ClassLayout& L = layoutOf(owner);
        auto it = L.index.find(field);
        if (it == L.index.end()) throw Error("", 0, 0, "字段不属于类 " + owner->name().spell());
        return it->second;
    }

    // 实例字段的地址：getelementptr %class.X, ptr %obj, i32 0, i32 <下标>
    lir::Value* fieldPtr(lir::Value* obj, ObjectDeclaration* owner, VarDeclarator* field) {
        const ClassLayout& L = layoutOf(owner);
        return gep(obj, L.type, {ci(i32Ty(), 0), ci(i32Ty(), fieldIndex(owner, field))});
    }

    // ------------------------------------------------------------------
    // 函数声明
    // ------------------------------------------------------------------
    // 实例方法不接受 self 之外的额外约定：this 作为第一个参数显式传入，
    // 与 LLVM 自己生成 C++ 成员函数的方式一致（不需要特殊调用约定）。
    bool needsThis(FunctionDeclaration* d) const {
        return d->owner && !d->isStatic;
    }

    // 语言级终结器约定：类（或基类）提供零参数、返回 void 的 finalize 方法。
    // 方法按普通(虚)分派调用，因此子类覆写也会生效。
    FunctionDeclaration* finalizeMethodOf(ObjectDeclaration* cls) {
        for (ObjectDeclaration* c = cls; c; c = baseOfClass(c)) {
            for (Node* member : c->body) {
                auto* f = as<FunctionDeclaration>(member);
                if (!f || f->isStatic || f->isConstructor) continue;
                if (f->name().spell() != "finalize") continue;
                if (f->nparams != 0) continue;
                if (!f->resultType().isVoid()) continue;
                return f;
            }
        }
        return nullptr;
    }

    lir::Type* fnTypeOfDecl(FunctionDeclaration* d) {
        std::vector<lir::Type*> params;
        if (d->isLambda) params.push_back(ptr1());
        if (needsThis(d)) params.push_back(ptr1());
        for (size_t i = 0; i < d->nparams; ++i)
            params.push_back(d->paramType(i).isVar() ? ptr2() : lirType(d->paramType(i)));
        return ctx_.fnTy(d->resultType().isVoid() ? voidTy() : lirType(d->resultType()), params);
    }

    // ------------------------------------------------------------------
    // 字段初始化器
    // ------------------------------------------------------------------
    // 基类声明：跨模块时类名表里可能没有这个名字，优先用语义分析记下的指针。
    ObjectDeclaration* baseOfClass(ObjectDeclaration* cls) {
        if (!cls) return nullptr;
        if (cls->baseClass) return cls->baseClass;
        return classTableFind(cls->extends());
    }

    // ------------------------------------------------------------------
    // 类型信息：CmClassInfo / CmTypeDesc / GC 引用位图
    //
    // 内存布局与 runtime_cabi.h 一一对应：
    //   CmTypeDesc  { uint32 nbits; uint32 reserved; const uint8* bits; }
    //   CmClassInfo { CmTypeDesc layout; const CmClassInfo* base;
    //                 uint32 id; uint32 reserved; const char* name; }
    // 位图覆盖对象的每个 8 字节字；word 0（类型字）恒为 0，不被当作引用。
    // ------------------------------------------------------------------
    lir::Type* typeDescTy() { return ctx_.structTy({i32Ty(), i32Ty(), ptr0()}); }
    lir::Type* classInfoTy() {
        return ctx_.structTy({typeDescTy(), ptr0(), i32Ty(), i32Ty(), ptr0()});
    }

    // 引用位图。nbits 是对象的机器字数，bytes 是 nbits 位的位图（低位在前）。
    //
    // reserved 的最低位表示「还要一张条件引用位图」（var 槽）：运行时的
    // visitWords 会从 bits + ceil(nbits/8) 再取一张同样宽度的位图，标记为 1
    // 的字按 16 字节 var 值解释（读 meta 决定 payload 是否引用）。因此带 var
    // 的描述符必须输出两倍长度，否则运行时会从空指针的偏移处读位图。
    struct RefBitmap {
        uint32_t nbits = 0;
        std::vector<uint8_t> bytes;
        bool any = false;
        std::vector<uint8_t> valueBytes;
        bool anyValue = false;
        uint32_t reserved = 0;
        void set(uint64_t word) {
            if (word >= nbits) return;
            const size_t i = static_cast<size_t>(word >> 3);
            if (bytes.size() <= i) bytes.resize(i + 1, 0);
            bytes[i] = static_cast<uint8_t>(bytes[i] | (1u << (word & 7)));
            any = true;
        }
        // 标记一个「按 var 值解释」的字（meta 字），payload 紧随其后。
        void setValue(uint64_t word) {
            if (word >= nbits) return;
            const size_t i = static_cast<size_t>(word >> 3);
            if (valueBytes.size() <= i) valueBytes.resize(i + 1, 0);
            valueBytes[i] = static_cast<uint8_t>(valueBytes[i] | (1u << (word & 7)));
            anyValue = true;
        }
    };

    // 语言类型 t 在该字节偏移处是否放着一个需要追踪的引用。
    // string 是 {Data*, len}，只标记第一个字；类/数组是 8 字节指针。
    void markRefAt(const Type& t, uint64_t byteOffset, RefBitmap& out) {
        if (t.isVar()) {
            out.reserved = 1;
            const uint64_t word = byteOffset / 8;
            if (word + 2 > out.nbits) out.nbits = static_cast<uint32_t>(word + 2);
            // meta 字标记为 var 值：payload 是否引用由运行时读 meta 判定。
            out.setValue(word);
            return;
        }
        if (t.isClass() || t.isArray() || t.isNull() || t.isString() || t.isFunction()) out.set(byteOffset / 8);
    }

    // 位图字节的 [N x i8] 常量全局。没有引用时返回 nullptr（运行时按空扫描处理）。
    // reserved 最低位为 1 时输出「主位图 + 条件引用位图」两张，长度翻倍：
    // 运行时按 bits + ceil(nbits/8) 定位第二张，空指针会让它读到非法地址。
    lir::GlobalVariable* bitsGlobal(const RefBitmap& bm, const std::string& name) {
        const bool withValues = (bm.reserved & 1u) != 0;
        if (!bm.any && !withValues) return nullptr;
        const size_t n = (static_cast<size_t>(bm.nbits) + 7) / 8;
        const size_t total = withValues ? n * 2 : n;
        std::vector<uint8_t> bytes(total, 0);
        for (size_t i = 0; i < bm.bytes.size() && i < n; ++i) bytes[i] = bm.bytes[i];
        for (size_t i = 0; i < bm.valueBytes.size() && i < n; ++i) bytes[n + i] = bm.valueBytes[i];
        lir::Type* arrTy = ctx_.arrayTy(i8Ty(), total);
        std::vector<lir::Constant*> init;
        init.reserve(total);
        for (uint8_t b : bytes) init.push_back(ci(i8Ty(), b));
        auto* g = mod_->addGlobal(arrTy, name, true);
        g->setInitializer(ctx_.getAggregate(arrTy, init));
        g->setAlign(1);
        return g;
    }

    // 独立的 CmTypeDesc 全局，供 cm_alloc_array 的元素描述使用。
    lir::GlobalVariable* typeDescGlobal(const RefBitmap& bm, const std::string& name) {
        lir::GlobalVariable* bits = bitsGlobal(bm, name + ".bits");
        lir::Type* ty = typeDescTy();
        std::vector<lir::Constant*> fields;
        fields.push_back(ci(i32Ty(), (bm.any || bm.reserved) ? bm.nbits : 0u));
        fields.push_back(ci(i32Ty(), bm.reserved));
        fields.push_back(bits ? static_cast<lir::Constant*>(bits) : ctx_.getNull(ptr0()));
        auto* g = mod_->addGlobal(ty, name, true);
        g->setInitializer(ctx_.getAggregate(ty, fields));
        g->setAlign(8);
        return g;
    }

    // 指向类描述里内嵌 CmTypeDesc 的指针（cm_alloc 的第二个实参）。
    lir::Value* layoutPtr(lir::GlobalVariable* info) {
        return gep(info, classInfoTy(), {ci(i32Ty(), 0), ci(i32Ty(), 0)});
    }

    // 类描述全局。基类链、id、名字都在这里，向下转型与 is 直接比指针。
    lir::GlobalVariable* classInfoOf(ObjectDeclaration* cls) {
        auto it = classInfos_.find(cls);
        if (it != classInfos_.end()) return it->second;
        const ClassLayout& L = layoutOf(cls);
        const std::string name = "cm$cls$" + mangleIdent(cls->name().spell().str());
        auto* g = mod_->addGlobal(classInfoTy(), name, true);
        g->setAlign(8);
        classInfos_[cls] = g;   // 先登记：基类链与后续查询都走这张表

        RefBitmap bm;
        bm.nbits = static_cast<uint32_t>((layout_.allocSizeBytes(L.type) + 7) / 8);
        for (size_t i = 0; i < L.fields.size(); ++i) {
            const uint64_t off = layout_.fieldOffsetBytes(
                L.type, kHeaderWords + static_cast<unsigned>(i));
            markRefAt(L.fields[i]->semType(), off, bm);
        }
        lir::GlobalVariable* bits = bitsGlobal(bm, name + ".bits");
        lir::Constant* basePtr = ctx_.getNull(ptr0());
        if (ObjectDeclaration* base = baseOfClass(cls)) basePtr = classInfoOf(base);

        std::vector<lir::Constant*> desc;
        desc.push_back(ci(i32Ty(), (bm.any || bm.reserved) ? bm.nbits : 0u));
        desc.push_back(ci(i32Ty(), bm.reserved));
        desc.push_back(bits ? static_cast<lir::Constant*>(bits) : ctx_.getNull(ptr0()));

        std::vector<lir::Constant*> init;
        init.push_back(ctx_.getAggregate(typeDescTy(), desc));
        init.push_back(basePtr);
        init.push_back(ci(i32Ty(), nextClassId_++));
        init.push_back(ci(i32Ty(), 0));
        init.push_back(stringConst(cls->name().spell().str()));
        g->setInitializer(ctx_.getAggregate(classInfoTy(), init));
        return g;
    }

    // 类描述指针作为操作数（word 0 的初值）。
    lir::Value* classInfoValue(ObjectDeclaration* cls) { return classInfoOf(cls); }

    // 数组对象 {data, length, capacity, identity} 的位图：只标记 word 0。
    lir::GlobalVariable* arrayObjDesc() {
        if (arrayObjDesc_) return arrayObjDesc_;
        RefBitmap bm;
        bm.nbits = 4;
        bm.set(0);
        arrayObjDesc_ = typeDescGlobal(bm, "cm$arr$desc");
        return arrayObjDesc_;
    }

    // 数组元素的引用描述；元素不含引用时返回空指针（运行时不扫描）。
    lir::Value* elemDesc(const Type& elem) {
        if (elem.isVar()) {
            const std::string key = "var:" + elem.toString();
            auto it = elemDescs_.find(key);
            if (it != elemDescs_.end()) return it->second;
            RefBitmap bm;
            bm.nbits = 2;
            bm.reserved = 1;
            bm.setValue(0);   // 元素自身就是 16 字节 var：word 0 是 meta

            lir::GlobalVariable* g = typeDescGlobal(bm, "cm$elem$" + std::to_string(++elemDescCount_));
            elemDescs_[key] = g;
            return g;
        }
        if (!(elem.isClass() || elem.isArray() || elem.isString() || elem.isNull()))
            return nullPtr(ptr0());
        const std::string key = elem.toString();
        auto it = elemDescs_.find(key);
        if (it != elemDescs_.end()) return it->second;
        RefBitmap bm;
        bm.nbits = (elementSize(elem) + 7) / 8;
        bm.set(0);
        lir::GlobalVariable* g = typeDescGlobal(bm, "cm$elem$" + std::to_string(++elemDescCount_));
        elemDescs_[key] = g;
        return g;
    }

    // 字段是否需要在运行时初始化：写了初始化器，或者是带声明长度的数组。
    // 后者即使没有初始化器也要分配数组对象，否则字段一直是空引用，
    // `hd.items[] = 1` 这种追加会在第一次解引用时抛 null reference。
    static bool needsFieldInit(VarDeclarator* f) {
        if (!f) return false;
        if (f->initExpr) return true;
        return f->semType().isArray() && !f->dims().empty();
    }

    // 本类自己声明的、需要在运行时初始化的实例字段，按声明顺序。
    std::vector<VarDeclarator*> ownFieldInits(ObjectDeclaration* cls) {
        std::vector<VarDeclarator*> out;
        if (!cls) return out;
        for (Node* member : cls->body) {
            auto* v = as<VarDeclarator>(member);
            if (!v || v->isStatic || !needsFieldInit(v)) continue;
            out.push_back(v);
        }
        return out;
    }

    // 字段初值：数组字段按声明长度分配（与局部变量的规则一致），
    // 其余按初始化表达式求值后转换到字段类型。
    lir::Value* fieldInitValue(VarDeclarator* f) {
        const Type& t = f->semType();
        if (auto* lit = as<ArrayLiteralExpr>(f->initExpr))
            return makeArray(t, f->dims(), 0, lit);
        if (!f->initExpr) return makeArray(t, f->dims(), 0, static_cast<ArrayLiteralExpr*>(nullptr));
        return convert(lowerExpr(f->initExpr), f->initExpr->semType(), t);
    }

    // 本类或任一祖先是否需要生成初始化函数。
    //
    // 不只看字段初始化器：本类没有字段、但需要调用基类的无参构造
    // （`class Child : Base {}` 且 Base 有 `Base()`）时同样要生成，
    // 否则基类构造永远不会执行。
    bool classNeedsInit(ObjectDeclaration* cls) {
        std::unordered_set<ObjectDeclaration*> seen;
        for (ObjectDeclaration* c = cls; c && seen.insert(c).second; c = baseOfClass(c)) {
            if (c->implicitBaseCtor) return true;
            if (!ownFieldInits(c).empty()) return true;
        }
        return false;
    }

    // 类初始化函数的符号。'%' 会被 mangleIdent 转义，任何用户标识符都
    // 造不出这个形式（mangleIdent 只透传 [A-Za-z0-9._$]），所以不会撞名。
    std::string classInitSymbol(ObjectDeclaration* cls) {
        return std::string(sym::kPrefix) + "%init$" + mangleIdent(cls->name().spell().str());
    }

    // 生成 `cm$%init$<类>`：先跑基类那一环，再按声明顺序写本类带初始化器的字段。
    //
    // 顺序依据 document/impl/native-backend.md：
    //   基类构造（或基类的字段初始化）→ 本类字段初始化 → 构造函数体。
    void buildClassInit(ObjectDeclaration* cls) {
        if (!cls || !classNeedsInit(cls)) return;
        if (classInits_.count(cls)) return;
        classInits_[cls] = nullptr;      // 占位，防循环继承导致的递归

        lir::Function* f = mod_->addFunction(ctx_.fnTy(voidTy(), {ptr1()}),
                                             classInitSymbol(cls), false);
        setFunctionDebugLoc(f, cls->name());
        lir::Argument* self = f->addArgument(ptr1());
        self->setName("this");

        // 保存外层状态：字段初始化器可能出现在任何函数里（new 在函数体内）。
        // 局部变量表、形参表、循环栈、panic 块表都必须一起保存和恢复 ——
        // 只清不恢复会把调用方的局部变量槽丢掉，后续读写会落到一个
        // 从未写过的 alloca 上（表现为读空引用）。
        lir::Function* savedFn = curFn_;
        FunctionDeclaration* savedDecl = curDecl_;
        ObjectDeclaration* savedClass = curClass_;
        Type savedRet = curRet_;
        lir::Value* savedThisSlot = thisSlot_;
        lir::BasicBlock* savedEntry = entry_;
        lir::BasicBlock* savedCur = cur_;
        int savedBlocks = blockCounter_;
        auto savedParams = params_;
        auto savedLocals = locals_;
        auto savedStackArrays = stackArrays_;
        auto savedCachedFixed = cachedFixedArrays_;
        auto savedLoops = loops_;
        auto savedPanic = panicBlocks_;
        auto savedNullChecked = nullCheckedSlots_;
        auto savedAllocas = pendingAllocas_;
        auto savedStackRoots = stackRootSlots_;
        // 作用域与异常状态也必须成对保存/恢复。字段初始化器是用「内联建另一个
        // 函数」实现的，清空而不恢复会让调用方的 scopes_ 变成空表，外层再
        // 取 scopes_.back() 就是越界（表现为堆损坏式的 abort）。
        auto savedScopes = scopes_;
        auto savedTryDispatch = tryDispatch_;
        auto savedCatchHeld = catchHeld_;
        lir::BasicBlock* savedUnwind = unwindBlock_;
        const bool savedHasDefers = hasDefers_;
        const bool savedBuildingCleanup = buildingCleanup_;
        lir::Value* savedRetSlot = retSlot_;
        lir::Type* savedRetSlotTy = retSlotTy_;
        const uint64_t savedFrameBytes = frameBytes_;
        Inst* savedEnterCall = enterCall_;
        const bool savedFromNullCheck = startFromNullCheck_;
        const bool savedDirtyArmed = stackDirtyArmed_;
        lir::Value* savedPollAddr = pollAddrSlot_;
        lir::Value* savedPollSeen = pollSeenSlot_;

        pendingAllocas_.clear();
        stackRootSlots_.clear();
        curFn_ = f;
        curDecl_ = nullptr;
        curClass_ = cls;
        curRet_ = Type::voidType();
        params_.clear();
        locals_.clear();
        stackArrays_.clear();
        cachedFixedArrays_.clear();
        cachedGrowableArrays_.clear();
        loops_.clear();
        panicBlocks_.clear();
        // 这些都是「每函数」状态：跨函数残留会让新函数引用上一个函数
        // 入口块里的 alloca（操作数不属于本函数），或带着别人的 defer 栈。
        scopes_.clear();
        hasDefers_ = false;
        insidePanic_ = false;
        tryDispatch_.clear();
        catchHeld_.clear();
        unwindBlock_ = nullptr;
        buildingCleanup_ = false;
        retSlot_ = nullptr;
        retSlotTy_ = nullptr;
        nullCheckedSlots_.clear();
        startFromNullCheck_ = false;
        blockCounter_ = 0;
        thisSlot_ = nullptr;
        entry_ = f->addBlock("bb");
        cur_ = entry_;
        resetFrameAccounting();
        emitFunctionEnter();
        thisSlot_ = entryAlloca(ptr1());
        storeValue(self, thisSlot_);

        // 基类那一环：本类没有构造函数时，语义分析已经挑好基类的无参构造；
        // 否则走基类的初始化函数（它自己会继续往上处理）。
        if (cls->implicitBaseCtor) {
            auto bit = fnMap_.find(cls->implicitBaseCtor);
            if (bit == fnMap_.end())
                throw errorAt(cls->name(), "基类构造函数未被登记: " + cls->name().spell());
            emit(lir::Opcode::Call, voidTy(),
                 {bit->second, loadValue(ptr1(), thisSlot_)});
            noteGcBoundary();
            emitExcCheck();
        } else if (ObjectDeclaration* base = baseOfClass(cls)) {
            emitClassInitCall(base, loadValue(ptr1(), thisSlot_));
        }

        // 本类字段初始化：始终在类作用域里解析，不被构造参数遮蔽。
        lir::Value* obj = loadValue(ptr1(), thisSlot_);
        for (VarDeclarator* field : ownFieldInits(cls)) {
            storeField(fieldPtr(obj, cls, field), fieldInitValue(field), field->semType());
        }
        terminateRest();
        flushAllocas();
        finalizeFunctionEnter();

        classInits_[cls] = f;

        curFn_ = savedFn;
        curDecl_ = savedDecl;
        curClass_ = savedClass;
        curRet_ = savedRet;
        thisSlot_ = savedThisSlot;
        entry_ = savedEntry;
        cur_ = savedCur;
        blockCounter_ = savedBlocks;
        params_ = std::move(savedParams);
        locals_ = std::move(savedLocals);
        stackArrays_ = std::move(savedStackArrays);
        cachedFixedArrays_ = std::move(savedCachedFixed);
        loops_ = std::move(savedLoops);
        panicBlocks_ = std::move(savedPanic);
        nullCheckedSlots_ = std::move(savedNullChecked);
        pendingAllocas_ = std::move(savedAllocas);
        stackRootSlots_ = std::move(savedStackRoots);
        scopes_ = std::move(savedScopes);
        tryDispatch_ = std::move(savedTryDispatch);
        catchHeld_ = std::move(savedCatchHeld);
        unwindBlock_ = savedUnwind;
        hasDefers_ = savedHasDefers;
        buildingCleanup_ = savedBuildingCleanup;
        retSlot_ = savedRetSlot;
        retSlotTy_ = savedRetSlotTy;
        frameBytes_ = savedFrameBytes;
        enterCall_ = savedEnterCall;
        startFromNullCheck_ = savedFromNullCheck;
        stackDirtyArmed_ = savedDirtyArmed;
        pollAddrSlot_ = savedPollAddr;
        pollSeenSlot_ = savedPollSeen;
    }

    // 在 `obj` 上执行完整的字段初始化（基类链 + 本类字段）。
    //
    // 必须走函数调用而不是就地内联：字段初始化器里的裸字段名（`int b = a + 10`）
    // 要解析成 `this->a`，只有初始化函数自己才有正确的 this 槽。
    void emitClassInitCall(ObjectDeclaration* cls, lir::Value* obj) {
        if (!cls || !classNeedsInit(cls)) return;
        buildClassInit(cls);
        auto it = classInits_.find(cls);
        if (it == classInits_.end() || !it->second)
            throw errorAt(cls->name(), "类初始化函数未被登记: " + cls->name().spell());
        emit(lir::Opcode::Call, voidTy(), {it->second, obj});
        noteGcBoundary();
        // 字段初始化器可能抛异常（例如 `int v = fail();`），必须检查待处理槽，
        // 否则 new 的调用方会继续执行并把构造失败当成成功。
        emitExcCheck();
    }

    // 按需取得（或创建）被调函数的 IR 声明。
    // 标准库在第一遍被跳过，这里第一次真正调用时再登记定义；未用到的不出现。
    lir::Function* calleeOf(FunctionDeclaration* d, Loc at) {
        auto it = fnMap_.find(d);
        if (it != fnMap_.end()) {
            auto missing = bodylessDecls_.find(d);
            if (missing != bodylessDecls_.end()) {
                throw errorAt(at, "被调函数 " + d->name().spell() + " 无法生成代码: " +
                                   unsupportedReason(missing->second));
            }
            return it->second;
        }
        if (!typeOk(d->resultType())) throw errorAt(at, "被调函数返回类型暂不支持");
        for (size_t i = 0; i < d->nparams; ++i)
            if (!typeOk(d->paramType(i))) throw errorAt(at, "被调函数参数类型暂不支持");
        // 内建/内部函数没有可降级的语言体，只留声明（调用点走 intrinsic 或外部符号）。
        if (d->isBuiltin || d->intrinsic) return predeclare(d, false);
        const Node* bad = firstUnsupported(d);
        if (bad) {
            bodylessDecls_[d] = bad;
            throw errorAt(at, "被调函数 " + d->name().spell() + " 无法生成代码: " +
                               unsupportedReason(bad));
        }
        return predeclare(d, true);
    }

    lir::Function* predeclare(FunctionDeclaration* d, bool define) {
        lir::Function* f = mod_->addFunction(fnTypeOfDecl(d), symbolOf(d), !define);
        fnMap_[d] = f;
        if (define) setFunctionDebugLoc(f, d->loc());
        std::vector<lir::Argument*> args;
        if (d->isLambda) {
            lir::Argument* clo = f->addArgument(ptr1());
            clo->setName("closure");
            args.push_back(clo);
        }
        if (needsThis(d)) {
            lir::Argument* self = f->addArgument(ptr1());
            self->setName("this");
            thisArg_[d] = self;
        }
        for (size_t i = 0; i < d->nparams; ++i) {
            lir::Type* pt = d->paramType(i).isVar() ? ptr2() : lirType(d->paramType(i));
            args.push_back(f->addArgument(pt));
        }
        fnArgs_[d] = args;
        if (define) definitions_.push_back(d);
        return f;
    }

    void lowerFunctionBody(FunctionDeclaration* d) {
        lir::Function* f = fnMap_[d];
        f->setDeclaration(false);
        curFn_ = f;
        // 函数级兜底位置：合成指令（入口 alloca、panic 块、包装函数里的调用）
        // 没有自己的源码节点，统一落到函数起始行。LLVM 要求带调试信息的函数里
        // 每个可内联调用都有 !dbg，否则整份调试信息会被忽略。
        curFnDbgFile_ = f->debugFile();
        curFnDbgLine_ = f->debugLine();
        locCacheValid_ = false;
        curDecl_ = d;
        curClass_ = d->owner ? d->owner : nullptr;
        curRet_ = d->resultType();
        params_.clear();
        locals_.clear();
        captureLocal_.clear();
        captureParam_.clear();
        capturedThis_ = nullptr;
        closureSlot_ = nullptr;
        stackArrays_.clear();
        cachedFixedArrays_.clear();
        cachedGrowableArrays_.clear();
        loops_.clear();
        panicBlocks_.clear();
        // 这些都是「每函数」状态：跨函数残留会让新函数引用上一个函数
        // 入口块里的 alloca（操作数不属于本函数），或带着别人的 defer 栈。
        scopes_.clear();
        hasDefers_ = false;
        insidePanic_ = false;
        tryDispatch_.clear();
        catchHeld_.clear();
        unwindBlock_ = nullptr;
        buildingCleanup_ = false;
        retSlot_ = nullptr;
        retSlotTy_ = nullptr;
        nullCheckedSlots_.clear();
        pendingAllocas_.clear();
        startFromNullCheck_ = false;
        blockCounter_ = 0;
        // 入口块直接当函数体块：不再另建一个只含 br 的转发块。
        // alloca 先收集，函数体降级完成后一次性插到入口块开头（LLVM 惯例）。
        entry_ = f->addBlock("bb");
        cur_ = entry_;
        resetFrameAccounting();
        // this / 形参必须在 cm_function_enter 之前落入帧根槽：enter 会交帧并可能
        // 推进 GC，此时引用若只活在参数寄存器/callee-saved 里会被误回收。
        auto thisIt = thisArg_.find(d);
        thisSlot_ = nullptr;
        if (thisIt != thisArg_.end()) {
            thisSlot_ = entryAlloca(ptr1());
                storeValue(thisIt->second, thisSlot_);
        }
        const std::vector<lir::Argument*>& args = fnArgs_[d];
        size_t argBase = 0;
        if (d->isLambda) {
            closureSlot_ = entryAlloca(ptr1());
            storeValue(args[0], closureSlot_);
            argBase = 1;
            bindLambdaCaptures(d);
        }
        for (size_t i = 0; i < d->nparams; ++i) {
            lir::Argument* a = args[i + argBase];
            const Type& pt = d->paramType(i);
            if (pt.isVar()) {
                // var 形参是指向调用者槽的指针，不能改成副本，否则写回失效。
                params_.push_back(a);
            } else {
                lir::Value* slot = entryAlloca(a->type());
                storeValue(a, slot);
                params_.push_back(slot);
            }
        }
        promoteCapturedParams(d);
        // 入口协作点：栈检查 / GC 交帧 / 让出。引用形参已在根槽。
        emitFunctionEnter();
        // 基类构造要在本函数的形参都就位之后调用：它的实参可以引用这些形参。
        if (d->isConstructor && d->hasBaseInit() && d->baseCtor) {
            auto bit = fnMap_.find(d->baseCtor);
            if (bit == fnMap_.end())
                throw errorAt(d->baseInitType(), "基类构造函数未被登记");
            std::vector<lir::Value*> ops;
            ops.push_back(bit->second);
            ops.push_back(loadValue(ptr1(), thisSlot_));
            auto bound = lowerBoundArgs(d->nbase, d->baseInitArgs().p, d->baseArgNames(),
                                        d->baseCtor, 0, false, false);
            for (lir::Value* v : bound) ops.push_back(v);
            emit(lir::Opcode::Call, voidTy(), ops);
            noteGcBoundary();
            emitExcCheck();
        }
        // 构造函数体之前：先补基类那一环（显式基类构造已经做过了），
        // 再按声明顺序写本类带初始化器的字段。顺序见 document/impl/native-backend.md。
        if (d->isConstructor && d->owner) {
            const bool baseHandled = d->hasBaseInit() && d->baseCtor;
            if (!baseHandled) {
                if (ObjectDeclaration* base = baseOfClass(d->owner))
                    emitClassInitCall(base, loadValue(ptr1(), thisSlot_));
            }
            lir::Value* self = loadValue(ptr1(), thisSlot_);
            for (VarDeclarator* field : ownFieldInits(d->owner)) {
                storeField(fieldPtr(self, d->owner, field), fieldInitValue(field),
                           field->semType());
            }
        }
        // 全局定长数组在启动后地址不变；函数入口缓存 data，热环与 C 全局数组一样直接寻址。
        cacheFixedGlobalsInFunction();
        // 函数体顶层也是作用域：顶层 defer 在函数退出时执行。
        scopes_.push_back(ScopeRec{});
        for (Node* s : d->body) lowerStmt(s);
        if (!scopes_.empty() && !scopes_.back().defers.empty() && !currentTerminated())
            emitDefersDownTo(scopes_.size() - 1);
        scopes_.pop_back();
        terminateRest();
        flushAllocas();
        finalizeFunctionEnter();
    }

    // ------------------------------------------------------------------
    // 变量与左值
    // ------------------------------------------------------------------
    uint64_t cellBytes(const Type& t) {
        uint64_t n = layout_.allocSizeBytes(lirType(t));
        return n < 8 ? 8 : n;
    }

    lir::GlobalVariable* cellDesc(const Type& t) {
        const std::string key = t.toString();
        auto it = cellDescs_.find(key);
        if (it != cellDescs_.end()) return it->second;
        RefBitmap bm;
        const uint64_t bytes = cellBytes(t);
        bm.nbits = static_cast<uint32_t>((bytes + 7) / 8);
        markRefAt(t, 0, bm);
        lir::GlobalVariable* g = typeDescGlobal(bm, "cm$cell$" + mangleIdent(key) + "$" +
                                                       std::to_string(cellDescs_.size()));
        cellDescs_[key] = g;
        return g;
    }

    lir::Value* allocCell(const Type& t) {
        lir::GlobalVariable* desc = cellDesc(t);
        return pinHeapRef(callRuntime(allocFn(), {ci(i64Ty(), cellBytes(t)), desc}));
    }

    lir::Value* cellOfCapture(const Capture& cap) {
        if (cap.kind == Capture::Local) {
            if (lir::Value* cell = ensureLocal(cap.decl)) return cell;
        }
        if (cap.kind == Capture::Param) {
            if (cap.fn == curDecl_) {
                if (cap.paramIndex >= 0 && static_cast<size_t>(cap.paramIndex) < params_.size()) {
                    if (curDecl_->params[cap.paramIndex].captured)
                        return loadCell(params_[static_cast<size_t>(cap.paramIndex)]);
                    return params_[static_cast<size_t>(cap.paramIndex)];
                }
            }
            auto fit = captureParam_.find(cap.fn);
            if (fit != captureParam_.end()) {
                auto it = fit->second.find(cap.paramIndex);
                if (it != fit->second.end()) return loadCell(it->second);
            }
        }
        throw Error("", 0, 0, "内部错误: 无法解析闭包捕获");
    }

    void bindLambdaCaptures(FunctionDeclaration* d) {
        lir::Value* clo = loadValue(ptr1(), closureSlot_);
        lir::Type* ty = closureTy(d);
        unsigned field = 1;
        if (d->capturesThis) {
            thisSlot_ = entryAlloca(ptr1());
            storeValue(loadValue(ptr1(), gep(clo, ty, {ci(i32Ty(), 0), ci(i32Ty(), field++)})), thisSlot_);
        }
        for (uint16_t i = 0; i < d->ncaptures; ++i) {
            const Capture& cap = d->captures[i];
            if (cap.kind == Capture::This) continue;
            lir::Value* cell = loadValue(ptr1(), gep(clo, ty, {ci(i32Ty(), 0), ci(i32Ty(), field++)}));
            lir::Value* slot = entryAlloca(ptr1());
            storeValue(cell, slot);
            if (cap.kind == Capture::Local) captureLocal_[cap.decl] = slot;
            else captureParam_[cap.fn][cap.paramIndex] = slot;
        }
    }

    lir::Value* loadCell(lir::Value* slot) {
        return loadValue(ptr1(), slot);
    }

    lir::Type* closureTy(FunctionDeclaration* d) {
        std::vector<lir::Type*> fields;
        fields.push_back(ptr0());
        if (d->capturesThis) fields.push_back(ptr1());
        for (uint16_t i = 0; i < d->ncaptures; ++i) {
            if (d->captures[i].kind != Capture::This) fields.push_back(ptr1());
        }
        return ctx_.structTy(fields);
    }

    lir::Value* lowerLambda(LambdaExpr* x) {
        FunctionDeclaration* d = x->fn;
        if (!d) throw errorAt(x, "无效的 lambda");
        lir::Function* fn = calleeOf(d, x->loc());
        lir::Type* ty = closureTy(d);
        const uint64_t bytes = layout_.allocSizeBytes(ty);
        RefBitmap bm;
        bm.nbits = static_cast<uint32_t>((bytes + 7) / 8);
        unsigned field = 1;
        if (d->capturesThis) {
            markRefAt(Type::object("Object"), layout_.fieldOffsetBytes(ty, field), bm);
            field++;
        }
        for (uint16_t i = 0; i < d->ncaptures; ++i) {
            if (d->captures[i].kind == Capture::This) continue;
            markRefAt(Type::object("Object"), layout_.fieldOffsetBytes(ty, field), bm);
            field++;
        }
        lir::GlobalVariable* desc = typeDescGlobal(
            bm, "cm$clo$" + std::to_string(++lambdaSerial_));
        lir::Value* clo = pinHeapRef(callRuntime(allocFn(), {ci(i64Ty(), bytes), desc}));
        storeValue(ctx_.getZero(ty), clo);
        storeValue(asPtr0(fn), gep(clo, ty, {ci(i32Ty(), 0), ci(i32Ty(), 0)}));
        field = 1;
        if (d->capturesThis) {
            storeValueTyped(gep(clo, ty, {ci(i32Ty(), 0), ci(i32Ty(), field++)}),
                            currentThis(x), Type::object("Object"));
        }
        for (uint16_t i = 0; i < d->ncaptures; ++i) {
            const Capture& cap = d->captures[i];
            if (cap.kind == Capture::This) continue;
            lir::Value* cell = cellOfCapture(cap);
            storeValueTyped(gep(clo, ty, {ci(i32Ty(), 0), ci(i32Ty(), field++)}),
                            cell, Type::object("Object"));
        }
        return clo;
    }

    lir::Value* lowerIndirectCall(CallExpr* c) {
        lir::Value* clo = lowerExpr(c->callee);
        if (!clo) throw errorAt(c, "无法调用空的函数值");
        lir::BasicBlock* ok = addBlock("fnok");
        lir::Value* isNull = icmp(lir::IPred::EQ, clo, nullPtr(ptr1()));
        condBrTo(isNull, panicBlock(CM_ERR_NULL_REF), ok);
        start(ok);
        const Type& ft = c->callee->semType();
        lir::Value* fn = loadValue(ptr0(), gep(clo, closureCallTy(), {ci(i32Ty(), 0), ci(i32Ty(), 0)}));
        std::vector<lir::Value*> ops;
        ops.push_back(fn);
        ops.push_back(clo);
        std::vector<Type> pts = ft.fnParams();
        for (uint32_t i = 0; i < c->argc; ++i) {
            ExprNode* a = c->arguments()[i];
            const Type& pt = pts[i];
            if (pt.isVar()) ops.push_back(varArgumentAddress(a));
            else ops.push_back(pinIfHeapRef(convert(lowerExpr(a), a->semType(), pt), pt));
        }
        lir::Type* ret = ft.fnReturn().isVoid() ? voidTy() : lirType(ft.fnReturn());
        lir::Value* call = emit(lir::Opcode::Call, ret, ops);
        noteGcBoundary();
        refreshAllGrowableCaches();
        {
            LocScope callLoc(*this, callLocOf(c));
            emitExcCheck();
        }
        return pinIfHeapRef(call, ft.fnReturn());
    }

    lir::Type* closureCallTy() {
        return ctx_.structTy({ptr0()});
    }

    void promoteCapturedParams(FunctionDeclaration* d) {
        for (size_t i = 0; i < d->nparams; ++i) {
            if (!d->params[i].captured) continue;
            const Type& pt = d->paramType(i);
            lir::Value* cell = allocCell(pt);
            lir::Value* cur = pt.isVar() ? loadValue(ctx_.varTy(), params_[i])
                                         : loadValue(lirType(pt), params_[i]);
            storeValueTyped(cell, cur, pt);
            lir::Value* root = entryAlloca(ptr1());
            storeValue(cell, root);
            params_[i] = root;
        }
    }

    void collectLambdas(const Node* n, std::vector<FunctionDeclaration*>& out) {
        if (!n) return;
        if (auto* lam = as<LambdaExpr>(const_cast<Node*>(n))) {
            out.push_back(lam->fn);
            collectLambdas(lam->fn, out);
            return;
        }
        switch (n->tag) {
            case NodeKind::BinaryExpr: {
                auto* b = static_cast<const BinaryExpr*>(n);
                collectLambdas(b->left, out);
                collectLambdas(b->right, out);
                return;
            }
            case NodeKind::UnaryExpr:
                collectLambdas(static_cast<const UnaryExpr*>(n)->operand, out);
                return;
            case NodeKind::PostfixExpr:
                collectLambdas(static_cast<const PostfixExpr*>(n)->left, out);
                return;
            case NodeKind::CallExpr: {
                auto* c = static_cast<const CallExpr*>(n);
                collectLambdas(c->callee, out);
                for (ExprNode* a : c->arguments()) collectLambdas(a, out);
                return;
            }
            case NodeKind::ArrayAccessExpr: {
                auto* a = static_cast<const ArrayAccessExpr*>(n);
                collectLambdas(a->array, out);
                collectLambdas(a->index, out);
                return;
            }
            case NodeKind::MemberAccessExpr:
                collectLambdas(static_cast<const MemberAccessExpr*>(n)->object, out);
                return;
            case NodeKind::TernaryExpr: {
                auto* t = static_cast<const TernaryExpr*>(n);
                collectLambdas(t->condition, out);
                collectLambdas(t->thenExpr, out);
                collectLambdas(t->elseExpr, out);
                return;
            }
            case NodeKind::VarDeclarator:
                collectLambdas(static_cast<const VarDeclarator*>(n)->initExpr, out);
                return;
            case NodeKind::ReturnStatement:
                collectLambdas(static_cast<const ReturnStatement*>(n)->value, out);
                return;
            case NodeKind::BlockStatement:
                for (Node* s : static_cast<const BlockStatement*>(n)->body) collectLambdas(s, out);
                return;
            case NodeKind::FunctionDeclaration:
                for (Node* s : static_cast<const FunctionDeclaration*>(n)->body) collectLambdas(s, out);
                return;
            case NodeKind::IfStatement: {
                auto* s = static_cast<const IfStatement*>(n);
                collectLambdas(s->condition, out);
                collectLambdas(s->thenBranch, out);
                collectLambdas(s->elseBranch, out);
                return;
            }
            case NodeKind::WhileStatement: {
                auto* s = static_cast<const WhileStatement*>(n);
                collectLambdas(s->condition, out);
                collectLambdas(s->body, out);
                return;
            }
            case NodeKind::DoWhileStatement: {
                auto* s = static_cast<const DoWhileStatement*>(n);
                collectLambdas(s->body, out);
                collectLambdas(s->condition, out);
                return;
            }
            case NodeKind::ForStatement: {
                auto* s = static_cast<const ForStatement*>(n);
                for (ExprNode* e : s->inits()) collectLambdas(e, out);
                collectLambdas(s->condition, out);
                for (ExprNode* e : s->updates()) collectLambdas(e, out);
                collectLambdas(s->body, out);
                return;
            }
            case NodeKind::GoStatement:
                collectLambdas(static_cast<const GoStatement*>(n)->call, out);
                return;
            case NodeKind::AtomicStatement: {
                auto* s = static_cast<const AtomicStatement*>(n);
                for (ExprNode* t : s->targets) collectLambdas(t, out);
                collectLambdas(s->body, out);
                return;
            }
            case NodeKind::RangeForStatement: {
                auto* s = static_cast<const RangeForStatement*>(n);
                collectLambdas(s->rangeExpr, out);
                collectLambdas(s->rangeHi, out);
                collectLambdas(s->body, out);
                return;
            }
            case NodeKind::SwitchStatement: {
                auto* s = static_cast<const SwitchStatement*>(n);
                collectLambdas(s->value, out);
                for (const SwitchCase& c : s->cases) collectLambdas(c.body, out);
                return;
            }
            case NodeKind::TryStatement: {
                auto* s = static_cast<const TryStatement*>(n);
                collectLambdas(s->body, out);
                for (const auto& c : s->catches) collectLambdas(c.body, out);
                return;
            }
            case NodeKind::DeferStatement:
                collectLambdas(static_cast<const DeferStatement*>(n)->body, out);
                return;
            case NodeKind::ThrowStatement:
                collectLambdas(static_cast<const ThrowStatement*>(n)->value, out);
                return;
            case NodeKind::ArrayLiteralExpr: {
                auto* a = static_cast<const ArrayLiteralExpr*>(n);
                for (ExprNode* e : a->elements()) collectLambdas(e, out);
                return;
            }
            case NodeKind::NewExpr: {
                auto* x = static_cast<const NewExpr*>(n);
                for (ExprNode* a : x->arguments()) collectLambdas(a, out);
                return;
            }
            case NodeKind::TypeCastExpr:
                collectLambdas(static_cast<const TypeCastExpr*>(n)->expr, out);
                return;
            case NodeKind::AwaitExpr:
                collectLambdas(static_cast<const AwaitExpr*>(n)->call, out);
                return;
            case NodeKind::AwaitGroupStatement: {
                auto* s = static_cast<const AwaitGroupStatement*>(n);
                collectLambdas(s->canceller, out);
                for (const AwaitEntry& e : s->entries) collectLambdas(e.call, out);
                return;
            }
            default:
                return;
        }
    }

    lir::Value* ensureLocal(VarDeclarator* d) {
        auto cap = captureLocal_.find(d);
        if (cap != captureLocal_.end()) return loadCell(cap->second);
        auto it = locals_.find(d);
        if (it != locals_.end()) return d->captured ? loadCell(it->second) : it->second;
        if (stackArrays_.count(d))
            throw errorAt(d->name(), "内部错误: 栈上定长数组不能作为堆引用槽使用");
        if (d->captured) {
            lir::Value* cell = allocCell(d->semType());
            storeValueTyped(cell, zeroVal(d->semType()), d->semType());
            lir::Value* root = entryAlloca(ptr1());
            storeValue(cell, root);
            locals_[d] = root;
            return cell;
        }
        lir::Value* slot = entryAlloca(lirType(d->semType()));
        locals_[d] = slot;
        return slot;
    }

    struct LV {
        enum Kind { Memory, ArrayElem, StackArrayElem, DynField } kind = Memory;
        lir::Value* addr = nullptr;   // Memory：值所在地址
        lir::Value* arr = nullptr;    // ArrayElem：数组对象（AS1）
        lir::Value* idx = nullptr;    // ArrayElem / StackArrayElem：i64 下标
        lir::Value* stackData = nullptr;    // StackArrayElem：元素缓冲
        lir::Value* stackLen = nullptr;     // StackArrayElem：length 槽
        int64_t stackCap = 0;               // StackArrayElem：编译期容量，0 表示看 stackLen
        lir::Value* dynObj = nullptr; // DynField：动态对象指针
        lir::Value* keyData = nullptr;
        lir::Value* keyLen = nullptr;
        Loc loc{};                    // ArrayElem / 共享槽：诊断位置
        bool indirectVar = false;     // Param：var形参直接指向调用者槽
        // 全局/字段槽在含 atomic 的程序里走 cm_shared_*；局部/形参仍是普通 load/store。
        bool shared = false;
        bool arrayFixed = false;      // ArrayElem：声明为定长的数组，按下标直接写
        lir::Value* cacheDataSlot = nullptr;  // 可增长数组缓存的 data 槽
        lir::Value* cacheLenSlot = nullptr;
        lir::Value* cacheCapSlot = nullptr;
        Type type;
    };

    // 定长局部数组进栈：容量编译期已知、标量元素、本函数可证不追加且不逃逸。
    // 与 C 局部数组一样按固定缓冲寻址。超过字节上限或长度要到运行期才知道时留在堆上。
    // 不确定时保持堆分配（document/impl/frame-layout.md）。
    // 帧超过 256 字节时，X86FrameLowering 在 sub rsp 之前调用 cm_stack_check，
    // 单栈硬顶仍是 kStackMax（4 MiB）。
    static constexpr int64_t kMaxStackArrayBytes = 65536;

    static bool isStackScalarElem(const Type& t) {
        if (t.isArray() || t.isClass() || t.isString() || t.isVar() || t.isNull())
            return false;
        return t.isInteger() || t.isFloat() || t.isBool() || t.isChar() || t.isWchar() ||
               t.isUnsigned();
    }

    bool declaredFixedScalarCapacity(VarDeclarator* d, int64_t& outCap) const {
        const Type t = d->semType();
        if (!t.isArray() || !isStackScalarElem(t.element())) return false;
        size_t initCount = 0;
        if (auto* lit = as<ArrayLiteralExpr>(d->initExpr))
            initCount = lit->elements().size();
        // 非字面量初值是共享堆数组引用，不能改成栈缓冲或缓存 data。
        if (d->initExpr && !as<ArrayLiteralExpr>(d->initExpr)) return false;
        ExprSpan dims = d->dims();
        // 只有写出长度的定长数组才能直接寻址；`T a[]` 仍按可增长数组分配。
        // 运行期长度不能进帧，但仍可在堆上缓存 data。
        if (dims.empty() || !dims[0]) return false;
        if (!as<LiteralExpr>(dims[0])) {
            outCap = 0;
            return true;
        }
        outCap = declaredCapacity(dims, 0, initCount);
        return outCap > 0;
    }

    bool fixedArrayCapacity(VarDeclarator* d, int64_t& outCap) const {
        if (!declaredFixedScalarCapacity(d, outCap)) return false;
        if (outCap <= 0) return false;
        return static_cast<uint64_t>(outCap) <=
               static_cast<uint64_t>(kMaxStackArrayBytes) / elementSize(d->semType().element());
    }

    enum class ArrayUse : uint8_t {
        Value, IndexBase, LenCap, ForeachRange, AppendBase, SliceBase, AssignWhole
    };

    bool arrayUseEscapes(VarDeclarator* target, const Node* n, ArrayUse ctx) const {
        if (!n) return false;
        switch (n->tag) {
            case NodeKind::VariableExpr: {
                auto* v = static_cast<const VariableExpr*>(n);
                if (v->binding() != VariableExpr::Binding::Local || v->decl != target)
                    return false;
                return ctx == ArrayUse::Value || ctx == ArrayUse::AppendBase ||
                       ctx == ArrayUse::SliceBase || ctx == ArrayUse::AssignWhole;
            }
            case NodeKind::BinaryExpr: {
                auto* b = static_cast<const BinaryExpr*>(n);
                const TokEnum op = b->opKind();
                const bool assign = op == TokEnum::ASSIGN || op == TokEnum::ADD_ASS ||
                                    op == TokEnum::MIN_ASS || op == TokEnum::MUL_ASS ||
                                    op == TokEnum::DIV_ASS || op == TokEnum::MOD_ASS ||
                                    op == TokEnum::AND_ASS || op == TokEnum::OR_ASS ||
                                    op == TokEnum::XOR_ASS || op == TokEnum::SHL_ASS ||
                                    op == TokEnum::SHR_ASS || op == TokEnum::TILDE_ASS;
                if (assign) {
                    if (as<VariableExpr>(b->left)) {
                        if (arrayUseEscapes(target, b->left, ArrayUse::AssignWhole)) return true;
                    } else if (as<ArrayAppendExpr>(b->left)) {
                        if (arrayUseEscapes(target, b->left, ArrayUse::AppendBase)) return true;
                    } else if (as<ArraySliceExpr>(b->left)) {
                        if (arrayUseEscapes(target, b->left, ArrayUse::SliceBase)) return true;
                    } else {
                        if (arrayUseEscapes(target, b->left, ArrayUse::Value)) return true;
                    }
                    return arrayUseEscapes(target, b->right, ArrayUse::Value);
                }
                if (arrayUseEscapes(target, b->left, ArrayUse::Value)) return true;
                return arrayUseEscapes(target, b->right, ArrayUse::Value);
            }
            case NodeKind::UnaryExpr:
                return arrayUseEscapes(target, static_cast<const UnaryExpr*>(n)->operand,
                                       ArrayUse::Value);
            case NodeKind::PostfixExpr:
                return arrayUseEscapes(target, static_cast<const PostfixExpr*>(n)->left,
                                       ArrayUse::Value);
            case NodeKind::CallExpr: {
                auto* c = static_cast<const CallExpr*>(n);
                if (arrayUseEscapes(target, c->callee, ArrayUse::Value)) return true;
                for (ExprNode* a : c->arguments())
                    if (arrayUseEscapes(target, a, ArrayUse::Value)) return true;
                return false;
            }
            case NodeKind::ArrayAccessExpr: {
                auto* a = static_cast<const ArrayAccessExpr*>(n);
                if (ctx == ArrayUse::Value) {
                    // 作为完整表达式时：基址是下标基，下标是值。
                    if (arrayUseEscapes(target, a->array, ArrayUse::IndexBase)) return true;
                    return arrayUseEscapes(target, a->index, ArrayUse::Value);
                }
                if (arrayUseEscapes(target, a->array, ArrayUse::IndexBase)) return true;
                return arrayUseEscapes(target, a->index, ArrayUse::Value);
            }
            case NodeKind::ArrayAppendExpr:
                return arrayUseEscapes(target, static_cast<const ArrayAppendExpr*>(n)->array,
                                       ArrayUse::AppendBase);
            case NodeKind::ArraySliceExpr: {
                auto* a = static_cast<const ArraySliceExpr*>(n);
                if (arrayUseEscapes(target, a->array, ArrayUse::SliceBase)) return true;
                if (arrayUseEscapes(target, a->lo, ArrayUse::Value)) return true;
                return arrayUseEscapes(target, a->hi, ArrayUse::Value);
            }
            case NodeKind::MemberAccessExpr: {
                auto* m = static_cast<const MemberAccessExpr*>(n);
                if (m->kind() == MemberAccessExpr::Kind::StaticField) return false;
                ArrayUse objCtx =
                    (m->kind() == MemberAccessExpr::Kind::ArrayLength ||
                     m->kind() == MemberAccessExpr::Kind::ArrayCapacity)
                        ? ArrayUse::LenCap
                        : ArrayUse::Value;
                return arrayUseEscapes(target, m->object, objCtx);
            }
            case NodeKind::TernaryExpr: {
                auto* t = static_cast<const TernaryExpr*>(n);
                if (arrayUseEscapes(target, t->condition, ArrayUse::Value)) return true;
                if (arrayUseEscapes(target, t->thenExpr, ArrayUse::Value)) return true;
                return arrayUseEscapes(target, t->elseExpr, ArrayUse::Value);
            }
            case NodeKind::ArrayLiteralExpr: {
                auto* a = static_cast<const ArrayLiteralExpr*>(n);
                for (ExprNode* e : a->elements())
                    if (arrayUseEscapes(target, e, ArrayUse::Value)) return true;
                return false;
            }
            case NodeKind::ObjectLiteralExpr: {
                auto* o = static_cast<const ObjectLiteralExpr*>(n);
                for (uint32_t i = 0; i < o->n; ++i)
                    if (arrayUseEscapes(target, o->fields()[i].value, ArrayUse::Value))
                        return true;
                return false;
            }
            case NodeKind::TypeCastExpr:
                return arrayUseEscapes(target, static_cast<const TypeCastExpr*>(n)->expr,
                                       ArrayUse::Value);
            case NodeKind::NewExpr: {
                auto* x = static_cast<const NewExpr*>(n);
                for (ExprNode* a : x->arguments())
                    if (arrayUseEscapes(target, a, ArrayUse::Value)) return true;
                return false;
            }
            case NodeKind::TypeTestExpr:
                return arrayUseEscapes(target, static_cast<const TypeTestExpr*>(n)->value,
                                       ArrayUse::Value);
            case NodeKind::AwaitExpr:
                return arrayUseEscapes(target, static_cast<const AwaitExpr*>(n)->call,
                                       ArrayUse::Value);
            case NodeKind::VarDeclarator: {
                auto* d = static_cast<const VarDeclarator*>(n);
                for (ExprNode* dim : d->dims())
                    if (arrayUseEscapes(target, dim, ArrayUse::Value)) return true;
                return arrayUseEscapes(target, d->initExpr, ArrayUse::Value);
            }
            case NodeKind::BlockStatement: {
                for (Node* s : static_cast<const BlockStatement*>(n)->body)
                    if (arrayUseEscapes(target, s, ArrayUse::Value)) return true;
                return false;
            }
            case NodeKind::ReturnStatement:
                return arrayUseEscapes(target, static_cast<const ReturnStatement*>(n)->value,
                                       ArrayUse::Value);
            case NodeKind::FunctionDeclaration: {
                for (Node* s : static_cast<const FunctionDeclaration*>(n)->body)
                    if (arrayUseEscapes(target, s, ArrayUse::Value)) return true;
                return false;
            }
            case NodeKind::IfStatement: {
                auto* s = static_cast<const IfStatement*>(n);
                if (arrayUseEscapes(target, s->condition, ArrayUse::Value)) return true;
                if (arrayUseEscapes(target, s->thenBranch, ArrayUse::Value)) return true;
                return arrayUseEscapes(target, s->elseBranch, ArrayUse::Value);
            }
            case NodeKind::SwitchStatement: {
                auto* s = static_cast<const SwitchStatement*>(n);
                if (arrayUseEscapes(target, s->value, ArrayUse::Value)) return true;
                for (const SwitchCase& c : s->cases)
                    if (arrayUseEscapes(target, c.body, ArrayUse::Value)) return true;
                return false;
            }
            case NodeKind::WhileStatement: {
                auto* s = static_cast<const WhileStatement*>(n);
                if (arrayUseEscapes(target, s->condition, ArrayUse::Value)) return true;
                return arrayUseEscapes(target, s->body, ArrayUse::Value);
            }
            case NodeKind::DoWhileStatement: {
                auto* s = static_cast<const DoWhileStatement*>(n);
                if (arrayUseEscapes(target, s->body, ArrayUse::Value)) return true;
                return arrayUseEscapes(target, s->condition, ArrayUse::Value);
            }
            case NodeKind::ForStatement: {
                auto* s = static_cast<const ForStatement*>(n);
                for (ExprNode* e : s->inits())
                    if (arrayUseEscapes(target, e, ArrayUse::Value)) return true;
                if (arrayUseEscapes(target, s->condition, ArrayUse::Value)) return true;
                if (arrayUseEscapes(target, s->body, ArrayUse::Value)) return true;
                for (ExprNode* e : s->updates())
                    if (arrayUseEscapes(target, e, ArrayUse::Value)) return true;
                return false;
            }
            case NodeKind::RangeForStatement: {
                auto* s = static_cast<const RangeForStatement*>(n);
                if (arrayUseEscapes(target, s->rangeExpr, ArrayUse::ForeachRange)) return true;
                if (arrayUseEscapes(target, s->rangeHi, ArrayUse::Value)) return true;
                return arrayUseEscapes(target, s->body, ArrayUse::Value);
            }
            case NodeKind::ThrowStatement:
                return arrayUseEscapes(target, static_cast<const ThrowStatement*>(n)->value,
                                       ArrayUse::Value);
            case NodeKind::DeferStatement:
                return arrayUseEscapes(target, static_cast<const DeferStatement*>(n)->body,
                                       ArrayUse::Value);
            case NodeKind::TryStatement: {
                auto* s = static_cast<const TryStatement*>(n);
                if (arrayUseEscapes(target, s->body, ArrayUse::Value)) return true;
                for (const CatchClause& c : s->catches)
                    if (arrayUseEscapes(target, c.body, ArrayUse::Value)) return true;
                return false;
            }
            case NodeKind::GoStatement:
                return arrayUseEscapes(target, static_cast<const GoStatement*>(n)->call,
                                       ArrayUse::Value);
            case NodeKind::AwaitGroupStatement: {
                auto* s = static_cast<const AwaitGroupStatement*>(n);
                if (arrayUseEscapes(target, s->canceller, ArrayUse::Value)) return true;
                for (const AwaitEntry& entry : s->entries)
                    if (arrayUseEscapes(target, entry.call, ArrayUse::Value)) return true;
                return false;
            }
            case NodeKind::AtomicStatement: {
                auto* s = static_cast<const AtomicStatement*>(n);
                for (ExprNode* t : s->targets)
                    if (arrayUseEscapes(target, t, ArrayUse::Value)) return true;
                return arrayUseEscapes(target, s->body, ArrayUse::Value);
            }
            case NodeKind::LambdaExpr:
                return arrayUseEscapes(target, static_cast<const LambdaExpr*>(n)->fn, ArrayUse::Value);
            default:
                return false;
        }
    }

    bool canStackAllocateArray(VarDeclarator* d) const {
        if (hasAtomicInProgram_) return false;
        int64_t cap = 0;
        if (!fixedArrayCapacity(d, cap)) return false;
        if (!curDecl_) return false;
        return !arrayUseEscapes(d, curDecl_, ArrayUse::Value);
    }

    static bool exprRefersToDecl(ExprNode* e, VarDeclarator* target) {
        if (!e || !target) return false;
        if (auto* v = as<VariableExpr>(e)) return v->decl == target;
        if (auto* m = as<MemberAccessExpr>(e)) {
            const auto kind = m->kind();
            return (kind == MemberAccessExpr::Kind::Field ||
                    kind == MemberAccessExpr::Kind::StaticField) &&
                   m->field == target;
        }
        return false;
    }


    // 本函数是否把该数组变量整体改绑。定长缓冲本身不会搬家，但变量可以指向另一个数组或 null。
    bool arrayVarRebound(VarDeclarator* target, const Node* n) const {
        if (!n || !target) return false;
        switch (n->tag) {
            case NodeKind::BinaryExpr: {
                auto* b = static_cast<const BinaryExpr*>(n);
                if (b->opKind() == TokEnum::ASSIGN && exprRefersToDecl(b->left, target))
                    return true;
                return arrayVarRebound(target, b->left) || arrayVarRebound(target, b->right);
            }
            case NodeKind::UnaryExpr:
                return arrayVarRebound(target, static_cast<const UnaryExpr*>(n)->operand);
            case NodeKind::PostfixExpr:
                return arrayVarRebound(target, static_cast<const PostfixExpr*>(n)->left);
            case NodeKind::CallExpr: {
                auto* c = static_cast<const CallExpr*>(n);
                if (arrayVarRebound(target, c->callee)) return true;
                for (ExprNode* a : c->arguments())
                    if (arrayVarRebound(target, a)) return true;
                return false;
            }
            case NodeKind::ArrayAccessExpr: {
                auto* a = static_cast<const ArrayAccessExpr*>(n);
                return arrayVarRebound(target, a->array) || arrayVarRebound(target, a->index);
            }
            case NodeKind::ArrayAppendExpr:
                return arrayVarRebound(target, static_cast<const ArrayAppendExpr*>(n)->array);
            case NodeKind::ArraySliceExpr: {
                auto* a = static_cast<const ArraySliceExpr*>(n);
                return arrayVarRebound(target, a->array) || arrayVarRebound(target, a->lo) ||
                       arrayVarRebound(target, a->hi);
            }
            case NodeKind::MemberAccessExpr:
                return arrayVarRebound(target, static_cast<const MemberAccessExpr*>(n)->object);
            case NodeKind::TernaryExpr: {
                auto* t = static_cast<const TernaryExpr*>(n);
                return arrayVarRebound(target, t->condition) ||
                       arrayVarRebound(target, t->thenExpr) ||
                       arrayVarRebound(target, t->elseExpr);
            }
            case NodeKind::ArrayLiteralExpr: {
                auto* a = static_cast<const ArrayLiteralExpr*>(n);
                for (ExprNode* e : a->elements())
                    if (arrayVarRebound(target, e)) return true;
                return false;
            }
            case NodeKind::ObjectLiteralExpr: {
                auto* o = static_cast<const ObjectLiteralExpr*>(n);
                for (uint32_t i = 0; i < o->n; ++i)
                    if (arrayVarRebound(target, o->fields()[i].value)) return true;
                return false;
            }
            case NodeKind::TypeCastExpr:
                return arrayVarRebound(target, static_cast<const TypeCastExpr*>(n)->expr);
            case NodeKind::NewExpr: {
                auto* x = static_cast<const NewExpr*>(n);
                for (ExprNode* a : x->arguments())
                    if (arrayVarRebound(target, a)) return true;
                return false;
            }
            case NodeKind::TypeTestExpr:
                return arrayVarRebound(target, static_cast<const TypeTestExpr*>(n)->value);
            case NodeKind::AwaitExpr:
                return arrayVarRebound(target, static_cast<const AwaitExpr*>(n)->call);
            case NodeKind::VarDeclarator: {
                auto* d = static_cast<const VarDeclarator*>(n);
                for (ExprNode* dim : d->dims())
                    if (arrayVarRebound(target, dim)) return true;
                return arrayVarRebound(target, d->initExpr);
            }
            case NodeKind::BlockStatement: {
                for (Node* s : static_cast<const BlockStatement*>(n)->body)
                    if (arrayVarRebound(target, s)) return true;
                return false;
            }
            case NodeKind::ReturnStatement:
                return arrayVarRebound(target, static_cast<const ReturnStatement*>(n)->value);
            case NodeKind::FunctionDeclaration: {
                for (Node* s : static_cast<const FunctionDeclaration*>(n)->body)
                    if (arrayVarRebound(target, s)) return true;
                return false;
            }
            case NodeKind::IfStatement: {
                auto* s = static_cast<const IfStatement*>(n);
                return arrayVarRebound(target, s->condition) ||
                       arrayVarRebound(target, s->thenBranch) ||
                       arrayVarRebound(target, s->elseBranch);
            }
            case NodeKind::SwitchStatement: {
                auto* s = static_cast<const SwitchStatement*>(n);
                if (arrayVarRebound(target, s->value)) return true;
                for (const SwitchCase& c : s->cases)
                    if (arrayVarRebound(target, c.body)) return true;
                return false;
            }
            case NodeKind::WhileStatement: {
                auto* s = static_cast<const WhileStatement*>(n);
                return arrayVarRebound(target, s->condition) || arrayVarRebound(target, s->body);
            }
            case NodeKind::DoWhileStatement: {
                auto* s = static_cast<const DoWhileStatement*>(n);
                return arrayVarRebound(target, s->body) || arrayVarRebound(target, s->condition);
            }
            case NodeKind::ForStatement: {
                auto* s = static_cast<const ForStatement*>(n);
                for (ExprNode* e : s->inits())
                    if (arrayVarRebound(target, e)) return true;
                if (arrayVarRebound(target, s->condition)) return true;
                if (arrayVarRebound(target, s->body)) return true;
                for (ExprNode* e : s->updates())
                    if (arrayVarRebound(target, e)) return true;
                return false;
            }
            case NodeKind::RangeForStatement: {
                auto* s = static_cast<const RangeForStatement*>(n);
                return arrayVarRebound(target, s->rangeExpr) ||
                       arrayVarRebound(target, s->rangeHi) || arrayVarRebound(target, s->body);
            }
            case NodeKind::ThrowStatement:
                return arrayVarRebound(target, static_cast<const ThrowStatement*>(n)->value);
            case NodeKind::DeferStatement:
                return arrayVarRebound(target, static_cast<const DeferStatement*>(n)->body);
            case NodeKind::TryStatement: {
                auto* s = static_cast<const TryStatement*>(n);
                if (arrayVarRebound(target, s->body)) return true;
                for (const CatchClause& c : s->catches)
                    if (arrayVarRebound(target, c.body)) return true;
                return false;
            }
            case NodeKind::GoStatement:
                return arrayVarRebound(target, static_cast<const GoStatement*>(n)->call);
            case NodeKind::AwaitGroupStatement: {
                auto* s = static_cast<const AwaitGroupStatement*>(n);
                if (arrayVarRebound(target, s->canceller)) return true;
                for (const AwaitEntry& entry : s->entries) {
                    if (entry.target && entry.target->decl == target) return true;
                    if (arrayVarRebound(target, entry.call)) return true;
                }
                return false;
            }
            case NodeKind::AtomicStatement: {
                auto* s = static_cast<const AtomicStatement*>(n);
                for (ExprNode* t : s->targets)
                    if (arrayVarRebound(target, t)) return true;
                return arrayVarRebound(target, s->body);
            }
            case NodeKind::LambdaExpr:
                return arrayVarRebound(target, static_cast<const LambdaExpr*>(n)->fn);
            default:
                return false;
        }
    }

    // 局部对象只在字段读写中作为基址时，实例可以标量替换到帧里。
    // 进入调用实参/构造实参/任务实参时 inCall=true：字段本身可能通过 var
    // 形参的地址被带出当前帧，因此这种用法一律拒绝。
    bool stackObjectUsesOnlyFields(VarDeclarator* target, const Node* n, bool inCall) const {
        if (!n || !target) return true;
        switch (n->tag) {
            case NodeKind::VariableExpr: {
                auto* v = static_cast<const VariableExpr*>(n);
                return v->decl != target;
            }
            case NodeKind::MemberAccessExpr: {
                auto* m = static_cast<const MemberAccessExpr*>(n);
                auto* v = as<VariableExpr>(m->object);
                if (v && v->binding() == VariableExpr::Binding::Local && v->decl == target) {
                    if (inCall) return false;
                    return m->kind() == MemberAccessExpr::Kind::Field && m->field != nullptr;
                }
                return stackObjectUsesOnlyFields(target, m->object, inCall);
            }
            case NodeKind::CallExpr: {
                auto* c = static_cast<const CallExpr*>(n);
                if (!stackObjectUsesOnlyFields(target, c->callee, true)) return false;
                for (ExprNode* a : c->arguments())
                    if (!stackObjectUsesOnlyFields(target, a, true)) return false;
                return true;
            }
            case NodeKind::NewExpr: {
                auto* x = static_cast<const NewExpr*>(n);
                for (ExprNode* a : x->arguments())
                    if (!stackObjectUsesOnlyFields(target, a, true)) return false;
                return true;
            }
            case NodeKind::AwaitGroupStatement: {
                auto* s = static_cast<const AwaitGroupStatement*>(n);
                if (!stackObjectUsesOnlyFields(target, s->canceller, true)) return false;
                for (const AwaitEntry& entry : s->entries) {
                    if (entry.target && entry.target->decl == target) return false;
                    if (!stackObjectUsesOnlyFields(target, entry.call, false)) return false;
                }
                return true;
            }
            case NodeKind::AtomicStatement: {
                auto* s = static_cast<const AtomicStatement*>(n);
                for (ExprNode* t : s->targets)
                    if (!stackObjectUsesOnlyFields(target, t, true)) return false;
                return stackObjectUsesOnlyFields(target, s->body, inCall);
            }
            case NodeKind::BinaryExpr: {
                auto* b = static_cast<const BinaryExpr*>(n);
                return stackObjectUsesOnlyFields(target, b->left, inCall) &&
                       stackObjectUsesOnlyFields(target, b->right, inCall);
            }
            case NodeKind::UnaryExpr:
                return stackObjectUsesOnlyFields(target,
                    static_cast<const UnaryExpr*>(n)->operand, inCall);
            case NodeKind::PostfixExpr:
                return stackObjectUsesOnlyFields(target,
                    static_cast<const PostfixExpr*>(n)->left, inCall);
            case NodeKind::ArrayAccessExpr: {
                auto* a = static_cast<const ArrayAccessExpr*>(n);
                return stackObjectUsesOnlyFields(target, a->array, inCall) &&
                       stackObjectUsesOnlyFields(target, a->index, inCall);
            }
            case NodeKind::ArrayAppendExpr:
                return stackObjectUsesOnlyFields(target,
                    static_cast<const ArrayAppendExpr*>(n)->array, inCall);
            case NodeKind::ArraySliceExpr: {
                auto* a = static_cast<const ArraySliceExpr*>(n);
                return stackObjectUsesOnlyFields(target, a->array, inCall) &&
                       stackObjectUsesOnlyFields(target, a->lo, inCall) &&
                       stackObjectUsesOnlyFields(target, a->hi, inCall);
            }
            case NodeKind::TernaryExpr: {
                auto* t = static_cast<const TernaryExpr*>(n);
                return stackObjectUsesOnlyFields(target, t->condition, inCall) &&
                       stackObjectUsesOnlyFields(target, t->thenExpr, inCall) &&
                       stackObjectUsesOnlyFields(target, t->elseExpr, inCall);
            }
            case NodeKind::ArrayLiteralExpr: {
                auto* a = static_cast<const ArrayLiteralExpr*>(n);
                for (ExprNode* e : a->elements())
                    if (!stackObjectUsesOnlyFields(target, e, inCall)) return false;
                return true;
            }
            case NodeKind::ObjectLiteralExpr: {
                auto* o = static_cast<const ObjectLiteralExpr*>(n);
                for (uint32_t i = 0; i < o->n; ++i)
                    if (!stackObjectUsesOnlyFields(target, o->fields()[i].value, inCall))
                        return false;
                return true;
            }
            case NodeKind::TypeCastExpr:
                return stackObjectUsesOnlyFields(target,
                    static_cast<const TypeCastExpr*>(n)->expr, inCall);
            case NodeKind::TypeTestExpr:
                return stackObjectUsesOnlyFields(target,
                    static_cast<const TypeTestExpr*>(n)->value, inCall);
            case NodeKind::VarDeclarator: {
                auto* d = static_cast<const VarDeclarator*>(n);
                for (ExprNode* dim : d->dims())
                    if (!stackObjectUsesOnlyFields(target, dim, inCall)) return false;
                return stackObjectUsesOnlyFields(target, d->initExpr, inCall);
            }
            case NodeKind::BlockStatement: {
                for (Node* s : static_cast<const BlockStatement*>(n)->body)
                    if (!stackObjectUsesOnlyFields(target, s, inCall)) return false;
                return true;
            }
            case NodeKind::ReturnStatement:
                return stackObjectUsesOnlyFields(target,
                    static_cast<const ReturnStatement*>(n)->value, inCall);
            case NodeKind::FunctionDeclaration: {
                if (n != curDecl_) return false;
                for (Node* s : static_cast<const FunctionDeclaration*>(n)->body)
                    if (!stackObjectUsesOnlyFields(target, s, inCall)) return false;
                return true;
            }
            case NodeKind::IfStatement: {
                auto* s = static_cast<const IfStatement*>(n);
                return stackObjectUsesOnlyFields(target, s->condition, inCall) &&
                       stackObjectUsesOnlyFields(target, s->thenBranch, inCall) &&
                       stackObjectUsesOnlyFields(target, s->elseBranch, inCall);
            }
            case NodeKind::SwitchStatement: {
                auto* s = static_cast<const SwitchStatement*>(n);
                if (!stackObjectUsesOnlyFields(target, s->value, inCall)) return false;
                for (const SwitchCase& c : s->cases)
                    if (!stackObjectUsesOnlyFields(target, c.body, inCall)) return false;
                return true;
            }
            case NodeKind::WhileStatement: {
                auto* s = static_cast<const WhileStatement*>(n);
                return stackObjectUsesOnlyFields(target, s->condition, inCall) &&
                       stackObjectUsesOnlyFields(target, s->body, inCall);
            }
            case NodeKind::DoWhileStatement: {
                auto* s = static_cast<const DoWhileStatement*>(n);
                return stackObjectUsesOnlyFields(target, s->body, inCall) &&
                       stackObjectUsesOnlyFields(target, s->condition, inCall);
            }
            case NodeKind::ForStatement: {
                auto* s = static_cast<const ForStatement*>(n);
                for (ExprNode* e : s->inits())
                    if (!stackObjectUsesOnlyFields(target, e, inCall)) return false;
                if (!stackObjectUsesOnlyFields(target, s->condition, inCall)) return false;
                if (!stackObjectUsesOnlyFields(target, s->body, inCall)) return false;
                for (ExprNode* e : s->updates())
                    if (!stackObjectUsesOnlyFields(target, e, inCall)) return false;
                return true;
            }
            case NodeKind::RangeForStatement: {
                auto* s = static_cast<const RangeForStatement*>(n);
                return stackObjectUsesOnlyFields(target, s->rangeExpr, inCall) &&
                       stackObjectUsesOnlyFields(target, s->rangeHi, inCall) &&
                       stackObjectUsesOnlyFields(target, s->body, inCall);
            }
            case NodeKind::ThrowStatement:
                return stackObjectUsesOnlyFields(target,
                    static_cast<const ThrowStatement*>(n)->value, inCall);
            case NodeKind::DeferStatement:
                return stackObjectUsesOnlyFields(target,
                    static_cast<const DeferStatement*>(n)->body, inCall);
            case NodeKind::TryStatement: {
                auto* s = static_cast<const TryStatement*>(n);
                if (!stackObjectUsesOnlyFields(target, s->body, inCall)) return false;
                for (const CatchClause& c : s->catches)
                    if (!stackObjectUsesOnlyFields(target, c.body, inCall)) return false;
                return true;
            }
            case NodeKind::GoStatement:
                return stackObjectUsesOnlyFields(target,
                    static_cast<const GoStatement*>(n)->call, false);
            case NodeKind::AwaitExpr:
                return stackObjectUsesOnlyFields(target,
                    static_cast<const AwaitExpr*>(n)->call, false);
            case NodeKind::LiteralExpr:
            case NodeKind::ImportExpr:
            case NodeKind::EmptyStatement:
            case NodeKind::JumpStatement:
                return true;
            default:
                // ObjectDeclaration 等不可能出现在局部对象活跃的函数体里；未知节点
                // 一律保守拒绝，避免未来语法悄悄把对象地址带出帧。
                return false;
        }
    }

    bool canStackAllocateObject(VarDeclarator* d) {
        if (!d || !curDecl_ || hasAtomicInProgram_) return false;
        if (d->storage != VarDeclarator::Storage::Local || !d->dims().empty()) return false;
        auto* x = as<NewExpr>(d->initExpr);
        if (!x || !x->cls || x->ctor || !x->arguments().empty()) return false;
        ObjectDeclaration* cls = x->cls;
        const ClassLayout& L = layoutOf(cls);
        if (L.base) return false;
        if (classNeedsInit(cls)) return false;
        if (finalizeMethodOf(cls)) return false;
        if (arrayVarRebound(d, curDecl_)) return false;
        return stackObjectUsesOnlyFields(d, curDecl_, false);
    }

    bool tryStackAllocateObject(VarDeclarator* d) {
        if (!canStackAllocateObject(d)) return false;
        auto* x = as<NewExpr>(d->initExpr);
        const ClassLayout& L = layoutOf(x->cls);
        StackObject so;
        so.cls = x->cls;
        for (VarDeclarator* f : L.fields) {
            lir::Value* slot = entryAlloca(lirType(f->semType()));
            storeValue(zeroVal(f->semType()), slot);
            so.fields.emplace(f, slot);
        }
        stackObjects_.emplace(d, std::move(so));
        return true;
    }

    bool canCacheFixedHeapArray(VarDeclarator* d) const {
        if (hasAtomicInProgram_) return false;
        int64_t cap = 0;
        if (!declaredFixedScalarCapacity(d, cap)) return false;
        if (canStackAllocateArray(d)) return false;
        if (!curDecl_) return false;
        // 定长缓冲地址不变。只要本函数不改绑这个变量，传参或返回之后仍可按下标直接寻址。
        return !arrayVarRebound(d, curDecl_);
    }

    StackArray* stackArrayOf(ExprNode* e) {
        auto* v = as<VariableExpr>(e);
        if (!v || v->binding() != VariableExpr::Binding::Local || !v->decl) return nullptr;
        auto it = stackArrays_.find(v->decl);
        return it == stackArrays_.end() ? nullptr : &it->second;
    }

    VarDeclarator* fixedArrayDeclOf(ExprNode* e) const {
        if (auto* v = as<VariableExpr>(e)) {
            if (!v->decl || !declHasFixedDim(v->decl)) return nullptr;
            if (v->binding() == VariableExpr::Binding::Local ||
                v->binding() == VariableExpr::Binding::Global)
                return v->decl;
            if (v->binding() == VariableExpr::Binding::Field && v->decl->isStatic)
                return v->decl;
            return nullptr;
        }
        if (auto* m = as<MemberAccessExpr>(e)) {
            if (m->kind() == MemberAccessExpr::Kind::StaticField && declHasFixedDim(m->field))
                return m->field;
        }
        return nullptr;
    }

    CachedFixedArray* cachedFixedArrayOf(ExprNode* e) {
        VarDeclarator* d = fixedArrayDeclOf(e);
        if (!d) return nullptr;
        auto it = cachedFixedArrays_.find(d);
        return it == cachedFixedArrays_.end() ? nullptr : &it->second;
    }

    void rememberFixedData(VarDeclarator* d, lir::Value* arr) {
        int64_t cap = 0;
        declaredFixedScalarCapacity(d, cap);
        lir::Value* data =
            loadValue(ptr1(), gep(arr, arrayObjTy(), {ci(i32Ty(), 0), ci(i32Ty(), 0)}));
        lir::Value* dataSlot = entryAlloca(ptr1());
        storeValue(data, dataSlot);
        CachedFixedArray cached;
        cached.dataSlot = dataSlot;
        cached.capacity = cap;
        cached.elem = d->semType().element();
        if (cap <= 0) {
            cached.lengthSlot = entryAlloca(i64Ty());
            storeValue(loadValue(i64Ty(), gep(arr, arrayObjTy(), {ci(i32Ty(), 0), ci(i32Ty(), 1)})),
                       cached.lengthSlot);
        }
        cachedFixedArrays_[d] = cached;
    }

    bool canCacheGrowableArray(VarDeclarator* d) const {
        if (hasAtomicInProgram_ || !d || !curDecl_) return false;
        const Type t = d->semType();
        if (!t.isArray() || !isStackScalarElem(t.element())) return false;
        ExprSpan dims = d->dims();
        if (!dims.empty() && dims[0]) return false;
        return !arrayVarRebound(d, curDecl_);
    }

    void refreshGrowableCache(CachedGrowableArray& cached) {
        lir::Value* arr = loadValue(ptr1(), cached.arrSlot);
        lir::Value* dataSlot = cached.dataSlot;
        lir::Value* lengthSlot = cached.lengthSlot;
        lir::Value* capacitySlot = cached.capacitySlot;
        lir::Value* isNull = icmp(lir::IPred::EQ, arr, nullPtr(ptr1()));
        lir::BasicBlock* empty = addBlock("ag0");
        lir::BasicBlock* live = addBlock("ag1");
        lir::BasicBlock* done = addBlock("ag2");
        // 先在当前块写入空缓存，保证后续循环前有一条支配性的槽写入。
        // 空/非空分支再覆盖；LICM 才能把环内的 data 装载外提。
        storeValue(nullPtr(ptr1()), dataSlot);
        storeValue(ci(i64Ty(), 0), lengthSlot);
        storeValue(ci(i64Ty(), 0), capacitySlot);
        condBrTo(isNull, empty, live);
        start(empty);
        jumpTo(done);
        start(live);
        storeValue(loadValue(ptr1(), gep(arr, arrayObjTy(), {ci(i32Ty(), 0), ci(i32Ty(), 0)})),
                   dataSlot);
        storeValue(loadValue(i64Ty(), gep(arr, arrayObjTy(), {ci(i32Ty(), 0), ci(i32Ty(), 1)})),
                   lengthSlot);
        storeValue(loadValue(i64Ty(), gep(arr, arrayObjTy(), {ci(i32Ty(), 0), ci(i32Ty(), 2)})),
                   capacitySlot);
        jumpTo(done);
        start(done);
    }

    void rememberGrowableData(VarDeclarator* d, lir::Value* arrSlot) {
        if (!canCacheGrowableArray(d) || cachedGrowableArrays_.count(d)) return;
        CachedGrowableArray cached;
        cached.arrSlot = arrSlot;
        cached.dataSlot = entryAlloca(ptr1());
        cached.lengthSlot = entryAlloca(i64Ty());
        cached.capacitySlot = entryAlloca(i64Ty());
        cached.elem = d->semType().element();
        cachedGrowableArrays_[d] = cached;
        refreshGrowableCache(cachedGrowableArrays_[d]);
    }

    void refreshAllGrowableCaches() {
        for (auto& kv : cachedGrowableArrays_) refreshGrowableCache(kv.second);
    }


    CachedGrowableArray* cachedGrowableArrayOf(ExprNode* e) {
        auto* v = as<VariableExpr>(e);
        if (!v || !v->decl) return nullptr;
        if (v->binding() != VariableExpr::Binding::Local &&
            v->binding() != VariableExpr::Binding::Param)
            return nullptr;
        auto it = cachedGrowableArrays_.find(v->decl);
        return it == cachedGrowableArrays_.end() ? nullptr : &it->second;
    }

    bool bindFixedInstanceElem(ExprNode* arrayExpr, lir::Value* idx, LV& lv, Loc at) {
        if (hasAtomicInProgram_ || !arrayExpr) return false;
        VarDeclarator* field = nullptr;
        lir::Value* arr = nullptr;
        if (auto* v = as<VariableExpr>(arrayExpr)) {
            if (v->binding() != VariableExpr::Binding::Field || !v->decl || v->decl->isStatic)
                return false;
            field = v->decl;
        } else if (auto* m = as<MemberAccessExpr>(arrayExpr)) {
            if (m->kind() != MemberAccessExpr::Kind::Field || !m->field) return false;
            field = m->field;
        } else {
            return false;
        }
        if (!declHasFixedDim(field) || !field->semType().isArray() ||
            !isStackScalarElem(field->semType().element()))
            return false;
        arr = lowerExpr(arrayExpr);
        nullCheck(arr);
        lv.kind = LV::StackArrayElem;
        lv.stackData = loadValue(ptr1(), gep(arr, arrayObjTy(), {ci(i32Ty(), 0), ci(i32Ty(), 0)}));
        lv.stackLen = nullptr;
        lv.stackCap = 0;
        lv.idx = idx;
        lv.loc = at;
        lv.type = field->semType().element();
        return true;
    }

    void cacheFixedGlobalsInFunction() {
        if (hasAtomicInProgram_ || !curDecl_) return;
        for (auto& kv : globals_) {
            VarDeclarator* d = kv.first;
            int64_t cap = 0;
            if (!declaredFixedScalarCapacity(d, cap)) continue;
            if (arrayVarRebound(d, curDecl_)) continue;
            if (cachedFixedArrays_.count(d)) continue;
            lir::Value* arr = loadValue(ptr1(), kv.second);
            nullCheck(arr);
            rememberFixedData(d, arr);
        }
    }

    static bool declHasFixedDim(VarDeclarator* d) {
        if (!d) return false;
        ExprSpan dims = d->dims();
        return !dims.empty() && dims[0] != nullptr;
    }

    // 声明写出长度的定长数组。形参只保留维数，切片类型是 T[]，这两类仍走运行时检查。
    bool exprIsFixedArray(ExprNode* e) const {
        if (auto* v = as<VariableExpr>(e))
            return declHasFixedDim(v->decl);
        if (auto* m = as<MemberAccessExpr>(e)) {
            const auto kind = m->kind();
            if (kind == MemberAccessExpr::Kind::Field ||
                kind == MemberAccessExpr::Kind::StaticField)
                return declHasFixedDim(m->field);
        }
        return false;
    }

    void zeroStackArrayGap(StackArray& sa, lir::Value* from, lir::Value* to) {
        // 将 [from, to) 清零，使稀疏下标写入后中间读到的仍是 0（与堆分配语义一致）。
        lir::BasicBlock* head = addBlock("zhead");
        lir::BasicBlock* body = addBlock("zbody");
        lir::BasicBlock* done = addBlock("zdone");
        lir::Value* iSlot = entryAlloca(i64Ty());
        storeValue(from, iSlot);
        jumpTo(head);
        start(head);
        lir::Value* i = loadValue(i64Ty(), iSlot);
        condBrTo(icmp(lir::IPred::ULT, i, to), body, done);
        start(body);
        lir::Type* elemTy = lirType(sa.elem);
        storeValue(zeroVal(sa.elem), gep(sa.data, elemTy, {i}));
        storeValue(binOp(lir::Opcode::Add, i, ci(i64Ty(), 1)), iSlot);
        jumpTo(head);
        start(done);
    }

    lir::Value* stackArrayElemRead(StackArray& sa, lir::Value* idx, Loc at) {
        (void)at;
        lir::Type* elemTy = lirType(sa.elem);
        return loadValue(elemTy, gep(sa.data, elemTy, {idx}));
    }

    void stackArrayElemWrite(StackArray& sa, lir::Value* idx, lir::Value* value, Loc at) {
        // 定长缓冲与 C 局部数组一样直接写；越界由调用方负责。
        (void)at;
        storeValue(value, gep(sa.data, lirType(sa.elem), {idx}));
    }

    // 同一种运行时错误的 panic 块在函数内只建一次。
    // 每个检查点各建一个块会让 CFG 膨胀好几倍（循环里尤其明显），
    // 而这些块的内容完全相同：call cm_panic(kind, loc) + unreachable。
    // 同一种错误的 panic 块按「错误种类 + 异常出口」复用：不同作用域的
    // 同一个检查点跳往不同的清理链，共用一块会跳错层。
    lir::BasicBlock* panicBlock(uint32_t kind) {
        // 构造清理块期间发生 panic：不再往下递归（会在建链过程中回头引用
        // 尚未建好的块），直接走函数出口。异常已经在待处理槽里，外层
        // 检查点会继续把它传出去。
        const bool nested = buildingCleanup_ || insidePanic_;
        lir::BasicBlock* target = nested ? unwindBlock() : currentExcTarget();
        const auto key = std::make_pair(kind, target);
        auto it = panicBlocks_.find(key);
        if (it != panicBlocks_.end()) return it->second;

        lir::BasicBlock* saved = cur_;
        lir::BasicBlock* bb = addBlock("fail");
        cur_ = bb;
        emit(lir::Opcode::Call, voidTy(), {panicFn(), ci(i32Ty(), kind), srcLocFor(curLoc_)});
        // 登记了标准异常类时 cm_panic 只写入待处理槽并返回，不能落到
        // unreachable —— 那样会把「可捕获的运行时错误」变成非法指令。
        // 这里跳到异常出口：本作用域的清理链 → 外层 try 的分派块 →
        // 函数出口，与普通调用点的检查完全同一条路径。
        insidePanic_ = true;
        jumpTo(target);
        insidePanic_ = false;
        cur_ = saved;
        panicBlocks_[key] = bb;
        return bb;
    }

    // 数组或对象为空引用时报运行时错误；返回后进入 ok 块。
    // key 非空时按变量槽去重：同一路径上同一个变量只查一次。变量被赋值
    // （storeValue）或进入新的用户基本块（start）后重新需要检查。
    bool localAlwaysNonNull(VarDeclarator* d) {
        if (!d || !curDecl_ || d->storage != VarDeclarator::Storage::Local) return false;
        auto cached = localNonNullCache_.find(d);
        if (cached != localNonNullCache_.end()) return cached->second;
        bool known = false;
        if (d->dims().empty() && d->initExpr && as<NewExpr>(d->initExpr))
            known = !arrayVarRebound(d, curDecl_);
        localNonNullCache_.emplace(d, known);
        return known;
    }

    // new 成功返回时引用必定非空；未改绑的 new 本地变量跨块也保持这个事实。
    bool knownNonNullExpr(ExprNode* e) {
        if (!e) return false;
        if (as<NewExpr>(e)) return true;
        auto* v = as<VariableExpr>(e);
        if (!v) return false;
        if (v->binding() == VariableExpr::Binding::This) return true;
        if (v->binding() != VariableExpr::Binding::Local) return false;
        return localAlwaysNonNull(v->decl);
    }

    void nullCheckExpr(lir::Value* ref, ExprNode* expr) {
        if (knownNonNullExpr(expr)) return;
        nullCheck(ref, slotKeyOf(expr));
    }

    void nullCheck(lir::Value* ref, lir::Value* key = nullptr) {
        if (key && nullCheckedSlots_.count(key)) return;
        lir::Value* ok = icmp(lir::IPred::NE, ref, nullPtr(ptr1()));
        lir::BasicBlock* good = addBlock("nn");
        condBrTo(ok, good, panicBlock(CM_ERR_NULL_REF));
        startFromNullCheck_ = true;
        start(good);
        if (key) nullCheckedSlots_[key] = true;
    }

    // 变量表达式对应的栈槽；调用结果、字段、下标等其它表达式返回 nullptr。
    // 必须在 lowerExpr 之后调用：ensureLocal/ensureGlobal 在首次使用时才建槽。
    lir::Value* slotKeyOf(ExprNode* e) {
        auto* v = as<VariableExpr>(e);
        if (!v) return nullptr;
        switch (v->binding()) {
            case VariableExpr::Binding::Local:
                return v->decl ? ensureLocal(v->decl) : nullptr;
            case VariableExpr::Binding::Global:
                return v->decl ? ensureGlobal(v->decl) : nullptr;
            case VariableExpr::Binding::Param:
                return v->paramIndex < params_.size() ? params_[v->paramIndex] : nullptr;
            default: return nullptr;
        }
    }

    // 写入数组元素：可增长数组要求下标在容量以内，超出长度时把长度扩到 idx + 1。
    // 声明为定长的数组与 C 一样直接写，长度不变，不做越界检查。
    // 含 atomic 的程序改走 cm_shared_array_write（运行时内含越界与扩 length）。
    void arrayElemWrite(lir::Value* arr, lir::Value* idx, lir::Value* value, const Type& elem,
                        Loc at = {}, bool fixed = false, lir::Value* cacheDataSlot = nullptr,
                        lir::Value* cacheLenSlot = nullptr, lir::Value* cacheCapSlot = nullptr) {
        if (hasAtomicInProgram_) {
            sharedArrayElemWrite(arr, idx, value, elem, at);
            return;
        }
        nullCheck(arr);
        lir::Type* objTy = arrayObjTy();
        if (!fixed) {
            lir::Value* capPtr = gep(arr, objTy, {ci(i32Ty(), 0), ci(i32Ty(), 2)});
            lir::Value* cap = cacheCapSlot ? loadValue(i64Ty(), cacheCapSlot)
                                           : loadValue(i64Ty(), capPtr);
            lir::Value* lenPtr = gep(arr, objTy, {ci(i32Ty(), 0), ci(i32Ty(), 1)});
            lir::Value* len = cacheLenSlot ? loadValue(i64Ty(), cacheLenSlot)
                                           : loadValue(i64Ty(), lenPtr);
            lir::Value* limit = cap;
            if (!cacheCapSlot) {
                lir::Value* identity =
                    loadValue(i64Ty(), gep(arr, objTy, {ci(i32Ty(), 0), ci(i32Ty(), 3)}));
                lir::Value* isFixed = icmp(lir::IPred::NE, binOp(lir::Opcode::And, identity, ci(i64Ty(), 2)),
                                           ci(i64Ty(), 0));
                limit = emit(lir::Opcode::Select, i64Ty(), {isFixed, len, cap});
            }
            lir::Value* inRange = icmp(lir::IPred::ULT, idx, limit);
            lir::BasicBlock* good = addBlock("in");
            condBrTo(inRange, good, panicBlock(CM_ERR_BOUNDS));
            start(good);
            lir::Value* inside = icmp(lir::IPred::ULT, idx, len);
            lir::BasicBlock* grow = addBlock("grow");
            lir::BasicBlock* put = addBlock("put");
            lir::BasicBlock* maybeGrow = addBlock("maybegrow");
            condBrTo(inside, put, maybeGrow);
            start(maybeGrow);
            if (cacheCapSlot) jumpTo(grow);
            else {
                lir::Value* identity =
                    loadValue(i64Ty(), gep(arr, objTy, {ci(i32Ty(), 0), ci(i32Ty(), 3)}));
                lir::Value* isFixed = icmp(lir::IPred::NE, binOp(lir::Opcode::And, identity, ci(i64Ty(), 2)),
                                           ci(i64Ty(), 0));
                condBrTo(isFixed, panicBlock(CM_ERR_BOUNDS), grow);
            }
            start(grow);
            lir::Value* grown = binOp(lir::Opcode::Add, idx, ci(i64Ty(), 1));
            storeValue(grown, lenPtr);
            if (cacheLenSlot) storeValue(grown, cacheLenSlot);
            jumpTo(put);
            start(put);
        }
        lir::Value* data = cacheDataSlot
                               ? loadValue(ptr1(), cacheDataSlot)
                               : loadValue(ptr1(), gep(arr, objTy, {ci(i32Ty(), 0), ci(i32Ty(), 0)}));
        lir::Value* addr = gep(data, lirType(elem), {idx});
        storeValueTyped(addr, value, elem);
    }

    // 下标读直接取 data[index]，不比 length、越界也不合成零值。
    // 定长数组的读写都与 C 相同：调用方保证下标落在缓冲内。
    // 含 atomic 时仍走 cm_shared_array_read，那边同样直接读。
    lir::Value* arrayElemRead(lir::Value* arr, lir::Value* idx, const Type& elem, Loc at = {}) {
        (void)at;
        if (hasAtomicInProgram_) return sharedArrayElemRead(arr, idx, elem, at);
        // 越界读不按 length 拦截；空引用仍必须变成运行时错误，不能直接取 data。
        nullCheck(arr);
        lir::Type* elemTy = lirType(elem);
        lir::Value* data = loadValue(ptr1(), gep(arr, arrayObjTy(),
                                                 {ci(i32Ty(), 0), ci(i32Ty(), 0)}));
        return loadValue(elemTy, gep(data, elemTy, {idx}));
    }

    LV lowerLValue(ExprNode* e) {
        LV lv;
        if (auto* v = as<VariableExpr>(e)) {
            lv.loc = v->loc();
            switch (v->binding()) {
                case VariableExpr::Binding::Local:
                case VariableExpr::Binding::Global: {
                    if (v->binding() == VariableExpr::Binding::Local) {
                        if (!v->decl) throw errorAt(v, "无法解析的局部变量");
                        if (stackArrays_.count(v->decl))
                            throw errorAt(v, "内部错误: 栈上定长数组不能作为整体值使用");
                        lv.addr = ensureLocal(v->decl);
                    } else {
                        if (!v->decl) throw errorAt(v, "无法解析的全局变量");
                        lv.addr = ensureGlobal(v->decl);
                        lv.shared = hasAtomicInProgram_;
                    }
                    lv.type = v->semType();
                    return lv;
                }
                case VariableExpr::Binding::Param: {
                    if (v->paramFn && curDecl_ && v->paramFn != curDecl_) {
                        auto fit = captureParam_.find(v->paramFn);
                        if (fit == captureParam_.end() || !fit->second.count(v->paramIndex))
                            throw errorAt(v, "无法解析被捕获的形参");
                        lv.addr = loadCell(fit->second[v->paramIndex]);
                        lv.indirectVar = false;
                        lv.type = v->semType();
                        return lv;
                    }
                    if (v->paramIndex >= params_.size())
                        throw errorAt(v, "形参下标越界");
                    lv.addr = params_[v->paramIndex];
                    if (curDecl_ && v->paramIndex < curDecl_->nparams &&
                        curDecl_->params[v->paramIndex].captured) {
                        lv.addr = loadCell(lv.addr);
                        lv.indirectVar = false;
                    } else {
                        lv.indirectVar = v->semType().isVar();
                    }
                    lv.type = v->semType();
                    return lv;
                }
                case VariableExpr::Binding::This:
                    throw errorAt(v, "不能给 this 赋值");
                case VariableExpr::Binding::Field: {
                    if (!v->decl) throw errorAt(v, "无法解析的字段 " + v->spell().str());
                    // 静态字段在任何语境下都是全局变量，不需要 this。
                    // 静态方法里裸写字段名曾经被当成实例字段，报「this 只能用在实例方法中」。
                    if (v->decl->isStatic) {
                        lv.addr = ensureGlobal(v->decl);
                        lv.shared = hasAtomicInProgram_;
                        lv.type = v->semType();
                        return lv;
                    }
                    ObjectDeclaration* owner = currentFieldOwner(v->decl);
                    lv.addr = fieldPtr(currentThis(v), owner, v->decl);
                    lv.shared = hasAtomicInProgram_;
                    lv.type = v->semType();
                    return lv;
                }
                default:
                    throw errorAt(v, "不能赋值给 " + v->spell().str());
            }
        }
        if (auto* a = as<ArrayAccessExpr>(e)) {
            const Type& arrT = a->array->semType();
            if (arrT.isVar()) {
                lir::Value* boxed = lowerExpr(a->array);
                lir::Value* key = lowerExpr(a->index);
                lv.kind = LV::DynField;
                lv.dynObj = dynObjPtr(boxed);
                lv.keyData = strData0(key);
                lv.keyLen = strLen(key);
                lv.loc = a->bracket();
                lv.type = Type::primitive(TokEnum::type_var);
                return lv;
            }
            if (isStr(arrT)) throw errorAt(a, "string 不能按下标赋值");
            if (!isArr(arrT)) throw errorAt(a, "不能按下标赋值");
            lir::Value* idx = convert(lowerExpr(a->index), a->index->semType(), Type::integer64());
            if (StackArray* sa = stackArrayOf(a->array)) {
                lv.kind = LV::StackArrayElem;
                lv.stackData = sa->data;
                lv.stackLen = sa->length;
                lv.stackCap = sa->capacity;
                lv.idx = idx;
                lv.loc = a->bracket();
                lv.type = arrT.element();
                return lv;
            }
            if (CachedFixedArray* cached = cachedFixedArrayOf(a->array)) {
                lv.kind = LV::StackArrayElem;
                lv.stackData = loadValue(ptr1(), cached->dataSlot);
                lv.stackLen = cached->lengthSlot;
                lv.stackCap = cached->capacity;
                lv.idx = idx;
                lv.loc = a->bracket();
                lv.type = arrT.element();
                return lv;
            }
            if (CachedGrowableArray* cached = cachedGrowableArrayOf(a->array)) {
                lv.kind = LV::ArrayElem;
                lv.arr = loadValue(ptr1(), cached->arrSlot);
                lv.idx = idx;
                lv.loc = a->bracket();
                lv.type = arrT.element();
                lv.arrayFixed = false;
                lv.cacheDataSlot = cached->dataSlot;
                lv.cacheLenSlot = cached->lengthSlot;
                lv.cacheCapSlot = cached->capacitySlot;
                return lv;
            }
            if (bindFixedInstanceElem(a->array, idx, lv, a->bracket())) return lv;
            lv.kind = LV::ArrayElem;
            lv.arr = lowerExpr(a->array);
            lv.idx = idx;
            lv.loc = a->bracket();
            lv.type = arrT.element();
            lv.arrayFixed = exprIsFixedArray(a->array);
            return lv;
        }
        if (auto* m = as<MemberAccessExpr>(e)) {
            if (m->kind() == MemberAccessExpr::Kind::StaticField) {
                if (!m->field) throw errorAt(m->memberName(), "无法解析的静态字段");
                lv.addr = ensureGlobal(m->field);
                lv.shared = hasAtomicInProgram_;
                lv.loc = m->memberName();
                lv.type = m->semType();
                return lv;
            }
            if (m->kind() == MemberAccessExpr::Kind::DynField) {
                lir::Value* boxed = lowerExpr(m->object);
                lir::Value* keyStr = stringAggregate(m->memberName().spell().str());
                lv.kind = LV::DynField;
                lv.dynObj = dynObjPtr(boxed);
                lv.keyData = strData0(keyStr);
                lv.keyLen = strLen(keyStr);
                lv.loc = m->memberName();
                lv.type = Type::primitive(TokEnum::type_var);
                return lv;
            }
            if (m->kind() != MemberAccessExpr::Kind::Field)
                throw errorAt(m->memberName(), "只读属性不能赋值");
            lv.addr = memberAddr(m);
            lv.shared = hasAtomicInProgram_;
            lv.loc = m->memberName();
            lv.type = m->semType();
            return lv;
        }
        throw errorAt(e, "不能赋值");
    }

    lir::Value* readLV(const LV& lv) {
        if (lv.kind == LV::Memory) {
            if (lv.shared) return sharedSlotRead(lv.addr, lv.type);
            return loadValue(lirType(lv.type), lv.addr);
        }
        if (lv.kind == LV::DynField) {
            LocScope scope(*this, lv.loc);
            return dynGetField(lv.dynObj, lv.keyData, lv.keyLen);
        }
        if (lv.kind == LV::StackArrayElem) {
            StackArray sa;
            sa.data = lv.stackData;
            sa.length = lv.stackLen;
            sa.capacity = lv.stackCap;
            sa.elem = lv.type;
            return stackArrayElemRead(sa, lv.idx, lv.loc);
        }
        // 越界/空引用诊断指向方括号，而不是整条语句。
        LocScope scope(*this, lv.loc);
        if (lv.cacheDataSlot) {
            nullCheck(lv.arr);
            lir::Type* elemTy = lirType(lv.type);
            lir::Value* data = loadValue(ptr1(), lv.cacheDataSlot);
            return loadValue(elemTy, gep(data, elemTy, {lv.idx}));
        }
        return arrayElemRead(lv.arr, lv.idx, lv.type, lv.loc);
    }

    lir::Value* addressLV(const LV& lv) {
        if (lv.kind == LV::Memory) return lv.addr;
        if (lv.kind == LV::DynField)
            throw Error("", 0, 0, "动态对象字段不能取地址作 var 实参");
        if (lv.kind == LV::StackArrayElem)
            return gep(lv.stackData, lirType(lv.type), {lv.idx});
        lir::Value* data = loadValue(ptr1(), gep(lv.arr, arrayObjTy(),
                                               {ci(i32Ty(), 0), ci(i32Ty(), 0)}));
        return gep(data, lirType(lv.type), {lv.idx});
    }

    void writeLV(const LV& lv, lir::Value* v) {
        if (lv.kind == LV::Memory) {
            if (lv.indirectVar) {
                callRuntime(hasAtomicInProgram_ ? varStoreFn() : varStoreNoAtomicFn(), {
                    addSpaceCast(lv.addr, ptr0()), varTag(v), varPayload(v)});
                return;
            }
            if (lv.shared) {
                sharedSlotWrite(lv.addr, v, lv.type, lv.loc);
                return;
            }
            // 堆对象/全局/静态字段里的引用、string 和 var 必须走写屏障，
            // 否则标记期间会出现黑→白；栈槽由 storeValueTyped 识别后直接写。
            storeValueTyped(lv.addr, v, lv.type);
            return;
        }
        if (lv.kind == LV::DynField) {
            LocScope scope(*this, lv.loc);
            lir::Value* boxed = lv.type.isVar() ? v : boxVar(v, lv.type);
            dynSetField(lv.dynObj, lv.keyData, lv.keyLen, boxed);
            return;
        }
        if (lv.kind == LV::StackArrayElem) {
            StackArray sa;
            sa.data = lv.stackData;
            sa.length = lv.stackLen;
            sa.capacity = lv.stackCap;
            sa.elem = lv.type;
            stackArrayElemWrite(sa, lv.idx, v, lv.loc);
            return;
        }
        LocScope scope(*this, lv.loc);
        arrayElemWrite(lv.arr, lv.idx, v, lv.type, lv.loc, lv.arrayFixed, lv.cacheDataSlot,
                       lv.cacheLenSlot, lv.cacheCapSlot);
    }

    // ------------------------------------------------------------------
    // 数组
    // ------------------------------------------------------------------
    static bool dimIsFixed(ExprSpan dims, size_t level) {
        return level < dims.size() && dims[level] != nullptr;
    }

    static int64_t declaredCapacity(ExprSpan dims, size_t level, size_t initCount) {
        uint64_t cap = 32;
        if (level < dims.size() && dims[level]) {
            if (auto* dl = as<LiteralExpr>(dims[level])) {
                uint64_t n = 0;
                if (parseIntegerLiteralValue(dl->loc(), n) && n > 0) cap = n;
            }
            // 定长数组的长度就是声明值，初始化元素再多也不能把长度撑大。
            return static_cast<int64_t>(cap);
        }
        while (cap < initCount) cap *= 2;
        return static_cast<int64_t>(cap);
    }

    // 分配数组对象与数据缓冲。length 直接按调用方给的初值写一次：
    // 以前固定写 0、再在 makeArray 里覆盖成 n，那条 store 是死的。
    // 需要 data 指针的调用方用 outData 取回，避免存进对象再读出来。
    //
    // cm_alloc 与 cm_alloc_array 之间必须把 obj 落根：后者可能触发 GC。
    // data 在写入 obj.data 之前也要落根，避免只活在非根 spill 里。
    lir::Value* allocArray(const Type& arrType, lir::Value* capacity,
                           lir::Value* length, const Loc& at, lir::Value** outData = nullptr) {
        const Type elem = arrType.element();
        lir::Value* obj = pinHeapRef(
            callRuntime(allocFn(), {ci(i64Ty(), 32), arrayObjDesc()}));
        lir::Value* data = callRuntime(
            allocArrayFn(), {ci(i64Ty(), elementSize(elem)), capacity, elemDesc(elem),
                             srcLocFor(at)});
        lir::Type* objTy = arrayObjTy();
        heapStoreRef(gep(obj, objTy, {ci(i32Ty(), 0), ci(i32Ty(), 0)}), data);
        storeValue(length, gep(obj, objTy, {ci(i32Ty(), 0), ci(i32Ty(), 1)}));
        storeValue(capacity, gep(obj, objTy, {ci(i32Ty(), 0), ci(i32Ty(), 2)}));
        if (outData) *outData = data;
        return obj;
    }

    void markFixedArray(lir::Value* obj) {
        // identity 低位 2 表示定长：长度不可变，追加由运行时拒绝。
        storeValue(ci(i64Ty(), 2), gep(obj, arrayObjTy(), {ci(i32Ty(), 0), ci(i32Ty(), 3)}));
    }

    lir::Value* allocArray(const Type& arrType, int64_t capacity,
                           int64_t length = 0, lir::Value** outData = nullptr) {
        return allocArray(arrType, ci(i64Ty(), static_cast<uint64_t>(capacity)),
                          ci(i64Ty(), static_cast<uint64_t>(length)), curLoc_, outData);
    }

    // 容量：字面量维用常量；运行时维（如 char buf[n]）求值后必须为正。
    // 可增长数组仍与字面量初值个数取较大，默认 32。
    lir::Value* capacityForDim(ExprSpan dims, size_t level, size_t initCount) {
        lir::Value* cap = ci(i64Ty(), static_cast<uint64_t>(declaredCapacity(dims, level, initCount)));
        if (level >= dims.size() || !dims[level] || as<LiteralExpr>(dims[level])) return cap;
        lir::Value* runtime = convert(lowerExpr(dims[level]), dims[level]->semType(),
                                      Type::integer64());
        lir::BasicBlock* good = addBlock("alen");
        condBrTo(icmp(lir::IPred::SGT, runtime, ci(i64Ty(), 0)), good, panicBlock(CM_ERR_BOUNDS));
        start(good);
        if (initCount > 0) {
            lir::BasicBlock* fits = addBlock("afit");
            condBrTo(icmp(lir::IPred::UGE, runtime, ci(i64Ty(), static_cast<uint64_t>(initCount))),
                     fits, panicBlock(CM_ERR_BOUNDS));
            start(fits);
        }
        return runtime;
    }

    lir::Value* makeArray(const Type& arrType, ExprSpan dims, size_t level, ArrayLiteralExpr* lit) {
        const Type elem = arrType.element();
        const size_t n = lit ? lit->elements().size() : 0;
        const bool fixed = dimIsFixed(dims, level);
        // 定长数组的 length 与 capacity 都等于声明长度；可增长数组的 length 从初值个数起算。
        // 数据缓冲在整段初始化期间不变：下面只往缓冲里写元素，不 append、不扩容；
        // 元素表达式也拿不到这个还没绑定到变量的新数组，所以取一次就够了。
        lir::Value* data = nullptr;
        lir::Value* cap = capacityForDim(dims, level, n);
        lir::Value* len = fixed ? cap : ci(i64Ty(), static_cast<uint64_t>(n));
        const Loc& at = fixed ? dims[level]->loc() : curLoc_;
        lir::Value* arr = allocArray(arrType, cap, len, at, (lit || fixed) ? &data : nullptr);
        if (fixed) markFixedArray(arr);
        if (!lit) return arr;
        for (size_t i = 0; i < n; ++i) {
            ExprNode* el = lit->elements()[static_cast<uint32_t>(i)];
            lir::Value* v;
            if (elem.isArray()) {
                // 多维：内层仍是字面量时递归分配；已是数组引用（变量/调用等）
                // 则直接写入外层缓冲，允许 int[][] xs = [[1], row];。
                if (auto* sub = as<ArrayLiteralExpr>(el))
                    v = makeArray(elem, dims, level + 1, sub);
                else
                    v = convert(lowerExpr(el), el->semType(), elem);
            } else {
                v = convert(lowerExpr(el), el->semType(), elem);
            }
            lir::Value* addr = gep(data, lirType(elem), {ci(i64Ty(), i)});
            storeValueTyped(addr, v, elem);
        }
        return arr;
    }

    // ------------------------------------------------------------------
    // 对象：new、字段、方法
    // ------------------------------------------------------------------
    // new C(args)：
    //   %obj = call ptr addrspace(1) @cm_alloc(i64 <字节数>, ptr null)
    //   字段清零 -> 调用构造函数（this 作为第一个实参）
    // 按源码顺序求值，再按形参槽返回。命名参数打乱书写顺序时，副作用顺序仍跟源码一致。
    std::vector<lir::Value*> lowerBoundArgs(uint32_t argc,
                                            ExprNode* const* sourceArgs,
                                            const CallArgName* names,
                                            FunctionDeclaration* d,
                                            uint32_t paramBase,
                                            bool pinHeap,
                                            bool taskVar) {
        std::vector<lir::Value*> bySlot(argc, nullptr);
        for (uint32_t i = 0; i < argc; ++i) {
            ExprNode* a = sourceArgs[i];
            const uint32_t slot = names ? names[i].slot : i;
            const Type& pt = d->paramType(slot + paramBase);
            lir::Value* v = nullptr;
            if (pt.isVar()) {
                if (taskVar) {
                    if (as<VariableExpr>(a) || as<MemberAccessExpr>(a) || as<ArrayAccessExpr>(a))
                        v = varArgumentAddress(a);
                    else
                        v = lowerExpr(a);
                } else {
                    v = varArgumentAddress(a);
                }
            } else {
                v = convert(lowerExpr(a), a->semType(), pt);
                if (pinHeap) v = pinIfHeapRef(v, pt);
            }
            bySlot[slot] = v;
        }
        return bySlot;
    }

    lir::Value* lowerNew(NewExpr* x) {
        ObjectDeclaration* cls = x->cls;
        if (!cls) throw errorAt(x->constructorName(), "无法解析的类");
        const ClassLayout& L = layoutOf(cls);
        lir::GlobalVariable* info = classInfoOf(cls);
        // 用结构体类型算字节数与对齐，而不是手数槽位。
        // 类型字保证 size >= 8，空类也有独立地址。
        const uint64_t bytes = layout_.allocSizeBytes(L.type);
        lir::Value* obj = pinHeapRef(
            callRuntime(allocFn(), {ci(i64Ty(), bytes), layoutPtr(info)}));
        // 字段清零：结构体整体存零值，保证未赋值字段是确定的 null/0。
        // 类型字紧随其后被覆盖，清零只是让字段初始值确定。
        storeValue(ctx_.getZero(L.type), obj);
        storeValue(info, gep(obj, L.type, {ci(i32Ty(), 0), ci(i32Ty(), 0)}));

        // 没有构造函数时，字段初始化器要在这里跑完（基类链 + 本类字段）。
        // 有构造函数时由构造函数在函数体之前执行同样的链，见 lowerFunctionBody。
        if (!x->ctor) emitClassInitCall(cls, obj);

        // 构造函数（如果有）按实例方法调用，this 是第一个实参。
        // 标准库构造函数第一遍被跳过，这里按需登记（与普通方法调用同一条路径）。
        if (x->ctor) {
            lir::Function* f = calleeOf(x->ctor, x->constructorName());
            std::vector<lir::Value*> ops;
            ops.push_back(f);
            ops.push_back(obj);
            auto bound = lowerBoundArgs(x->argc, x->arguments().p, x->argNames(),
                                        x->ctor, 0, false, false);
            for (lir::Value* v : bound) ops.push_back(v);
            emit(lir::Opcode::Call, voidTy(), ops);
            noteGcBoundary();
            emitExcCheck();
        } else if (x->arguments().size() == 1) {
            // 异常类的隐式构造：`new RuntimeError("...")` 的 message 直接写进
            // 基类字段。语义层已限定「无构造方法的异常类最多接受一个 string」。
            VarDeclarator* messageField = nullptr;
            for (ObjectDeclaration* c = cls; c && !messageField; c = baseOfClass(c)) {
                for (Node* member : c->body) {
                    auto* field = as<VarDeclarator>(member);
                    if (field && !field->isStatic && field->name().spell() == "message") {
                        messageField = field;
                        break;
                    }
                }
            }
            if (messageField) {
                lir::Value* text = convert(lowerExpr(x->arguments()[0]),
                                           x->arguments()[0]->semType(), Type::str());
                storeStringValue(fieldPtr(obj, messageField->owner, messageField), text);
            }
        }
        if (FunctionDeclaration* fin = finalizeMethodOf(cls)) {
            // 生成与 finalize 方法匹配的 CmTaskFn 包装；holder 对象作为任务
            // 参数，第 0 个字指向目标对象。真正回调在 GC 线程外派发。
            TaskLaunchSpec& spec = ensureTaskSpec(fin, true);
            lir::Value* fnPtr = castTo(lir::Opcode::BitCast, spec.wrapper, ptr0());
            emit(lir::Opcode::Call, voidTy(),
                 {finalizerAttachFn(), asPtr0(obj), fnPtr});
            noteGcBoundary();
        }
        return obj;
    }

    // x is T
    //   T 为 null         -> x == null
    //   T 为类名          -> cm_is_instance(x, &T_info)：空引用为 false，
    //                        不匹配为 false，不抛异常（与 (T) 的「失败即报错」互补）
    lir::Value* lowerTypeTest(TypeTestExpr* x) {
        lir::Value* v = lowerExpr(x->value);
        const Type src = x->value->semType();
        (void)src;
        const Type target = Type::fromToken(x->target(), 0);
        if (src.isVar()) {
            lir::Value* tag = varTag(v);
            if (x->target().tokenType() == TokEnum::NULL_VALUE)
                return varIsNull(v);
            // meta 低 8 位是 Kind；string 还会带 ShortString/Reference 等表示位，
            // 不能拿整段 meta 和裸 kind 比。
            lir::Value* kindBits = varKindBits(tag);
            if (int category = varCategoryName(x->target())) {
                if (category == 1) return varKindBetween(kindBits, kKindI8, kKindU64);
                if (category == 2) return varKindBetween(kindBits, kKindF32, kKindF64);
                return varKindBetween(kindBits, kKindI8, kKindF64);
            }
            const uint64_t kind = varKindTag(target);
            if (kind == UINT64_MAX) throw errorAt(x, "is 仅支持标量、string 或 null");
            return icmp(lir::IPred::EQ, kindBits, ci(i64Ty(), kind & 0xff));
        }
        if (x->target().tokenType() == TokEnum::NULL_VALUE) {
            // 前端只允许 var / 类 / 数组 / null 做 is null，都是单字引用。
            return icmp(lir::IPred::EQ, v, nullPtr(ptr1()));
        }
        ObjectDeclaration* cls = classOfType(target);
        if (!cls) throw errorAt(x, "is 后需要类名：" + target.toString());
        lir::Value* asPtr = addSpaceCast(v, ptr0());
        lir::Value* r = callRuntime(isInstanceFn(), {asPtr, classInfoValue(cls)});
        return icmp(lir::IPred::NE, r, ci(i64Ty(), 0));
    }

    // this 表达式：从槽里读出当前对象。
    lir::Value* currentThis(ExprNode* at) {
        if (capturedThis_) return capturedThis_;
        if (!thisSlot_) throw errorAt(at, "this 只能用在实例方法中");
        return loadValue(ptr1(), thisSlot_);
    }

    // 裸字段名（方法里直接写 f）一定属于当前方法所在的类；
    // 用派生类布局找字段，跨模块也不依赖类名表。
    ObjectDeclaration* currentFieldOwner(VarDeclarator* field) {
        // 字段初始化器没有 FunctionDeclaration，靠 curClass_ 定类。
        if (curClass_) return curClass_;
        if (curDecl_ && curDecl_->owner) return curDecl_->owner;
        return enclosingObject(field);
    }

    // 字段地址。两类绑定：
    //   this.f     -> 直接用 this
    //   其它 .f    -> 由调用方给出对象
    lir::Value* memberAddr(MemberAccessExpr* m) {
        if (!m->field || !m->owner) throw errorAt(m->memberName(), "无法解析的字段");
        // 非逃逸局部对象：字段就是帧里的独立槽，不需要对象基址和空检查。
        auto* v = as<VariableExpr>(m->object);
        if (v && v->binding() == VariableExpr::Binding::Local) {
            auto found = stackObjects_.find(v->decl);
            if (found != stackObjects_.end()) {
                auto field = found->second.fields.find(m->field);
                if (field == found->second.fields.end())
                    throw errorAt(m, "内部错误: 栈对象字段布局缺失");
                return field->second;
            }
        }
        // this 一定非空：构造函数拿的是 new 刚分配的对象，方法调用方已检查过接收者。
        // 再查一次会让每个字段访问都多一条分支，而它永远成立。
        if (auto* v = as<VariableExpr>(m->object)) {
            if (v->binding() == VariableExpr::Binding::This)
                return fieldPtr(currentThis(m), m->owner, m->field);
        }
        lir::Value* obj = lowerExpr(m->object);
        nullCheckExpr(obj, m->object);
        return fieldPtr(obj, m->owner, m->field);
    }

    lir::Value* varArgumentAddress(ExprNode* e) {
        if (e->semType().isVar() &&
            (as<VariableExpr>(e) || as<MemberAccessExpr>(e) || as<ArrayAccessExpr>(e))) {
            LV lv = lowerLValue(e);
            if (lv.type.isVar()) return addSpaceCast(addressLV(lv), ptr2());
        }
        lir::Value* value = lowerExpr(e);
        if (!e->semType().isVar()) value = boxVar(value, e->semType());
        lir::Value* slot = entryAlloca(ctx_.varTy());
        storeValue(value, slot);
        return addSpaceCast(slot, ptr2());
    }

    // 收集声明类及其子类里同名同签名的方法实现（用于虚分派）。
    std::vector<std::pair<ObjectDeclaration*, FunctionDeclaration*>>
    virtualImpls(FunctionDeclaration* method) {
        std::vector<std::pair<ObjectDeclaration*, FunctionDeclaration*>> out;
        if (!method || !method->owner || method->isStatic || method->isConstructor)
            return out;
        const std::string want = method->name().spell().str();
        auto sameSig = [&](FunctionDeclaration* a, FunctionDeclaration* b) {
            if (a->nparams != b->nparams) return false;
            if (a->resultType() != b->resultType()) return false;
            for (size_t i = 0; i < a->nparams; ++i)
                if (a->paramType(i) != b->paramType(i)) return false;
            return true;
        };
        auto isDerivedFrom = [&](ObjectDeclaration* cls, ObjectDeclaration* base) {
            for (int hop = 0; cls && hop < 64; ++hop) {
                if (cls == base) return true;
                cls = cls->baseClass;
            }
            return false;
        };
        std::unordered_set<ObjectDeclaration*> seen;
        auto consider = [&](ObjectDeclaration* cls) {
            if (!cls || !seen.insert(cls).second) return;
            if (!isDerivedFrom(cls, method->owner)) return;
            for (Node* n : cls->body) {
                auto* m = as<FunctionDeclaration>(n);
                if (!m || m->isStatic || m->isConstructor) continue;
                if (m->name().spell().str() != want) continue;
                if (!sameSig(m, method)) continue;
                out.push_back({cls, m});
            }
        };
        for (auto& e : Helper::pkg) {
            if (!e.second) continue;
            for (const auto& item : e.second->classTable)
                if (item.second) consider(item.second);
        }
        if (Parser* p = Helper::contextParser()) {
            for (const auto& item : p->classTable)
                if (item.second) consider(item.second);
        }
        return out;
    }

    // 实例方法：按接收者 word0 的 CmClassInfo* 做虚分派（与 native-backend 一致）。
    lir::Value* lowerMethodCall(CallExpr* c, MemberAccessExpr* member) {
        FunctionDeclaration* d = c->function;
        if (!d) throw errorAt(c->parenToken(), "无法解析的被调方法");

        lir::Value* recv;
        if (auto* v = as<VariableExpr>(member->object)) {
            if (v->binding() == VariableExpr::Binding::This) recv = currentThis(c);
            else recv = lowerExpr(member->object);
        } else {
            recv = lowerExpr(member->object);
        }
        nullCheckExpr(recv, member->object);
        recv = pinIfHeapRef(recv, member->object->semType());

        std::vector<lir::Value*> argVals;
        argVals.push_back(recv);
        auto bound = lowerBoundArgs(c->argc, c->arguments().p, c->argNames(), d, 0, true, false);
        for (lir::Value* v : bound) argVals.push_back(v);

        auto impls = virtualImpls(d);
        auto emitCall = [&](FunctionDeclaration* target) -> lir::Value* {
            lir::Function* f = calleeOf(target, c->parenToken());
            std::vector<lir::Value*> ops;
            ops.push_back(f);
            ops.insert(ops.end(), argVals.begin(), argVals.end());
            lir::Value* r = emit(lir::Opcode::Call, mod_->fnTypeOf(f)->returnType(), ops);
            noteGcBoundary();
            refreshAllGrowableCaches();
            return pinIfHeapRef(r, target->resultType());
        };
        auto finish = [&](lir::Value* r) -> lir::Value* {
            // 与 lowerCall 一致：方法返回后立刻检查 pending（含非虚早退路径）。
            LocScope callLoc(*this, callLocOf(c));
            emitExcCheck();
            return r;
        };

        // 无覆写：直接调静态解析结果。
        if (impls.size() <= 1) return finish(emitCall(d));

        lir::Type* retTy = lirType(d->resultType());
        const bool isVoid = d->resultType().isVoid();
        lir::Value* retSlot = isVoid ? nullptr : entryAlloca(retTy);
        lir::BasicBlock* done = addBlock("vdone");
        // 沿运行时类的 base 链向上找「定义了该方法」的最近类。
        lir::Value* infoSlot = entryAlloca(ptr0());
        storeValue(loadValue(ptr0(), addSpaceCast(recv, ptr0())), infoSlot);
        lir::BasicBlock* head = addBlock("vhead");
        jumpTo(head);
        start(head);
        lir::Value* info = loadValue(ptr0(), infoSlot);
        lir::Value* hasInfo = icmp(lir::IPred::NE, info, nullPtr(ptr0()));
        lir::BasicBlock* body = addBlock("vbody");
        lir::BasicBlock* fallback = addBlock("vdef");
        condBrTo(hasInfo, body, fallback);
        start(body);
        lir::BasicBlock* cont = addBlock("vcont");
        for (auto& impl : impls) {
            lir::BasicBlock* hit = addBlock("vhit");
            lir::BasicBlock* next = addBlock("vnext");
            lir::Value* eq = icmp(lir::IPred::EQ, info, classInfoValue(impl.first));
            condBrTo(eq, hit, next);
            start(hit);
            lir::Value* r = emitCall(impl.second);
            if (retSlot) storeValue(r, retSlot);
            jumpTo(done);
            start(next);
        }
        jumpTo(cont);
        start(cont);
        // CmClassInfo.base 是结构体第 1 个字段（第 0 个是 layout）。
        lir::Value* basePtr = loadValue(
            ptr0(), gep(info, classInfoTy(), {ci(i32Ty(), 0), ci(i32Ty(), 1)}));
        storeValue(basePtr, infoSlot);
        jumpTo(head);
        start(fallback);
        {
            lir::Value* r = emitCall(d);
            if (retSlot) storeValue(r, retSlot);
            jumpTo(done);
        }
        start(done);
        return finish(retSlot ? loadValue(retTy, retSlot) : nullptr);
    }

    // ------------------------------------------------------------------
    // 表达式
    // ------------------------------------------------------------------
    lir::Value* lowerExpr(ExprNode* e) {
        if (!e) return nullptr;
        LocScope locScope(*this, e->loc());
        switch (e->tag) {
            case NodeKind::LiteralExpr: return lowerLiteral(static_cast<LiteralExpr*>(e));
            case NodeKind::VariableExpr: return lowerVariable(static_cast<VariableExpr*>(e));
            case NodeKind::BinaryExpr: return lowerBinary(static_cast<BinaryExpr*>(e));
            case NodeKind::UnaryExpr: return lowerUnary(static_cast<UnaryExpr*>(e));
            case NodeKind::PostfixExpr: return lowerPostfix(static_cast<PostfixExpr*>(e));
            case NodeKind::CallExpr: return lowerCall(static_cast<CallExpr*>(e));
            case NodeKind::ArrayAccessExpr: return lowerIndex(static_cast<ArrayAccessExpr*>(e));
            case NodeKind::ArraySliceExpr: return lowerSlice(static_cast<ArraySliceExpr*>(e));
            case NodeKind::ArrayAppendExpr:
                throw errorAt(e, "追加写法 a[] 只能作为赋值左侧");
            case NodeKind::MemberAccessExpr: return lowerMember(static_cast<MemberAccessExpr*>(e));
            case NodeKind::TernaryExpr: return lowerTernary(static_cast<TernaryExpr*>(e));
            case NodeKind::ArrayLiteralExpr:
                return makeArray(e->semType(), ExprSpan{}, 0, static_cast<ArrayLiteralExpr*>(e));
            case NodeKind::ObjectLiteralExpr:
                return lowerObjectLiteral(static_cast<ObjectLiteralExpr*>(e));
            case NodeKind::TypeCastExpr: {
                auto* c = static_cast<TypeCastExpr*>(e);
                const Type& from = c->expr->semType();
                const Type& to = c->semType();
                // 向上转换（目标是源的基类或同类）只是换个静态类型，零开销。
                // 向下转换要读对象 word 0 的类描述并沿 base 链核对，
                // 失败时报 RuntimeError（CM_ERR_BAD_CAST）；空引用保持为空。
                if (from.isClass() && to.isClass() && from != to) {
                    ObjectDeclaration* toCls = classOfType(to);
                    ObjectDeclaration* fromCls = classOfType(from);
                    if (toCls && fromCls && !isBaseOrSame(toCls, fromCls)) {
                        lir::Value* obj = lowerExpr(c->expr);
                        lir::Value* asPtr = addSpaceCast(obj, ptr0());
                        lir::Value* checked = callRuntime(
                            castCheckFn(), {asPtr, classInfoValue(toCls), nullPtr(ptr0())});
                        return addSpaceCast(checked, ptr1());
                    }
                }
                return convert(lowerExpr(c->expr), from, to);
            }
            case NodeKind::NewExpr: return lowerNew(static_cast<NewExpr*>(e));
            case NodeKind::LambdaExpr: return lowerLambda(static_cast<LambdaExpr*>(e));
            case NodeKind::TypeTestExpr: return lowerTypeTest(static_cast<TypeTestExpr*>(e));
            case NodeKind::AwaitExpr:
                return lowerTaskCall(static_cast<CallExpr*>(static_cast<AwaitExpr*>(e)->call), true);
            case NodeKind::VarDeclarator:
                throw errorAt(e, "声明不能当作表达式使用");
            default:
                throw errorAt(e, unsupportedReason(e));
        }
    }

    lir::Value* lowerLiteral(LiteralExpr* x) {
        const Type& type = x->semType();
        switch (x->tokenType()) {
            case TokEnum::NULL_VALUE:
                return zeroVal(type);
            case TokEnum::STR_STRING:
                return stringAggregate(x->spell().str());
            case TokEnum::CHAR: {
                const std::string s = x->spell().str();
                const int8_t c = s.empty() ? 0 : static_cast<int8_t>(s[0]);
                return ci(i8Ty(), static_cast<uint64_t>(static_cast<int64_t>(c)));
            }
            case TokEnum::WCHAR:
                return ci(i32Ty(), decodeFirstCodepoint(x->spell().str()));
            case TokEnum::NUM_DOUBLE: {
                try {
                    return cf64(std::stod(x->spell().str()));
                } catch (...) {
                    throw errorAt(x, "无法解析的浮点字面量");
                }
            }
            default: {
                uint64_t value = 0;
                if (!parseIntegerLiteralValue(x->loc(), value))
                    throw errorAt(x, "无法解析的整数字面量");
                return ci(lirType(type), value);
            }
        }
    }

    lir::Value* lowerVariable(VariableExpr* x) {
        switch (x->binding()) {
            case VariableExpr::Binding::BoolLiteral:
                return ci(i1Ty(), x->boolValue() ? 1 : 0);
            case VariableExpr::Binding::This:
                return currentThis(x);
            case VariableExpr::Binding::Field: {
                // 裸字段名（方法里直接写 f 而不是 this.f）等价于 this.f；
                // 但静态字段是全局变量，没有 this 也成立。
                if (!x->decl) throw errorAt(x, "无法解析的字段 " + x->spell().str());
                if (x->decl->isStatic) {
                    lir::Value* addr = ensureGlobal(x->decl);
                    if (hasAtomicInProgram_) return sharedSlotRead(addr, x->semType());
                    return loadValue(lirType(x->semType()), addr);
                }
                ObjectDeclaration* owner = currentFieldOwner(x->decl);
                lir::Value* addr = fieldPtr(currentThis(x), owner, x->decl);
                if (hasAtomicInProgram_) return sharedSlotRead(addr, x->semType());
                return loadValue(lirType(x->semType()), addr);
            }
            default:
                return readLV(lowerLValue(x));
        }
    }

    lir::Value* lowerPostfix(PostfixExpr* x) {
        return incdec(x->left, x->opKind() == TokEnum::ADD_ADD, false);
    }

    lir::Value* incdec(ExprNode* target, bool increment, bool prefix) {
        if (isConstWriteTarget(target)) return lowerConstWrite(target);
        LV lv = lowerLValue(target);
        lir::Value* old = readLV(lv);
        lir::Value* saved = old;
        lir::Value* updated;
        if (lv.type.isFloat()) {
            lir::Type* ft = lirType(lv.type);
            lir::Value* one = lv.type.kind == TokEnum::type_double ? cf64(1.0) : cf64(1.0);
            if (ft == f32Ty()) {
                float f = 1.0f;
                uint32_t bits;
                std::memcpy(&bits, &f, sizeof(bits));
                one = ctx_.getFpBits(f32Ty(), bits);
            }
            updated = binOp(increment ? lir::Opcode::FAdd : lir::Opcode::FSub, old, one);
        } else if (lv.type.isVar()) {
            // 加上 int 1，结果按 C 的提升规则留下。int8 的 var 自增后变成 int。
            lir::Value* one = boxVar(ci(i32Ty(), 1), Type::integer());
            updated = emitVarBinop(old, one, increment ? 0 : 1);
        } else {
            Type pt = integerPromote(lv.type);
            lir::Value* wide = convert(old, lv.type, pt);
            lir::Value* raw = binOp(increment ? lir::Opcode::Add : lir::Opcode::Sub, wide,
                                    ci(lirType(pt), 1));
            updated = convert(raw, pt, lv.type);
        }
        writeLV(lv, updated);
        return prefix ? updated : saved;
    }

    lir::Value* lowerUnary(UnaryExpr* x) {
        TokEnum op = x->opKind();
        if (op == TokEnum::ADD_ADD || op == TokEnum::MIN_MIN) {
            return incdec(x->operand, op == TokEnum::ADD_ADD, true);
        }
        const Type& t = x->semType();
        if (op == TokEnum::MIN) {
            if (auto* lit = as<LiteralExpr>(x->operand)) {
                TokEnum tok = lit->tokenType();
                if (tok != TokEnum::NUM_DOUBLE && tok != TokEnum::CHAR &&
                    tok != TokEnum::WCHAR && tok != TokEnum::STR_STRING &&
                    tok != TokEnum::NULL_VALUE) {
                    uint64_t mag = 0;
                    if (!parseIntegerLiteralValue(lit->loc(), mag))
                        throw errorAt(x, "无法解析的整数字面量");
                    return ci(lirType(t), static_cast<uint64_t>(0 - mag));
                }
            }
        }
        lir::Value* v = lowerExpr(x->operand);
        const Type& ot = x->operand->semType();
        if (ot.isVar() && (op == TokEnum::ADD || op == TokEnum::MIN || op == TokEnum::TILDE)) {
            // +v 是 v + 0，-v 是 0 - v，~v 是 v ^ -1。0 和 -1 都是 int，提升规则与 C 相同。
            if (op == TokEnum::ADD) {
                return emitVarBinop(v, boxVar(ci(i32Ty(), 0), Type::integer()), 0);
            }
            if (op == TokEnum::MIN) {
                return emitVarBinop(boxVar(ci(i32Ty(), 0), Type::integer()), v, 1);
            }
            return emitVarBinop(v, boxVar(ci(i32Ty(), static_cast<uint64_t>(int32_t{-1})), Type::integer()), 7);
        }
        switch (op) {
            case TokEnum::NOT: {
                lir::Value* tr = truth(v, ot);
                return binOp(lir::Opcode::Xor, tr, ci(i1Ty(), 1));
            }
            case TokEnum::TILDE: {
                lir::Value* a = convert(v, ot, t);
                if (t.isFloat()) throw errorAt(x, "浮点不能按位取反");
                return binOp(lir::Opcode::Xor, a, ci(a->type(), ~static_cast<uint64_t>(0)));
            }
            case TokEnum::ADD:
                return convert(v, ot, t);
            case TokEnum::MIN: {
                lir::Value* a = convert(v, ot, t);
                if (t.isFloat()) {
                    return emit(lir::Opcode::FNeg, lirType(t), {a});
                }
                return binOp(lir::Opcode::Sub, ci(lirType(t), 0), a);
            }
            default:
                throw errorAt(x, "暂不支持的一元运算");
        }
    }

    lir::IPred condFor(TokEnum op, bool unsign) {
        switch (op) {
            case TokEnum::EQ: return lir::IPred::EQ;
            case TokEnum::NOT_EQ: return lir::IPred::NE;
            case TokEnum::LT: return unsign ? lir::IPred::ULT : lir::IPred::SLT;
            case TokEnum::LE: return unsign ? lir::IPred::ULE : lir::IPred::SLE;
            case TokEnum::GT: return unsign ? lir::IPred::UGT : lir::IPred::SGT;
            default: return unsign ? lir::IPred::UGE : lir::IPred::SGE;
        }
    }

    lir::FPred fcondFor(TokEnum op) {
        switch (op) {
            case TokEnum::EQ: return lir::FPred::OEQ;
            case TokEnum::NOT_EQ: return lir::FPred::UNE;   // IEEE：NaN != NaN 为 true
            case TokEnum::LT: return lir::FPred::OLT;
            case TokEnum::LE: return lir::FPred::OLE;
            case TokEnum::GT: return lir::FPred::OGT;
            default: return lir::FPred::OGE;
        }
    }

    bool isCompare(TokEnum op) {
        return op == TokEnum::EQ || op == TokEnum::NOT_EQ || op == TokEnum::LT ||
               op == TokEnum::GT || op == TokEnum::LE || op == TokEnum::GE;
    }

    lir::Value* lowerCompare(BinaryExpr* x) {
        TokEnum op = x->opKind();
        const Type& lt = x->left->semType();
        const Type& rt = x->right->semType();
        if (isStr(lt) && isStr(rt)) {
            lir::Value* l = lowerExpr(x->left);
            lir::Value* r = lowerExpr(x->right);
            if (op == TokEnum::EQ || op == TokEnum::NOT_EQ) {
                lir::Value* eq = callRuntime(
                    strEqFn(), {strData0(l), strLen(l), strData0(r), strLen(r)});
                lir::Value* isEq = icmp(lir::IPred::NE, eq, ci(i32Ty(), 0));
                return op == TokEnum::EQ ? isEq : binOp(lir::Opcode::Xor, isEq, ci(i1Ty(), 1));
            }
            lir::Value* c = callRuntime(
                strCmpFn(), {strData0(l), strLen(l), strData0(r), strLen(r)});
            return icmp(condFor(op, false), c, ci(i32Ty(), 0));
        }
        // 与 null 比较：只看引用/数据指针。
        if (lt.isNull() || rt.isNull()) {
            if (op != TokEnum::EQ && op != TokEnum::NOT_EQ)
                throw errorAt(x, "只能与 null 比较相等性");
            const bool leftNull = lt.isNull();
            ExprNode* objExpr = leftNull ? x->right : x->left;
            const Type& objT = objExpr->semType();
            lir::Value* obj = lowerExpr(objExpr);
            lir::Value* p;
            if (isStr(objT)) p = strData(obj);
            else if (objT.isVar()) {
                lir::Value* isNull = varIsNull(obj);
                return op == TokEnum::EQ ? isNull
                                         : binOp(lir::Opcode::Xor, isNull, ci(i1Ty(), 1));
            }
            else if (isArr(objT) || objT.isClass() || objT.isCptr() || objT.isFunction()) p = obj;
            else throw errorAt(x, "只能把引用类型与 null 比较");
            lir::Value* isNull = icmp(lir::IPred::EQ, p, nullPtr(p->type()));
            return op == TokEnum::EQ ? isNull : binOp(lir::Opcode::Xor, isNull, ci(i1Ty(), 1));
        }
        // var 与对象、数组混比时要先装箱再按标签比较，不能把 var 当指针。
        if (lt.isVar() || rt.isVar()) {
            // var == 静态 / 关系比较：装箱后走 cm_var_binop，结果 bool。
            auto code = [&]() -> int32_t {
                switch (op) {
                    case TokEnum::LT: return 10;
                    case TokEnum::LE: return 11;
                    case TokEnum::GT: return 12;
                    case TokEnum::GE: return 13;
                    case TokEnum::EQ: return 14;
                    case TokEnum::NOT_EQ: return 15;
                    default: return -1;
                }
            }();
            if (code < 0) throw errorAt(x, "var 不支持该比较");
            lir::Value* lv = lowerExpr(x->left);
            lir::Value* rv = lowerExpr(x->right);
            if (!lt.isVar()) lv = boxVar(lv, lt);
            if (!rt.isVar()) rv = boxVar(rv, rt);
            lir::Value* boxed = emitVarBinop(lv, rv, code);
            lir::Value* bit = icmp(lir::IPred::NE, varPayload(boxed), ci(i64Ty(), 0));
            // 比较的语义类型是 bool，直接交回 i1。若语义层仍标成 var，再装箱。
            if (x->semType().isVar()) return boxVar(bit, Type::boolean());
            return bit;
        }
        if (isArr(lt) || isArr(rt)) {
            if (op != TokEnum::EQ && op != TokEnum::NOT_EQ)
                throw errorAt(x, "数组只能比较相等性");
            lir::Value* l = lowerExpr(x->left);
            lir::Value* r = lowerExpr(x->right);
            return icmp(op == TokEnum::EQ ? lir::IPred::EQ : lir::IPred::NE, l, r);
        }
        // 类实例按引用身份比较，等价于指针相等。
        if (lt.isClass() || rt.isClass() || lt.isCptr() || rt.isCptr() || lt.isFunction() || rt.isFunction()) {
            if (op != TokEnum::EQ && op != TokEnum::NOT_EQ)
                throw errorAt(x, "类实例只能比较相等性");
            lir::Value* l = lowerExpr(x->left);
            lir::Value* r = lowerExpr(x->right);
            return icmp(op == TokEnum::EQ ? lir::IPred::EQ : lir::IPred::NE, l, r);
        }
        if (lt.isFloat() || rt.isFloat()) {
            Type ct = usualArithmetic(lt, rt);
            lir::Value* a = convert(lowerExpr(x->left), lt, ct);
            lir::Value* b = convert(lowerExpr(x->right), rt, ct);
            return fcmp(fcondFor(op), a, b);
        }
        // 参与整型比较的类型：isNumeric()（整数 + 浮点，但浮点上面已分支）
        // 再加上 wchar。
        //
        // 必须显式带上 wchar：`isNumeric()` 的定义是 isInteger() || isFloat()，
        // 而 isInteger() **不含** wchar（wchar 在 IR 里是 i32，char 是 i8）。
        // 语义层是允许 `wchar` 与 `char` 比较的（见 SemExpr 的相等/关系比较：
        // isWchar/isChar 两两放行），所以这里若不做类型统一，就会把 i32 与 i8
        // 直接喂给 icmp，产出 `icmp 操作数类型不匹配: i32 vs i8` 的非法 IR。
        // `string[i] == 'x'` 是最常见的触发方式。
        // usualArithmetic 对 wchar/char 会给出 int（i32），正是我们要的宽度。
        const bool lCmpInt = lt.isNumeric() || lt.isWchar();
        const bool rCmpInt = rt.isNumeric() || rt.isWchar();
        bool unsign = false;
        Type ct = Type::integer();
        if (lCmpInt && rCmpInt) {
            ct = usualArithmetic(lt, rt);
            unsign = unsignedCompare(ct);
        } else {
            ct = Type::integer64();
        }
        lir::Value* a = (lCmpInt && rCmpInt)
                            ? convert(lowerExpr(x->left), lt, ct)
                            : lowerExpr(x->left);
        lir::Value* b = (lCmpInt && rCmpInt)
                            ? convert(lowerExpr(x->right), rt, ct)
                            : lowerExpr(x->right);
        return icmp(condFor(op, unsign), a, b);
    }

    lir::Opcode arithOp(TokEnum op, const Type& ct) {
        const bool flt = ct.isFloat();
        const bool uns = ct.isUnsigned() || ct.isWchar();
        switch (op) {
            case TokEnum::ADD: return flt ? lir::Opcode::FAdd : lir::Opcode::Add;
            case TokEnum::MIN: return flt ? lir::Opcode::FSub : lir::Opcode::Sub;
            case TokEnum::MUL: return flt ? lir::Opcode::FMul : lir::Opcode::Mul;
            case TokEnum::DIV: return flt ? lir::Opcode::FDiv : (uns ? lir::Opcode::UDiv : lir::Opcode::SDiv);
            case TokEnum::MOD:
                if (flt) throw Error("", 0, 0, "浮点不能取模");
                return uns ? lir::Opcode::URem : lir::Opcode::SRem;
            case TokEnum::AND: return lir::Opcode::And;
            case TokEnum::OR: return lir::Opcode::Or;
            case TokEnum::XOR: return lir::Opcode::Xor;
            default: break;
        }
        throw Error("", 0, 0, "内部错误: 不是算术运算");
    }

    lir::Value* arith(TokEnum op, lir::Value* a, lir::Value* b, const Type& ct) {
        lir::Opcode o = arithOp(op, ct);
        // 语言约定：浮点除数为 ±0 时结果是 +0（覆盖 0/0、NaN/0 等 IEEE 例外）。
        if (o == lir::Opcode::FDiv) {
            lir::Type* ty = lirType(ct);
            lir::Value* zero = ty == f32Ty() ? ctx_.getFpBits(f32Ty(), 0) : cf64(0.0);
            lir::Value* divisorZero = fcmp(lir::FPred::OEQ, b, zero);
            return selectValue(divisorZero, zero, binOp(o, a, b));
        }
        // 旧后端的语言语义：除数为 0 时商和余数都是 0；有符号 INT_MIN / -1 回绕。
        // 除零在 LLVM 里是立即 UB（不只是 poison），所以先把除数 0/-1 换成 1 再除，
        // 再把结果 select 回语言语义。
        if (o == lir::Opcode::SDiv || o == lir::Opcode::UDiv ||
            o == lir::Opcode::SRem || o == lir::Opcode::URem) {
            lir::Type* ty = lirType(ct);
            lir::Value* zero = ci(ty, 0);
            lir::Value* one = ci(ty, 1);
            lir::Value* divisorZero = icmp(lir::IPred::EQ, b, zero);
            lir::Value* bad = divisorZero;
            lir::Value* minusOne = nullptr;
            if (o == lir::Opcode::SDiv || o == lir::Opcode::SRem) {
                minusOne = icmp(lir::IPred::EQ, b, ci(ty, static_cast<uint64_t>(-1)));
                bad = binOp(lir::Opcode::Or, divisorZero, minusOne);
            }
            lir::Value* divisor = selectValue(bad, one, b);
            lir::Value* safe = binOp(o, a, divisor);
            if (o == lir::Opcode::SDiv)
                safe = selectValue(minusOne, binOp(lir::Opcode::Sub, zero, a), safe);
            return selectValue(divisorZero, zero, safe);
        }
        // 有符号溢出按补码回绕，不标 nsw。
        return binOp(o, a, b);
    }

    lir::Value* shiftAmount(lir::Value* amt, const Type& ct) {
        lir::Type* opTy = lirType(ct);
        lir::Value* a = amt;
        if (a->type() != i64Ty()) a = intCast(a, Type::integer64(), i64Ty());
        if (opTy->bits() != 64) a = castTo(lir::Opcode::Trunc, a, opTy);
        // 旧后端在 64 位槽里移位、硬件按 63 掩码。这里按目标位宽掩码，
        // 语义更明确，也避免 LLVM 对超宽位移产生 poison。
        return binOp(lir::Opcode::And, a, ci(opTy, opTy->bits() - 1));
    }

    lir::Value* emitVarBinop(lir::Value* lv, lir::Value* rv, int32_t code) {
        lir::Value* buf = entryAlloca(ctx_.varTy());
        callRuntime(varBinopFn(),
                    {addSpaceCast(buf, ptr0()), varTag(lv), varPayload(lv),
                     varTag(rv), varPayload(rv), ci(i32Ty(), static_cast<uint64_t>(code)),
                     srcLocFor(curLoc_)});
        noteStackRootWrite(buf);
        return loadValue(ctx_.varTy(), buf);
    }

    lir::Value* lowerBinary(BinaryExpr* x) {
        TokEnum op = x->opKind();
        if (op == TokEnum::ASSIGN) return lowerAssign(x);
        if (op == TokEnum::TILDE) return lowerConcat(x);
        if (op == TokEnum::AND_AND || op == TokEnum::OR_OR) return lowerShortCircuit(x);
        if (isCompare(op)) return lowerCompare(x);
        if (op == TokEnum::ADD_ASS || op == TokEnum::MIN_ASS || op == TokEnum::MUL_ASS ||
            op == TokEnum::DIV_ASS || op == TokEnum::MOD_ASS || op == TokEnum::AND_ASS ||
            op == TokEnum::OR_ASS || op == TokEnum::XOR_ASS || op == TokEnum::TILDE_ASS ||
            op == TokEnum::SHL_ASS || op == TokEnum::SHR_ASS) {
            return lowerCompound(x);
        }
        const Type& lt = x->left->semType();
        const Type& rt = x->right->semType();
        // 两侧都是 var 时结果类型仍是 var，必须交给 cm_var_binop（opcode 8/9）。
        // 在这里按整数截断会把 var 结构体当成整数，IR 验证报位宽错误。
        if ((op == TokEnum::SH_L || op == TokEnum::SH_R) && !x->semType().isVar()) {
            const Type& ct = x->semType();
            lir::Value* a = convert(lowerExpr(x->left), lt, ct);
            lir::Value* amount = convert(lowerExpr(x->right), rt, Type::integer64());
            amount = shiftAmount(amount, ct);
            bool uns = ct.isUnsigned() || ct.isWchar();
            lir::Opcode o = op == TokEnum::SH_L ? lir::Opcode::Shl
                                                 : (uns ? lir::Opcode::LShr : lir::Opcode::AShr);
            return binOp(o, a, amount);
        }
        Type ct = x->semType();
        if (lt.isVar() || rt.isVar()) {
            // var 参与运算：两侧装箱后交给 cm_var_binop；一侧静态时先包装。
            auto binopCode = [&]() -> int32_t {
                switch (op) {
                    case TokEnum::ADD: return 0;
                    case TokEnum::MIN: return 1;
                    case TokEnum::MUL: return 2;
                    case TokEnum::DIV: return 3;
                    case TokEnum::MOD: return 4;
                    case TokEnum::AND: return 5;
                    case TokEnum::OR: return 6;
                    case TokEnum::XOR: return 7;
                    case TokEnum::SH_L: return 8;
                    case TokEnum::SH_R: return 9;
                    default: return -1;
                }
            };
            // 比较已在 lowerCompare；此处处理算术。结果为 var 时走运行时；
            // 结果为静态数值时：把 var 断言成另一侧类型再算。
            if (ct.isVar() || (lt.isVar() && rt.isVar())) {
                int32_t code = binopCode();
                if (code < 0) throw errorAt(x, "var 不支持该运算");
                lir::Value* lv = lowerExpr(x->left);
                lir::Value* rv = lowerExpr(x->right);
                if (!lt.isVar()) lv = boxVar(lv, lt);
                if (!rt.isVar()) rv = boxVar(rv, rt);
                lir::Value* boxed = emitVarBinop(lv, rv, code);
                if (ct.isVar()) return boxed;
                return unboxVar(boxed, ct);
            }
            // var + int → int：按结果类型取出 var。
            lir::Value* a = convert(lowerExpr(x->left), lt, ct);
            lir::Value* b = convert(lowerExpr(x->right), rt, ct);
            return arith(op, a, b, ct);
        }
        if (isStr(lt) || isStr(rt) || isArr(lt) || isArr(rt))
            throw errorAt(x, "运算不支持字符串/数组: " + ct.toString());
        lir::Value* a = convert(lowerExpr(x->left), lt, ct);
        lir::Value* b = convert(lowerExpr(x->right), rt, ct);
        return arith(op, a, b, ct);
    }

    lir::Value* lowerShortCircuit(BinaryExpr* x) {
        const bool isAnd = x->opKind() == TokEnum::AND_AND;
        lir::Value* slot = entryAlloca(i1Ty());
        lir::Value* left = truth(lowerExpr(x->left), x->left->semType());
        lir::BasicBlock* rhs = addBlock("rhs");
        lir::BasicBlock* shortB = addBlock("short");
        lir::BasicBlock* done = addBlock("join");
        condBrTo(left, isAnd ? rhs : shortB, isAnd ? shortB : rhs);
        start(rhs);
        lir::Value* right = truth(lowerExpr(x->right), x->right->semType());
        storeValue(right, slot);
        jumpTo(done);
        start(shortB);
        storeValue(ci(i1Ty(), isAnd ? 0 : 1), slot);
        jumpTo(done);
        start(done);
        return loadValue(i1Ty(), slot);
    }

    lir::Value* pieceToString(lir::Value* v, const Type& t) {
        if (isStr(t)) return v;
        if (t.isVar()) {
            // 语义允许任意 var 参与拼接，文本由载荷种类决定，不能一律按 string 拆箱。
            return callStrOut(strFromVarFn(), {varTag(v), varPayload(v), srcLocFor(curLoc_)});
        }
        if (t.isBool()) {
            lir::Value* i = castTo(lir::Opcode::ZExt, v, i32Ty());
            return callStrOut(strFromBoolFn(), {i});
        }
        if (t.isWchar()) return callStrOut(strFromWcharFn(), {v});
        if (t.isFloat()) {
            lir::Value* d = t.kind == TokEnum::type_double
                                ? v
                                : castTo(lir::Opcode::FPExt, v, f64Ty());
            return callStrOut(strFromF64Fn(), {d});
        }
        if (t.isUnsigned() && t.integerBits() == 64) {
            return callStrOut(strFromU64Fn(), {v});
        }
        if (t.isInteger() || t.isChar()) {
            return callStrOut(strFromI64Fn(), {intCast(v, t, i64Ty())});
        }
        throw Error("", 0, 0, "不能拼接的类型: " + t.toString());
    }

    // 一条 ~ 链的一个片段。kind 与运行时 CM_STR_PIECE_* 一致。
    // 字符串片段的 Data* 留在根槽里，后面的分配才能保住它。
    struct StrPiece {
        int64_t kind = 0;
        lir::Value* str = nullptr;
        lir::Value* bits = nullptr;
    };

    StrPiece materializeConcatPiece(lir::Value* v, const Type& t) {
        StrPiece piece;
        piece.bits = ci(i64Ty(), 0);
        if (isStr(t) || t.isVar()) {
            if (t.isVar()) v = pieceToString(v, t);
            lir::Value* slot = entryAlloca(stringTy());
            storeValue(v, slot);
            piece.kind = 0; // CM_STR_PIECE_STR
            piece.str = loadString(slot);
            return piece;
        }
        if (t.isBool()) {
            piece.kind = 4;
            piece.bits = castTo(lir::Opcode::ZExt, v, i64Ty());
            return piece;
        }
        if (t.isWchar()) {
            piece.kind = 5;
            piece.bits = castTo(lir::Opcode::ZExt, v, i64Ty());
            return piece;
        }
        if (t.isFloat()) {
            lir::Value* d = t.kind == TokEnum::type_double
                                ? v
                                : castTo(lir::Opcode::FPExt, v, f64Ty());
            piece.kind = 3;
            piece.bits = castTo(lir::Opcode::BitCast, d, i64Ty());
            return piece;
        }
        if (t.isUnsigned() && t.integerBits() == 64) {
            piece.kind = 2;
            piece.bits = v;
            return piece;
        }
        if (t.isInteger() || t.isChar()) {
            piece.kind = 1;
            piece.bits = intCast(v, t, i64Ty());
            return piece;
        }
        throw Error("", 0, 0, "不能拼接的类型: " + t.toString());
    }

    // 左结合的 a ~ b ~ c 收成一次分配。叶子从左到右求值，数字直接写入结果缓冲。
    void gatherStringConcat(ExprNode* e, std::vector<ExprNode*>& out) {
        if (auto* b = as<BinaryExpr>(e)) {
            if (b->opKind() == TokEnum::TILDE &&
                !isArr(b->left->semType()) && !isArr(b->right->semType())) {
                gatherStringConcat(b->left, out);
                gatherStringConcat(b->right, out);
                return;
            }
        }
        out.push_back(e);
    }

    lir::Value* emitStrBuild(const std::vector<StrPiece>& pieces) {
        const int64_t n = static_cast<int64_t>(pieces.size());
        lir::Value* words = entryAllocaN(i64Ty(), n * 4);
        for (int64_t i = 0; i < n; ++i) {
            const StrPiece& piece = pieces[static_cast<size_t>(i)];
            auto storeAt = [&](int64_t slot, lir::Value* value) {
                storeValue(value, gep(words, i64Ty(), {ci(i64Ty(), static_cast<uint64_t>(i * 4 + slot))}));
            };
            if (piece.kind == 0) {
                lir::Value* data = emit(lir::Opcode::PtrToInt, i64Ty(), {strData0(piece.str)});
                storeAt(0, data);
                storeAt(1, strLen(piece.str));
            } else {
                storeAt(0, ci(i64Ty(), 0));
                storeAt(1, ci(i64Ty(), 0));
            }
            storeAt(2, ci(i64Ty(), static_cast<uint64_t>(piece.kind)));
            storeAt(3, piece.bits);
        }
        return callStrOut(strBuildFn(),
                          {addSpaceCast(words, ptr0()), ci(i64Ty(), static_cast<uint64_t>(n)),
                           srcLocFor(curLoc_)});
    }

    lir::Value* emitStrAppendSlow(lir::Value* base, const std::vector<StrPiece>& pieces) {
        const int64_t n = static_cast<int64_t>(pieces.size());
        lir::Value* words = n > 0 ? entryAllocaN(i64Ty(), n * 4) : nullptr;
        for (int64_t i = 0; i < n; ++i) {
            const StrPiece& piece = pieces[static_cast<size_t>(i)];
            auto storeAt = [&](int64_t slot, lir::Value* value) {
                storeValue(value, gep(words, i64Ty(), {ci(i64Ty(), static_cast<uint64_t>(i * 4 + slot))}));
            };
            if (piece.kind == 0) {
                lir::Value* data = emit(lir::Opcode::PtrToInt, i64Ty(), {strData0(piece.str)});
                storeAt(0, data);
                storeAt(1, strLen(piece.str));
            } else {
                storeAt(0, ci(i64Ty(), 0));
                storeAt(1, ci(i64Ty(), 0));
            }
            storeAt(2, ci(i64Ty(), static_cast<uint64_t>(piece.kind)));
            storeAt(3, piece.bits);
        }
        lir::Value* wordPtr = words ? addSpaceCast(words, ptr0()) : nullPtr(ptr0());
        return callStrOut(strAppendFn(),
                          {strData0(base), strRawLen(base), wordPtr,
                           ci(i64Ty(), static_cast<uint64_t>(n)), srcLocFor(curLoc_)});
    }


    lir::Value* emitStrAppend(lir::Value* base, const std::vector<StrPiece>& pieces) {
        // 单段字符串先尝试原地写入预留缓冲；失败再走完整追加。
        if (pieces.size() == 1 && pieces[0].kind == 0 && pieces[0].str) {
            lir::Value* buf = strOutBuffer();
            lir::Value* out = addSpaceCast(buf, ptr0());
            lir::Value* ok = callRuntime(strTryAppendFn(),
                                         {out, strData0(base), strRawLen(base),
                                          strData0(pieces[0].str), strRawLen(pieces[0].str)});
            noteStackRootWrite(buf);
            lir::Value* slot = entryAlloca(stringTy());
            lir::BasicBlock* fast = addBlock("strapp.fast");
            lir::BasicBlock* slow = addBlock("strapp.slow");
            lir::BasicBlock* join = addBlock("strapp.join");
            condBrTo(icmp(lir::IPred::NE, ok, ci(i32Ty(), 0)), fast, slow);
            start(fast);
            storeValue(loadString(buf), slot);
            jumpTo(join);
            start(slow);
            storeValue(emitStrAppendSlow(base, pieces), slot);
            jumpTo(join);
            start(join);
            return loadValue(stringTy(), slot);
        }
        return emitStrAppendSlow(base, pieces);
    }

    static bool sameLocalString(ExprNode* target, ExprNode* value) {
        auto* left = as<VariableExpr>(target);
        auto* right = as<VariableExpr>(value);
        if (!left || !right || !left->decl || left->decl != right->decl) return false;
        return left->binding() == VariableExpr::Binding::Local &&
               right->binding() == VariableExpr::Binding::Local;
    }

    bool tryAppendAssign(LV& lv, ExprNode* target, ExprNode* rhs, lir::Value*& result) {
        if (lv.kind != LV::Memory || lv.shared || lv.indirectVar || !lv.type.isString())
            return false;
        auto* bin = as<BinaryExpr>(rhs);
        if (!bin || bin->opKind() != TokEnum::TILDE) return false;
        if (isArr(bin->left->semType()) || isArr(bin->right->semType())) return false;
        std::vector<ExprNode*> leaves;
        gatherStringConcat(bin, leaves);
        if (leaves.empty() || !sameLocalString(target, leaves[0])) return false;
        lir::Value* cur = readLV(lv);
        std::vector<StrPiece> pieces;
        pieces.reserve(leaves.size() - 1);
        for (size_t i = 1; i < leaves.size(); ++i)
            pieces.push_back(materializeConcatPiece(lowerExpr(leaves[i]), leaves[i]->semType()));
        result = emitStrAppend(cur, pieces);
        writeLV(lv, result);
        return true;
    }

    lir::Value* lowerConcat(BinaryExpr* x) {
        const Type& lt = x->left->semType();
        const Type& rt = x->right->semType();
        if (isArr(lt) || isArr(rt)) {
            if (!isArr(lt) || !isArr(rt)) throw errorAt(x, "数组只能与数组拼接");
            lir::Value* l = lowerExpr(x->left);
            lir::Value* r = lowerExpr(x->right);
            nullCheck(l);
            nullCheck(r);
            return callRuntime(arrayConcatFn(),
                               {l, r, ci(i64Ty(), elementSize(lt.element())), elemDesc(lt.element()),
                                arrayObjDesc()});
        }
        std::vector<ExprNode*> leaves;
        gatherStringConcat(x, leaves);
        bool allLiterals = !leaves.empty();
        std::string folded;
        for (ExprNode* leaf : leaves) {
            auto* lit = as<LiteralExpr>(leaf);
            if (!lit || lit->tokenType() != TokEnum::STR_STRING || !isStr(leaf->semType())) {
                allLiterals = false;
                break;
            }
            folded += lit->spell().str();
        }
        if (allLiterals) return stringAggregate(folded);
        std::vector<StrPiece> pieces;
        pieces.reserve(leaves.size());
        for (ExprNode* leaf : leaves)
            pieces.push_back(materializeConcatPiece(lowerExpr(leaf), leaf->semType()));
        return emitStrBuild(pieces);
    }

    lir::Value* lowerConstWrite(ExprNode* target) {
        LV lv = lowerLValue(target);
        return readLV(lv);
    }

    lir::Value* lowerAssign(BinaryExpr* x) {
        if (auto* ap = as<ArrayAppendExpr>(x->left)) return lowerAppend(x, ap);
        if (auto* sl = as<ArraySliceExpr>(x->left)) return lowerSliceAssign(x, sl);
        if (isConstWriteTarget(x->left)) {
            lir::Value* saved = lowerConstWrite(x->left);
            lowerExpr(x->right);
            return saved;
        }
        LV lv = lowerLValue(x->left);
        lir::Value* appended = nullptr;
        if (tryAppendAssign(lv, x->left, x->right, appended)) return appended;
        lir::Value* rhs = lowerExpr(x->right);
        lir::Value* v = convert(rhs, x->right->semType(), lv.type);
        writeLV(lv, v);
        return v;
    }

    lir::Value* lowerCompound(BinaryExpr* x) {
        if (isConstWriteTarget(x->left)) {
            lir::Value* saved = lowerConstWrite(x->left);
            lowerExpr(x->right);
            return saved;
        }
        TokEnum op = x->opKind();
        LV lv = lowerLValue(x->left);
        lir::Value* cur = readLV(lv);
        const Type& lt = lv.type;
        const Type& rt = x->right->semType();
        lir::Value* result;
        if (op == TokEnum::TILDE_ASS && !isArr(lt)) {
            // 右侧链留到这里再求值，避免先被降成一段、再拼一次。
            std::vector<ExprNode*> leaves;
            gatherStringConcat(x->right, leaves);
            std::vector<StrPiece> pieces;
            pieces.reserve(leaves.size());
            for (ExprNode* leaf : leaves)
                pieces.push_back(materializeConcatPiece(lowerExpr(leaf), leaf->semType()));
            if (lv.kind == LV::Memory && !lv.shared && !lv.indirectVar && lt.isString())
                result = emitStrAppend(cur, pieces);
            else {
                pieces.insert(pieces.begin(), materializeConcatPiece(cur, lt));
                result = emitStrBuild(pieces);
            }
        } else {
        lir::Value* r = lowerExpr(x->right);
        if (lt.isVar() || rt.isVar()) {
            int32_t code = 0;
            switch (op) {
                case TokEnum::ADD_ASS: code = 0; break;
                case TokEnum::MIN_ASS: code = 1; break;
                case TokEnum::MUL_ASS: code = 2; break;
                case TokEnum::DIV_ASS: code = 3; break;
                case TokEnum::MOD_ASS: code = 4; break;
                case TokEnum::AND_ASS: code = 5; break;
                case TokEnum::OR_ASS: code = 6; break;
                case TokEnum::XOR_ASS: code = 7; break;
                case TokEnum::SHL_ASS: code = 8; break;
                case TokEnum::SHR_ASS: code = 9; break;
                default: throw errorAt(x, "var 不支持该复合赋值");
            }
            lir::Value* a = lt.isVar() ? cur : boxVar(cur, lt);
            lir::Value* b = rt.isVar() ? r : boxVar(r, rt);
            lir::Value* boxed = emitVarBinop(a, b, code);
            result = lt.isVar() ? boxed : unboxVar(boxed, lt);
        } else if (op == TokEnum::TILDE_ASS) {
            lir::Value* rr = convert(r, rt, lt);
            nullCheck(cur);
            nullCheck(rr);
            result = callRuntime(arrayConcatFn(),
                                 {cur, rr, ci(i64Ty(), elementSize(lt.element())),
                                  elemDesc(lt.element()), arrayObjDesc()});
        } else if (op == TokEnum::SHL_ASS || op == TokEnum::SHR_ASS) {
            Type pt = integerPromote(lt);
            lir::Value* a = convert(cur, lt, pt);
            lir::Value* amount = convert(r, rt, Type::integer64());
            amount = shiftAmount(amount, pt);
            bool uns = pt.isUnsigned() || pt.isWchar();
            lir::Opcode o = op == TokEnum::SHL_ASS ? lir::Opcode::Shl
                                                    : (uns ? lir::Opcode::LShr : lir::Opcode::AShr);
            result = convert(binOp(o, a, amount), pt, lt);
        } else {
            Type ct = usualArithmetic(lt, rt);
            lir::Value* a = convert(cur, lt, ct);
            lir::Value* b = convert(r, rt, ct);
            TokEnum base = TokEnum::ADD;
            switch (op) {
                case TokEnum::ADD_ASS: base = TokEnum::ADD; break;
                case TokEnum::MIN_ASS: base = TokEnum::MIN; break;
                case TokEnum::MUL_ASS: base = TokEnum::MUL; break;
                case TokEnum::DIV_ASS: base = TokEnum::DIV; break;
                case TokEnum::MOD_ASS: base = TokEnum::MOD; break;
                case TokEnum::AND_ASS: base = TokEnum::AND; break;
                case TokEnum::OR_ASS: base = TokEnum::OR; break;
                case TokEnum::XOR_ASS: base = TokEnum::XOR; break;
                default: break;
            }
            result = convert(arith(base, a, b, ct), ct, lt);
        }
        }
        writeLV(lv, result);
        return result;
    }

    lir::Value* lowerAppend(BinaryExpr* x, ArrayAppendExpr* ap) {
        const Type& arrT = ap->array->semType();
        if (!isArr(arrT)) throw errorAt(ap, "a[] 只能用于数组");
        const Type elem = arrT.element();
        lir::Value* arr = lowerExpr(ap->array);
        lir::Value* v = convert(lowerExpr(x->right), x->right->semType(), elem);
        nullCheck(arr);
        lir::Value* buf = entryAlloca(lirType(elem));
        storeValue(v, buf);
        lir::Value* elemPtr = addSpaceCast(buf, ptr0());
        int isRefKind = 0;
        if (isStr(elem)) isRefKind = 2;
        else if (elem.isVar()) isRefKind = 3;
        else if (isRef(elem)) isRefKind = 1;
        callRuntime(arrayAppendFn(),
                    {arr, elemPtr, ci(i32Ty(), elementSize(elem)), ci(i32Ty(), isRefKind),
                     elemDesc(elem), srcLocFor(ap->bracket())});
        refreshAllGrowableCaches();
        return v;
    }

    // 第 idx 个字节。越界或空串得到 0，不读指针。
    lir::Value* loadStringByte(lir::Value* s, lir::Value* idx) {
        lir::Value* slot = entryAlloca(i8Ty());
        storeValue(ci(i8Ty(), 0), slot);
        lir::Value* inRange = icmp(lir::IPred::ULT, idx, strLen(s));
        lir::BasicBlock* good = addBlock("byt");
        lir::BasicBlock* done = addBlock("byd");
        condBrTo(inRange, good, done);
        start(good);
        storeValue(loadValue(i8Ty(), gep(strData(s), i8Ty(), {idx})), slot);
        jumpTo(done);
        start(done);
        return loadValue(i8Ty(), slot);
    }

    lir::Value* lowerIndex(ArrayAccessExpr* x) {
        const Type& arrT = x->array->semType();
        if (isStr(arrT)) {
            lir::Value* s = lowerExpr(x->array);
            lir::Value* idx = convert(lowerExpr(x->index), x->index->semType(), Type::integer64());
            // ASCII 标记成立时，第 i 个码点就是第 i 个字节。否则仍从字节 0 数。
            lir::Value* slot = entryAlloca(i32Ty());
            storeValue(ci(i32Ty(), 0), slot);
            lir::BasicBlock* fast = addBlock("cpa");
            lir::BasicBlock* slow = addBlock("cps");
            lir::BasicBlock* done = addBlock("cpd");
            condBrTo(strIsAscii(s), fast, slow);
            start(fast);
            storeValue(castTo(lir::Opcode::ZExt, loadStringByte(s, idx), i32Ty()), slot);
            jumpTo(done);
            start(slow);
            storeValue(callRuntime(strAtFn(), {strData0(s), strLen(s), idx}), slot);
            jumpTo(done);
            start(done);
            return loadValue(i32Ty(), slot);
        }
        return readLV(lowerLValue(x));
    }

    lir::Value* sliceBound(ExprNode* e, int64_t fallback) {
        if (!e) return ci(i64Ty(), static_cast<uint64_t>(fallback));
        return convert(lowerExpr(e), e->semType(), Type::integer64());
    }

    lir::Value* lowerSlice(ArraySliceExpr* x) {
        const Type& arrT = x->array->semType();
        lir::Value* arr = lowerExpr(x->array);
        lir::Value* lo = sliceBound(x->lo, 0);
        lir::Value* hi = sliceBound(x->hi, std::numeric_limits<int64_t>::max());
        if (isStr(arrT)) {
            return callStrOut(strSliceFn(), {strData0(arr), strLen(arr), lo, hi});
        }
        nullCheck(arr);
        return callRuntime(arraySliceFn(),
                           {arr, lo, hi, ci(i64Ty(), elementSize(arrT.element())),
                            elemDesc(arrT.element()), arrayObjDesc()});
    }

    // a[lo:hi] = 源数组：区间截到 [0, length]，数量必须相等，重叠时运行时先复制右侧。
    lir::Value* lowerSliceAssign(BinaryExpr* x, ArraySliceExpr* sl) {
        const Type& arrT = sl->array->semType();
        if (!isArr(arrT)) throw errorAt(sl, "只有数组支持切片赋值");
        lir::Value* dst = lowerExpr(sl->array);
        nullCheck(dst, slotKeyOf(sl->array));
        lir::Value* lo = sliceBound(sl->lo, 0);
        lir::Value* hi = sliceBound(sl->hi, std::numeric_limits<int64_t>::max());
        lir::Value* src = convert(lowerExpr(x->right), x->right->semType(), arrT);
        nullCheck(src, slotKeyOf(x->right));
        callRuntime(arraySliceAssignFn(),
                    {dst, lo, hi, src, ci(i64Ty(), elementSize(arrT.element())),
                     elemDesc(arrT.element())});
        return src;
    }

    lir::Value* lowerObjectLiteral(ObjectLiteralExpr* x) {
        lir::Value* obj = callRuntime(dynNewFn(), {});
        for (uint32_t i = 0; i < x->n; ++i) {
            ObjectLitField& f = x->fields()[i];
            lir::Value* keyStr = stringAggregate(f.keyLoc().spell().str());
            lir::Value* val = lowerExpr(f.value);
            const Type& vt = f.value->semType();
            lir::Value* boxed = vt.isNull() ? ctx_.getZero(ctx_.varTy())
                               : vt.isVar() ? val
                                            : boxVar(val, vt);
            dynSetField(obj, strData0(keyStr), strLen(keyStr), boxed);
        }
        return boxDynObject(obj);
    }

    lir::Value* lowerMember(MemberAccessExpr* x) {
        switch (x->kind()) {
            case MemberAccessExpr::Kind::ArrayLength:
            case MemberAccessExpr::Kind::ArrayCapacity: {
                const bool isCap = x->kind() == MemberAccessExpr::Kind::ArrayCapacity;
                if (StackArray* sa = stackArrayOf(x->object))
                    return isCap ? ci(i64Ty(), static_cast<uint64_t>(sa->capacity))
                                 : loadValue(i64Ty(), sa->length);
                if (CachedFixedArray* cached = cachedFixedArrayOf(x->object)) {
                    if (cached->capacity > 0)
                        return ci(i64Ty(), static_cast<uint64_t>(cached->capacity));
                    return loadValue(i64Ty(), cached->lengthSlot);
                }
                lir::Value* arr = lowerExpr(x->object);
                if (hasAtomicInProgram_)
                    return sharedArrayLen(arr, isCap, x->memberName());
                nullCheck(arr);
                // 语义类型是 uint64，字段本身也是 i64，不做截断，否则比较时两侧宽度不一致。
                const int field = isCap ? 2 : 1;
                return loadValue(
                    i64Ty(), gep(arr, arrayObjTy(), {ci(i32Ty(), 0), ci(i32Ty(), field)}));
            }
            case MemberAccessExpr::Kind::StringByteLength: {
                lir::Value* s = lowerExpr(x->object);
                return intCast(strLen(s), Type::integer64(), i32Ty());
            }
            case MemberAccessExpr::Kind::StringLength: {
                lir::Value* s = lowerExpr(x->object);
                lir::Value* slot = entryAlloca(i64Ty());
                lir::BasicBlock* fast = addBlock("lna");
                lir::BasicBlock* slow = addBlock("lns");
                lir::BasicBlock* done = addBlock("lnd");
                condBrTo(strIsAscii(s), fast, slow);
                start(fast);
                storeValue(strLen(s), slot);
                jumpTo(done);
                start(slow);
                storeValue(callRuntime(strLengthFn(), {strData0(s), strLen(s)}), slot);
                jumpTo(done);
                start(done);
                return intCast(loadValue(i64Ty(), slot), Type::integer64(), i32Ty());
            }
            case MemberAccessExpr::Kind::DynField: {
                lir::Value* boxed = lowerExpr(x->object);
                lir::Value* keyStr = stringAggregate(x->memberName().spell().str());
                return dynGetField(dynObjPtr(boxed), strData0(keyStr), strLen(keyStr));
            }
            case MemberAccessExpr::Kind::Field: {
                lir::Value* addr = memberAddr(x);
                if (hasAtomicInProgram_) return sharedSlotRead(addr, x->semType());
                return loadValue(lirType(x->semType()), addr);
            }
            case MemberAccessExpr::Kind::StaticField: {
                // C::f 等价于一个全局变量：语义层已解析出字段声明，按它建全局槽即可。
                if (!x->field) throw errorAt(x->memberName(), "无法解析的静态字段");
                lir::Value* addr = ensureGlobal(x->field);
                if (hasAtomicInProgram_) return sharedSlotRead(addr, x->semType());
                return loadValue(lirType(x->semType()), addr);
            }
            default:
                throw errorAt(x->memberName(), "无法解析的成员访问");
        }
    }

    lir::Value* lowerTernary(TernaryExpr* x) {
        const Type& rt = x->semType();
        lir::Type* slotTy = lirType(rt);
        lir::Value* slot = rt.isVoid() ? nullptr : entryAlloca(slotTy);
        lir::Value* cond = truth(lowerExpr(x->condition), x->condition->semType());
        lir::BasicBlock* thenB = addBlock("then");
        lir::BasicBlock* elseB = addBlock("else");
        lir::BasicBlock* done = addBlock("join");
        condBrTo(cond, thenB, elseB);
        start(thenB);
        lir::Value* a = lowerExpr(x->thenExpr);
        if (slot) storeValue(convert(a, x->thenExpr->semType(), rt), slot);
        jumpTo(done);
        start(elseB);
        lir::Value* b = lowerExpr(x->elseExpr);
        if (slot) storeValue(convert(b, x->elseExpr->semType(), rt), slot);
        jumpTo(done);
        start(done);
        return slot ? loadValue(slotTy, slot) : nullptr;
    }

    // ------------------------------------------------------------------
    // 调用
    // ------------------------------------------------------------------
    lir::Value* lowerDup(CallExpr* c) {
        auto* member = as<MemberAccessExpr>(c->callee);
        if (!member) throw errorAt(c, "无法解析的重复调用");
        const Type& t = member->object->semType();
        lir::Value* recv = lowerExpr(member->object);
        if (isStr(t)) {
            return callStrOut(strDupFn(), {strData0(recv), strLen(recv)});
        }
        if (isArr(t)) {
            nullCheck(recv);
            return pinHeapRef(callRuntime(arrayDupFn(),
                               {pinHeapRef(recv), ci(i64Ty(), elementSize(t.element())), elemDesc(t.element()),
                                arrayObjDesc()}));
        }
        throw errorAt(c, "dup() 暂不支持该类型");
    }

    // 内部函数：按语言的参数展开约定直接调用运行时入口（i=int64，s=data,length，
    // a=数组对象；返回 s 经 CmStr* 输出参数）。
    lir::Value* lowerIntrinsic(CallExpr* c, FunctionDeclaration* d) {
        const std::string sym = d->intrinsic;
        Type retT = d->resultType();
        const bool outString = retT.isString();
        const bool outVar = retT.isVar();

        std::vector<lir::Type*> params;
        std::vector<lir::Value*> args;
        lir::Value* buf = nullptr;
        if (outString) {
            buf = strOutBuffer();
            params.push_back(ptr0());
            args.push_back(addSpaceCast(buf, ptr0()));
        } else if (outVar) {
            // var 返回值由运行时写入这个语言栈根槽；与 outString 一样，
            // 调用方随后把结果载入并发布根槽。不要在调用前显式 store 零：
            // 当前优化器会把显式初始化后的调用结果前向成零；由 C ABI 入口清零。
            buf = entryAlloca(ctx_.varTy());
            params.push_back(ptr0());
            args.push_back(addSpaceCast(buf, ptr0()));
        }
        std::vector<ExprNode*> boundIntrinsic(c->argc, nullptr);
        for (uint32_t i = 0; i < c->argc; ++i) boundIntrinsic[c->argSlot(i)] = c->arguments()[i];
        std::vector<lir::Value*> loweredIntrinsic(c->argc, nullptr);
        for (uint32_t i = 0; i < c->argc; ++i) {
            ExprNode* a = c->arguments()[i];
            Type pt = (c->argSlot(i) < d->nparams) ? d->paramType(c->argSlot(i)) : Type::integer64();
            if (pt.isVar()) loweredIntrinsic[c->argSlot(i)] = varArgumentAddress(a);
            else loweredIntrinsic[c->argSlot(i)] = convert(lowerExpr(a), a->semType(), pt);
        }
        for (size_t i = 0; i < boundIntrinsic.size(); ++i) {
            Type pt = (i < d->nparams) ? d->paramType(i) : Type::integer64();
            if (pt.isVar()) {
                params.push_back(ptr0());
                args.push_back(asPtr0(loweredIntrinsic[i]));
                continue;
            }
            lir::Value* v = loweredIntrinsic[i];
            if (isStr(pt)) {
                params.push_back(ptr0());
                params.push_back(i64Ty());
                args.push_back(strData0(v));
                args.push_back(strLen(v));
            } else if (isArr(pt)) {
                // 内建若再触发 GC，数组实参必须已在帧根槽里（见 cm_bytes_index_of）。
                params.push_back(ptr1());
                args.push_back(pinHeapRef(v));
            } else if (pt.isClass()) {
                // Canceller 等对象引用：语言侧一个参数，C ABI 要 ptr0。
                params.push_back(ptr0());
                args.push_back(v->type() == ptr1() ? addSpaceCast(v, ptr0()) : v);
            } else {
                params.push_back(lirType(pt));
                args.push_back(v);
            }
        }
        // 这些入口多一个 CmSrcLoc*，让运行时错误指向调用处。
        if (sym == "cm_canceller_cancel" || sym == "cm_text_append_bytes" || sym == "cm_bytes_append") {
            params.push_back(ptr0());
            args.push_back(srcLocFor(callLocOf(c)));
        }
        lir::Type* ret = (outString || outVar)
                              ? voidTy()
                              : (retT.isArray() ? ptr1()
                                                : (retT.isVoid() ? voidTy() : i64Ty()));
        lir::Function* f = rtDecl(sym, ret, params);
        lir::Value* r = callRuntime(f, args);
        if (outString) {
            noteStackRootWrite(buf);
            return loadString(buf);
        }
        if (outVar) {
            noteStackRootWrite(buf);
            return loadValue(ctx_.varTy(), buf);
        }
        if (retT.isVoid()) return nullptr;
        if (retT.isArray()) return pinHeapRef(r);
        if (isRef(retT)) return pinIfHeapRef(r, retT);
        return convert(r, Type::integer64(), retT);
    }

    TaskLaunchSpec& ensureTaskSpec(FunctionDeclaration* d, bool receiver) {
        auto key = std::make_pair(d, receiver);
        auto found = taskSpecs_.find(key);
        if (found != taskSpecs_.end()) return found->second;

        std::vector<lir::Type*> fieldTypes;
        std::vector<Type> fieldTypesLang;
        if (receiver) {
            if (needsThis(d)) {
                fieldTypes.push_back(ptr1());
                fieldTypesLang.push_back(Type::object(d->owner->name().spell().str()));
                for (size_t i = 0; i < d->nparams; ++i) {
                    Type pt = d->paramType(i);
                    fieldTypes.push_back(pt.isVar() ? ctx_.varTy() : lirType(pt));
                    fieldTypesLang.push_back(pt);
                }
            } else {
                for (size_t i = 0; i < d->nparams; ++i) {
                    Type pt = d->paramType(i);
                    fieldTypes.push_back(pt.isVar() ? ctx_.varTy() : lirType(pt));
                    fieldTypesLang.push_back(pt);
                }
            }
        } else {
            for (size_t i = 0; i < d->nparams; ++i) {
                Type pt = d->paramType(i);
                fieldTypes.push_back(pt.isVar() ? ctx_.varTy() : lirType(pt));
                fieldTypesLang.push_back(pt);
            }
        }

        int outputIndex = -1;
        Type retType = d->resultType();
        if (!retType.isVoid()) {
            outputIndex = static_cast<int>(fieldTypes.size());
            fieldTypes.push_back(retType.isVar() ? ctx_.varTy() : lirType(retType));
            fieldTypesLang.push_back(retType);
        }

        lir::Type* argType = ctx_.structTy(fieldTypes);
        RefBitmap bm;
        bm.nbits = static_cast<uint32_t>((layout_.allocSizeBytes(argType) + 7) / 8);
        for (size_t i = 0; i < fieldTypesLang.size(); ++i) {
            uint64_t offset = layout_.fieldOffsetBytes(argType, i);
            markRefAt(fieldTypesLang[i], offset, bm);
        }
        lir::GlobalVariable* argDesc = typeDescGlobal(
            bm, "cm$task$args$" + std::to_string(++taskArgDescCount_));

        lir::Function* wrapper = mod_->addFunction(
            ctx_.fnTy(voidTy(), {ptr0()}),
            "cm$task$trampoline$" + std::to_string(++taskWrapperCount_), false);
        setFunctionDebugLoc(wrapper, d->loc());
        lir::Argument* arg = wrapper->addArgument(ptr0());
        arg->setName("arg");

        lir::Function* savedFn = curFn_;
        lir::BasicBlock* savedEntry = entry_;
        lir::BasicBlock* savedCur = cur_;
        lir::BasicBlock* savedUnwind = unwindBlock_;
        Type savedRet = curRet_;
        FunctionDeclaration* savedDecl = curDecl_;
        ObjectDeclaration* savedClass = curClass_;
        Loc savedLoc = curLoc_;
        bool savedLocValid = locCacheValid_;
        unsigned savedFnDbgFile = curFnDbgFile_;
        unsigned savedFnDbgLine = curFnDbgLine_;
        int savedBlockCounter = blockCounter_;
        auto savedPanic = panicBlocks_;
        bool savedInsidePanic = insidePanic_;
        std::vector<ScopeRec> savedScopes = scopes_;
        auto savedTry = tryDispatch_;
        std::vector<lir::Value*> savedCatch = catchHeld_;
        std::vector<lir::BasicBlock*> savedGroupTargets = groupCleanupTargets_;
        bool savedBuilding = buildingCleanup_;
        auto savedParams = params_;
        auto savedLocals = locals_;
        auto savedLoops = loops_;
        bool savedHasDefers = hasDefers_;
        lir::Value* savedRetSlot = retSlot_;
        lir::Type* savedRetSlotTy = retSlotTy_;
        auto savedNullChecked = nullCheckedSlots_;
        bool savedStartFromNull = startFromNullCheck_;
        auto savedAllocas = pendingAllocas_;
        auto savedStackRoots = stackRootSlots_;
        const uint64_t savedFrameBytes = frameBytes_;
        Inst* savedEnterCall = enterCall_;
        auto savedStackArrays = stackArrays_;
        auto savedCachedFixed = cachedFixedArrays_;
        const bool savedDirtyArmed = stackDirtyArmed_;
        lir::Value* savedPollAddr = pollAddrSlot_;
        lir::Value* savedPollSeen = pollSeenSlot_;

        pendingAllocas_.clear();
        stackRootSlots_.clear();
        curFn_ = wrapper;
        curDecl_ = d;
        curRet_ = Type::voidType();
        curClass_ = d->owner ? d->owner : nullptr;
        curLoc_ = d->loc();
        locCacheValid_ = false;
        curFnDbgFile_ = wrapper->debugFile();
        curFnDbgLine_ = wrapper->debugLine();
        blockCounter_ = 0;
        panicBlocks_.clear();
        insidePanic_ = false;
        scopes_.clear();
        tryDispatch_.clear();
        catchHeld_.clear();
        groupCleanupTargets_.clear();
        buildingCleanup_ = false;
        params_.clear();
        locals_.clear();
        stackArrays_.clear();
        cachedFixedArrays_.clear();
        cachedGrowableArrays_.clear();
        loops_.clear();
        nullCheckedSlots_.clear();
        startFromNullCheck_ = false;
        hasDefers_ = false;
        retSlot_ = nullptr;
        retSlotTy_ = nullptr;
        resetFrameAccounting();

        entry_ = wrapper->addBlock("entry");
        cur_ = entry_;
        unwindBlock_ = addBlock("unwind");
        cur_ = unwindBlock_;
        ret(nullptr);

        cur_ = entry_;
        lir::Value* argObj = addSpaceCast(arg, ptr1());

        // 收集 trampoline 实参（含可选 this），与 go 入口打包顺序一致。
        std::vector<lir::Value*> argVals;
        lir::Value* recv = nullptr;
        if (receiver && needsThis(d)) {
            recv = loadValue(ptr1(), gep(argObj, argType,
                {ci(i32Ty(), 0), ci(i32Ty(), 0)}));
            argVals.push_back(recv);
            for (size_t i = 0; i < d->nparams; ++i) {
                size_t field = 1u + i;
                lir::Value* slot = gep(argObj, argType,
                    {ci(i32Ty(), 0), ci(i32Ty(), static_cast<uint32_t>(field))});
                Type pt = d->paramType(i);
                if (pt.isVar()) argVals.push_back(addSpaceCast(slot, ptr2()));
                else argVals.push_back(loadValue(lirType(pt), slot));
            }
        } else if (receiver) {
            // UFCS: d 的第 0 参数就是接收者。
            for (size_t i = 0; i < d->nparams; ++i) {
                lir::Value* slot = gep(argObj, argType,
                    {ci(i32Ty(), 0), ci(i32Ty(), static_cast<uint32_t>(i))});
                Type pt = d->paramType(i);
                if (pt.isVar()) argVals.push_back(addSpaceCast(slot, ptr2()));
                else argVals.push_back(loadValue(lirType(pt), slot));
            }
        } else {
            for (size_t i = 0; i < d->nparams; ++i) {
                lir::Value* slot = gep(argObj, argType,
                    {ci(i32Ty(), 0), ci(i32Ty(), static_cast<uint32_t>(i))});
                Type pt = d->paramType(i);
                if (pt.isVar()) argVals.push_back(addSpaceCast(slot, ptr2()));
                else argVals.push_back(loadValue(lirType(pt), slot));
            }
        }

        auto emitDirect = [&](FunctionDeclaration* target) -> lir::Value* {
            if (target->isExtern) return emitForeignCall(target, argVals, d->loc());
            lir::Function* f = calleeOf(target, d->loc());
            std::vector<lir::Value*> ops;
            ops.push_back(f);
            ops.insert(ops.end(), argVals.begin(), argVals.end());
            return emit(lir::Opcode::Call, mod_->fnTypeOf(f)->returnType(), ops);
        };

        lir::Value* result = nullptr;
        auto impls = virtualImpls(d);
        if (!recv || !needsThis(d) || impls.size() <= 1) {
            result = emitDirect(d);
        } else {
            // 与 lowerMethodCall 相同的虚分派：按运行时类 info 选覆写实现。
            lir::Type* retTy = lirType(d->resultType());
            const bool isVoid = d->resultType().isVoid();
            lir::Value* retSlot = isVoid ? nullptr : entryAlloca(retTy);
            lir::BasicBlock* done = addBlock("task_vdone");
            lir::Value* infoSlot = entryAlloca(ptr0());
            storeValue(loadValue(ptr0(), addSpaceCast(recv, ptr0())), infoSlot);
            lir::BasicBlock* head = addBlock("task_vhead");
            jumpTo(head);
            start(head);
            lir::Value* info = loadValue(ptr0(), infoSlot);
            lir::Value* hasInfo = icmp(lir::IPred::NE, info, nullPtr(ptr0()));
            lir::BasicBlock* body = addBlock("task_vbody");
            lir::BasicBlock* fallback = addBlock("task_vdef");
            condBrTo(hasInfo, body, fallback);
            start(body);
            lir::BasicBlock* cont = addBlock("task_vcont");
            for (auto& impl : impls) {
                lir::BasicBlock* hit = addBlock("task_vhit");
                lir::BasicBlock* next = addBlock("task_vnext");
                lir::Value* eq = icmp(lir::IPred::EQ, info, classInfoValue(impl.first));
                condBrTo(eq, hit, next);
                start(hit);
                lir::Value* r = emitDirect(impl.second);
                if (retSlot) storeValue(r, retSlot);
                jumpTo(done);
                start(next);
            }
            jumpTo(cont);
            start(cont);
            lir::Value* basePtr = loadValue(
                ptr0(), gep(info, classInfoTy(), {ci(i32Ty(), 0), ci(i32Ty(), 1)}));
            storeValue(basePtr, infoSlot);
            jumpTo(head);
            start(fallback);
            {
                lir::Value* r = emitDirect(d);
                if (retSlot) storeValue(r, retSlot);
                jumpTo(done);
            }
            start(done);
            result = retSlot ? loadValue(retTy, retSlot) : nullptr;
        }

        if (outputIndex >= 0 && result) {
            lir::Value* slot = gep(argObj, argType,
                {ci(i32Ty(), 0), ci(i32Ty(), static_cast<uint32_t>(outputIndex))});
            storeValue(result, slot);
        }
        emitExcCheck();
        ret(nullptr);
        flushAllocas();

        curFn_ = savedFn;
        entry_ = savedEntry;
        cur_ = savedCur;
        unwindBlock_ = savedUnwind;
        curRet_ = savedRet;
        curDecl_ = savedDecl;
        curClass_ = savedClass;
        curLoc_ = savedLoc;
        locCacheValid_ = savedLocValid;
        curFnDbgFile_ = savedFnDbgFile;
        curFnDbgLine_ = savedFnDbgLine;
        blockCounter_ = savedBlockCounter;
        panicBlocks_ = std::move(savedPanic);
        insidePanic_ = savedInsidePanic;
        scopes_ = std::move(savedScopes);
        tryDispatch_ = std::move(savedTry);
        catchHeld_ = std::move(savedCatch);
        groupCleanupTargets_ = std::move(savedGroupTargets);
        buildingCleanup_ = savedBuilding;
        params_ = std::move(savedParams);
        locals_ = std::move(savedLocals);
        stackArrays_ = std::move(savedStackArrays);
        cachedFixedArrays_ = std::move(savedCachedFixed);
        loops_ = std::move(savedLoops);
        hasDefers_ = savedHasDefers;
        retSlot_ = savedRetSlot;
        retSlotTy_ = savedRetSlotTy;
        nullCheckedSlots_ = std::move(savedNullChecked);
        startFromNullCheck_ = savedStartFromNull;
        pendingAllocas_ = std::move(savedAllocas);
        stackRootSlots_ = std::move(savedStackRoots);
        frameBytes_ = savedFrameBytes;
        enterCall_ = savedEnterCall;
        stackDirtyArmed_ = savedDirtyArmed;
        pollAddrSlot_ = savedPollAddr;
        pollSeenSlot_ = savedPollSeen;

        taskSpecs_[key] = TaskLaunchSpec{};
        TaskLaunchSpec& spec = taskSpecs_[key];
        spec.wrapper = wrapper;
        spec.argType = argType;
        spec.argDesc = argDesc;
        spec.fields = std::move(fieldTypesLang);
        spec.outputIndex = outputIndex;
        return spec;
    }

    struct TaskLaunchField {
        Type type;
        lir::Value* value = nullptr;
        bool varAddress = false;
    };

    lir::Value* taskLaunchArg(CallExpr* c, TaskLaunchSpec& spec, bool receiver,
                              lir::Value** outArgObj, bool stackArgs = false) {
        FunctionDeclaration* d = c->function;
        if (!d) throw errorAt(c, "无法解析协程被调函数");

        std::vector<TaskLaunchField> fields;
        if (receiver) {
            auto* member = as<MemberAccessExpr>(c->callee);
            if (!member) throw errorAt(c, "无法解析协程接收者");
            lir::Value* recv = lowerExpr(member->object);
            if (isRef(member->object->semType())) nullCheckExpr(recv, member->object);
            auto appendBoundTaskArgs = [&](uint32_t paramBase) {
                std::vector<TaskLaunchField> bound(c->argc);
                for (uint32_t i = 0; i < c->argc; ++i) {
                    ExprNode* arg = c->arguments()[i];
                    const uint32_t slot = c->argSlot(i);
                    Type pt = d->paramType(slot + paramBase);
                    if (pt.isVar()) {
                        if (as<VariableExpr>(arg) || as<MemberAccessExpr>(arg) || as<ArrayAccessExpr>(arg))
                            bound[slot] = {pt, varArgumentAddress(arg), true};
                        else
                            bound[slot] = {pt, lowerExpr(arg), false};
                    } else {
                        bound[slot] = {pt, convert(lowerExpr(arg), arg->semType(), pt), false};
                    }
                }
                for (const TaskLaunchField& field : bound) fields.push_back(field);
            };
            if (needsThis(d)) {
                fields.push_back({Type::object(d->owner->name().spell().str()), recv, false});
                appendBoundTaskArgs(0);
            } else {
                Type recvType = d->paramType(0);
                if (recvType.isVar()) {
                    lir::Value* recvVar = varArgumentAddress(member->object);
                    fields.push_back({recvType, recvVar, true});
                } else {
                    fields.push_back({recvType, convert(recv, member->object->semType(), recvType), false});
                }
                appendBoundTaskArgs(1);
            }
        } else {
            std::vector<TaskLaunchField> bound(c->argc);
            for (uint32_t i = 0; i < c->argc; ++i) {
                ExprNode* arg = c->arguments()[i];
                const uint32_t slot = c->argSlot(i);
                Type pt = d->paramType(slot);
                if (pt.isVar()) {
                    if (as<VariableExpr>(arg) || as<MemberAccessExpr>(arg) || as<ArrayAccessExpr>(arg))
                        bound[slot] = {pt, varArgumentAddress(arg), true};
                    else
                        bound[slot] = {pt, lowerExpr(arg), false};
                } else {
                    bound[slot] = {pt, convert(lowerExpr(arg), arg->semType(), pt), false};
                }
            }
            for (const TaskLaunchField& field : bound) fields.push_back(field);
        }

        // 纯标量参数的 await/await 组：参数记录放父任务栈，runtime 会复制到
        // ScalarTaskCtx 内联区；不分配 GC 对象，也不建立 argRoot。
        lir::Value* argObj = stackArgs
            ? entryAlloca(spec.argType)
            : callRuntime(allocFn(), {ci(i64Ty(), layout_.allocSizeBytes(spec.argType)),
                                      layoutPtr(spec.argDesc)});
        *outArgObj = argObj;

        for (size_t i = 0; i < fields.size(); ++i) {
            lir::Value* slot = gep(argObj, spec.argType,
                {ci(i32Ty(), 0), ci(i32Ty(), static_cast<uint32_t>(i))});
            if (fields[i].type.isVar()) {
                if (fields[i].varAddress) {
                    lir::Value* var = loadValue(ctx_.varTy(), fields[i].value);
                    storeValue(var, slot);
                } else {
                    storeValue(fields[i].value, slot);
                }
            } else {
                storeValue(fields[i].value, slot);
            }
        }
        return argObj;
    }

    bool isScalarTaskType(const Type& t) const {
        if (t.isVoid() || t.isVar() || t.isString() || t.isClass() || t.isArray() ||
            t.isCptr() || t.isNull())
            return false;
        return t.isNumeric() || t.isBool() || t.isChar() || t.isWchar();
    }

    bool canFuseScalarAwait(const TaskLaunchSpec& spec, FunctionDeclaration* d) const {
        if (!d || !spec.argType) return false;
        if (!d->resultType().isVoid() && !isScalarTaskType(d->resultType())) return false;
        for (const Type& field : spec.fields)
            if (!isScalarTaskType(field)) return false;
        const uint64_t bytes = layout_.allocSizeBytes(spec.argType);
        // Keep in sync with kScalarTaskInlineBytes in runtime_cabi.cpp.
        return bytes > 0 && bytes <= 64;
    }

    lir::Value* scalarAwaitResult(lir::Value* bits, const Type& t) {
        lir::Type* lt = lirType(t);
        if (t.isFloat()) {
            if (lt == f32Ty())
                return emit(lir::Opcode::BitCast, f32Ty(),
                            {emit(lir::Opcode::Trunc, i32Ty(), {bits})});
            return emit(lir::Opcode::BitCast, f64Ty(), {bits});
        }
        if (lt->isInt() && lt->bits() < 64)
            return emit(lir::Opcode::Trunc, lt, {bits});
        return bits;
    }

    lir::Value* lowerTaskCall(CallExpr* c, bool awaited) {
        FunctionDeclaration* d = c->function;
        if (!d) throw errorAt(c, "协程调用无法解析被调函数");
        bool receiver = c->target == CallExpr::Target::Method || c->target == CallExpr::Target::Ufcs;
        TaskLaunchSpec& spec = ensureTaskSpec(d, receiver);
        const bool fuseScalar = awaited && canFuseScalarAwait(spec, d);
        lir::Value* argObj = nullptr;
        taskLaunchArg(c, spec, receiver, &argObj, fuseScalar);

        lir::Value* wrapperPtr = castTo(lir::Opcode::BitCast, spec.wrapper, ptr0());
        lir::Value* argPtr = addSpaceCast(argObj, ptr0());
        lir::Value* loc = srcLocFor(callLocOf(c));
        if (awaited) {
            if (fuseScalar) {
                const uint64_t argBytes = layout_.allocSizeBytes(spec.argType);
                uint64_t resultOffset = 0;
                uint64_t resultSize = 0;
                if (!d->resultType().isVoid()) {
                    resultOffset = layout_.fieldOffsetBytes(spec.argType, spec.outputIndex);
                    resultSize = layout_.allocSizeBytes(lirType(d->resultType()));
                }
                lir::Value* bits = emit(lir::Opcode::Call, i64Ty(),
                    {awaitCallScalarFn(), wrapperPtr, argPtr,
                     ci(i64Ty(), argBytes), ci(i64Ty(), resultOffset),
                     ci(i64Ty(), resultSize), loc});
                lir::Value* result = nullptr;
                if (!d->resultType().isVoid())
                    result = scalarAwaitResult(bits, d->resultType());
                refreshAllGrowableCaches();
                emitExcCheck();
                return result;
            }
            lir::Value* handle = emit(lir::Opcode::Call, ptr0(),
                {goAwaitedFn(), wrapperPtr, argPtr, loc});
            emit(lir::Opcode::Call, i32Ty(), {awaitFn(), handle});
            // 结果必须在释放任务前读出：任务句柄持有参数对象的 GC 根。
            lir::Value* result = nullptr;
            if (!d->resultType().isVoid()) {
                lir::Value* out = gep(argObj, spec.argType,
                    {ci(i32Ty(), 0), ci(i32Ty(), static_cast<uint32_t>(spec.outputIndex))});
                result = loadValue(lirType(d->resultType()), out);
            }
            emit(lir::Opcode::Call, voidTy(), {taskReleaseFn(), handle});
            refreshAllGrowableCaches();
            emitExcCheck();
            return result;
        }

        // 后台 go：任务句柄不保留，交还运行时。隐式组仍持有任务引用，任务照常运行。
        lir::Value* handle = emit(lir::Opcode::Call, ptr0(), {goFn(), wrapperPtr, argPtr, loc});
        emitExcCheck();
        emit(lir::Opcode::Call, voidTy(), {taskReleaseFn(), handle});
        return nullptr;
    }

    // Foreign calls run on g0 through a generated native thunk. Slots contain
    // scalar bits; managed arrays are rooted separately and converted by runtime.
    std::unordered_map<FunctionDeclaration*, lir::Function*> externThunks_;

    lir::Value* ffiBits(lir::Value* v) {
        if (v->type()->isPtr()) return emit(lir::Opcode::PtrToInt, i64Ty(), {v});
        if (v->type()->isFloat()) {
            v = castTo(lir::Opcode::BitCast, v, v->type() == f32Ty() ? i32Ty() : i64Ty());
        }
        if (v->type() != i64Ty()) v = castTo(lir::Opcode::ZExt, v, i64Ty());
        return v;
    }

    lir::Value* ffiValue(lir::Value* bits, lir::Type* type) {
        if (type->isPtr()) return emit(lir::Opcode::IntToPtr, type, {bits});
        if (type->isFloat()) {
            if (type == f32Ty()) bits = castTo(lir::Opcode::Trunc, bits, i32Ty());
            return castTo(lir::Opcode::BitCast, bits, type);
        }
        return type == i64Ty() ? bits : castTo(lir::Opcode::Trunc, bits, type);
    }

    lir::Value* emitForeignCall(FunctionDeclaration* d, const std::vector<lir::Value*>& values, Loc at) {
        auto found = externThunks_.find(d);
        lir::Function* thunk;
        if (found == externThunks_.end()) {
            thunk = mod_->addFunction(ctx_.fnTy(voidTy(), {ptr0()}),
                                     "cm_ffi_thunk_" + std::to_string(externThunks_.size()), false);
            thunk->addArgument(ptr0());
            externThunks_[d] = thunk;
        } else thunk = found->second;
        uint64_t arrays = 0;
        auto* packedType = ctx_.arrayTy(i64Ty(), d->nparams + 1);
        auto* packed = entryAlloca(packedType);
        storeValue(ci(i64Ty(), 0), gep(packed, packedType, {ci(i32Ty(), 0), ci(i32Ty(), 0)}));
        for (size_t i = 0; i < values.size(); ++i) {
            if (d->paramType(i).isArray()) arrays |= uint64_t{1} << i;
            storeValue(ffiBits(values[i]), gep(packed, packedType, {ci(i32Ty(), 0), ci(i32Ty(), i + 1)}));
        }
        callRuntime(rtDecl("cm_ffi_call", voidTy(), {ptr0(), ptr0(), i32Ty(), i64Ty(), ptr0()}),
                    {thunk, asPtr0(packed), ci(i32Ty(), d->nparams), ci(i64Ty(), arrays), srcLocFor(at)});
        refreshAllGrowableCaches();
        if (d->resultType().isVoid()) return nullptr;
        return ffiValue(loadValue(i64Ty(), gep(packed, packedType, {ci(i32Ty(), 0), ci(i32Ty(), 0)})), lirType(d->resultType()));
    }

    lir::Value* lowerExtern(CallExpr* c, FunctionDeclaration* d) {
        std::vector<lir::Value*> values;
        size_t base = c->target == CallExpr::Target::Ufcs ? 1 : 0;
        if (base) {
            auto* m = as<MemberAccessExpr>(c->callee);
            values.push_back(pinIfHeapRef(convert(lowerExpr(m->object), m->object->semType(), d->paramType(0)), d->paramType(0)));
        }
        auto bound = lowerBoundArgs(c->argc, c->arguments().p, c->argNames(), d,
                                    static_cast<uint32_t>(base), true, false);
        for (lir::Value* v : bound) values.push_back(v);
        return emitForeignCall(d, values, c->parenToken());
    }

    void buildExternThunks() {
        for (const auto& item : externThunks_) {
            FunctionDeclaration* d = item.first;
            curFn_ = item.second;
            cur_ = curFn_->addBlock("entry");
            auto* slots = curFn_->argument(0);
            std::vector<lir::Type*> types;
            std::vector<lir::Value*> args;
            for (size_t i = 0; i < d->nparams; ++i) {
                auto* type = d->paramType(i).isArray() ? ptr0() : lirType(d->paramType(i));
                types.push_back(type);
                auto* value = loadValue(i64Ty(), gep(slots, i64Ty(), {ci(i64Ty(), i + 1)}));
                args.push_back(ffiValue(value, type));
            }
            auto* native = rtDecl(d->name().spell(), lirType(d->resultType()), types);
            std::vector<lir::Value*> operands{native};
            operands.insert(operands.end(), args.begin(), args.end());
            // No runtime helpers between the C return and errno capture.
            auto* result = emit(lir::Opcode::Call, lirType(d->resultType()), operands);
            if (!d->resultType().isVoid()) storeValue(ffiBits(result), slots);
            emit(lir::Opcode::Ret, voidTy());
        }
    }

    // 参数已按源码顺序求值并持根。成功路径没有分配、挂起或 GC 协作点。
    void lowerStringCopyTo(lir::Value* text, lir::Value* arr, lir::Value* at) {
        nullCheck(arr);
        auto* zero = ci(i64Ty(), 0);
        auto* valid = addBlock("append.offset");
        auto* nonempty = addBlock("append.nonempty");
        auto* copy = addBlock("append.copy");
        auto* extend = addBlock("append.extend");
        auto* grow = addBlock("append.grow");
        auto* done = addBlock("append.done");
        auto* bounds = panicBlock(CM_ERR_BOUNDS);
        condBrTo(icmp(lir::IPred::SLT, at, zero), bounds, valid);
        start(valid);
        auto* n = strLen(text);
        // 与运行时一致，空串只检查空引用和负偏移。
        condBrTo(icmp(lir::IPred::EQ, n, zero), done, nonempty);
        start(nonempty);
        auto field = [&](unsigned i) {
            return gep(arr, arrayObjTy(), {ci(i32Ty(), 0), ci(i32Ty(), i)});
        };
        auto* cap = loadValue(i64Ty(), field(2));
        // 两个操作数都在 [0, INT64_MAX] 内，和按无符号数比较不会回绕。
        auto* end = binOp(lir::Opcode::Add, at, n);
        condBrTo(icmp(lir::IPred::ULE, end, cap), copy, bounds);
        start(copy);
        auto* lenPtr = field(1);
        auto* identity = loadValue(i64Ty(), field(3));
        auto* fixed = icmp(lir::IPred::NE, binOp(lir::Opcode::And, identity, ci(i64Ty(), 2)),
                           ci(i64Ty(), 0));
        lir::BasicBlock* write = addBlock("append.write");
        lir::BasicBlock* fixedOk = addBlock("append.fixed");
        condBrTo(fixed, fixedOk, write);
        start(fixedOk);
        // 定长数组长度不变，写入区间必须已经落在 length 以内。
        condBrTo(icmp(lir::IPred::ULE, end, loadValue(i64Ty(), lenPtr)), write, bounds);
        start(write);
        auto* data = loadValue(ptr1(), field(0));
        auto* dst = asPtr0(gep(data, i8Ty(), {at}));
        auto* fn = rtDecl("cm_copy_utf8_bytes", voidTy(), {ptr0(), ptr0(), i64Ty()});
        emit(lir::Opcode::Call, voidTy(), {fn, dst, strData0(text), n});
        condBrTo(fixed, done, extend);
        start(extend);
        condBrTo(icmp(lir::IPred::ULT, loadValue(i64Ty(), lenPtr), end), grow, done);
        start(grow);
        storeValue(end, lenPtr);
        jumpTo(done);
        start(done);
    }

    lir::Value* lowerCall(CallExpr* c) {
        FunctionDeclaration* d = c->function;
        if (c->target == CallExpr::Target::Indirect) return lowerIndirectCall(c);
        if (c->target == CallExpr::Target::Method) {
            auto* member = as<MemberAccessExpr>(c->callee);
            if (!member) throw errorAt(c, "无法解析的方法调用");
            return lowerMethodCall(c, member);
        }
        if (c->target == CallExpr::Target::Dup) return lowerDup(c);
        if (c->target == CallExpr::Target::StringByteAt) {
            auto* member = as<MemberAccessExpr>(c->callee);
            if (!member) throw errorAt(c, "无法解析的 byteAt 调用");
            lir::Value* s = lowerExpr(member->object);
            lir::Value* idx = convert(lowerExpr(c->arguments()[0]), c->arguments()[0]->semType(),
                                      Type::integer64());
            return loadStringByte(s, idx);
        }
        if (c->target == CallExpr::Target::DynKeys) {
            auto* member = as<MemberAccessExpr>(c->callee);
            if (!member) throw errorAt(c, "无法解析的 keys 调用");
            lir::Value* boxed = lowerExpr(member->object);
            return callRuntime(dynKeysFn(), {dynObjPtr(boxed)});
        }
        if (c->target == CallExpr::Target::DynRemove) {
            auto* member = as<MemberAccessExpr>(c->callee);
            if (!member) throw errorAt(c, "无法解析的 remove 调用");
            lir::Value* boxed = lowerExpr(member->object);
            lir::Value* key = lowerExpr(c->arguments()[0]);
            callRuntime(dynRemoveFn(), {dynObjPtr(boxed), strData0(key), strLen(key)});
            return nullptr;
        }
        if (!d) throw errorAt(c->parenToken(), "无法解析被调用的函数");

        if (d->isExtern) return lowerExtern(c, d);
        if (d->isBuiltin) {
            const std::string builtinName = d->name().spell();
            if (builtinName == "println" || builtinName == "print") {
                lir::Value* v = c->arguments().empty() ? nullptr : lowerExpr(c->arguments()[0]);
                lir::Value* s;
                if (!v) s = nullString();
                else if (isStr(c->arguments()[0]->semType())) s = v;
                else s = pieceToString(v, c->arguments()[0]->semType());
                callRuntime(printStrFn(), {strData0(s), strLen(s)});
                if (builtinName == "println") callRuntime(printNlFn(), {});
                return nullptr;
            }
            if (d->intrinsic) return lowerIntrinsic(c, d);
            throw errorAt(c->parenToken(), "未知的内建函数: " + d->name().spell());
        }

        const bool copyTo = (d == stdStringCopyTo_ || d == stdArrayCopyRange_) && !hasAtomicInProgram_;
        lir::Function* f = copyTo ? nullptr : calleeOf(d, c->parenToken());
        std::vector<lir::Value*> args;
        size_t argBase = 0;
        std::vector<ExprNode*> argExprs;
        if (c->target == CallExpr::Target::Ufcs) {
            auto* member = as<MemberAccessExpr>(c->callee);
            if (!member) throw errorAt(c, "无法解析的 UFCS 调用");
            Type pt = d->paramType(0);
            if (pt.isVar()) args.push_back(varArgumentAddress(member->object));
            else args.push_back(pinIfHeapRef(
                convert(lowerExpr(member->object), member->object->semType(), pt), pt));
            argBase = 1;
        }
        auto bound = lowerBoundArgs(c->argc, c->arguments().p, c->argNames(), d,
                                    static_cast<uint32_t>(argBase), true, false);
        for (uint32_t i = 0; i < c->argc; ++i) argExprs.push_back(c->argumentForSlot(i));
        for (lir::Value* v : bound) args.push_back(v);
        if (copyTo) {
            LocScope callLoc(*this, callLocOf(c));
            if (d == stdArrayCopyRange_) {
                // 跳过标准库包装函数，保留运行时的区间检查和调用处诊断。
                auto* copy = rtDecl("cm_bytes_append", voidTy(),
                                    {ptr1(), ptr1(), i64Ty(), i64Ty(), i64Ty(), ptr0()});
                args.push_back(srcLocFor(callLocOf(c)));
                callRuntime(copy, args);
            } else {
                lowerStringCopyTo(args[0], args[1], args[2]);
            }
            return nullptr;
        }
        lir::Type* ret = mod_->fnTypeOf(f)->returnType();
        std::vector<lir::Value*> ops;
        ops.push_back(f);
        for (lir::Value* a : args) ops.push_back(a);
        lir::Value* call = emit(lir::Opcode::Call, ret, ops);
        noteGcBoundary();
        refreshAllGrowableCaches();
        // 语言函数也可能带着未处理的异常返回（它自己不处理，就往上传）。
        // 位置取被调用表达式的起点：诊断里要指向 `f(` 的 `f`，而不是整条语句。
        {
            LocScope callLoc(*this, callLocOf(c));
            emitExcCheck();
        }
        return pinIfHeapRef(call, d->resultType());
    }

    // ------------------------------------------------------------------
    // 语句
    // ------------------------------------------------------------------
    void lowerBlock(BlockExprNode* b) {
        scopes_.push_back(ScopeRec{});
        for (Node* s : b->body) lowerStmt(s);
        // 正常落到块尾：执行本块登记的 defer。没有 defer 时不产生任何指令。
        bool exitsHere = false;
        if (!scopes_.empty() && !scopes_.back().defers.empty() && !currentTerminated()) {
            emitDefersDownTo(scopes_.size() - 1);
            exitsHere = true;
        }
        (void)exitsHere;
        scopes_.pop_back();
    }

    void lowerLocalDecl(VarDeclarator* d) {
        Type t = d->semType();
        if (!typeOk(t)) throw errorAt(d->name(), "局部变量类型暂不支持: " + t.toString());

        if (d->captured) {
            lir::Value* slot = ensureLocal(d);
            if (d->initExpr) {
                lir::Value* v = convert(lowerExpr(d->initExpr), d->initExpr->semType(), t);
                storeValueTyped(slot, v, t);
            }
            return;
        }

        // 定长不逃逸标量数组：元素与 length 进帧，跳过堆上的数组头/数据缓冲。
        if (t.isArray() && canStackAllocateArray(d)) {
            int64_t cap = 0;
            fixedArrayCapacity(d, cap);
            auto* lit = as<ArrayLiteralExpr>(d->initExpr);
            const size_t n = lit ? lit->elements().size() : 0;
            StackArray sa;
            sa.elem = t.element();
            sa.capacity = cap;
            sa.data = entryAllocaN(lirType(sa.elem), cap);
            sa.length = entryAlloca(i64Ty());
            // 定长数组的长度始终等于声明长度，未写出的元素保持 0。读写都与 C 局部数组相同。
            storeValue(ci(i64Ty(), static_cast<uint64_t>(cap)), sa.length);
            zeroStackArrayGap(sa, ci(i64Ty(), 0), ci(i64Ty(), static_cast<uint64_t>(cap)));
            if (lit) {
                for (size_t i = 0; i < n; ++i) {
                    ExprNode* el = lit->elements()[static_cast<uint32_t>(i)];
                    lir::Value* v = convert(lowerExpr(el), el->semType(), sa.elem);
                    storeValue(v, gep(sa.data, lirType(sa.elem),
                                      {ci(i64Ty(), static_cast<uint64_t>(i))}));
                }
            }
            stackArrays_[d] = sa;
            return;
        }

        if (t.isClass() && tryStackAllocateObject(d)) return;

        // 每个局部变量一个槽：这是 clang 的常规做法，语义最稳、不依赖任何分析。
        // 值的提升（alloca → SSA 值）由 LLVM 的 mem2reg 完成，不在这里揣测。
        lir::Value* slot = ensureLocal(d);
        if (!d->dims().empty()) {
            auto* lit = as<ArrayLiteralExpr>(d->initExpr);
            if (d->initExpr && !lit) {
                lir::Value* v = convert(lowerExpr(d->initExpr), d->initExpr->semType(), t);
                storeValue(v, slot);
            } else {
                lir::Value* arr = makeArray(t, d->dims(), 0, lit);
                storeValue(arr, slot);
                // 定长缓冲地址不变：即使数组逃逸，只要本函数不改绑，就缓存 data 后直接寻址。
                if (canCacheFixedHeapArray(d)) rememberFixedData(d, arr);
            }
            rememberGrowableData(d, slot);
            return;
        }
        if (d->initExpr) {
            if (auto* lit = as<ArrayLiteralExpr>(d->initExpr)) {
                storeValue(makeArray(t, ExprSpan{}, 0, lit), slot);
            } else {
                lir::Value* v = convert(lowerExpr(d->initExpr), d->initExpr->semType(), t);
                storeValue(v, slot);
            }
            rememberGrowableData(d, slot);
            return;
        }
        storeValue(zeroVal(t), slot);
        rememberGrowableData(d, slot);
    }

    // defer 只在登记时记账，体在退出点才降级（见 emitDefersDownTo）。
    void lowerDeferStatement(DeferStatement* d) {
        if (scopes_.empty()) throw errorAt(d, "defer 必须在块内");
        scopes_.back().defers.push_back(d);
        hasDefers_ = true;
    }

    // throw expr; / throw;
    //   有值：求值异常对象后写入待处理槽，然后沿清理路径退出本函数。
    //   无值：catch 里的重抛，把 held 槽里的原异常重新置为待处理，保留身份与原始链。
    void lowerThrow(ThrowStatement* t) {
        if (t->value) {
            Type vt = t->value->semType();
            if (!isRef(vt)) throw errorAt(t->value, "throw 需要异常对象");
            lir::Value* exc = lowerExpr(t->value);
            // 异常对象是托管堆引用（AS1），cm_throw 收 ptr(0)。
            if (exc->type() != ptr0()) exc = addSpaceCast(exc, ptr0());
            callRuntime(throwFn(), {exc, srcLocFor(t->loc())});
        } else {
            // 无值重抛：重新抛出正在执行的 catch 接管的对象。
            // 这里不能再用 cm_exc_hold（held 槽在分派时已经空了），
            // 直接用 catch 体里那份值，身份与原始调用链都不变。
            if (catchHeld_.empty()) throw errorAt(t, "throw; 只能在 catch 内使用");
            lir::Value* held = catchHeld_.back();
            callRuntime(throwFn(), {held, srcLocFor(t->loc())});
        }
        // 异常已经登记。跳到当前异常出口：它要么是本函数某个作用域的
        // 清理链（跑 defer），要么是外层 try 的分派块，要么是函数出口。
        if (!currentTerminated()) jumpTo(currentExcTarget());
    }

    // try { body } catch (T e) { ... } ...
    //
    // 结构：tryBody → done
    //        dispatch: hold → 依次 catch_match → 命中进 catch 体 / 否则 restore + 外包
    // 每个 catch 体结束后跳到 done（catch 内再抛则走它自己的检查点）。
    void lowerTry(TryStatement* x) {
        lir::BasicBlock* dispatch = addBlock("dispatch");
        lir::BasicBlock* done = addBlock("trydone");
        std::vector<lir::BasicBlock*> bodies;
        for (size_t i = 0; i < x->catches.size(); ++i) bodies.push_back(addBlock("catch"));

        // try 体的异常目标就是分派块。scopeIndex 把「try 里面」和更外层隔开。
        tryDispatch_.push_back(TryFrame{dispatch, scopes_.size()});
        scopes_.push_back(ScopeRec{});
        lowerBlock(x->body);
        bool bodyFellThrough = !currentTerminated();
        // 正常落到 try 体末尾：先执行它自己的 defer，再跳过所有 catch。
        if (!currentTerminated() && !scopes_.back().defers.empty())
            emitDefersDownTo(scopes_.size() - 1);
        scopes_.pop_back();
        tryDispatch_.pop_back();
        if (bodyFellThrough) jumpTo(done);

        // ---- 分派 ----
        start(dispatch);
        // 异常已被本 try 接管：从待处理槽移到 held 槽，运行时的 held 槽持根，
        // catch 体里的分配不会把它回收。此后 pending 为空。
        lir::Value* held = callRuntime(holdFn(), {});
        for (size_t i = 0; i < x->catches.size(); ++i) {
            const CatchClause& c = x->catches[i];
            ObjectDeclaration* cls = classOfType(Type::object(c.type->spell()));
            if (!cls) throw errorAt(c.type, "未声明的异常类型 " + c.type->spell());
            lir::Value* match = callRuntime(catchMatchFn(), {held, classInfoOf(cls)});
            lir::Value* hit = icmp(lir::IPred::NE, match, ci(i32Ty(), 0));
            lir::BasicBlock* next = addBlock("catchnext");
            condBrTo(hit, bodies[i], next);
            start(next);
        }
        // 一个都不匹配：把异常放回待处理槽。try 里面的 defer 已经跑过；
        // 这里再清理更外层真正被离开的作用域，然后到外层 try 或函数出口。
        callRuntime(restoreFn(), {held});
        jumpTo(currentExcTarget());

        for (size_t i = 0; i < x->catches.size(); ++i) {
            const CatchClause& c = x->catches[i];
            start(bodies[i]);
            // catch 变量在帧里有自己的槽；held 槽在运行时侧同时持根，
            // 所以 catch 体内的分配不会回收它。
            lir::Value* slot = ensureLocal(c.var);
            catchHeld_.push_back(held);
            lir::Value* bound = held;
            if (slot->type() != held->type())
                bound = addSpaceCast(held, ptrAs(loadValue(slot->type(), slot)));
            storeValue(bound, slot);
            callRuntime(excCaughtFn(), {});
            lowerBlock(c.body);
            catchHeld_.pop_back();
            if (!currentTerminated()) {
                callRuntime(releaseFn(), {});
                jumpTo(done);
            }
        }
        start(done);
    }

    void lowerReturn(ReturnStatement* r) {
        const Type retT = curDecl_->resultType();
        lir::Value* v = nullptr;
        if (r->value && !retT.isVoid())
            v = convert(lowerExpr(r->value), r->value->semType(), retT);
        else if (r->value && retT.isVoid())
            lowerExpr(r->value);
        if (anyDefers()) {
            // 返回值先求值、再清理：defer 里改局部变量不影响已经算好的值。
            // 值先落槽，清理后重新读出再返回。
            if (v) storeValue(v, retSlot(lirType(retT)));
            emitDefersDownTo(0);
            if (v) v = loadValue(retSlotTy_, retSlot_);
        }
        ret(v);
    }

    void lowerIf(IfStatement* s) {
        lir::Value* cond = truth(lowerExpr(s->condition), s->condition->semType());
        lir::BasicBlock* thenB = addBlock("then");
        lir::BasicBlock* elseB = s->elseBranch ? addBlock("else") : nullptr;
        lir::BasicBlock* done = addBlock("join");
        condBrTo(cond, thenB, elseB ? elseB : done);
        start(thenB);
        lowerBlock(s->thenBranch);
        jumpTo(done);
        if (elseB) {
            start(elseB);
            lowerBlock(s->elseBranch);
            jumpTo(done);
        }
        start(done);
    }

    // 循环体单独一层作用域，记录它对应 loops_ 里的哪个循环，
    // 这样 break/continue 知道要跑到哪一层 defer 为止。
    void lowerLoopBody(BlockExprNode* body, bool isSwitch) {
        ScopeRec rec;
        rec.loopIndex = static_cast<int>(loops_.size()) - 1;
        rec.isSwitch = isSwitch;
        scopes_.push_back(std::move(rec));
        lowerBlock(body);
        scopes_.pop_back();
    }

    void lowerWhile(WhileStatement* s) {
        lir::BasicBlock* head = addBlock("while");
        lir::BasicBlock* body = addBlock("body");
        lir::BasicBlock* done = addBlock("done");
        jumpTo(head);
        start(head);
        emitSafepoint();
        lir::Value* cond = truth(lowerExpr(s->condition), s->condition->semType());
        condBrTo(cond, body, done);
        start(body);
        loops_.push_back({done, head});
        lowerLoopBody(s->body, false);
        emitLoopBackedgePoll();
        loops_.pop_back();
        jumpTo(head);
        start(done);
    }

    void lowerDoWhile(DoWhileStatement* s) {
        lir::BasicBlock* body = addBlock("body");
        lir::BasicBlock* test = addBlock("test");
        lir::BasicBlock* done = addBlock("done");
        jumpTo(body);
        start(body);
        loops_.push_back({done, test});
        lowerLoopBody(s->body, false);
        emitLoopBackedgePoll();
        loops_.pop_back();
        jumpTo(test);
        start(test);
        emitSafepoint();
        lir::Value* cond = truth(lowerExpr(s->condition), s->condition->semType());
        condBrTo(cond, body, done);
        start(done);
    }

    void lowerFor(ForStatement* f) {
        for (ExprNode* item : f->inits()) {
            if (auto* d = as<VarDeclarator>(item)) lowerLocalDecl(d);
            else lowerExpr(item);
        }
        lir::BasicBlock* head = addBlock("for");
        lir::BasicBlock* body = addBlock("body");
        lir::BasicBlock* step = addBlock("step");
        lir::BasicBlock* done = addBlock("done");
        jumpTo(head);
        start(head);
        emitSafepoint();
        if (f->condition) {
            lir::Value* cond = truth(lowerExpr(f->condition), f->condition->semType());
            condBrTo(cond, body, done);
        } else {
            jumpTo(body);
        }
        start(body);
        loops_.push_back({done, step});
        lowerLoopBody(f->body, false);
        emitLoopBackedgePoll();
        loops_.pop_back();
        jumpTo(step);
        start(step);
        for (ExprNode* item : f->updates()) lowerExpr(item);
        jumpTo(head);
        start(done);
    }

    void lowerRangeFor(RangeForStatement* f) {
        VarDeclarator* varDecl = f->rangeVar;
        lir::Value* varSlot = ensureLocal(varDecl);
        lir::BasicBlock* head = addBlock("rfor");
        lir::BasicBlock* body = addBlock("body");
        lir::BasicBlock* step = addBlock("step");
        lir::BasicBlock* done = addBlock("done");
        lir::Value* counter = entryAlloca(i64Ty());

        if (f->rangeHi) {
            // for (int i : lo..hi) 闭区间。
            lir::Value* lo = convert(lowerExpr(f->rangeExpr), f->rangeExpr->semType(), Type::integer64());
            lir::Value* hi = convert(lowerExpr(f->rangeHi), f->rangeHi->semType(), Type::integer64());
            storeValue(lo, counter);
            jumpTo(head);
            start(head);
            emitSafepoint();
            lir::Value* i = loadValue(i64Ty(), counter);
            lir::Value* more = icmp(lir::IPred::SLE, i, hi);
            condBrTo(more, body, done);
            start(body);
            storeValue(convert(i, Type::integer64(), varDecl->semType()), varSlot);
            loops_.push_back({done, step});
            lowerLoopBody(f->body, false);
            emitLoopBackedgePoll();
            loops_.pop_back();
            jumpTo(step);
            start(step);
            storeValue(binOp(lir::Opcode::Add, loadValue(i64Ty(), counter), ci(i64Ty(), 1)), counter);
            jumpTo(head);
            start(done);
            return;
        }

        const Type& srcT = f->rangeExpr->semType();
        if (srcT.isString()) {
            // ASCII 一字节一个码点。其他文本用 cm_str_next 沿字节向前解，不再对每个下标从头扫描。
            lir::Value* s = lowerExpr(f->rangeExpr);
            lir::Value* byteLen = strLen(s);
            storeValue(ci(i64Ty(), 0), counter);
            lir::BasicBlock* slow = addBlock("rslow");
            condBrTo(strIsAscii(s), head, slow);

            start(head);
            emitSafepoint();
            lir::Value* i = loadValue(i64Ty(), counter);
            condBrTo(icmp(lir::IPred::SLT, i, byteLen), body, done);
            start(body);
            lir::Value* byte = loadStringByte(s, i);
            storeValue(convert(castTo(lir::Opcode::ZExt, byte, i32Ty()), Type::wideChar(), varDecl->semType()), varSlot);
            loops_.push_back({done, step});
            lowerLoopBody(f->body, false);
            emitLoopBackedgePoll();
            loops_.pop_back();
            jumpTo(step);
            start(step);
            storeValue(binOp(lir::Opcode::Add, i, ci(i64Ty(), 1)), counter);
            jumpTo(head);

            lir::BasicBlock* shead = addBlock("rsh");
            lir::BasicBlock* sbody = addBlock("rsb");
            lir::BasicBlock* sstep = addBlock("rss");
            lir::Value* cpSlot = entryAlloca(i64Ty());
            lir::Value* nextSlot = entryAlloca(i64Ty());
            lir::Function* nextFn = rtDecl("cm_str_next", i64Ty(), {ptr0(), i64Ty(), i64Ty(), ptr0(), ptr0()});
            start(slow);
            jumpTo(shead);
            start(shead);
            emitSafepoint();
            lir::Value* off = loadValue(i64Ty(), counter);
            lir::Value* yielded = callRuntime(nextFn, {strData0(s), byteLen, off, asPtr0(cpSlot), asPtr0(nextSlot)});
            condBrTo(icmp(lir::IPred::NE, yielded, ci(i64Ty(), 0)), sbody, done);
            start(sbody);
            lir::Value* cp = castTo(lir::Opcode::Trunc, loadValue(i64Ty(), cpSlot), i32Ty());
            storeValue(convert(cp, Type::wideChar(), varDecl->semType()), varSlot);
            loops_.push_back({done, sstep});
            lowerLoopBody(f->body, false);
            emitLoopBackedgePoll();
            loops_.pop_back();
            jumpTo(sstep);
            start(sstep);
            storeValue(loadValue(i64Ty(), nextSlot), counter);
            jumpTo(shead);

            start(done);
            return;
        }

        if (!isArr(srcT) && !srcT.isVar())
            throw errorAt(f->rangeName(), "范围 for 只能遍历数组、string、整数区间或动态对象");
        // 一维或多维只扫最外维。动态对象先做成 var[] 浅值快照，循环里再改对象不会增减本轮次数。
        const Type elemT = srcT.isVar() ? Type::primitive(TokEnum::type_var) : srcT.element();
        StackArray* stackRange = srcT.isVar() ? nullptr : stackArrayOf(f->rangeExpr);
        CachedFixedArray* cachedRange =
            (!stackRange && !srcT.isVar()) ? cachedFixedArrayOf(f->rangeExpr) : nullptr;
        lir::Value* cachedData = nullptr;
        lir::Value* arr = nullptr;
        lir::Value* len = nullptr;
        if (stackRange) {
            len = loadValue(i64Ty(), stackRange->length);
        } else if (cachedRange) {
            cachedData = loadValue(ptr1(), cachedRange->dataSlot);
            len = cachedRange->capacity > 0
                ? static_cast<lir::Value*>(ci(i64Ty(), static_cast<uint64_t>(cachedRange->capacity)))
                : loadValue(i64Ty(), cachedRange->lengthSlot);
        } else {
            if (srcT.isVar()) {
                lir::Value* boxed = lowerExpr(f->rangeExpr);
                arr = pinHeapRef(callRuntime(dynValuesFn(), {dynObjPtr(boxed)}));
            } else {
                arr = lowerExpr(f->rangeExpr);
            }
            if (hasAtomicInProgram_) {
                len = sharedArrayLen(arr, false, f->rangeName());
            } else {
                nullCheck(arr);
                len = loadValue(i64Ty(), gep(arr, arrayObjTy(), {ci(i32Ty(), 0), ci(i32Ty(), 1)}));
            }
        }
        storeValue(ci(i64Ty(), 0), counter);
        jumpTo(head);
        start(head);
        emitSafepoint();
        lir::Value* i = loadValue(i64Ty(), counter);
        lir::Value* more = icmp(lir::IPred::SLT, i, len);
        condBrTo(more, body, done);
        start(body);
        lir::Value* elemVal = nullptr;
        if (stackRange) {
            lir::Type* elemTy = lirType(elemT);
            elemVal = loadValue(elemTy, gep(stackRange->data, elemTy, {i}));
        } else if (cachedRange) {
            lir::Type* elemTy = lirType(elemT);
            elemVal = loadValue(elemTy, gep(cachedData, elemTy, {i}));
        } else if (hasAtomicInProgram_) {
            elemVal = sharedArrayElemRead(arr, i, elemT, f->rangeName());
        } else {
            lir::Type* elemTy = lirType(elemT);
            lir::Value* data = loadValue(ptr1(), gep(arr, arrayObjTy(),
                                                    {ci(i32Ty(), 0), ci(i32Ty(), 0)}));
            elemVal = loadValue(elemTy, gep(data, elemTy, {i}));
        }
        // 快照里的元素已经是 var，再包一次会把标签当成整数。
        if (elemT.isVar() && varDecl->semType().isVar()) storeValue(elemVal, varSlot);
        else storeValue(convert(elemVal, elemT, varDecl->semType()), varSlot);
        loops_.push_back({done, step});
        lowerLoopBody(f->body, false);
        emitLoopBackedgePoll();
        loops_.pop_back();
        jumpTo(step);
        start(step);
        storeValue(binOp(lir::Opcode::Add, loadValue(i64Ty(), counter), ci(i64Ty(), 1)), counter);
        jumpTo(head);
        start(done);
    }

    lir::Value* switchMatchCond(lir::Value* v, const Type& vt, const SwitchMatch& m) {
        if (vt.isString()) {
            lir::Constant* lit = stringAggregate(m.stringValue);
            lir::Value* eq = callRuntime(strEqFn(),
                                         {strData0(v), strLen(v), strData0(lit), strLen(lit)});
            return icmp(lir::IPred::NE, eq, ci(i32Ty(), 0));
        }
        lir::Type* lt = lirType(vt);
        const bool unsign = unsignedCompare(vt);
        lir::Value* acc = nullptr;
        for (const auto& range : m.ranges) {
            lir::Value* lo = ci(lt, range.first);
            lir::Value* hi = ci(lt, range.second);
            lir::Value* cond;
            if (range.first == range.second) {
                cond = icmp(lir::IPred::EQ, v, lo);
            } else {
                lir::Value* a = icmp(unsign ? lir::IPred::UGE : lir::IPred::SGE, v, lo);
                lir::Value* b = icmp(unsign ? lir::IPred::ULE : lir::IPred::SLE, v, hi);
                cond = binOp(lir::Opcode::And, a, b);
            }
            acc = acc ? binOp(lir::Opcode::Or, acc, cond) : cond;
        }
        if (!acc) return ci(i1Ty(), 0);
        return acc;
    }

    // switch 的 case 常量展开。范围 case 变成逐个常量；总个数有上限，
    // 超过就退回比较链。上限只防「一个范围覆盖整个取值空间」这类病态展开：
    // 单条 switch 指令比等价的几千个比较块紧凑得多，所以放得比较宽。
    static constexpr int kMaxSwitchCases = 8192;

    bool expandCases(const SwitchStatement* x, const Type& vt,
                     std::vector<std::pair<int64_t, size_t>>& out) {
        if (vt.isString()) return false;
        for (size_t i = 0; i < x->cases.size(); ++i) {
            const SwitchCase& c = x->cases[i];
            if (c.isDefault) continue;
            for (const SwitchMatch& m : c.matches) {
                if (!m.unicode.empty()) return false;
                for (const auto& r : m.ranges) {
                    const int64_t lo = static_cast<int64_t>(r.first);
                    const int64_t hi = static_cast<int64_t>(r.second);
                    if (hi < lo) return false;
                    // +1 防回绕：hi-lo 可能是 INT64_MAX。
                    if (hi - lo >= kMaxSwitchCases) return false;
                    for (int64_t v = lo; v <= hi; ++v) {
                        if (static_cast<int>(out.size()) >= kMaxSwitchCases) return false;
                        out.push_back({v, i});
                        if (v == hi) break;
                    }
                }
            }
        }
        return true;
    }

    void lowerSwitch(SwitchStatement* x) {
        const Type& vt = x->value->semType();
        lir::Value* v = lowerExpr(x->value);
        lir::BasicBlock* done = addBlock("done");
        lir::BasicBlock* otherwise = done;
        std::vector<lir::BasicBlock*> bodies;
        for (const SwitchCase& c : x->cases) {
            bodies.push_back(addBlock("case"));
            if (c.isDefault) otherwise = bodies.back();
        }

        // 整数 case 能折成常量集合时，用一条 switch：CFG 只需 case+done，
        // 也不用为每个候选建一个 next 块。LLVM 后续还能据此生成跳表。
        std::vector<std::pair<int64_t, size_t>> expanded;
        if (expandCases(x, vt, expanded)) {
            auto* sw = makeInst(lir::Opcode::Switch, voidTy(), 1);
            sw->setOperand(0, v);
            for (const auto& e : expanded) {
                sw->addCase(e.first);
                sw->addSuccessor(bodies[e.second]);
            }
            sw->addSuccessor(otherwise);   // 最后一个后继是 default
            cur_->appendArena(sw);
        } else {
            for (size_t i = 0; i < x->cases.size(); ++i) {
                for (const SwitchMatch& m : x->cases[i].matches) {
                    lir::BasicBlock* next = addBlock("next");
                    lir::Value* cond = switchMatchCond(v, vt, m);
                    condBrTo(cond, bodies[i], next);
                    start(next);
                }
            }
            jumpTo(otherwise);
        }

        loops_.push_back({done, nullptr});
        for (size_t i = 0; i < x->cases.size(); ++i) {
            start(bodies[i]);
            lowerLoopBody(x->cases[i].body, true);
            jumpTo(done);
        }
        loops_.pop_back();
        start(done);
    }

    void lowerJump(JumpStatement* s) {
        if (loops_.empty()) throw errorAt(s, "循环外的跳转");
        // break/continue 跳出的是「最近的那个循环体作用域」以及它内侧的所有
        // 作用域，这些作用域的 defer 必须执行。switch 只提供 break 目标。
        const bool isBreak = s->isBreak();
        size_t lowest = SIZE_MAX;
        int loopIndex = -1;
        for (size_t i = scopes_.size(); i-- > 0;) {
            if (scopes_[i].loopIndex < 0) continue;
            if (!isBreak && scopes_[i].isSwitch) continue;
            lowest = i;
            loopIndex = scopes_[i].loopIndex;
            break;
        }
        if (lowest != SIZE_MAX && anyDefers()) emitDefersDownTo(lowest);
        if (isBreak) {
            jumpTo(loopIndex >= 0 ? loops_[static_cast<size_t>(loopIndex)].brk
                                  : loops_.back().brk);
            return;
        }
        if (loopIndex >= 0 && loops_[static_cast<size_t>(loopIndex)].cont) {
            jumpTo(loops_[static_cast<size_t>(loopIndex)].cont);
            return;
        }
        for (auto it = loops_.rbegin(); it != loops_.rend(); ++it) {
            if (it->cont) {
                jumpTo(it->cont);
                return;
            }
        }
        throw errorAt(s, "continue 没有外层循环");
    }

    void lowerGoStatement(GoStatement* s) {
        if (!as<CallExpr>(s->call)) throw errorAt(s, "go 后面必须是函数或方法调用");
        lowerTaskCall(static_cast<CallExpr*>(s->call), false);
    }

    void lowerAwaitGroup(AwaitGroupStatement* s) {
        lir::Value* handleSlot = entryAlloca(ptr0());
        storeValue(nullPtr(ptr0()), handleSlot);

        lir::BasicBlock* outerCleanup = !groupCleanupTargets_.empty()
            ? groupCleanupTargets_.back()
            : currentExcTarget();
        lir::BasicBlock* cleanup = addBlock("await_cleanup");
        lir::BasicBlock* saved = cur_;
        start(cleanup);
        lir::Value* handleForAbort = loadValue(ptr0(), handleSlot);
        callRuntime(groupAbortFn(), {handleForAbort});
        jumpTo(outerCleanup);
        cur_ = saved;
        groupCleanupTargets_.push_back(cleanup);

        lir::Value* canceller = nullPtr(ptr0());
        if (s->canceller) {
            canceller = lowerExpr(s->canceller);
            if (canceller->type() == ptr1()) canceller = addSpaceCast(canceller, ptr0());
        } else {
            canceller = castTo(lir::Opcode::IntToPtr, ci(i64Ty(), 1), ptr0());
        }

        lir::Value* groupHandle = emit(lir::Opcode::Call, ptr0(),
            {groupBeginFn(), canceller, srcLocFor(s->loc())});
        storeValue(groupHandle, handleSlot);
        emitExcCheck();

        struct ReceiverResult {
            LV lv;
            lir::Value* argSlot = nullptr;   // 参数对象指针槽（跨块可见）
            lir::Type* argType = nullptr;
            int outputIndex = -1;
            Type retType;
            Type dstType;
            bool scalarFused = false;
            lir::Value* tokenSlot = nullptr;
            uint64_t resultOffset = 0;
            uint64_t resultSize = 0;
        };
        std::vector<ReceiverResult> receivers;

        lir::BasicBlock* waitBlock = addBlock("await_wait");
        for (size_t i = 0; i < s->entries.size(); ++i) {
            const AwaitEntry& entry = s->entries[i];
            CallExpr* call = static_cast<CallExpr*>(entry.call);
            FunctionDeclaration* d = call->function;
            if (!d) throw errorAt(entry.goToken, "协程清单无法解析被调函数");

            // 接收变量的地址和参数对象都先落到栈槽：启动分支可能被跳过，
            // 后续等待块只能用在这些分支之外仍然有效的值。
            // const 接收变量的结果按普通赋值规则丢弃，不写回。
            const bool wantWrite = entry.target && !isConstWriteTarget(entry.target);
            ReceiverResult rec;
            if (wantWrite) {
                rec.lv = lowerLValue(entry.target);
                rec.dstType = entry.target->semType();
            }
            bool receiver = call->target == CallExpr::Target::Method ||
                            call->target == CallExpr::Target::Ufcs;
            TaskLaunchSpec& spec = ensureTaskSpec(d, receiver);
            rec.argType = spec.argType;
            rec.outputIndex = spec.outputIndex;
            rec.retType = d->resultType();
            const bool fuseThis = canFuseScalarAwait(spec, d) &&
                                  (!wantWrite || !d->resultType().isVoid());
            rec.scalarFused = fuseThis;
            if (wantWrite) {
                if (fuseThis) {
                    rec.tokenSlot = entryAlloca(ptr0());
                    storeValue(nullPtr(ptr0()), rec.tokenSlot);
                    rec.resultOffset = layout_.fieldOffsetBytes(spec.argType, spec.outputIndex);
                    rec.resultSize = layout_.allocSizeBytes(lirType(d->resultType()));
                } else {
                    rec.argSlot = entryAlloca(ptr1());
                    storeValue(nullPtr(ptr1()), rec.argSlot);
                }
                receivers.push_back(rec);
            }

            lir::BasicBlock* launch = addBlock("await_launch");
            lir::BasicBlock* skip = addBlock("await_skip");
            lir::BasicBlock* next = addBlock("await_next");

            lir::Value* stopped = emit(lir::Opcode::Call, i32Ty(),
                {groupCheckFn(), groupHandle});
            lir::Value* stopBit = icmp(lir::IPred::NE, stopped, ci(i32Ty(), 0));
            condBrTo(stopBit, skip, launch);

            start(launch);
            lir::Value* argObj = nullptr;
            taskLaunchArg(call, spec, receiver, &argObj, fuseThis);
            lir::Value* wrapperPtr = castTo(lir::Opcode::BitCast, spec.wrapper, ptr0());
            lir::Value* argPtr = addSpaceCast(argObj, ptr0());
            if (fuseThis) {
                if (!d->resultType().isVoid()) {
                    lir::Value* out = gep(argObj, spec.argType,
                        {ci(i32Ty(), 0), ci(i32Ty(), static_cast<uint32_t>(spec.outputIndex))});
                    storeValue(zeroVal(d->resultType()), out);
                }
                lir::Value* token = emit(lir::Opcode::Call, ptr0(),
                    {groupGoScalarFn(), groupHandle, wrapperPtr, argPtr,
                     ci(i64Ty(), layout_.allocSizeBytes(spec.argType)), srcLocFor(s->loc())});
                emitExcCheck();
                if (wantWrite) storeValue(token, receivers.back().tokenSlot);
            } else {
                emit(lir::Opcode::Call, voidTy(),
                    {groupGoFn(), groupHandle, wrapperPtr, argPtr, srcLocFor(s->loc())});
                emitExcCheck();
                if (wantWrite) storeValue(argObj, receivers.back().argSlot);
            }
            jumpTo(next);

            start(skip);
            jumpTo(next);

            start(next);
        }
        jumpTo(waitBlock);

        start(waitBlock);
        emit(lir::Opcode::Call, voidTy(), {groupWaitFn(), groupHandle});
        emitExcCheck();

        // 结果先转换到临时槽：转换失败也必须走 abort，不能部分提交。
        std::vector<std::pair<LV, lir::Value*>> pendingWrites;
        for (ReceiverResult& rr : receivers) {
            lir::Value* temp = entryAlloca(lirType(rr.dstType));
            // 被组取消/失败跳过的条目没有参数对象：不能读它的结果槽。
            // 这些条目随后会在 group_commit 判定失败，写回阶段不会执行。
            lir::Value* marker = rr.scalarFused
                ? loadValue(ptr0(), rr.tokenSlot)
                : loadValue(ptr1(), rr.argSlot);
            lir::Value* missing = icmp(lir::IPred::EQ, marker,
                                       rr.scalarFused ? nullPtr(ptr0()) : nullPtr(ptr1()));
            lir::BasicBlock* readB = addBlock("await_res");
            lir::BasicBlock* skipB = addBlock("await_nores");
            lir::BasicBlock* joinB = addBlock("await_resjoin");
            condBrTo(missing, skipB, readB);

            start(readB);
            lir::Value* result = nullptr;
            if (rr.scalarFused) {
                lir::Value* bits = emit(lir::Opcode::Call, i64Ty(),
                    {groupResultScalarFn(), marker, ci(i64Ty(), rr.resultOffset),
                     ci(i64Ty(), rr.resultSize)});
                result = scalarAwaitResult(bits, rr.retType);
            } else {
                lir::Value* out = gep(marker, rr.argType,
                    {ci(i32Ty(), 0), ci(i32Ty(), static_cast<uint32_t>(rr.outputIndex))});
                result = loadValue(lirType(rr.retType), out);
            }
            lir::Value* converted = convert(result, rr.retType, rr.dstType);
            storeValue(converted, temp);
            emitExcCheck();
            jumpTo(joinB);

            start(skipB);
            jumpTo(joinB);

            start(joinB);
            pendingWrites.push_back({rr.lv, temp});
        }

        groupCleanupTargets_.pop_back();
        emit(lir::Opcode::Call, voidTy(),
            {groupCommitFn(), groupHandle, srcLocFor(s->loc())});
        emitExcCheck();

        for (auto& pw : pendingWrites) {
            lir::Value* result = loadValue(lirType(pw.first.type), pw.second);
            writeLV(pw.first, result);
        }
    }

    void lowerStmt(Node* s) {
        if (!s) return;
        LocScope locScope(*this, s->loc());
        switch (s->tag) {
            case NodeKind::ImportExpr:
            case NodeKind::EmptyStatement:
                return;
            case NodeKind::VarDeclarator:
                lowerLocalDecl(static_cast<VarDeclarator*>(s));
                return;
            case NodeKind::ReturnStatement:
                lowerReturn(static_cast<ReturnStatement*>(s));
                return;
            case NodeKind::IfStatement:
                lowerIf(static_cast<IfStatement*>(s));
                return;
            case NodeKind::SwitchStatement:
                lowerSwitch(static_cast<SwitchStatement*>(s));
                return;
            case NodeKind::WhileStatement:
                lowerWhile(static_cast<WhileStatement*>(s));
                return;
            case NodeKind::DoWhileStatement:
                lowerDoWhile(static_cast<DoWhileStatement*>(s));
                return;
            case NodeKind::ForStatement:
                lowerFor(static_cast<ForStatement*>(s));
                return;
            case NodeKind::RangeForStatement:
                lowerRangeFor(static_cast<RangeForStatement*>(s));
                return;
            case NodeKind::JumpStatement:
                lowerJump(static_cast<JumpStatement*>(s));
                return;
            case NodeKind::BlockStatement:
                lowerBlock(static_cast<BlockStatement*>(s));
                return;
            case NodeKind::DeferStatement:
                lowerDeferStatement(static_cast<DeferStatement*>(s));
                return;
            case NodeKind::ThrowStatement:
                lowerThrow(static_cast<ThrowStatement*>(s));
                return;
            case NodeKind::TryStatement:
                lowerTry(static_cast<TryStatement*>(s));
                return;
            case NodeKind::GoStatement:
                lowerGoStatement(static_cast<GoStatement*>(s));
                return;
            case NodeKind::AwaitGroupStatement:
                lowerAwaitGroup(static_cast<AwaitGroupStatement*>(s));
                return;
            case NodeKind::AtomicStatement:
                lowerAtomic(static_cast<AtomicStatement*>(s));
                return;
            case NodeKind::ObjectDeclaration:
            case NodeKind::FunctionDeclaration:
                throw errorAt(s, unsupportedReason(s));
            default:
                lowerExpr(static_cast<ExprNode*>(s));
                return;
        }
    }

    // atomic 路径上的中间对象：局部/this 用 check_obj；全局/字段槽用 load_path。
    lir::Value* lowerAtomicPathObject(ExprNode* e) {
        if (auto* v = as<VariableExpr>(e)) {
            LocScope scope(*this, v->loc());
            switch (v->binding()) {
                case VariableExpr::Binding::This: {
                    lir::Value* self = currentThis(v);
                    return asPtr1(callRuntime(atomicCheckObjFn(),
                                             {asPtr0(self), srcLocFor(v->loc())}));
                }
                case VariableExpr::Binding::Local:
                case VariableExpr::Binding::Param: {
                    lir::Value* obj = lowerExpr(v);
                    return asPtr1(callRuntime(atomicCheckObjFn(),
                                             {asPtr0(obj), srcLocFor(v->loc())}));
                }
                case VariableExpr::Binding::Global: {
                    if (!v->decl) throw errorAt(v, "无法解析的全局变量");
                    return asPtr1(callRuntime(atomicLoadPathFn(),
                                             {asPtr0(ensureGlobal(v->decl)), srcLocFor(v->loc())}));
                }
                case VariableExpr::Binding::Field: {
                    if (!v->decl) throw errorAt(v, "无法解析的字段");
                    if (v->decl->isStatic) {
                        return asPtr1(callRuntime(atomicLoadPathFn(),
                                                 {asPtr0(ensureGlobal(v->decl)),
                                                  srcLocFor(v->loc())}));
                    }
                    lir::Value* self = asPtr1(callRuntime(
                        atomicCheckObjFn(), {asPtr0(currentThis(v)), srcLocFor(v->loc())}));
                    ObjectDeclaration* owner = currentFieldOwner(v->decl);
                    return asPtr1(callRuntime(
                        atomicLoadPathFn(),
                        {asPtr0(fieldPtr(self, owner, v->decl)), srcLocFor(v->loc())}));
                }
                default:
                    throw errorAt(v, "非法的 atomic 目标路径");
            }
        }
        if (auto* m = as<MemberAccessExpr>(e)) {
            LocScope scope(*this, m->memberName());
            if (m->kind() == MemberAccessExpr::Kind::StaticField && m->field) {
                return asPtr1(callRuntime(
                    atomicLoadPathFn(),
                    {asPtr0(ensureGlobal(m->field)), srcLocFor(m->memberName())}));
            }
            lir::Value* base = lowerAtomicPathObject(m->object);
            if (!m->field || !m->owner) throw errorAt(m->memberName(), "无法解析的字段");
            return asPtr1(callRuntime(
                atomicLoadPathFn(),
                {asPtr0(fieldPtr(base, m->owner, m->field)), srcLocFor(m->memberName())}));
        }
        throw errorAt(e, "非法的 atomic 目标路径");
    }

    void lowerAtomicTarget(ExprNode* target) {
        auto targetScalar = [&](lir::Value* slot, const Type& t) {
            callRuntime(atomicTargetScalarFn(),
                        {asPtr0(slot), ci(i32Ty(), elementSize(t))});
        };
        auto targetArraySlot = [&](lir::Value* slot, Loc at) {
            callRuntime(atomicTargetArraySlotFn(), {asPtr0(slot), srcLocFor(at)});
        };
        auto targetArrayObj = [&](lir::Value* arr, Loc at) {
            callRuntime(atomicTargetArrayFn(), {asPtr0(arr), srcLocFor(at)});
        };

        if (auto* v = as<VariableExpr>(target)) {
            LocScope scope(*this, v->loc());
            switch (v->binding()) {
                case VariableExpr::Binding::Local:
                case VariableExpr::Binding::Param: {
                    if (v->semType().isArray()) {
                        targetArrayObj(lowerExpr(v), v->loc());
                    } else if (v->binding() == VariableExpr::Binding::Local) {
                        if (!v->decl) throw errorAt(v, "无法解析的局部变量");
                        targetScalar(ensureLocal(v->decl), v->semType());
                    } else {
                        if (v->paramIndex >= params_.size())
                            throw errorAt(v, "形参下标越界");
                        targetScalar(params_[v->paramIndex], v->semType());
                    }
                    return;
                }
                case VariableExpr::Binding::Global: {
                    if (!v->decl) throw errorAt(v, "无法解析的全局变量");
                    lir::Value* slot = ensureGlobal(v->decl);
                    if (v->semType().isArray()) targetArraySlot(slot, v->loc());
                    else targetScalar(slot, v->semType());
                    return;
                }
                case VariableExpr::Binding::Field: {
                    if (!v->decl) throw errorAt(v, "无法解析的字段");
                    if (v->decl->isStatic) {
                        lir::Value* slot = ensureGlobal(v->decl);
                        if (v->semType().isArray()) targetArraySlot(slot, v->loc());
                        else targetScalar(slot, v->semType());
                        return;
                    }
                    lir::Value* self = asPtr1(callRuntime(
                        atomicCheckObjFn(), {asPtr0(currentThis(v)), srcLocFor(v->loc())}));
                    ObjectDeclaration* owner = currentFieldOwner(v->decl);
                    lir::Value* slot = fieldPtr(self, owner, v->decl);
                    if (v->semType().isArray()) targetArraySlot(slot, v->loc());
                    else targetScalar(slot, v->semType());
                    return;
                }
                default:
                    throw errorAt(v, "非法的 atomic 目标");
            }
        }
        if (auto* m = as<MemberAccessExpr>(target)) {
            LocScope scope(*this, m->memberName());
            if (m->kind() == MemberAccessExpr::Kind::StaticField && m->field) {
                lir::Value* slot = ensureGlobal(m->field);
                if (m->semType().isArray()) targetArraySlot(slot, m->memberName());
                else targetScalar(slot, m->semType());
                return;
            }
            lir::Value* base = lowerAtomicPathObject(m->object);
            if (!m->field || !m->owner) throw errorAt(m->memberName(), "无法解析的字段");
            lir::Value* slot = fieldPtr(base, m->owner, m->field);
            if (m->semType().isArray()) targetArraySlot(slot, m->memberName());
            else targetScalar(slot, m->semType());
            return;
        }
        throw errorAt(target, "非法的 atomic 目标");
    }

    void lowerAtomic(AtomicStatement* x) {
        LocScope scope(*this, x->loc());
        lir::BasicBlock* retry = addBlock("atomic.retry");
        lir::BasicBlock* bodyB = addBlock("atomic.body");
        jumpTo(retry);
        start(retry);
        callRuntime(atomicBeginFn(), {});
        for (ExprNode* t : x->targets) lowerAtomicTarget(t);
        lir::Value* entered = callRuntime(atomicEnterFn(), {srcLocFor(x->loc())});
        // enter：1 进入；0 路径/前置值失配，重试；-1 已取消（pending 已由 callRuntime 检查）。
        lir::Value* again = icmp(lir::IPred::EQ, entered, ci(i32Ty(), 0));
        condBrTo(again, retry, bodyB);

        start(bodyB);
        ScopeRec asc;
        asc.atomicLeave = true;
        scopes_.push_back(asc);
        if (x->body) lowerBlock(x->body);
        if (!currentTerminated()) callRuntime(atomicLeaveFn(), {});
        scopes_.pop_back();
    }

    // ------------------------------------------------------------------
    // 入口
    // ------------------------------------------------------------------
    // 启动期初始化：把全局数组这类需要运行时分配的初始化集中到 cm_init，
    // 由 cm_main 最先调用。等价于 LLVM 里挂在 llvm.global_ctors 上的函数。
    lir::Function* lowerGlobalInits() {
        if (pendingGlobals_.empty()) return nullptr;
        lir::Function* init = mod_->addFunction(ctx_.fnTy(voidTy(), {}), sym::kGlobalInit, false);
        curFn_ = init;
        curDecl_ = nullptr;
        curRet_ = Type::voidType();
        params_.clear();
        locals_.clear();
        stackArrays_.clear();
        cachedFixedArrays_.clear();
        cachedGrowableArrays_.clear();
        loops_.clear();
        panicBlocks_.clear();
        // 这些都是「每函数」状态：跨函数残留会让新函数引用上一个函数
        // 入口块里的 alloca（操作数不属于本函数），或带着别人的 defer 栈。
        scopes_.clear();
        hasDefers_ = false;
        insidePanic_ = false;
        tryDispatch_.clear();
        catchHeld_.clear();
        unwindBlock_ = nullptr;
        buildingCleanup_ = false;
        retSlot_ = nullptr;
        retSlotTy_ = nullptr;
        nullCheckedSlots_.clear();
        pendingAllocas_.clear();
        startFromNullCheck_ = false;
        thisSlot_ = nullptr;
        blockCounter_ = 0;
        entry_ = init->addBlock("entry");
        cur_ = entry_;

        for (VarDeclarator* d : pendingGlobals_) {
            const Type t = d->semType();
            lir::GlobalVariable* g = globals_.at(d);
            lir::Value* v;
            if (auto* lit = as<ArrayLiteralExpr>(d->initExpr)) {
                v = makeArray(t, d->dims(), 0, lit);
            } else if (!d->initExpr) {
                // 定长全局数组按声明长度分配；可增长全局数组长度为 0。
                v = makeArray(t, d->dims(), 0, static_cast<ArrayLiteralExpr*>(nullptr));
            } else {
                v = convert(lowerExpr(d->initExpr), d->initExpr->semType(), t);
            }
            storeValueTyped(g, v, t);
        }
        ret(nullptr);
        flushAllocas();
        return init;
    }

    // 内建异常类必须由程序入口登记一次。未登记时 cm_panic 只能打印位置并
    // 终止进程，运行时错误（越界、空引用等）无法被 catch 接住。
    // 这里顺带强制发出四个类描述，即使源码里一次都没提到它们。
    void registerBuiltinExceptions() {
        auto infoOf = [&](const char* name) -> lir::Value* {
            ObjectDeclaration* cls = classTableFind(Loc{name, 0, 0});
            if (!cls) {
                Parser* parser = Helper::contextParser();
                if (parser) {
                    auto it = parser->classTable.find(std::string(name));
                    if (it != parser->classTable.end()) cls = it->second;
                }
            }
            return cls ? classInfoOf(cls) : nullPtr(ptr0());
        };
        lir::Value* runtimeErr = infoOf("RuntimeError");
        lir::Value* cancelledErr = infoOf("CancelledError");
        lir::Value* timeoutErr = infoOf("TimeoutError");
        lir::Function* setFn = rtDecl("cm_rt_set_exceptions", voidTy(), {ptr0(), ptr0(), ptr0()});
        emit(lir::Opcode::Call, voidTy(), {setFn, runtimeErr, cancelledErr, timeoutErr});
    }

    // 全局引用/静态字段在初始化任何对象前登记为永久根。全局 var 必须走
    // value root（两字标签），类/数组/字符串槽按首字指针登记。
    void registerGlobalRoots() {
        for (auto& kv : globals_) {
            VarDeclarator* d = kv.first;
            lir::GlobalVariable* g = kv.second;
            const Type t = d->semType();
            if (t.isVar()) {
                callRuntime(varRootRegisterFn(), {asPtr0(g)});
            } else if (t.isString() || isRef(t)) {
                callRuntime(rootRegisterFn(), {asPtr0(g)});
            }
        }
    }

    void lowerEntryWrapper(FunctionDeclaration* mainDecl) {
        if (mainDecl->nparams > 0)
            throw errorAt(mainDecl->name(), "main 暂不支持参数");
        const Type retT = mainDecl->resultType();
        auto mainIt = fnMap_.find(mainDecl);
        if (mainIt == fnMap_.end() || !mainIt->second)
            throw Error("", 0, 0, "内部错误: 入口 main 尚未降级");
        lir::Function* userMain = mainIt->second;
        // symbolOf() 对入口模块的 main 必须产出约定的名字，否则 C 运行时
        // 按名字找不到入口。这条不变量以前只靠命名约定维持。
        if (userMain->name() != sym::kUserEntry)
            throw Error("", 0, 0, std::string("内部错误: main 的符号名应为 ") + sym::kUserEntry +
                                  "，实际是 " + userMain->name());
        lir::Function* wrap = mod_->addFunction(ctx_.fnTy(i32Ty(), {}), sym::kEntryWrapper, false);
        // 包装函数没有对应的源码函数，位置跟随用户的 main。
        setFunctionDebugLoc(wrap, mainDecl->loc());
        curFn_ = wrap;
        curFnDbgFile_ = wrap->debugFile();
        curFnDbgLine_ = wrap->debugLine();
        locCacheValid_ = false;
        curLoc_ = Loc{};
        curDecl_ = mainDecl;
        curRet_ = Type::integer();
        panicBlocks_.clear();
        // 这些都是「每函数」状态：跨函数残留会让新函数引用上一个函数
        // 入口块里的 alloca（操作数不属于本函数），或带着别人的 defer 栈。
        scopes_.clear();
        hasDefers_ = false;
        insidePanic_ = false;
        tryDispatch_.clear();
        catchHeld_.clear();
        unwindBlock_ = nullptr;
        buildingCleanup_ = false;
        retSlot_ = nullptr;
        retSlotTy_ = nullptr;
        nullCheckedSlots_.clear();
        pendingAllocas_.clear();
        startFromNullCheck_ = false;
        params_.clear();
        blockCounter_ = 0;
        entry_ = wrap->addBlock("bb0");
        cur_ = entry_;
        registerGlobalRoots();
        if (lir::Function* init = globalInit_) callRuntime(init, {});
        registerBuiltinExceptions();
        lir::Value* result = nullptr;
        if (retT.isVoid()) {
            callRuntime(userMain, {});
        } else {
            std::vector<lir::Value*> ops;
            ops.push_back(userMain);
            lir::Value* call = emit(lir::Opcode::Call, lirType(retT), ops);
            result = convert(call, retT, Type::integer());
        }
        ret(result ? result : ci(i32Ty(), 0));
        flushAllocas();
    }
};

Generator::Generator(int debugInfo, LoopSafepoints loops)
    : layout_(lir::DataLayout::x86_64()), loopSafepoints_(loops) {
    // 调试信息的唯一开关。位置采集（applyDebugLoc）与元数据输出
    // （setDebugEnabled）必须同时开或同时关。
    // 命令行 -g / --no-debug-info 优先；未指定时默认输出，CM_NO_DEBUG_INFO 可关闭。
    if (debugInfo > 0) debugOn_ = true;
    else if (debugInfo == 0) debugOn_ = false;
    else debugOn_ = std::getenv("CM_NO_DEBUG_INFO") == nullptr;
#if defined(__aarch64__) || defined(_M_ARM64)
    layout_ = lir::DataLayout::aarch64();
#endif
    std::string source = "cminus";
    if (Parser* entry = Helper::contextParser()) source = entry->lexer->filePath;
    mod_.reset(new lir::Module(ctx_, layout_, source));
}

void Generator::build() {
    // 默认输出调试信息：没有 !dbg 时，LLVM 的校验/优化报错只能指到 bbN，
    // 无法回到 C-- 源码行。CM_NO_DEBUG_INFO 可关闭（对照产物用）。
    // 开关已按 debugOn_ 统一在构造函数里读过，这里不再重复查环境变量。
    if (debugOn_) mod_->setDebugEnabled(true);
    detectAtomicUsage();
    // 按依赖顺序处理模块：被导入的模块先于导入者（与旧后端一致）。
    std::vector<Parser*> ordered;
    {
        std::set<Parser*> seen;
        std::function<void(Parser*)> visit = [&](Parser* m) {
            if (!m || !seen.insert(m).second) return;
            for (Parser* dep : m->imports) visit(dep);
            ordered.push_back(m);
        };
        for (auto& entry : Helper::pkg) visit(entry.second);
    }
    Parser* entryParser = Helper::contextParser();

    FunctionDeclaration* mainDecl = nullptr;

    // 第一遍：函数声明、全局变量。
    for (Parser* p : ordered) {
        const bool entryModule = (p == entryParser);
        for (Node* node : p->body) {
            if (auto* fn = as<FunctionDeclaration>(node)) {
                if (fn->isBuiltin || fn->isExtern) continue;
                const Node* bad = firstUnsupported(fn);
                const bool sigOk = typeOk(fn->resultType()) && [&]() {
                    for (size_t i = 0; i < fn->nparams; ++i)
                        if (!typeOk(fn->paramType(i))) return false;
                    return true;
                }();
                if (!sigOk) {
                    if (entryModule)
                        throw errorAt(fn->name(), "函数签名包含暂不支持的类型");
                    continue;
                }
                if (entryModule && bad) throw errorAt(bad, unsupportedReason(bad));
                if (p->isStd) {
                    if (fn->module() == "std.string" && fn->name().spell() == "copyTo" &&
                        fn->nparams == 3 && fn->paramType(0).isString() &&
                        fn->paramType(1).isArray() && fn->paramType(1).element().isChar() &&
                        fn->paramType(2) == Type::integer64() && fn->resultType().isVoid())
                        stdStringCopyTo_ = fn;
                    if (fn->module() == "std.array" && fn->name().spell() == "copyTo" &&
                        fn->nparams == 5 && fn->paramType(0).isArray() && fn->paramType(0).element().isChar() &&
                        fn->paramType(1).isArray() && fn->paramType(1).element().isChar() &&
                        fn->paramType(2) == Type::integer64() && fn->paramType(3) == Type::integer64() &&
                        fn->paramType(4) == Type::integer64() && fn->resultType().isVoid())
                        stdArrayCopyRange_ = fn;
                    continue;     // 标准库函数按需声明
                }
                predeclare(fn, !bad);
                // 被导入模块里生成不了的函数只留声明；记下来，供调用点报错。
                if (bad) bodylessDecls_[fn] = bad;
                {
                    std::vector<FunctionDeclaration*> lams;
                    collectLambdas(fn, lams);
                    for (FunctionDeclaration* lam : lams) {
                        const Node* lamBad = firstUnsupported(lam);
                        if (entryModule && lamBad) throw errorAt(lamBad, unsupportedReason(lamBad));
                        predeclare(lam, !lamBad);
                        if (lamBad) bodylessDecls_[lam] = lamBad;
                    }
                }
                if (entryModule && !fn->owner && fn->name().spell() == "main") {
                    mainDecl = fn;
                }
            } else if (auto* v = as<VarDeclarator>(node)) {
                if (!typeOk(v->semType())) {
                    if (entryModule)
                        throw errorAt(v->name(), "全局变量类型暂不支持: " + v->semType().toString());
                    continue;
                }
                lir::GlobalVariable* g = ensureGlobal(v);
                initGlobal(v, g, entryModule);
            } else if (auto* cls = as<ObjectDeclaration>(node)) {
                // 类本身不产代码；布局在真正用到（new / 字段访问）时才建立，
                // 这样没用到的类不会出现在输出的类型定义里。
                // 方法签名只需要 ptr，不需要布局，所以这里先登记方法即可。
                // 类体里的方法（含构造函数）要像顶层函数一样登记与降级。
                // 静态字段：每个声明建一个全局变量，初始化排到启动期。
                for (Node* member : cls->body) {
                    auto* v = as<VarDeclarator>(member);
                    if (!v || !v->isStatic) continue;
                    if (!typeOk(v->semType())) {
                        if (entryModule) throw errorAt(v->name(), "静态字段类型暂不支持: " + v->semType().toString());
                        continue;
                    }
                    lir::GlobalVariable* g = ensureGlobal(v);
                    initGlobal(v, g, entryModule);
                }
                for (Node* member : cls->body) {
                    auto* fn = as<FunctionDeclaration>(member);
                    if (!fn || fn->isBuiltin) continue;
                    if (!typeOk(fn->resultType())) continue;
                    bool paramsOk = true;
                    for (size_t i = 0; i < fn->nparams; ++i)
                        if (!typeOk(fn->paramType(i))) paramsOk = false;
                    if (!paramsOk) continue;
                    if (p->isStd) continue;     // 标准库方法按需声明
                    const Node* bad = firstUnsupported(fn);
                    if (entryModule && bad) throw errorAt(bad, unsupportedReason(bad));
                    predeclare(fn, !bad);
                    if (bad) bodylessDecls_[fn] = bad;
                    std::vector<FunctionDeclaration*> lams;
                    collectLambdas(fn, lams);
                    for (FunctionDeclaration* lam : lams) {
                        const Node* lamBad = firstUnsupported(lam);
                        if (entryModule && lamBad) throw errorAt(lamBad, unsupportedReason(lamBad));
                        predeclare(lam, !lamBad);
                        if (lamBad) bodylessDecls_[lam] = lamBad;
                    }
                }
            }
        }
    }

    // 用下标遍历：标准库等按需登记的函数会在降级过程中追加到 definitions_。
    for (size_t di = 0; di < definitions_.size(); ++di)
        lowerFunctionBody(definitions_[di]);

    if (!mainDecl) throw Error("", 0, 0, "缺少 main 函数");
    globalInit_ = lowerGlobalInits();
    lowerEntryWrapper(mainDecl);
    buildExternThunks();

    if (std::getenv("CM_IR_STATS")) dumpModuleStats(*mod_);

    // 生成结束时就校验一次：错误信息能带上生成阶段已经算好的上下文，
    // 之后打印不必再查一遍（大模块上校验约占总打印时间的一半）。
    std::string verifyError;
    if (!lir::verifyModule(*mod_, verifyError))
        throw Error("", 0, 0, "内部错误: 生成的 IR 无效: " + verifyError);
    mod_->setVerifyOnPrint(false);
}

void Generator::run(std::ostream& os) {
    PhaseReport phase;
    phase.mark("frontend");
    build();
    phase.mark("build");
    lir::printModule(*mod_, os);
    phase.mark("print");
}

std::string Generator::run() {
    PhaseReport phase;
    phase.mark("frontend");
    build();
    phase.mark("build");
    std::string text = lir::printModule(*mod_);
    phase.mark("print");
    if (phase.on) std::cerr << "[ir] 输出 " << (text.size() / 1048576) << "MB\n";
    return text;
}

} // 结束匿名命名空间

static int debugMode(DebugInfo debug) { return static_cast<int>(debug); }

std::string generate(DebugInfo debug, LoopSafepoints loops) {
    Generator g(debugMode(debug), loops);
    return g.run();
}

void generate(std::ostream& os, DebugInfo debug, LoopSafepoints loops) {
    Generator g(debugMode(debug), loops);
    g.run(os);
}

void generateModule(const std::function<void(cminus::ir::Module&)>& visitor, DebugInfo debug,
                    LoopSafepoints loops) {
    Generator g(debugMode(debug), loops);
    g.build();
    visitor(*g.module());
}

} // 结束命名空间 irgen

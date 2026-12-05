// IR：中间表示，即编译器在源码与机器指令之间使用的指令形式。
// IR.h：中间表示（IR）的声明
// 后端中间表示：基本块 + 虚拟寄存器的三地址码。
//
// 设计要点：
// SSA：静态单赋值形式，每个中间变量只赋值一次。
//  1. 虚拟寄存器可以被多次赋值（不是 SSA），局部变量直接映射为虚拟寄存器。
// GC：垃圾回收，自动查找并释放不再使用的对象。
//  2. 每个虚拟寄存器带值类别：Int(非引用 64 位)、F32、F64、Ref(GC 引用)。
//     帧映射据此标记引用槽，见 design/frame-layout.md。
//  3. 窄整数在寄存器里按符号或零扩展保存；产生窄结果的运算之后显式插入 Ext。
//  4. 整数除以零的结果为零，由 SDiv/UDiv/SRem/URem 的语义保证，不是陷阱。
//  5. 所有 GC 引用的堆写入使用 StoreRef，读取使用 LoadRef。
#ifndef backend_ir_IR_h
#define backend_ir_IR_h

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace backend {
namespace ir {

enum class VT : uint8_t { Int, F32, F64, Ref, VarMeta };
const char* vtName(VT t);

typedef int Reg;           // 虚拟寄存器编号，-1 表示没有
const Reg NoReg = -1;

enum class Op : uint8_t {
    Const,      // 含义：dst = imm（加载立即数）
    FConst,     // dst = 浮点常量(imm 保存位模式)，类型取 type
    SymAddr,    // dst = 符号 sym 的地址
    Mov,        // 含义：dst = a（复制）
    Add, Sub, Mul,
    SDiv, UDiv, SRem, URem,
    And, Or, Xor,
    Shl, AShr, LShr,
    Neg, Not,
    FAdd, FSub, FMul, FDiv, FNeg,
    Cmp,        // dst = (a cc b)，整数/引用比较，结果 0 或 1
    FCmp,       // dst = (a cc b)，浮点比较
    Ext,        // dst = 按 ext 把 a 的低位扩展回 64 位
    CvtSI2F,    // 有符号 64 位整数转浮点，type 为目标浮点类型
    CvtUI2F,    // 无符号 64 位整数转浮点
    CvtF2SI,    // 浮点转有符号 64 位整数(向零截断)，源类型为 srcType
    CvtF2F,     // float 与 double 互转，源类型 srcType，目标 type
    Load,       // dst = *(size 字节)(a + imm)，isSigned 决定扩展方式
    Store,      // *(size 字节)(a + imm) = b
    LoadRef,    // 含义：dst = cm_load_ref(a + imm)（读取引用字段）
    StoreRef,   // 含义：cm_store_ref(a + imm, b)（写入引用字段）
    SlotAddr,   // dst = 栈槽 imm 的地址(只用于紧接着传给运行时函数)
    Call,       // 含义：[dst, dst2] = callee(args...)（调用，可有两个返回值）
    Poll,       // dst = request epoch changed; acknowledge before entering slow path
    VarMove,    // pair copy; no certified preemption point inside the operation
    Ret,        // 含义：return a, b（返回）
    Jmp,        // 含义：goto target0（无条件跳转）
    Br,         // 含义：if (a != 0) goto target0 else goto target1（条件跳转）
    Trap        // 不可达
};

enum class Cond : uint8_t { Eq, Ne, SLt, SLe, SGt, SGe, ULt, ULe, UGt, UGe };
const char* condName(Cond c);

enum class ExtKind : uint8_t { S8, S16, S32, Z8, Z16, Z32 };
const char* extName(ExtKind e);

// 被调用者种类：语言函数遵守 frame-layout.md 的语言约定，
// ABI：二进制调用约定，规定参数传递、返回值和寄存器使用方式。
// 运行时/外部函数遵守目标平台 C ABI。
enum class CallKind : uint8_t { Language, Runtime };

struct Inst {
    Op op = Op::Trap;
    VT type = VT::Int;          // 结果类型(浮点运算和转换用)
    VT srcType = VT::Int;       // 转换的源类型
    Reg dst = NoReg;
    Reg dst2 = NoReg;           // 两槽返回的第二个结果
    Reg a = NoReg;
    Reg b = NoReg;
    int64_t imm = 0;
    uint8_t size = 8;           // Load/Store 的访问宽度：1 2 4 8
    bool isSigned = false;      // Load 是否符号扩展
    Cond cc = Cond::Eq;
    ExtKind ext = ExtKind::S32;
    CallKind callKind = CallKind::Language;
    std::string sym;            // SymAddr / Call 的符号
    Reg callee = NoReg;         // 间接调用的目标寄存器(未使用时为 NoReg)
    std::vector<Reg> args;
    int target0 = -1;
    int target1 = -1;
    bool asyncSafe = true;    // false while runtime output has not yet been published to GC roots
    int asyncUnwind = -1;      // certified async cancellation destination; -1 means scheduling only
    int line = 0, col = 0;      // 源码位置，用于诊断
};

struct Block {
    int id = 0;
    std::vector<Inst> insts;
};

struct StackSlot {
    uint32_t size = 0;          // 字节数，向上取整为 8 的倍数
};

struct Function {
    std::string name;           // 目标文件符号名(不含平台前缀)
    std::string display;        // 源码层名称，用于调试和异常诊断
    std::vector<VT> regTypes;   // 下标即虚拟寄存器编号
    int paramCount = 0;         // 虚拟寄存器 0..paramCount-1 是形参
    std::vector<VT> returns;    // 0 至 2 个返回槽
    std::vector<Block> blocks;  // blocks[0] 是入口
    std::vector<StackSlot> slots;
    bool exported = true;

    Reg newReg(VT t) { regTypes.push_back(t); return static_cast<Reg>(regTypes.size()) - 1; }
    int newBlock() { Block b; b.id = static_cast<int>(blocks.size()); blocks.push_back(b); return b.id; }
    int newSlot(uint32_t size) {
        StackSlot s; s.size = (size + 7) & ~7u; slots.push_back(s);
        return static_cast<int>(slots.size()) - 1;
    }
};

// 数据段内容。bytes 里需要填入符号地址的位置由 relocs 描述(64 位绝对地址)。
struct DataReloc {
    uint32_t offset = 0;
    std::string symbol;
    int64_t addend = 0;
};

struct DataItem {
    std::string name;
    bool writable = false;      // true 放进可写数据段，否则放只读数据段
    uint32_t align = 8;
    std::vector<uint8_t> bytes;
    std::vector<DataReloc> relocs;
    bool exported = false;
};

struct Module {
    bool asyncRequired = false;
    std::vector<Function> functions;
    std::vector<DataItem> data;

    // 帧描述(CmFrameDesc 位图)由代码生成器按函数生成，这里只记录需要的外部符号。
    std::vector<std::string> externs;
};

// 文本形式，用于测试和调试。
std::string print(const Function& fn);
std::string print(const Module& m);

// 结构校验：每个块以终结指令结尾，跳转目标有效，寄存器编号在范围内。
// 返回空字符串表示通过，否则是第一条错误说明。
std::string verify(const Module& m);

} // 结束 ir 命名空间
} // 结束 backend 命名空间

#endif // 结束条件编译：backend_ir_IR_h。

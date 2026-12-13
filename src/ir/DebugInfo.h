// DebugInfo.h：LLVM 调试元数据（!dbg）的编号分配与输出。
//
// 与 Module.cpp 分开的原因：调试元数据是一套独立的编号体系（显式 !N、
// 稠密编号、位置去重），和「把指令拼成文本」是两件事。放在一起会让
// Module.cpp 变成一个什么都做的文件。
//
// 使用顺序固定为「先分配、后输出」：
//   DebugInfo dbg(m);             // 决定各段的起始编号
//   dbg.location(行, 列, scope)    // 打印指令时取/建 DILocation 编号
//   dbg.appendTo(m, out);          // 全部指令打印完之后输出 !N 定义
#ifndef cminus_ir_DebugInfo_h
#define cminus_ir_DebugInfo_h

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace cminus {
namespace ir {

class Module;
class Sink;

// 把无符号整数直接追加到缓冲，不产生 std::to_string 的临时字符串。
// 打印路径上这个转换会执行几十万到上百万次。
void appendUInt(std::string& out, unsigned long long v);

class DebugInfo {
public:
    // 从模块收集编号布局。模块未启用调试信息时 enabled() 为 false，
    // 此时各接口都不产生输出。
    explicit DebugInfo(Module& m);

    bool enabled() const { return enabled_; }

    // 第 i 个「有定义的函数」对应的 DISubprogram 编号。
    unsigned subprogramId(size_t definedIndex) const {
        return firstSubprogram_ + static_cast<unsigned>(definedIndex);
    }

    // 取 (行, 列, scope) 对应的 DILocation 编号，没有就分配一个。
    // 同一位置只输出一条 DILocation。
    unsigned location(unsigned line, unsigned col, unsigned scope) {
        // 相邻指令绝大多数落在同一源码行，这里直接命中上一次的结果，
        // 省掉每条指令一次哈希查找（大模块上是上百万次）。
        if (hasLast_ && line == lastLine_ && col == lastCol_ && scope == lastScope_)
            return lastId_;
        const unsigned id = locationSlow(line, col, scope);
        hasLast_ = true;
        lastLine_ = line;
        lastCol_ = col;
        lastScope_ = scope;
        lastId_ = id;
        return id;
    }

    // 追加 !llvm.dbg.cu / DIFile / DISubprogram / DILocation 等全部定义。
    // 必须在所有指令打印完之后调用，否则编号还不完整。
    // 写进任意 Sink：打印到流时元数据段有近 1 GB，必须边生成边落盘。
    void appendTo(Module& m, Sink& out) const;

private:
    // DILocation 的键：行、列、scope。scope 相同则函数相同。
    struct LocKey {
        unsigned line, col, scope;
        bool operator==(const LocKey& o) const {
            return line == o.line && col == o.col && scope == o.scope;
        }
    };
    // 槽里不存 scope（表本来就是单 scope 的），但**哈希必须用同一个函数**：
    // 扩容重哈希时如果少喂一个字段（曾经写成 scope=0），新旧桶位置就不一致，
    // 表里的条目会全部落在查询探不到的桶上，去重直接失效。
    // 所以统一走 locHash(line, col, scope)，槽记录里也保留 scope 供重哈希用。
    struct LocKeyHash {
        size_t operator()(const LocKey& k) const { return locHash(k.line, k.col, k.scope); }
    };
    static size_t locHash(unsigned line, unsigned col, unsigned scope) {
        size_t h = scope;
        h = h * 0x9e3779b97f4a7c15ull + line;
        h = h * 0x9e3779b97f4a7c15ull + col;
        return h;
    }

    bool enabled_ = false;
    unsigned compileUnit_ = 0;
    unsigned firstFile_ = 1;
    unsigned fileCount_ = 0;
    unsigned subroutineType_ = 0;
    unsigned typeArray_ = 0;
    unsigned dwarfVersion_ = 0;
    unsigned debugVersion_ = 0;
    unsigned firstSubprogram_ = 0;
    unsigned firstLocation_ = 0;
    unsigned nextId_ = 0;

    unsigned locationSlow(unsigned line, unsigned col, unsigned scope);

    // 最近一次位置查询的结果（见 location()）。
    bool hasLast_ = false;
    unsigned lastLine_ = 0, lastCol_ = 0, lastScope_ = 0, lastId_ = 0;

    // 位置去重只需要在同一个 scope（= 同一个函数）内做：
    // 不同函数的相同行列是不同的 DILocation。打印时同一函数的指令连续出现，
    // scope 单调推进，所以维护一张「当前 scope 的局部表」即可。
    // 这样 funcs（每函数一条指令）完全不建表，stmts（单函数数万条）
    // 也只占一张小表，不需要按整个模块的指令数预分配。
    //
    // 表里所有槽都属于当前 scope，键里不再重复存 scope —— 大模块上这张表
    // 会到 3000 万个槽，每个槽省 8 字节就是 240 MB。
    // id == 0 表示空槽：LLVM 编号从 0 起，但位置编号一定 ≥ 1
    // （compileUnit / DIFile / DISubroutineType 先占掉前面的号）。
    struct Slot {
        unsigned line = 0;
        unsigned col = 0;
        unsigned id = 0;        // 0 表示空槽
    };
    std::vector<Slot> slots_;   // 当前 scope 的局部表，容量是 2 的幂
    unsigned curScope_ = 0;
    bool hasScope_ = false;
    size_t usedInScope_ = 0;
    void resetSlotsFor(unsigned scope);
    void growSlots();
    // 编号是连续分配的，按发生顺序记一份，输出时直接遍历：
    // 不需要排序，产物也稳定。
    std::vector<LocKey> byId_;
};

} // 结束命名空间 ir
} // 结束命名空间 cminus

#endif // 结束条件编译：cminus_ir_DebugInfo_h。

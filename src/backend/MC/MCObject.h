#ifndef cminus_backend_MCObject_h
#define cminus_backend_MCObject_h

#include "MCInst.h"

#include <functional>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace backend {

// 目标文件里的一个符号。
struct MCSymbol {
    std::string name;
    uint32_t section = 0;    // 段下标（0 表示未定义）
    uint32_t offset = 0;     // 段内偏移
    bool defined = false;
    bool global = true;
};

// 一条需要重定位的项：段内 offset 处的数据要在链接期由符号地址修正。
struct MCRelocation {
    uint32_t section = 0;    // 段下标（1 起；由构建器填写）
    uint32_t offset = 0;     // 段内偏移
    std::string symbol;
    bool pcRelative = false;
    int32_t addend = 0;
    // log2(字段宽度)：2 = 4 字节，3 = 8 字节。
    uint8_t length = 2;
    // Mach-O x86_64 重定位类型：0 = UNSIGNED，1 = SIGNED，2 = BRANCH。
    uint8_t type = 0;
};

// 一个段。
struct MCSection {
    std::string name;         // 段内名字，如 __text / __data
    std::string segname;      // 所属大段，如 __TEXT / __DATA
    std::vector<uint8_t> bytes;
    uint32_t alignLog2 = 0;   // 对齐是 2^alignLog2 字节
    uint32_t flags = 0;       // section_64 的 flags
    std::vector<MCRelocation> relocations;
};

// 一个全局变量在目标文件里的形态。
// MC 层不依赖 IR：驱动层把初始值序列化成字节后交下来。
struct MCGlobal {
    std::string name;
    std::vector<uint8_t> bytes;
    unsigned align = 1;       // 字节对齐（2 的幂）
    bool readOnly = false;    // true -> __TEXT,__const
    // 初始化器里的符号地址。offset 相对 bytes 起点，构建器负责加上放置偏移。
    std::vector<MCRelocation> relocations;
};

// 单个函数的机器指令序列，由上层（CodeGenPassPipeline -> MC 对象层）给出。
struct MCFunction {
    // 定长指令目标在选择后输出机器字，局部分支已解析。跨符号修正交给对象层。
    std::vector<uint32_t> words;
    std::vector<MCRelocation> relocations;
    std::string name;
    std::vector<MCInst> instrs;
    // 可异步停靠的原始机器指令起点：MC 指令下标 -> 编译期根点编号。
    // 序言、尾声和寄存器分配插入的溢出访存指令不在这里。
    struct GcPoint {
        size_t instrIndex = 0;
        unsigned gcPointId = 0;
        uint32_t registerMask = 0;
        // 该根点上存活的指针溢出槽，值相对 rbp 的字节偏移（通常为负）。
        std::vector<int32_t> stackOffsets;
    };
    std::vector<GcPoint> gcPoints;
    // 函数内的基本块标签 -> 指令下标。分支目标用它解析成函数内偏移。
    std::map<std::string, size_t> labels;
    // 指令下标 i 处有一个标签（用于计算相对位移）。
    std::map<size_t, std::string> labelAtInstr;
    // 被调用者保存寄存器的 DWARF 编号，顺序与帧里 rbp-8、-16… 一致。
    std::vector<uint8_t> ehFrameSavedRegs;
    // 帧 GC 位图：只读全局，由帧布局生成，对象构建器写入 __TEXT,__const。
    std::string frameGcBitsName;
    std::vector<uint8_t> frameGcBits;
    std::string frameGcValuesName;
    std::vector<uint8_t> frameGcValues;
    // 静态精确帧图，供后续逐点异步栈扫描使用。
    std::string framePreciseBitsName;
    std::vector<uint8_t> framePreciseBits;
    std::string framePreciseValuesName;
    std::vector<uint8_t> framePreciseValues;
    // 帧字节数。回收时用「帧指针 − frameSize」得到位图的第 0 个字。
    uint32_t frameSize = 0;
};

// 把一组函数与全局变量布局成目标文件：
//   - 逐条编码函数，函数内分支直接回填，跨函数调用产生 BRANCH 重定位；
//   - 全局变量放入 __TEXT,__const（只读）或 __DATA,__data；
//   - 同时建立符号表（含被引用但未定义的外部符号）。
class MCObjectBuilder {
public:
    // 生成段与符号表。失败时 error 给出原因。
    bool build(const std::vector<MCFunction>& functions,
               const std::vector<MCGlobal>& globals,
               std::string& error);

    bool build(size_t functionCount,
               const std::function<bool(size_t, MCFunction&, std::string&)>& nextFunction,
               const std::vector<MCGlobal>& globals, std::string& error);

    bool build(size_t functionCount,
               const std::function<bool(size_t, MCFunction&, std::string&)>& nextFunction,
               size_t globalCount,
               const std::function<const MCGlobal*(size_t, std::string&)>& nextGlobal,
               std::string& error);

    const std::vector<MCSection>& sections() const { return sections_; }
    const std::vector<MCSymbol>& symbols() const { return symbols_; }

private:
    std::vector<MCSection> sections_;
    std::vector<MCSymbol> symbols_;
};

} // namespace backend

#endif

// Object.h：目标文件的通用表示
// 与平台无关的目标文件模型：三个节、符号、重定位。
// 具体格式（Mach-O、ELF、COFF）由各自的写入器负责。
#ifndef backend_obj_Object_h
#define backend_obj_Object_h

#include <cstdint>
#include <string>
#include <vector>

namespace backend {
namespace obj {

enum class Sec : uint8_t { Text, ROData, Data };

enum class RelocKind : uint8_t {
    Branch32,   // call/jmp 的 rel32，目标为函数符号
    PcRel32,    // RIP 相对的 32 位位移（lea / mov）
    Abs64,      // 数据中的 64 位绝对地址
    Arm26,      // AArch64 B/BL 的 26 位字偏移
    ArmPage21,  // AArch64 ADRP 的页地址(21 位)
    ArmPageOff12 // AArch64 ADD/LDR 的页内低 12 位
};

struct Reloc {
    Sec section = Sec::Text;
    uint32_t offset = 0;        // 在节内的偏移
    std::string symbol;         // 目标符号(无平台前缀)
    RelocKind kind = RelocKind::Abs64;
    int64_t addend = 0;
};

struct Symbol {
    std::string name;           // 无平台前缀的名字
    bool defined = false;
    Sec section = Sec::Text;
    uint32_t value = 0;         // 在节内的偏移
};

struct Section {
    std::vector<uint8_t> bytes;
    uint32_t align = 1;
};

struct Object {
    Section text;
    Section rodata;
    Section data;
    std::vector<Symbol> symbols;
    std::vector<Reloc> relocs;

    Section& section(Sec s) { return s == Sec::Text ? text : (s == Sec::ROData ? rodata : data); }
    const Section& section(Sec s) const { return s == Sec::Text ? text : (s == Sec::ROData ? rodata : data); }
};

// 目标平台，决定符号前缀、调用约定和文件格式。
enum class Os : uint8_t { MacOS, Linux, Windows };
enum class Arch : uint8_t { X64, Arm64 };

struct Target {
    Os os = Os::MacOS;
    Arch arch = Arch::X64;
};

Target hostTarget();

} // 结束 obj 命名空间
} // 结束 backend 命名空间

#endif // 结束条件编译：backend_obj_Object_h。

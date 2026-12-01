#include "MachO.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <stdexcept>
#include <string>

namespace backend {
namespace obj {

namespace {

class Buffer {
public:
    std::vector<uint8_t> bytes;
    void u8(uint8_t v) { bytes.push_back(v); }
    void u16(uint16_t v) { for (int i = 0; i < 2; ++i) u8(static_cast<uint8_t>(v >> (8 * i))); }
    void u32(uint32_t v) { for (int i = 0; i < 4; ++i) u8(static_cast<uint8_t>(v >> (8 * i))); }
    void u64(uint64_t v) { for (int i = 0; i < 8; ++i) u8(static_cast<uint8_t>(v >> (8 * i))); }
    void name16(const char* s) {
        size_t n = std::strlen(s);
        for (size_t i = 0; i < 16; ++i) u8(i < n ? static_cast<uint8_t>(s[i]) : 0);
    }
    void padTo(size_t alignment) { while (bytes.size() % alignment) u8(0); }
};

const uint32_t MH_MAGIC_64 = 0xfeedfacf;
const uint32_t CPU_TYPE_X86_64 = 0x01000007;
const uint32_t CPU_TYPE_ARM64 = 0x0100000c;
const uint32_t MH_OBJECT = 1;
const uint32_t LC_SEGMENT_64 = 0x19;
const uint32_t LC_SYMTAB = 0x2;
const uint32_t LC_DYSYMTAB = 0xb;
const uint32_t LC_BUILD_VERSION = 0x32;

const uint32_t X86_64_RELOC_UNSIGNED = 0;
const uint32_t X86_64_RELOC_SIGNED = 1;
const uint32_t X86_64_RELOC_BRANCH = 2;

const uint32_t ARM64_RELOC_UNSIGNED = 0;
const uint32_t ARM64_RELOC_BRANCH26 = 2;
const uint32_t ARM64_RELOC_PAGE21 = 3;
const uint32_t ARM64_RELOC_PAGEOFF12 = 4;

struct SecInfo {
    const char* name;
    const char* segment;
    uint32_t flags;
    Sec kind;
};

} // 结束匿名命名空间

std::vector<uint8_t> writeMachO(const Object& object, Arch arch) {
    const SecInfo infos[3] = {
        {"__text", "__TEXT", 0x80000400, Sec::Text},
        {"__const", "__TEXT", 0, Sec::ROData},
        {"__data", "__DATA", 0, Sec::Data},
    };

    // 符号表：先放已定义的外部符号，再放未定义符号。
    std::vector<Symbol> defined;
    std::map<std::string, size_t> index;
    for (const Symbol& s : object.symbols) {
        if (!s.defined) continue;
        index[s.name] = defined.size();
        defined.push_back(s);
    }
    std::vector<std::string> undefined;
    for (const Reloc& r : object.relocs) {
        if (index.count(r.symbol)) continue;
        index[r.symbol] = defined.size() + undefined.size();
        undefined.push_back(r.symbol);
    }

    // 节地址（目标文件中连续排布）与文件偏移
    uint64_t addr[3];
    uint64_t cursor = 0;
    for (int i = 0; i < 3; ++i) {
        const Section& s = object.section(infos[i].kind);
        uint64_t al = std::max<uint32_t>(s.align, 1);
        cursor = (cursor + al - 1) / al * al;
        addr[i] = cursor;
        cursor += s.bytes.size();
    }
    uint64_t vmsize = cursor;

    const uint32_t segCmdSize = 72 + 3 * 80;
    const uint32_t buildCmdSize = 24;
    const uint32_t symtabCmdSize = 24;
    const uint32_t dysymtabCmdSize = 80;
    const uint32_t cmdsSize = segCmdSize + buildCmdSize + symtabCmdSize + dysymtabCmdSize;

    uint64_t fileOff = 32 + cmdsSize;
    uint64_t secOff[3];
    for (int i = 0; i < 3; ++i) {
        fileOff = (fileOff + 15) / 16 * 16;
        secOff[i] = fileOff;
        fileOff += object.section(infos[i].kind).bytes.size();
    }
    uint64_t segFileSize = fileOff - secOff[0];

    // 每个节的重定位项，按地址降序
    std::vector<Reloc> perSec[3];
    for (const Reloc& r : object.relocs) {
        perSec[static_cast<int>(r.section)].push_back(r);
    }
    uint64_t relOff[3];
    for (int i = 0; i < 3; ++i) {
        std::sort(perSec[i].begin(), perSec[i].end(),
                  [](const Reloc& a, const Reloc& b) { return a.offset > b.offset; });
        fileOff = (fileOff + 7) / 8 * 8;
        relOff[i] = fileOff;
        fileOff += perSec[i].size() * 8;
    }
    fileOff = (fileOff + 7) / 8 * 8;
    uint64_t symOff = fileOff;
    uint32_t nsyms = static_cast<uint32_t>(defined.size() + undefined.size());
    fileOff += static_cast<uint64_t>(nsyms) * 16;
    uint64_t strOff = fileOff;

    // 字符串表
    std::string strtab(1, '\0');
    std::vector<uint32_t> strx;
    auto addName = [&](const std::string& n) {
        strx.push_back(static_cast<uint32_t>(strtab.size()));
        strtab += "_" + n;
        strtab.push_back('\0');
    };
    for (const Symbol& s : defined) addName(s.name);
    for (const std::string& n : undefined) addName(n);
    while (strtab.size() % 8) strtab.push_back('\0');

    Buffer out;
    // Mach-O 文件头
    out.u32(MH_MAGIC_64);
    out.u32(arch == Arch::X64 ? CPU_TYPE_X86_64 : CPU_TYPE_ARM64);
    out.u32(arch == Arch::X64 ? 3 : 0);   // CPU 子类型：CPU_SUBTYPE_X86_64_ALL（x86-64）/ CPU_SUBTYPE_ARM64_ALL（arm64）
    out.u32(MH_OBJECT);
    out.u32(4);                 // 加载命令数（ncmds）
    out.u32(cmdsSize);
    out.u32(0);                 // 标志（flags）
    out.u32(0);                 // 保留字段（reserved）

    // LC_SEGMENT_64（目标文件只有一个未命名段）
    out.u32(LC_SEGMENT_64);
    out.u32(segCmdSize);
    out.name16("");
    out.u64(0);                 // 虚拟地址（vmaddr）
    out.u64(vmsize);
    out.u64(secOff[0]);         // 文件偏移（fileoff）
    out.u64(segFileSize);
    out.u32(7);                 // 最大保护属性（maxprot）
    out.u32(7);                 // 初始保护属性（initprot）
    out.u32(3);                 // 节数（nsects）
    out.u32(0);                 // 标志（flags）
    for (int i = 0; i < 3; ++i) {
        const Section& s = object.section(infos[i].kind);
        uint32_t al = std::max<uint32_t>(s.align, 1);
        uint32_t log2 = 0;
        while ((1u << log2) < al) ++log2;
        out.name16(infos[i].name);
        out.name16(infos[i].segment);
        out.u64(addr[i]);
        out.u64(s.bytes.size());
        out.u32(static_cast<uint32_t>(secOff[i]));
        out.u32(log2);
        out.u32(perSec[i].empty() ? 0 : static_cast<uint32_t>(relOff[i]));
        out.u32(static_cast<uint32_t>(perSec[i].size()));
        out.u32(infos[i].flags);
        out.u32(0);
        out.u32(0);
        out.u32(0);
    }

    // LC_BUILD_VERSION：macOS 11.0，不带工具项
    out.u32(LC_BUILD_VERSION);
    out.u32(buildCmdSize);
    out.u32(1);                 // 平台 PLATFORM_MACOS
    out.u32(0x000B0000);        // 最低系统版本 minos 11.0
    out.u32(0x000B0000);        // SDK 版本 sdk 11.0
    out.u32(0);                 // 工具数（ntools）

    // 加载命令 LC_SYMTAB（符号表）
    out.u32(LC_SYMTAB);
    out.u32(symtabCmdSize);
    out.u32(static_cast<uint32_t>(symOff));
    out.u32(nsyms);
    out.u32(static_cast<uint32_t>(strOff));
    out.u32(static_cast<uint32_t>(strtab.size()));

    // 加载命令 LC_DYSYMTAB（动态符号表）
    out.u32(LC_DYSYMTAB);
    out.u32(dysymtabCmdSize);
    out.u32(0); out.u32(0);                                             // 本地符号
    out.u32(0); out.u32(static_cast<uint32_t>(defined.size()));         // 已定义外部符号
    out.u32(static_cast<uint32_t>(defined.size()));
    out.u32(static_cast<uint32_t>(undefined.size()));                   // 未定义符号
    for (int i = 0; i < 12; ++i) out.u32(0);

    // 节内容
    for (int i = 0; i < 3; ++i) {
        out.padTo(16);
        if (out.bytes.size() != secOff[i]) throw std::logic_error("Mach-O: 节偏移不一致");
        const Section& s = object.section(infos[i].kind);
        out.bytes.insert(out.bytes.end(), s.bytes.begin(), s.bytes.end());
    }

    // 重定位表。Mach-O 的 UNSIGNED/SIGNED 项把附加值保存在被修补的字段里，
    // 这里由调用者保证字段本来就是 addend：调用与 lea 为 0，数据项为 addend 本身。
    for (int i = 0; i < 3; ++i) {
        out.padTo(8);
        if (out.bytes.size() != relOff[i]) throw std::logic_error("Mach-O: 重定位偏移不一致");
        for (const Reloc& r : perSec[i]) {
            uint32_t symnum = static_cast<uint32_t>(index.at(r.symbol));
            uint32_t pcrel = 0, length = 2, type = 0;
            switch (r.kind) {
                case RelocKind::Branch32: pcrel = 1; length = 2; type = X86_64_RELOC_BRANCH; break;
                case RelocKind::PcRel32:  pcrel = 1; length = 2; type = X86_64_RELOC_SIGNED; break;
                case RelocKind::Abs64:    pcrel = 0; length = 3;
                                          type = arch == Arch::X64 ? X86_64_RELOC_UNSIGNED : ARM64_RELOC_UNSIGNED; break;
                case RelocKind::Arm26:        pcrel = 1; length = 2; type = ARM64_RELOC_BRANCH26; break;
                case RelocKind::ArmPage21:    pcrel = 1; length = 2; type = ARM64_RELOC_PAGE21; break;
                case RelocKind::ArmPageOff12: pcrel = 0; length = 2; type = ARM64_RELOC_PAGEOFF12; break;
            }
            out.u32(r.offset);
            out.u32((symnum & 0xFFFFFF) | (pcrel << 24) | (length << 25) | (1u << 27) | (type << 28));
        }
    }

    // 符号表
    out.padTo(8);
    if (out.bytes.size() != symOff) throw std::logic_error("Mach-O: 符号表偏移不一致");
    size_t k = 0;
    for (const Symbol& s : defined) {
        int sectIndex = static_cast<int>(s.section) + 1;
        out.u32(strx[k++]);
        out.u8(0x0F);                       // 符号类型 N_SECT | N_EXT（定义在节中，外部可见）
        out.u8(static_cast<uint8_t>(sectIndex));
        out.u16(0);
        out.u64(addr[sectIndex - 1] + s.value);
    }
    for (size_t i = 0; i < undefined.size(); ++i) {
        out.u32(strx[k++]);
        out.u8(0x01);                       // 符号类型 N_UNDF | N_EXT（未定义的外部符号）
        out.u8(0);
        out.u16(0);
        out.u64(0);
    }

    if (out.bytes.size() != strOff) throw std::logic_error("Mach-O: 字符串表偏移不一致");
    out.bytes.insert(out.bytes.end(), strtab.begin(), strtab.end());
    return out.bytes;
}

} // 结束 obj 命名空间
} // 结束 backend 命名空间

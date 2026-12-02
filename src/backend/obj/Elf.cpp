#include "Elf.h"

#include <algorithm>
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
    void padTo(size_t alignment) { while (bytes.size() % alignment) u8(0); }
};

const uint16_t EM_X86_64 = 62;
const uint16_t EM_AARCH64 = 183;

const uint32_t SHT_PROGBITS = 1;
const uint32_t SHT_SYMTAB = 2;
const uint32_t SHT_STRTAB = 3;
const uint32_t SHT_RELA = 4;

const uint64_t SHF_WRITE = 1;
const uint64_t SHF_ALLOC = 2;
const uint64_t SHF_EXECINSTR = 4;
const uint64_t SHF_INFO_LINK = 0x40;

// 使用 x86-64 处理器架构的机器类型编号。
const uint32_t R_X86_64_64 = 1;
const uint32_t R_X86_64_PC32 = 2;
const uint32_t R_X86_64_PLT32 = 4;

// AArch64 架构
const uint32_t R_AARCH64_ABS64 = 257;
const uint32_t R_AARCH64_ADR_PREL_PG_HI21 = 275;
const uint32_t R_AARCH64_ADD_ABS_LO12_NC = 277;
const uint32_t R_AARCH64_CALL26 = 283;

struct SectionHeader {
    uint32_t name = 0;
    uint32_t type = 0;
    uint64_t flags = 0;
    uint64_t offset = 0;
    uint64_t size = 0;
    uint32_t link = 0;
    uint32_t info = 0;
    uint64_t align = 1;
    uint64_t entsize = 0;
};

struct StringTable {
    std::string data = std::string(1, '\0');
    uint32_t add(const std::string& s) {
        uint32_t at = static_cast<uint32_t>(data.size());
        data += s;
        data.push_back('\0');
        return at;
    }
};

} // 结束匿名命名空间

std::vector<uint8_t> writeElf(const Object& object, Arch arch) {
    // 节序号：1 .text 2 .rodata 3 .data 4 .symtab 5 .strtab 6 .rela.text 7 .rela.data 8 .note.GNU-stack 9 .shstrtab
    enum { Text = 1, ROData = 2, Data = 3, SymTab = 4, StrTab = 5, RelaText = 6, RelaData = 7, Note = 8, ShStrTab = 9, Count = 10 };

    // 符号：空符号之后全部是全局符号（已定义的在前，未定义的在后）。
    std::vector<Symbol> defined;
    std::map<std::string, size_t> index;     // 名字 -> 符号表下标(含空符号)
    for (const Symbol& s : object.symbols) {
        if (!s.defined) continue;
        index[s.name] = defined.size() + 1;
        defined.push_back(s);
    }
    std::vector<std::string> undefined;
    for (const Reloc& r : object.relocs) {
        if (index.count(r.symbol)) continue;
        index[r.symbol] = defined.size() + undefined.size() + 1;
        undefined.push_back(r.symbol);
    }

    StringTable strtab;
    Buffer symtab;
    for (int i = 0; i < 24; ++i) symtab.u8(0);   // 空符号
    auto secIndexOf = [](Sec s) { return s == Sec::Text ? Text : (s == Sec::ROData ? ROData : Data); };
    for (const Symbol& s : defined) {
        symtab.u32(strtab.add(s.name));
        symtab.u8(static_cast<uint8_t>((1 << 4) | (s.section == Sec::Text ? 2 : 1)));   // 符号绑定 GLOBAL，类型为 FUNC 或 OBJECT
        symtab.u8(0);
        symtab.u16(static_cast<uint16_t>(secIndexOf(s.section)));
        symtab.u64(s.value);
        symtab.u64(0);
    }
    for (const std::string& n : undefined) {
        symtab.u32(strtab.add(n));
        symtab.u8(static_cast<uint8_t>(1 << 4));   // 符号绑定 GLOBAL，类型为 NOTYPE
        symtab.u8(0);
        symtab.u16(0);
        symtab.u64(0);
        symtab.u64(0);
    }

    // 重定位（RELA，附加值放在表项里，被修补的字段保持原样）
    Buffer rela[2];   // 0：代码段 text，1：数据段 data
    for (const Reloc& r : object.relocs) {
        if (r.section == Sec::ROData) throw std::logic_error("ELF: 只读节不应带重定位");
        Buffer& out = rela[r.section == Sec::Text ? 0 : 1];
        uint64_t sym = index.at(r.symbol);
        uint32_t type = 0;
        int64_t addend = r.addend;
        if (arch == Arch::X64) {
            switch (r.kind) {
                case RelocKind::Branch32: type = R_X86_64_PLT32; addend -= 4; break;
                case RelocKind::PcRel32:  type = R_X86_64_PC32;  addend -= 4; break;
                case RelocKind::Abs64:    type = R_X86_64_64; break;
                default: throw std::logic_error("ELF x86-64: 不支持的重定位种类");
            }
        } else {
            switch (r.kind) {
                case RelocKind::Arm26:        type = R_AARCH64_CALL26; break;
                case RelocKind::ArmPage21:    type = R_AARCH64_ADR_PREL_PG_HI21; break;
                case RelocKind::ArmPageOff12: type = R_AARCH64_ADD_ABS_LO12_NC; break;
                case RelocKind::Abs64:        type = R_AARCH64_ABS64; break;
                default: throw std::logic_error("ELF AArch64: 不支持的重定位种类");
            }
        }
        out.u64(r.offset);
        out.u64((sym << 32) | type);
        out.u64(static_cast<uint64_t>(addend));
    }

    // 节名
    StringTable shstr;
    SectionHeader hdr[Count];
    hdr[Text].name = shstr.add(".text");
    hdr[ROData].name = shstr.add(".rodata");
    hdr[Data].name = shstr.add(".data");
    hdr[SymTab].name = shstr.add(".symtab");
    hdr[StrTab].name = shstr.add(".strtab");
    hdr[RelaText].name = shstr.add(".rela.text");
    hdr[RelaData].name = shstr.add(".rela.data");
    hdr[Note].name = shstr.add(".note.GNU-stack");
    hdr[ShStrTab].name = shstr.add(".shstrtab");

    hdr[Text].type = SHT_PROGBITS; hdr[Text].flags = SHF_ALLOC | SHF_EXECINSTR; hdr[Text].align = std::max<uint32_t>(object.text.align, 16);
    hdr[ROData].type = SHT_PROGBITS; hdr[ROData].flags = SHF_ALLOC; hdr[ROData].align = std::max<uint32_t>(object.rodata.align, 16);
    hdr[Data].type = SHT_PROGBITS; hdr[Data].flags = SHF_ALLOC | SHF_WRITE; hdr[Data].align = std::max<uint32_t>(object.data.align, 16);
    hdr[SymTab].type = SHT_SYMTAB; hdr[SymTab].link = StrTab; hdr[SymTab].info = 1; hdr[SymTab].align = 8; hdr[SymTab].entsize = 24;
    hdr[StrTab].type = SHT_STRTAB;
    hdr[RelaText].type = SHT_RELA; hdr[RelaText].flags = SHF_INFO_LINK; hdr[RelaText].link = SymTab; hdr[RelaText].info = Text; hdr[RelaText].align = 8; hdr[RelaText].entsize = 24;
    hdr[RelaData].type = SHT_RELA; hdr[RelaData].flags = SHF_INFO_LINK; hdr[RelaData].link = SymTab; hdr[RelaData].info = Data; hdr[RelaData].align = 8; hdr[RelaData].entsize = 24;
    hdr[Note].type = SHT_PROGBITS;
    hdr[ShStrTab].type = SHT_STRTAB;

    const std::vector<uint8_t>* content[Count] = {};
    std::vector<uint8_t> strBytes(strtab.data.begin(), strtab.data.end());
    std::vector<uint8_t> shBytes(shstr.data.begin(), shstr.data.end());
    std::vector<uint8_t> empty;
    content[Text] = &object.text.bytes;
    content[ROData] = &object.rodata.bytes;
    content[Data] = &object.data.bytes;
    content[SymTab] = &symtab.bytes;
    content[StrTab] = &strBytes;
    content[RelaText] = &rela[0].bytes;
    content[RelaData] = &rela[1].bytes;
    content[Note] = &empty;
    content[ShStrTab] = &shBytes;

    // 布局：ELF 头(64) + 各节内容 + 节头表
    Buffer out;
    for (int i = 0; i < 64; ++i) out.u8(0);
    for (int i = 1; i < Count; ++i) {
        out.padTo(static_cast<size_t>(hdr[i].align));
        hdr[i].offset = out.bytes.size();
        hdr[i].size = content[i]->size();
        out.bytes.insert(out.bytes.end(), content[i]->begin(), content[i]->end());
    }
    out.padTo(8);
    uint64_t shoff = out.bytes.size();
    for (int i = 0; i < Count; ++i) {
        const SectionHeader& h = hdr[i];
        out.u32(h.name);
        out.u32(h.type);
        out.u64(h.flags);
        out.u64(0);                 // 地址（addr）
        out.u64(h.offset);
        out.u64(h.size);
        out.u32(h.link);
        out.u32(h.info);
        out.u64(h.align);
        out.u64(h.entsize);
    }

    // ELF 头
    std::vector<uint8_t>& b = out.bytes;
    const uint8_t ident[16] = {0x7f, 'E', 'L', 'F', 2, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    for (int i = 0; i < 16; ++i) b[static_cast<size_t>(i)] = ident[i];
    auto put16 = [&](size_t at, uint16_t v) { b[at] = static_cast<uint8_t>(v); b[at + 1] = static_cast<uint8_t>(v >> 8); };
    auto put32 = [&](size_t at, uint32_t v) { for (int i = 0; i < 4; ++i) b[at + static_cast<size_t>(i)] = static_cast<uint8_t>(v >> (8 * i)); };
    auto put64 = [&](size_t at, uint64_t v) { for (int i = 0; i < 8; ++i) b[at + static_cast<size_t>(i)] = static_cast<uint8_t>(v >> (8 * i)); };
    put16(16, 1);                                           // 文件类型 ET_REL（可重定位文件）
    put16(18, arch == Arch::X64 ? EM_X86_64 : EM_AARCH64);
    put32(20, 1);                                           // 版本 EV_CURRENT（当前版本）
    put64(24, 0);                                           // 入口地址（entry）
    put64(32, 0);                                           // 程序头表偏移（phoff）
    put64(40, shoff);
    put32(48, 0);                                           // 标志（flags）
    put16(52, 64);                                          // ELF 头大小（ehsize）
    put16(54, 0);                                           // 程序头表项大小（phentsize）
    put16(56, 0);                                           // 程序头表项数（phnum）
    put16(58, 64);                                          // 节头表项大小（shentsize）
    put16(60, Count);                                       // 节头表项数（shnum）
    put16(62, ShStrTab);                                    // 节名字符串表索引（shstrndx）
    return out.bytes;
}

} // 结束 obj 命名空间
} // 结束 backend 命名空间

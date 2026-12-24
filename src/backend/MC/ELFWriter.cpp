#include "ELFWriter.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <ostream>
#include <unordered_map>

namespace backend {

namespace {

constexpr uint16_t EM_X86_64 = 62;
constexpr uint32_t SHT_NULL = 0;
constexpr uint32_t SHT_PROGBITS = 1;
constexpr uint32_t SHT_SYMTAB = 2;
constexpr uint32_t SHT_STRTAB = 3;
constexpr uint32_t SHT_RELA = 4;
constexpr uint64_t SHF_WRITE = 1;
constexpr uint64_t SHF_ALLOC = 2;
constexpr uint64_t SHF_EXECINSTR = 4;
constexpr uint64_t SHF_INFO_LINK = 0x40;
constexpr uint32_t R_X86_64_64 = 1;
constexpr uint32_t R_X86_64_PC32 = 2;
constexpr uint32_t R_X86_64_32 = 10;
constexpr uint32_t R_X86_64_PLT32 = 4;

void putU8(std::vector<uint8_t>& out, uint8_t v) { out.push_back(v); }
void putU16(std::vector<uint8_t>& out, uint16_t v) {
    putU8(out, static_cast<uint8_t>(v & 0xFF));
    putU8(out, static_cast<uint8_t>((v >> 8) & 0xFF));
}
void putU32(std::vector<uint8_t>& out, uint32_t v) {
    for (int i = 0; i < 4; ++i) putU8(out, static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
}
void putU64(std::vector<uint8_t>& out, uint64_t v) {
    for (int i = 0; i < 8; ++i) putU8(out, static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
}

enum class ElfSecKind { Text, ROData, Data, EhFrame };

ElfSecKind classify(const MCSection& s) {
    // MC 层沿用 Mach-O 风格段名，ELF 写出时映射到标准段名。
    if (s.name == "__eh_frame") return ElfSecKind::EhFrame;
    if (s.name == "__text" || s.segname == "__TEXT") {
        if (s.name == "__const" || s.name.find("const") != std::string::npos)
            return ElfSecKind::ROData;
        // __TEXT,__text is executable; other __TEXT,* treated as rodata.
        if (s.name == "__text") return ElfSecKind::Text;
        return ElfSecKind::ROData;
    }
    if (s.name == "__const") return ElfSecKind::ROData;
    return ElfSecKind::Data;
}

struct StringTable {
    std::string data = std::string(1, '\0');
    uint32_t add(const std::string& s) {
        uint32_t at = static_cast<uint32_t>(data.size());
        data += s;
        data.push_back('\0');
        return at;
    }
};

struct SectionHeader {
    uint32_t name = 0;
    uint32_t type = SHT_NULL;
    uint64_t flags = 0;
    uint64_t offset = 0;
    uint64_t size = 0;
    uint32_t link = 0;
    uint32_t info = 0;
    uint64_t align = 1;
    uint64_t entsize = 0;
};

} // namespace

bool ELFWriter::write(const std::vector<MCSection>& sections,
                      const std::vector<MCSymbol>& symbols,
                      std::vector<uint8_t>& out, std::string& error) const {
    out.clear();
    error.clear();

    // 合并成 .text / .rodata / .data，并保留独立的 .eh_frame 及其重定位。
    std::vector<uint8_t> text, rodata, data, ehFrame;
    uint32_t textAlign = 16, roAlign = 16, dataAlign = 16, ehAlign = 8;
    std::vector<MCRelocation> textRelocs, dataRelocs, ehRelocs;
    // MC section index (1-based in MCSymbol.section) → (kind, offset within merged)
    std::map<uint32_t, std::pair<ElfSecKind, uint32_t>> secMap;

    for (size_t si = 0; si < sections.size(); ++si) {
        const MCSection& s = sections[si];
        const ElfSecKind kind = classify(s);
        const uint32_t align = 1u << std::min<uint32_t>(s.alignLog2, 12);
        std::vector<uint8_t>* dest = nullptr;
        uint32_t* destAlign = nullptr;
        std::vector<MCRelocation>* destRel = nullptr;
        switch (kind) {
            case ElfSecKind::Text:
                dest = &text; destAlign = &textAlign; destRel = &textRelocs; break;
            case ElfSecKind::ROData:
                dest = &rodata; destAlign = &roAlign; break;
            case ElfSecKind::Data:
                dest = &data; destAlign = &dataAlign; destRel = &dataRelocs; break;
            case ElfSecKind::EhFrame:
                dest = &ehFrame; destAlign = &ehAlign; destRel = &ehRelocs; break;
        }
        *destAlign = std::max(*destAlign, align);
        while (dest->size() % align) dest->push_back(0);
        const uint32_t base = static_cast<uint32_t>(dest->size());
        secMap[static_cast<uint32_t>(si + 1)] = {kind, base};
        dest->insert(dest->end(), s.bytes.begin(), s.bytes.end());
        if (destRel) {
            for (const MCRelocation& r : s.relocations) {
                MCRelocation copy = r;
                copy.offset = base + r.offset;
                destRel->push_back(copy);
            }
        } else if (!s.relocations.empty()) {
            error = "ELF: 只读节不应带重定位";
            return false;
        }
    }

    enum { Null = 0, Text = 1, ROData = 2, Data = 3, EhFrame = 4, SymTab = 5,
           StrTab = 6, RelaText = 7, RelaData = 8, RelaEhFrame = 9, Note = 10,
           ShStrTab = 11, Count = 12 };

    auto elfSecOf = [](ElfSecKind k) -> uint16_t {
        switch (k) {
            case ElfSecKind::Text: return Text;
            case ElfSecKind::ROData: return ROData;
            case ElfSecKind::Data: return Data;
            case ElfSecKind::EhFrame: return EhFrame;
        }
        return Text;
    };

    // 符号：已定义在前，未定义在后；下标含空符号。
    std::vector<const MCSymbol*> defined;
    std::map<std::string, size_t> index;
    for (const MCSymbol& s : symbols) {
        if (!s.defined) continue;
        index[s.name] = defined.size() + 1;
        defined.push_back(&s);
    }
    std::vector<std::string> undefined;
    auto noteUndef = [&](const std::string& name) {
        if (index.count(name)) return;
        index[name] = defined.size() + undefined.size() + 1;
        undefined.push_back(name);
    };
    for (const MCRelocation& r : textRelocs) noteUndef(r.symbol);
    for (const MCRelocation& r : dataRelocs) noteUndef(r.symbol);
    for (const MCRelocation& r : ehRelocs) noteUndef(r.symbol);
    for (const MCSymbol& s : symbols)
        if (!s.defined) noteUndef(s.name);

    StringTable strtab;
    std::vector<uint8_t> symtab(24, 0); // 空符号
    for (const MCSymbol* s : defined) {
        putU32(symtab, strtab.add(s->name));
        const auto it = secMap.find(s->section);
        const ElfSecKind kind = it == secMap.end() ? ElfSecKind::Text : it->second.first;
        const uint32_t off = it == secMap.end() ? s->offset : it->second.second + s->offset;
        const uint8_t type = (kind == ElfSecKind::Text) ? 2 : 1; // STT_FUNC / STT_OBJECT
        putU8(symtab, static_cast<uint8_t>((1 << 4) | type));   // STB_GLOBAL
        putU8(symtab, 0);
        putU16(symtab, elfSecOf(kind));
        putU64(symtab, off);
        putU64(symtab, 0);
    }
    for (const std::string& n : undefined) {
        putU32(symtab, strtab.add(n));
        putU8(symtab, static_cast<uint8_t>(1 << 4));
        putU8(symtab, 0);
        putU16(symtab, 0);
        putU64(symtab, 0);
        putU64(symtab, 0);
    }

    auto emitRela = [&](const std::vector<MCRelocation>& rels) {
        std::vector<uint8_t> buf;
        for (const MCRelocation& r : rels) {
            auto it = index.find(r.symbol);
            if (it == index.end()) {
                error = "ELF: 重定位引用未知符号 " + r.symbol;
                return std::vector<uint8_t>{};
            }
            uint32_t type = R_X86_64_64;
            int64_t addend = r.addend;
            // MCObject 对跨函数 call/lea 已按「相对 disp32 之后」写入 addend=-4；
            // ELF RELA 直接用该值，不要再减 4（否则会变成 -8，链接后跳飞 → SIGILL）。
            if (arm_) {
                // ABS64, CALL26, ADR_PREL_PG_HI21, ADD_ABS_LO12_NC
                switch (r.type) {
                    case 0: type = 257; break;
                    case 1: type = 261; break; // PREL32（.eh_frame 的 pcrel sdata4）
                    case 2: type = 283; break;
                    case 3: type = 275; break;
                    case 4: type = 277; break;
                    default: error = "ELF: 不支持的 AArch64 重定位"; return std::vector<uint8_t>{};
                }
            } else if (r.pcRelative || r.type == 2 /* BRANCH */ || r.type == 1 /* SIGNED */) {
                type = (r.type == 2) ? R_X86_64_PLT32 : R_X86_64_PC32;
            } else if (r.length == 2) {
                // 罕见的绝对 32 位；不要误判成 PC32。
                type = R_X86_64_32;
            }
            putU64(buf, r.offset);
            putU64(buf, (static_cast<uint64_t>(it->second) << 32) | type);
            putU64(buf, static_cast<uint64_t>(addend));
        }
        return buf;
    };
    std::vector<uint8_t> relaText = emitRela(textRelocs);
    if (!error.empty()) return false;
    std::vector<uint8_t> relaData = emitRela(dataRelocs);
    if (!error.empty()) return false;
    std::vector<uint8_t> relaEhFrame = emitRela(ehRelocs);
    if (!error.empty()) return false;

    StringTable shstr;
    SectionHeader hdr[Count] = {};
    hdr[Text].name = shstr.add(".text");
    hdr[ROData].name = shstr.add(".rodata");
    hdr[Data].name = shstr.add(".data");
    hdr[EhFrame].name = shstr.add(".eh_frame");
    hdr[SymTab].name = shstr.add(".symtab");
    hdr[StrTab].name = shstr.add(".strtab");
    hdr[RelaText].name = shstr.add(".rela.text");
    hdr[RelaData].name = shstr.add(".rela.data");
    hdr[RelaEhFrame].name = shstr.add(".rela.eh_frame");
    hdr[Note].name = shstr.add(".note.GNU-stack");
    hdr[ShStrTab].name = shstr.add(".shstrtab");

    hdr[Text].type = SHT_PROGBITS; hdr[Text].flags = SHF_ALLOC | SHF_EXECINSTR; hdr[Text].align = textAlign;
    hdr[ROData].type = SHT_PROGBITS; hdr[ROData].flags = SHF_ALLOC; hdr[ROData].align = roAlign;
    hdr[Data].type = SHT_PROGBITS; hdr[Data].flags = SHF_ALLOC | SHF_WRITE; hdr[Data].align = dataAlign;
    hdr[EhFrame].type = SHT_PROGBITS; hdr[EhFrame].flags = SHF_ALLOC; hdr[EhFrame].align = ehAlign;
    hdr[SymTab].type = SHT_SYMTAB; hdr[SymTab].link = StrTab; hdr[SymTab].info = 1;
    hdr[SymTab].align = 8; hdr[SymTab].entsize = 24;
    hdr[StrTab].type = SHT_STRTAB;
    hdr[RelaText].type = SHT_RELA; hdr[RelaText].flags = SHF_INFO_LINK;
    hdr[RelaText].link = SymTab; hdr[RelaText].info = Text; hdr[RelaText].align = 8; hdr[RelaText].entsize = 24;
    hdr[RelaData].type = SHT_RELA; hdr[RelaData].flags = SHF_INFO_LINK;
    hdr[RelaData].link = SymTab; hdr[RelaData].info = Data; hdr[RelaData].align = 8; hdr[RelaData].entsize = 24;
    hdr[RelaEhFrame].type = SHT_RELA; hdr[RelaEhFrame].flags = SHF_INFO_LINK;
    hdr[RelaEhFrame].link = SymTab; hdr[RelaEhFrame].info = EhFrame;
    hdr[RelaEhFrame].align = 8; hdr[RelaEhFrame].entsize = 24;
    hdr[Note].type = SHT_PROGBITS;
    hdr[ShStrTab].type = SHT_STRTAB;

    std::vector<uint8_t> strBytes(strtab.data.begin(), strtab.data.end());
    std::vector<uint8_t> shBytes(shstr.data.begin(), shstr.data.end());
    std::vector<uint8_t> empty;
    const std::vector<uint8_t>* content[Count] = {};
    content[Text] = &text;
    content[ROData] = &rodata;
    content[Data] = &data;
    content[EhFrame] = &ehFrame;
    content[SymTab] = &symtab;
    content[StrTab] = &strBytes;
    content[RelaText] = &relaText;
    content[RelaData] = &relaData;
    content[RelaEhFrame] = &relaEhFrame;
    content[Note] = &empty;
    content[ShStrTab] = &shBytes;

    out.assign(64, 0);
    auto padTo = [&](size_t a) { while (out.size() % a) out.push_back(0); };
    for (int i = 1; i < Count; ++i) {
        padTo(static_cast<size_t>(std::max<uint64_t>(hdr[i].align, 1)));
        hdr[i].offset = out.size();
        hdr[i].size = content[i]->size();
        out.insert(out.end(), content[i]->begin(), content[i]->end());
    }
    padTo(8);
    const uint64_t shoff = out.size();
    for (int i = 0; i < Count; ++i) {
        const SectionHeader& h = hdr[i];
        putU32(out, h.name);
        putU32(out, h.type);
        putU64(out, h.flags);
        putU64(out, 0);
        putU64(out, h.offset);
        putU64(out, h.size);
        putU32(out, h.link);
        putU32(out, h.info);
        putU64(out, h.align);
        putU64(out, h.entsize);
    }

    const uint8_t ident[16] = {0x7f, 'E', 'L', 'F', 2, 1, 1, 0};
    for (int i = 0; i < 16; ++i) out[static_cast<size_t>(i)] = ident[i];
    auto poke16 = [&](size_t at, uint16_t v) {
        out[at] = static_cast<uint8_t>(v);
        out[at + 1] = static_cast<uint8_t>(v >> 8);
    };
    auto poke32 = [&](size_t at, uint32_t v) {
        for (int i = 0; i < 4; ++i) out[at + i] = static_cast<uint8_t>(v >> (8 * i));
    };
    auto poke64 = [&](size_t at, uint64_t v) {
        for (int i = 0; i < 8; ++i) out[at + i] = static_cast<uint8_t>(v >> (8 * i));
    };
    poke16(16, 1);            // ET_REL
    poke16(18, arm_ ? 183 : EM_X86_64);
    poke32(20, 1);
    poke64(24, 0);
    poke64(32, 0);
    poke64(40, shoff);
    poke32(48, 0);
    poke16(52, 64);
    poke16(54, 0);
    poke16(56, 0);
    poke16(58, 64);
    poke16(60, Count);
    poke16(62, ShStrTab);
    return true;
}

bool ELFWriter::write(const std::vector<MCSection>& sections,
                      const std::vector<MCSymbol>& symbols,
                      std::ostream& stream, std::string& error) const {
    std::vector<uint8_t> bytes;
    if (!write(sections, symbols, bytes, error)) return false;
    stream.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(stream);
}

} // namespace backend

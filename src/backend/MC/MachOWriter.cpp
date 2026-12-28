#include "MachOWriter.h"

#include <algorithm>
#include <cstring>
#include <ostream>
#include <unordered_map>

namespace backend {

namespace {

constexpr uint32_t kMHMagic64 = 0xFEEDFACFu;
constexpr uint32_t kMHObject = 1;          // MH_OBJECT
constexpr uint32_t kLC_SEGMENT_64 = 0x19;
constexpr uint32_t kLC_SYMTAB = 0x02;
constexpr uint32_t kLC_DYSYMTAB = 0x0B;
constexpr uint32_t kLC_BUILD_VERSION = 0x32;
constexpr uint32_t kPlatformMacOS = 1;
constexpr uint32_t kPlatformIOS = 2;
constexpr uint32_t kPlatformIOSSimulator = 7;
// X.Y.Z 编码为 X<<16 | Y<<8 | Z
constexpr uint32_t kMinMacOS = (14u << 16);
constexpr uint32_t kMinIOS = (15u << 16);

constexpr uint32_t kSymbolSize = 16;       // nlist_64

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
// 固定长度的名字区（如 segname 16 字节），不足补零。
void putName(std::vector<uint8_t>& out, const std::string& name, size_t size) {
    for (size_t i = 0; i < size; ++i) putU8(out, i < name.size() ? static_cast<uint8_t>(name[i]) : 0);
}

uint64_t alignUp(uint64_t v, uint64_t a) { return a <= 1 ? v : (v + a - 1) / a * a; }

} // namespace

namespace {

template <typename Sink>
bool writeObject(const std::vector<MCSection>& sections,
                 const std::vector<MCSymbol>& symbols, Sink emit, std::string& error, bool arm_,
                 MachOPlatform platform) {
    std::vector<uint8_t> out;
    error.clear();

    if (sections.empty()) {
        error = "Mach-O: 没有可写入的段";
        return false;
    }

    // ---- 布局计算 ----
    //
    // 头 32 字节 + 4 个 load command（一条 LC_SEGMENT_64 包含全部 section）。
    // 段数据之前先放各 section 的重定位表，之后依次是段数据、符号表、字符串表。
    constexpr uint64_t maxOffset = UINT32_MAX;
    auto layoutOverflow = [&] {
        error = "Mach-O: 布局超过目标文件字段的可表示范围";
        return false;
    };
    if (sections.size() > UINT8_MAX || symbols.size() > 0x01000000u)
        return layoutOverflow();
    const uint32_t nsects = static_cast<uint32_t>(sections.size());
    const uint32_t segmentCmdSize = 72 + 80 * nsects;
    const uint32_t buildVersionCmdSize = 24;
    const uint32_t symtabCmdSize = 24;
    const uint32_t dysymtabCmdSize = 80;
    const uint32_t sizeofcmds = segmentCmdSize + buildVersionCmdSize +
                                symtabCmdSize + dysymtabCmdSize;
    const uint32_t ncmds = 4;
    const uint32_t headerSize = 32;

    // 每个 section 的布局结果。
    struct SectionLayout {
        const MCSection* section = nullptr;
        uint32_t addr = 0;       // 段内虚拟地址（对象文件里用来排布 section）
        uint32_t offset = 0;     // 文件偏移
        uint32_t reloff = 0;     // 重定位表偏移
        uint32_t nreloc = 0;
    };
    std::vector<SectionLayout> layout(sections.size());

    // 重定位表紧跟在 load command 之后。
    uint64_t cursor = alignUp(headerSize + sizeofcmds, 8);
    for (size_t i = 0; i < sections.size(); ++i) {
        layout[i].section = &sections[i];
        if (sections[i].relocations.size() > maxOffset || cursor > maxOffset)
            return layoutOverflow();
        layout[i].nreloc = static_cast<uint32_t>(sections[i].relocations.size());
        if (layout[i].nreloc) {
            layout[i].reloff = cursor;
            cursor = alignUp(cursor + uint64_t{layout[i].nreloc} * 8, 8);
        }
    }

    // 段数据依次按文件对齐排布。MH_OBJECT 要求同段内 vmsize == filesize，
    // 所以虚拟地址必须等于「相对第一段文件偏移」——不能单独对齐 addr，
    // 否则高对齐段（如 __const 的 32）会在文件里多出 padding，触发
    // filesize > vmsize，nm/ld 直接拒收。
    for (size_t i = 0; i < sections.size(); ++i) {
        if (sections[i].alignLog2 >= 32 || sections[i].bytes.size() > maxOffset)
            return layoutOverflow();
        const uint64_t a = uint64_t{1} << sections[i].alignLog2;
        cursor = alignUp(cursor, a);
        if (cursor + sections[i].bytes.size() > maxOffset) return layoutOverflow();
        layout[i].offset = cursor;
        cursor += static_cast<uint32_t>(sections[i].bytes.size());
    }
    const uint32_t firstSectionOffset = layout.front().offset;
    const uint32_t fileEnd = static_cast<uint32_t>(cursor);
    const uint32_t filesize = fileEnd - firstSectionOffset;
    const uint32_t vmsize = filesize;
    for (size_t i = 0; i < sections.size(); ++i)
        layout[i].addr = layout[i].offset - firstSectionOffset;

    const uint64_t symbolOffset = alignUp(fileEnd, 8);
    const uint32_t nsyms = static_cast<uint32_t>(symbols.size());

    // 已定义符号在前、未定义在后：LC_DYSYMTAB 的区间必须和这个顺序一致。
    uint32_t numDefined = 0;
    for (const MCSymbol& sym : symbols)
        if (sym.defined) ++numDefined;
    const uint32_t numUndefined = nsyms - numDefined;

    // 字符串表：第一字节是空串，之后每个符号一个以 NUL 结尾的名字。
    std::vector<uint8_t> strtab;
    putU8(strtab, 0);
    std::vector<uint32_t> nameOffsets;
    nameOffsets.reserve(symbols.size());
    for (const MCSymbol& sym : symbols) {
        if (sym.name.size() > maxOffset - strtab.size() ||
            strtab.size() + sym.name.size() > maxOffset - 2) return layoutOverflow();
        nameOffsets.push_back(static_cast<uint32_t>(strtab.size()));
        // 符号名要带下划线前缀（Mach-O 的 C 符号约定）。
        strtab.push_back('_');
        for (char c : sym.name) strtab.push_back(static_cast<uint8_t>(c));
        strtab.push_back(0);
    }
    const uint64_t stringOffset = symbolOffset + uint64_t{nsyms} * kSymbolSize;
    if (stringOffset + strtab.size() > maxOffset) return layoutOverflow();
    const uint32_t symoff = static_cast<uint32_t>(symbolOffset);
    const uint32_t stroff = static_cast<uint32_t>(stringOffset);
    const uint32_t strsize = static_cast<uint32_t>(strtab.size());

    // ---- 写头部 ----
    putU32(out, kMHMagic64);
    putU32(out, arm_ ? 0x0100000c : MachOWriter::kCpuTypeX86_64);
    putU32(out, arm_ ? 0 : MachOWriter::kCpuSubtypeX86_64All);
    putU32(out, kMHObject);
    putU32(out, ncmds);
    putU32(out, sizeofcmds);
    putU32(out, 0);              // flags
    putU32(out, 0);              // reserved

    // ---- LC_SEGMENT_64 ----
    putU32(out, kLC_SEGMENT_64);
    putU32(out, segmentCmdSize);
    putName(out, "", 16);        // segname（可重定位对象不用段名）
    putU64(out, 0);              // vmaddr
    putU64(out, vmsize);
    putU64(out, firstSectionOffset);
    putU64(out, filesize);
    putU32(out, 7);              // maxprot（rwx）
    putU32(out, 7);              // initprot
    putU32(out, nsects);
    putU32(out, 0);              // flags

    for (const SectionLayout& sl : layout) {
        putName(out, sl.section->name, 16);
        putName(out, sl.section->segname, 16);
        putU64(out, sl.addr);
        putU64(out, sl.section->bytes.size());
        putU32(out, sl.offset);
        putU32(out, sl.section->alignLog2);
        putU32(out, sl.reloff);
        putU32(out, sl.nreloc);
        putU32(out, sl.section->flags);
        putU32(out, 0);          // reserved1
        putU32(out, 0);          // reserved2
        putU32(out, 0);          // reserved3
    }

    // ---- LC_BUILD_VERSION ----
    putU32(out, kLC_BUILD_VERSION);
    putU32(out, buildVersionCmdSize);
    uint32_t platformId = kPlatformMacOS;
    uint32_t minVersion = kMinMacOS;
    if (platform == MachOPlatform::IOS) {
        platformId = kPlatformIOS;
        minVersion = kMinIOS;
    } else if (platform == MachOPlatform::IOSSimulator) {
        platformId = kPlatformIOSSimulator;
        minVersion = kMinIOS;
    }
    putU32(out, platformId);
    putU32(out, minVersion);
    putU32(out, 0);              // sdk n/a
    putU32(out, 0);              // ntools

    // ---- LC_SYMTAB ----
    putU32(out, kLC_SYMTAB);
    putU32(out, symtabCmdSize);
    putU32(out, symoff);
    putU32(out, nsyms);
    putU32(out, stroff);
    putU32(out, strsize);

    // ---- LC_DYSYMTAB ----
    putU32(out, kLC_DYSYMTAB);
    putU32(out, dysymtabCmdSize);
    putU32(out, 0);              // ilocalsym
    putU32(out, 0);              // nlocalsym
    putU32(out, 0);              // iextdefsym
    putU32(out, numDefined);     // nextdefsym：全部当作外部定义
    putU32(out, numDefined);     // iundefsym
    putU32(out, numUndefined);   // nundefsym
    for (int i = 0; i < 12; ++i) putU32(out, 0);   // 其余表为空

    // 符号名 -> 符号表下标，重定位表要用。
    std::unordered_map<std::string, uint32_t> symbolIndex;
    symbolIndex.reserve(symbols.size());
    for (uint32_t i = 0; i < nsyms; ++i) symbolIndex[symbols[i].name] = i;

    // ---- 重定位表 ----
    //
    // r_info 的位布局：
    //   symbolnum:24 | pcrel:1 | length:2 | extern:1 | type:4
    // r_address 小端，r_info 按小端连续写（与 clang 产物一致）。
    for (const SectionLayout& sl : layout) {
        if (!sl.nreloc) continue;
        out.resize(sl.reloff, 0);
        for (const MCRelocation& reloc : sl.section->relocations) {
            if (reloc.length > 3 || reloc.type > 15 ||
                reloc.offset > INT32_MAX ||
                uint64_t{reloc.offset} + (uint64_t{1} << reloc.length) > sl.section->bytes.size()) {
                error = "Mach-O: 重定位字段超出所在节或编码范围: " + reloc.symbol;
                return false;
            }
            putU32(out, reloc.offset);

            auto found = symbolIndex.find(reloc.symbol);
            if (found == symbolIndex.end()) {
                error = "Mach-O: 重定位目标符号不在符号表里: " + reloc.symbol;
                return false;
            }
            const uint32_t symIndex = found->second;
            const uint32_t pcrel = reloc.pcRelative ? 1u : 0u;
            const uint32_t length = reloc.length & 3u;
            const uint32_t external = 1u;  // 目标在另一个模块
            const uint32_t type = reloc.type & 0xFu;
            const uint32_t info = (symIndex & 0xFFFFFF) |
                                  (pcrel << 24) | (length << 25) |
                                  (external << 27) | (type << 28);
            putU32(out, info);
        }
    }

    auto send = [&](const std::vector<uint8_t>& bytes) {
        if (bytes.empty() || emit(bytes.data(), bytes.size())) return true;
        error = "Mach-O: 写入目标文件失败";
        return false;
    };
    uint64_t position = out.size();
    if (!send(out)) return false;
    out.clear();
    auto padTo = [&](uint64_t offset) {
        static const uint8_t zeros[4096] = {};
        while (position < offset) {
            const size_t count = static_cast<size_t>(std::min<uint64_t>(offset - position, sizeof zeros));
            if (!emit(zeros, count)) {
                error = "Mach-O: 写入目标文件填充失败";
                return false;
            }
            position += count;
        }
        return true;
    };
    for (const SectionLayout& sl : layout) {
        if (!padTo(sl.offset) || !send(sl.section->bytes)) return false;
        position += sl.section->bytes.size();
    }
    if (!padTo(symoff)) return false;

    for (uint32_t i = 0; i < nsyms; ++i) {
        const MCSymbol& sym = symbols[i];
        putU32(out, nameOffsets[i]);
        if (sym.defined) {
            // MH_OBJECT 里 n_value 是「段地址 + 段内偏移」。只写段内偏移的话，
            // ld 会判成「地址不在指定段内」而丢弃符号（重定位随之失败）。
            uint64_t value = sym.offset;
            if (sym.section >= 1 && sym.section <= layout.size())
                value += layout[sym.section - 1].addr;
            // N_SECT(0x0e) | N_EXT(0x01)
            putU8(out, 0x0f);
            putU8(out, static_cast<uint8_t>(sym.section));
            putU16(out, 0);      // n_desc
            putU64(out, value);
        } else {
            // N_UNDF(0x00) | N_EXT(0x01)：外部符号，链接期解析。
            putU8(out, 0x01);
            putU8(out, 0);       // NO_SECT
            putU16(out, 0);
            putU64(out, 0);
        }
    }

    // ---- 字符串表 ----
    return send(out) && send(strtab);
}

} // namespace

bool MachOWriter::write(const std::vector<MCSection>& sections,
                        const std::vector<MCSymbol>& symbols,
                        std::vector<uint8_t>& out, std::string& error) const {
    out.clear();
    return writeObject(sections, symbols, [&](const uint8_t* bytes, size_t size) {
        out.insert(out.end(), bytes, bytes + size);
        return true;
    }, error, arm_, platform_);
}

bool MachOWriter::write(const std::vector<MCSection>& sections,
                        const std::vector<MCSymbol>& symbols,
                        std::ostream& out, std::string& error) const {
    return writeObject(sections, symbols, [&](const uint8_t* bytes, size_t size) {
        return static_cast<bool>(out.write(reinterpret_cast<const char*>(bytes),
                                           static_cast<std::streamsize>(size)));
    }, error, arm_, platform_);
}

} // namespace backend

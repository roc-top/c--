#include "COFFWriter.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <ostream>

namespace backend {

namespace {

constexpr uint16_t IMAGE_FILE_MACHINE_AMD64 = 0x8664;
constexpr uint16_t IMAGE_REL_AMD64_ADDR64 = 1;
constexpr uint16_t IMAGE_REL_AMD64_ADDR32NB = 3;
constexpr uint16_t IMAGE_REL_AMD64_REL32 = 4;
constexpr uint16_t IMAGE_REL_ARM64_ADDR32NB = 2;

void putU8(std::vector<uint8_t>& out, uint8_t v) { out.push_back(v); }
void putU16(std::vector<uint8_t>& out, uint16_t v) {
    putU8(out, static_cast<uint8_t>(v & 0xFF));
    putU8(out, static_cast<uint8_t>((v >> 8) & 0xFF));
}
void putU32(std::vector<uint8_t>& out, uint32_t v) {
    for (int i = 0; i < 4; ++i) putU8(out, static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
}
void putName8(std::vector<uint8_t>& out, const char* s) {
    const size_t n = std::strlen(s);
    for (size_t i = 0; i < 8; ++i) putU8(out, i < n ? static_cast<uint8_t>(s[i]) : 0);
}

enum class CoffSecKind { Text, ROData, Data, XData, PData };

CoffSecKind classify(const MCSection& s) {
    if (s.name == "__text") return CoffSecKind::Text;
    if (s.name == ".xdata" || s.name == "__xdata") return CoffSecKind::XData;
    if (s.name == ".pdata" || s.name == "__pdata") return CoffSecKind::PData;
    if (s.name == "__const" || (s.segname == "__TEXT" && s.name != "__text"))
        return CoffSecKind::ROData;
    return CoffSecKind::Data;
}

} // namespace

bool COFFWriter::write(const std::vector<MCSection>& sections,
                       const std::vector<MCSymbol>& symbols,
                       std::vector<uint8_t>& out, std::string& error) const {
    out.clear();
    error.clear();

    std::vector<uint8_t> text, rdata, data, xdata, pdata;
    std::vector<MCRelocation> textRelocs, dataRelocs, rdataRelocs, xdataRelocs, pdataRelocs;
    std::map<uint32_t, std::pair<CoffSecKind, uint32_t>> secMap;

    for (size_t si = 0; si < sections.size(); ++si) {
        const MCSection& s = sections[si];
        const CoffSecKind kind = classify(s);
        const uint32_t align = 1u << std::min<uint32_t>(s.alignLog2, 12);
        std::vector<uint8_t>* dest = &data;
        std::vector<MCRelocation>* destRel = &dataRelocs;
        if (kind == CoffSecKind::Text) { dest = &text; destRel = &textRelocs; }
        else if (kind == CoffSecKind::ROData) { dest = &rdata; destRel = &rdataRelocs; }
        else if (kind == CoffSecKind::XData) { dest = &xdata; destRel = &xdataRelocs; }
        else if (kind == CoffSecKind::PData) { dest = &pdata; destRel = &pdataRelocs; }
        while (dest->size() % align) dest->push_back(0);
        const uint32_t base = static_cast<uint32_t>(dest->size());
        secMap[static_cast<uint32_t>(si + 1)] = {kind, base};
        dest->insert(dest->end(), s.bytes.begin(), s.bytes.end());
        for (const MCRelocation& r : s.relocations) {
            MCRelocation copy = r;
            copy.offset = base + r.offset;
            destRel->push_back(copy);
        }
    }

    const std::vector<uint8_t>* secBytes[5] = {&text, &rdata, &data, &xdata, &pdata};
    const std::vector<MCRelocation>* secRelocs[5] = {
        &textRelocs, &rdataRelocs, &dataRelocs, &xdataRelocs, &pdataRelocs};
    const char* secNames[5] = {".text", ".rdata", ".data", ".xdata", ".pdata"};
    const uint32_t secFlags[5] = {
        0x60500020u, 0x40500040u, 0xC0500040u, 0x40300040u, 0x40300040u};

    std::vector<const MCSymbol*> defined;
    std::map<std::string, uint32_t> index;
    for (const MCSymbol& s : symbols) {
        if (!s.defined) continue;
        index[s.name] = static_cast<uint32_t>(defined.size());
        defined.push_back(&s);
    }
    std::vector<std::string> undefined;
    auto noteUndef = [&](const std::string& name) {
        if (index.count(name)) return;
        index[name] = static_cast<uint32_t>(defined.size() + undefined.size());
        undefined.push_back(name);
    };
    for (int i = 0; i < 5; ++i)
        for (const MCRelocation& r : *secRelocs[i]) noteUndef(r.symbol);
    for (const MCSymbol& s : symbols)
        if (!s.defined) noteUndef(s.name);

    // 没有展开表的 ARM64/空对象保持原来的 3 段布局，避免给链接器送入
    // 空的 .xdata/.pdata（部分 PE 链接器在空 unwind 段上会崩溃）。
    int sectionOrder[5];
    int sectionCount = 0;
    sectionOrder[sectionCount++] = 0; // .text
    sectionOrder[sectionCount++] = 1; // .rdata
    sectionOrder[sectionCount++] = 2; // .data
    if (!xdata.empty()) sectionOrder[sectionCount++] = 3;
    if (!pdata.empty()) sectionOrder[sectionCount++] = 4;
    int sectionNumber[5] = {};
    for (int i = 0; i < sectionCount; ++i)
        sectionNumber[sectionOrder[i]] = i + 1;

    uint32_t cursor = 20 + sectionCount * 40;
    uint32_t rawOff[5] = {}, relOff[5] = {};
    for (int i = 0; i < sectionCount; ++i) {
        const int kind = sectionOrder[i];
        rawOff[kind] = secBytes[kind]->empty() ? 0 : cursor;
        cursor += static_cast<uint32_t>(secBytes[kind]->size());
        relOff[kind] = secRelocs[kind]->empty() ? 0 : cursor;
        cursor += static_cast<uint32_t>(secRelocs[kind]->size()) * 10;
    }
    const uint32_t symOff = cursor;
    const uint32_t nsyms = static_cast<uint32_t>(defined.size() + undefined.size());

    std::string longNames;
    auto emitSymName = [&](std::vector<uint8_t>& buf, const std::string& name) {
        if (name.size() <= 8) {
            putName8(buf, name.c_str());
        } else {
            putU32(buf, 0);
            putU32(buf, static_cast<uint32_t>(4 + longNames.size()));
            longNames += name;
            longNames.push_back('\0');
        }
    };

    std::vector<uint8_t> symBytes;
    auto emitDefined = [&](const MCSymbol* s) {
        emitSymName(symBytes, s->name);
        const auto it = secMap.find(s->section);
        const CoffSecKind kind = it == secMap.end() ? CoffSecKind::Text : it->second.first;
        const uint32_t off = it == secMap.end() ? s->offset : it->second.second + s->offset;
        putU32(symBytes, off);
        const int section = sectionNumber[static_cast<int>(kind)];
        putU16(symBytes, static_cast<uint16_t>(section));
        putU16(symBytes, kind == CoffSecKind::Text ? 0x20 : 0);
        putU8(symBytes, s->global ? 2 : 3); // EXTERNAL / STATIC
        putU8(symBytes, 0);
    };
    for (const MCSymbol* s : defined) emitDefined(s);
    for (const std::string& n : undefined) {
        emitSymName(symBytes, n);
        putU32(symBytes, 0);
        putU16(symBytes, 0);
        putU16(symBytes, 0x20);
        putU8(symBytes, 2);
        putU8(symBytes, 0);
    }

    putU16(out, arm_ ? 0xaa64 : IMAGE_FILE_MACHINE_AMD64);
    putU16(out, static_cast<uint16_t>(sectionCount));
    putU32(out, 0);
    putU32(out, symOff);
    putU32(out, nsyms);
    putU16(out, 0);
    putU16(out, 0);
    for (int i = 0; i < sectionCount; ++i) {
        const int kind = sectionOrder[i];
        putName8(out, secNames[kind]);
        putU32(out, 0);
        putU32(out, 0);
        putU32(out, static_cast<uint32_t>(secBytes[kind]->size()));
        putU32(out, rawOff[kind]);
        putU32(out, relOff[kind]);
        putU32(out, 0);
        putU16(out, static_cast<uint16_t>(secRelocs[kind]->size()));
        putU16(out, 0);
        putU32(out, secFlags[kind]);
    }
    for (int i = 0; i < sectionCount; ++i) {
        const int kind = sectionOrder[i];
        out.insert(out.end(), secBytes[kind]->begin(), secBytes[kind]->end());
        for (const MCRelocation& r : *secRelocs[kind]) {
            auto it = index.find(r.symbol);
            if (it == index.end()) {
                error = "COFF: 重定位引用未知符号 " + r.symbol;
                return false;
            }
            putU32(out, r.offset);
            putU32(out, it->second);
            if (arm_) {
                // ADDR64, ADDR32NB, BRANCH26, PAGEBASE_REL21, PAGEOFFSET_12A
                switch (r.type) {
                    case 0: putU16(out, 14); break;
                    case 1: putU16(out, IMAGE_REL_ARM64_ADDR32NB); break;
                    case 2: putU16(out, 3); break;
                    case 3: putU16(out, 4); break;
                    case 4: putU16(out, 6); break;
                    default: error = "COFF: 不支持的 ARM64 重定位"; return false;
                }
            } else {
                const uint16_t type = r.type == 3
                    ? IMAGE_REL_AMD64_ADDR32NB
                    : ((r.pcRelative || r.type == 1 || r.type == 2 || r.length == 2)
                        ? IMAGE_REL_AMD64_REL32 : IMAGE_REL_AMD64_ADDR64);
                putU16(out, type);
            }
        }
    }
    out.insert(out.end(), symBytes.begin(), symBytes.end());
    putU32(out, static_cast<uint32_t>(4 + longNames.size()));
    out.insert(out.end(), longNames.begin(), longNames.end());
    return true;
}

bool COFFWriter::write(const std::vector<MCSection>& sections,
                       const std::vector<MCSymbol>& symbols,
                       std::ostream& stream, std::string& error) const {
    std::vector<uint8_t> bytes;
    if (!write(sections, symbols, bytes, error)) return false;
    stream.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(stream);
}

} // namespace backend

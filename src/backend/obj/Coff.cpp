#include "Coff.h"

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
    void name8(const char* s) {
        size_t n = std::strlen(s);
        for (size_t i = 0; i < 8; ++i) u8(i < n ? static_cast<uint8_t>(s[i]) : 0);
    }
};

const uint16_t IMAGE_FILE_MACHINE_AMD64 = 0x8664;
const uint16_t IMAGE_REL_AMD64_ADDR64 = 1;
const uint16_t IMAGE_REL_AMD64_REL32 = 4;
const uint16_t IMAGE_FILE_MACHINE_ARM64 = 0xAA64;
const uint16_t IMAGE_REL_ARM64_ADDR64 = 0xE;
const uint16_t IMAGE_REL_ARM64_BRANCH26 = 3;
const uint16_t IMAGE_REL_ARM64_PAGEBASE_REL21 = 4;
const uint16_t IMAGE_REL_ARM64_PAGEOFFSET_12A = 6;

struct SecInfo {
    const char* name;
    uint32_t flags;
    Sec kind;
};

} // 结束匿名命名空间

std::vector<uint8_t> writeCoff(const Object& object, Arch arch) {
    const SecInfo infos[3] = {
        {".text", 0x60500020, Sec::Text},
        {".rdata", 0x40500040, Sec::ROData},
        {".data", 0xC0500040, Sec::Data},
    };

    // 符号：已定义在前，未定义在后；没有辅助符号记录，下标即序号。
    std::vector<Symbol> defined;
    std::map<std::string, uint32_t> index;
    for (const Symbol& s : object.symbols) {
        if (!s.defined) continue;
        index[s.name] = static_cast<uint32_t>(defined.size());
        defined.push_back(s);
    }
    std::vector<std::string> undefined;
    for (const Reloc& r : object.relocs) {
        if (index.count(r.symbol)) continue;
        index[r.symbol] = static_cast<uint32_t>(defined.size() + undefined.size());
        undefined.push_back(r.symbol);
    }

    std::vector<Reloc> perSec[3];
    for (const Reloc& r : object.relocs) perSec[static_cast<int>(r.section)].push_back(r);

    // 布局：文件头 20 + 节头 3*40，然后依次是各节内容与重定位。
    uint32_t cursor = 20 + 3 * 40;
    uint32_t rawOff[3], relOff[3];
    for (int i = 0; i < 3; ++i) {
        const Section& s = object.section(infos[i].kind);
        rawOff[i] = s.bytes.empty() ? 0 : cursor;
        cursor += static_cast<uint32_t>(s.bytes.size());
        relOff[i] = perSec[i].empty() ? 0 : cursor;
        cursor += static_cast<uint32_t>(perSec[i].size()) * 10;
    }
    uint32_t symOff = cursor;
    uint32_t nsyms = static_cast<uint32_t>(defined.size() + undefined.size());

    // 字符串表：开头 4 字节是表总长度；名字超过 8 字节时放这里。
    std::string longNames;
    auto symbolName = [&](Buffer& out, const std::string& name) {
        if (name.size() <= 8) {
            out.name8(name.c_str());
        } else {
            out.u32(0);
            out.u32(static_cast<uint32_t>(4 + longNames.size()));
            longNames += name;
            longNames.push_back('\0');
        }
    };

    Buffer symbols;
    for (const Symbol& s : defined) {
        symbolName(symbols, s.name);
        symbols.u32(s.value);
        symbols.u16(static_cast<uint16_t>(static_cast<int>(s.section) + 1));
        symbols.u16(s.section == Sec::Text ? 0x20 : 0);
        symbols.u8(2);   // 对应常量 IMAGE_SYM_CLASS_EXTERNAL（外部符号）
        symbols.u8(0);
    }
    for (const std::string& n : undefined) {
        symbolName(symbols, n);
        symbols.u32(0);
        symbols.u16(0);
        symbols.u16(0x20);
        symbols.u8(2);
        symbols.u8(0);
    }

    Buffer out;
    out.u16(arch == Arch::X64 ? IMAGE_FILE_MACHINE_AMD64 : IMAGE_FILE_MACHINE_ARM64);
    out.u16(3);
    out.u32(0);
    out.u32(symOff);
    out.u32(nsyms);
    out.u16(0);
    out.u16(0);
    for (int i = 0; i < 3; ++i) {
        const Section& s = object.section(infos[i].kind);
        out.name8(infos[i].name);
        out.u32(0);
        out.u32(0);
        out.u32(static_cast<uint32_t>(s.bytes.size()));
        out.u32(rawOff[i]);
        out.u32(relOff[i]);
        out.u32(0);
        out.u16(static_cast<uint16_t>(perSec[i].size()));
        out.u16(0);
        out.u32(infos[i].flags);
    }
    for (int i = 0; i < 3; ++i) {
        const Section& s = object.section(infos[i].kind);
        out.bytes.insert(out.bytes.end(), s.bytes.begin(), s.bytes.end());
        for (const Reloc& r : perSec[i]) {
            out.u32(r.offset);
            out.u32(index.at(r.symbol));
            uint16_t type = 0;
            if (arch == Arch::X64) {
                type = r.kind == RelocKind::Abs64 ? IMAGE_REL_AMD64_ADDR64 : IMAGE_REL_AMD64_REL32;
            } else {
                switch (r.kind) {
                    case RelocKind::Abs64:        type = IMAGE_REL_ARM64_ADDR64; break;
                    case RelocKind::Arm26:        type = IMAGE_REL_ARM64_BRANCH26; break;
                    case RelocKind::ArmPage21:    type = IMAGE_REL_ARM64_PAGEBASE_REL21; break;
                    case RelocKind::ArmPageOff12: type = IMAGE_REL_ARM64_PAGEOFFSET_12A; break;
                    default: throw std::logic_error("COFF ARM64: 不支持的重定位种类");
                }
            }
            out.u16(type);
        }
    }
    out.bytes.insert(out.bytes.end(), symbols.bytes.begin(), symbols.bytes.end());
    out.u32(static_cast<uint32_t>(4 + longNames.size()));
    out.bytes.insert(out.bytes.end(), longNames.begin(), longNames.end());
    return out.bytes;
}

} // 结束 obj 命名空间
} // 结束 backend 命名空间

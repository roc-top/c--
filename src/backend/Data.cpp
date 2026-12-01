#include "Data.h"

namespace backend {

void placeData(obj::Object& out, const ir::Module& module, const std::vector<FrameBits>& frameBits) {
    out.rodata.align = 16;
    out.data.align = 16;
    auto place = [&](const std::string& name, uint32_t align, bool writable,
                     const std::vector<uint8_t>& bytes, const std::vector<ir::DataReloc>& relocs) {
        obj::Sec sec = (writable || !relocs.empty()) ? obj::Sec::Data : obj::Sec::ROData;
        obj::Section& s = out.section(sec);
        if (align == 0) align = 1;
        while (s.bytes.size() % align != 0) s.bytes.push_back(0);
        obj::Symbol sym;
        sym.name = name;
        sym.defined = true;
        sym.section = sec;
        sym.value = static_cast<uint32_t>(s.bytes.size());
        out.symbols.push_back(sym);
        for (const ir::DataReloc& r : relocs) {
            obj::Reloc rel;
            rel.section = sec;
            rel.offset = sym.value + r.offset;
            rel.symbol = r.symbol;
            rel.kind = obj::RelocKind::Abs64;
            rel.addend = r.addend;
            out.relocs.push_back(rel);
        }
        s.bytes.insert(s.bytes.end(), bytes.begin(), bytes.end());
        // Mach-O 与 ELF REL 都把附加值保存在被修补的字段里，这里先写入。
        for (const ir::DataReloc& r : relocs) {
            for (int i = 0; i < 8; ++i) {
                s.bytes[sym.value + r.offset + i] = static_cast<uint8_t>(static_cast<uint64_t>(r.addend) >> (8 * i));
            }
        }
        // 保证节非空时也有一个字节，避免零长度符号紧挨着下一项。
        if (bytes.empty()) s.bytes.push_back(0);
    };
    for (const ir::DataItem& d : module.data) {
        place(d.name, d.align, d.writable, d.bytes, d.relocs);
    }
    for (const FrameBits& f : frameBits) {
        place(f.symbol, 1, false, f.bytes, {});
    }
}

} // 结束 backend 命名空间

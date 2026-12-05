#include "Data.h"
#include <map>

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
    place("cm_async_required", 8, false, {static_cast<uint8_t>(module.asyncRequired), 0, 0, 0, 0, 0, 0, 0}, {});
    for (const ir::DataItem& d : module.data) {
        place(d.name, d.align, d.writable, d.bytes, d.relocs);
    }
    for (const FrameBits& f : frameBits) {
        place(f.symbol, 1, false, f.bytes, {});
    }
}

void placeAsyncSites(obj::Object& out, const std::vector<AsyncSite>& sites) {
        while (out.data.bytes.size() % 8) out.data.bytes.push_back(0);
        const auto table = static_cast<uint32_t>(out.data.bytes.size());
        out.symbols.push_back({"cm_async_sites", true, obj::Sec::Data, table});
        std::map<uint32_t, std::string> labels;
        for (const auto& site : sites) {
            for (uint32_t offset : {site.begin, site.end, site.landing}) {
                auto label = labels.emplace(offset, "cm$async$" + std::to_string(offset));
                if (label.second)
                    out.symbols.push_back({label.first->second, true, obj::Sec::Text, offset});
                const auto field = static_cast<uint32_t>(out.data.bytes.size());
                out.relocs.push_back({obj::Sec::Data, field, label.first->second, obj::RelocKind::Abs64, 0});
                out.data.bytes.resize(field + 8, 0);
            }
        }
        out.data.bytes.resize(out.data.bytes.size() + 24, 0);
}

} // 结束 backend 命名空间

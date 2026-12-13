#ifndef cminus_backend_ELFWriter_h
#define cminus_backend_ELFWriter_h

#include "MCObject.h"

#include <cstdint>
#include <iosfwd>
#include <string>
#include <vector>

namespace backend {

// ELF64 ET_REL 可重定位目标文件写入器（x86-64）。
// 输入是 MC 层的段/符号（段名仍是 Mach-O 风格 __text/__const/__data）；
// 写出时映射为 .text / .rodata / .data。符号名不加下划线前缀。
class ELFWriter {
    bool arm_;
public:
    explicit ELFWriter(bool arm = false) : arm_(arm) {}
    bool write(const std::vector<MCSection>& sections,
               const std::vector<MCSymbol>& symbols,
               std::ostream& out, std::string& error) const;

    bool write(const std::vector<MCSection>& sections,
               const std::vector<MCSymbol>& symbols,
               std::vector<uint8_t>& out, std::string& error) const;
};

} // namespace backend

#endif

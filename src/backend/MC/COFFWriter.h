#ifndef cminus_backend_COFFWriter_h
#define cminus_backend_COFFWriter_h

#include "MCObject.h"

#include <cstdint>
#include <iosfwd>
#include <string>
#include <vector>

namespace backend {

// COFF/PE 可重定位目标文件写入器（x86-64 / MinGW）。
// 输入是 MC 层的段/符号；写出 .text / .rdata / .data。符号名不加下划线。
class COFFWriter {
    bool arm_;
public:
    explicit COFFWriter(bool arm = false) : arm_(arm) {}
    bool write(const std::vector<MCSection>& sections,
               const std::vector<MCSymbol>& symbols,
               std::ostream& out, std::string& error) const;

    bool write(const std::vector<MCSection>& sections,
               const std::vector<MCSymbol>& symbols,
               std::vector<uint8_t>& out, std::string& error) const;
};

} // namespace backend

#endif

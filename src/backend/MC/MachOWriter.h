#ifndef cminus_backend_MachOWriter_h
#define cminus_backend_MachOWriter_h

#include "MCObject.h"

#include <cstdint>
#include <iosfwd>
#include <string>
#include <vector>

namespace backend {

// 64 位 Mach-O 可重定位目标文件写入器。
//
// 生成链接器需要的最小集合：
//   LC_SEGMENT_64（一条命令包含全部 section：__TEXT,__text、__TEXT,__const、
//                  __DATA,__data …）
//   LC_BUILD_VERSION（平台与最低版本）
//   LC_SYMTAB / LC_DYSYMTAB
//
// 每个 section 有自己的重定位表；符号分已定义（N_SECT）与未定义（N_UNDF），
// 未定义符号由链接器从运行时库或系统库解析。
enum class MachOPlatform { MacOS, IOS, IOSSimulator };

class MachOWriter {
    bool arm_;
    MachOPlatform platform_;
public:
    explicit MachOWriter(bool arm = false, MachOPlatform platform = MachOPlatform::MacOS)
        : arm_(arm), platform_(platform) {}
    // cpuType/cpuSubType 取 Mach-O 的 CPU_TYPE_X86_64 / CPU_SUBTYPE_X86_64_ALL。
    static constexpr uint32_t kCpuTypeX86_64 = 0x01000007;
    static constexpr uint32_t kCpuSubtypeX86_64All = 3;

    bool write(const std::vector<MCSection>& sections,
               const std::vector<MCSymbol>& symbols,
               std::ostream& out, std::string& error) const;

    // 生成完整目标文件字节。
    bool write(const std::vector<MCSection>& sections,
               const std::vector<MCSymbol>& symbols,
               std::vector<uint8_t>& out, std::string& error) const;
};

} // namespace backend

#endif

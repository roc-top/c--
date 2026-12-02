// SHA-256(FIPS 180-4)，用于包快照、锁文件摘要和模块缓存键。
#ifndef build__Sha256_h
#define build__Sha256_h

#include <cstdint>
#include <string>

namespace build {

class Sha256 {
public:
    Sha256();
    void update(const void* data, size_t length);
    void update(const std::string& text) { update(text.data(), text.size()); }
    // 结束计算并返回小写十六进制摘要。之后不能再调用 update。
    std::string finish();

private:
    void block(const uint8_t* p);
    uint32_t state_[8];
    uint8_t buffer_[64];
    size_t bufferLen_ = 0;
    uint64_t totalBytes_ = 0;
};

// 便捷函数：对一段内存计算摘要。
std::string sha256Hex(const std::string& data);

} // 结束 build 命名空间。

#endif // 结束条件编译：build__Sha256_h。

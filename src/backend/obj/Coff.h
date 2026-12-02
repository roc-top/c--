// Coff.h：COFF 目标文件写入器的声明
// COFF 可重定位目标文件写入器，支持 x86-64 Windows。
#ifndef backend_obj_Coff_h
#define backend_obj_Coff_h

#include <cstdint>
#include <vector>

#include "Object.h"

namespace backend {
namespace obj {

std::vector<uint8_t> writeCoff(const Object& object, Arch arch);

} // 结束 obj 命名空间
} // 结束 backend 命名空间

#endif // 结束条件编译：backend_obj_Coff_h。

// MachO.h：Mach-O 目标文件写入器的声明
// Mach-O 64 位可重定位目标文件(MH_OBJECT)写入器，支持 x86_64。
#ifndef backend_obj_MachO_h
#define backend_obj_MachO_h

#include <cstdint>
#include <vector>

#include "Object.h"

namespace backend {
namespace obj {

// 符号名加前导下划线。重定位全部使用外部符号形式。
std::vector<uint8_t> writeMachO(const Object& object, Arch arch);

} // 结束 obj 命名空间
} // 结束 backend 命名空间

#endif // 结束条件编译：backend_obj_MachO_h。

// Data.h：数据段与帧位图的声明
// IR：中间表示，即编译器在源码与机器指令之间使用的指令形式。
// 把 IR 模块的数据项与帧位图放进目标文件的数据节。各架构的代码生成共用。
#ifndef backend_Data_h
#define backend_Data_h

#include <string>
#include <vector>

#include "ir/IR.h"
#include "obj/Object.h"

namespace backend {

// 帧描述位图：纯字节，放只读节。
struct FrameBits {
    std::string symbol;
    std::vector<uint8_t> bytes;
};

struct AsyncSite { uint32_t begin, end, landing; };
void placeAsyncSites(obj::Object& out, const std::vector<AsyncSite>& sites);

// 带重定位或可写的数据放可写数据节，其余放只读节。
void placeData(obj::Object& out, const ir::Module& module, const std::vector<FrameBits>& frameBits);

} // 结束 backend 命名空间

#endif // 结束条件编译：backend_Data_h。

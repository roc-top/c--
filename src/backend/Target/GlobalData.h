#ifndef cminus_backend_GlobalData_h
#define cminus_backend_GlobalData_h

#include "../MC/MCObject.h"

#include <string>
#include <vector>

namespace cminus {
namespace ir {
class Module;
class GlobalVariable;
}
}

namespace backend {

// 把 IR 模块里的全局变量序列化成目标文件的数据段内容。
//
// 初始化器必须是编译期常量：整型/浮点标量、零值、聚合常量，以及符号地址
// （生成为 8 字节指针 + 无符号重定位）。遇到还不支持的形态返回 false，
// 由调用方报告为编译错误，不能悄悄写错字节。
bool serializeGlobalData(const cminus::ir::Module& module,
                         const cminus::ir::GlobalVariable& global,
                         MCGlobal& out, std::string& error);

bool collectGlobalData(const cminus::ir::Module& module,
                       std::vector<MCGlobal>& out, std::string& error);

} // namespace backend

#endif

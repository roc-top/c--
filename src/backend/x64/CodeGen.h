// CodeGen.h：x86-64 代码生成的声明
// IR：中间表示，即编译器在源码与机器指令之间使用的指令形式。
// x86-64 代码生成：IR -> 机器码 + 帧描述位图 + 数据节。
#ifndef backend_x64_CodeGen_h
#define backend_x64_CodeGen_h

#include "../ir/IR.h"
#include "../obj/Object.h"

namespace backend {
namespace x64 {

// 首版策略：所有虚拟寄存器都放在 rbp 相对的栈槽，每条指令装入临时寄存器、计算、写回。
// 语言函数的调用约定与帧布局见 design/frame-layout.md。
obj::Object generate(const ir::Module& module, const obj::Target& target);

} // 结束 x64 命名空间
} // 结束 backend 命名空间

#endif // 结束条件编译：backend_x64_CodeGen_h。

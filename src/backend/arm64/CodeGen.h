// CodeGen.h：arm64 代码生成的声明
// IR：中间表示，即编译器在源码与机器指令之间使用的指令形式。
// AArch64 代码生成：IR -> 机器码 + 帧描述位图 + 数据节。
#ifndef backend_arm64_CodeGen_h
#define backend_arm64_CodeGen_h

#include "../ir/IR.h"
#include "../obj/Object.h"

namespace backend {
namespace arm64 {

// 与 x86-64 同样的首版策略：每个虚拟寄存器一个 8 字节栈槽，指令之间不保留寄存器。
// 槽用 sp 相对寻址；帧布局、序言和帧发布的语义与 x86-64 完全一致(见 design/frame-layout.md)。
obj::Object generate(const ir::Module& module, const obj::Target& target);

} // 结束 arm64 命名空间
} // 结束 backend 命名空间

#endif // 结束条件编译：backend_arm64_CodeGen_h。

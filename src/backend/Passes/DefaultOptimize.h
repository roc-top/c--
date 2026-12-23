#ifndef cminus_backend_Passes_DefaultOptimize_h
#define cminus_backend_Passes_DefaultOptimize_h

namespace cminus { namespace ir { class Module; } }

namespace backend {

// 默认优化管线：对照 LLVM -O2，始终开启。
//
//   SimplifyCFG / mem2reg（仅整数/浮点、地址未逃逸的标量槽）
//   IPSCCP / 常量折叠 / 代数化简 / 拷贝与 CSE / GVN / SCCP / DCE / DSE
//   按 LLVM -O2 门槛内联
//   跳转线程、值域、再结合、循环化简、LICM、归纳、死环删除、展开
//   尾递归成环、GlobalDCE
//
// 引用槽保持在帧上，避免拆掉 pinHeapRef 之后 GC 看不到仍活着的堆引用。
// 可增长数组热环先按入口 length/capacity 分出无检查快路径。
// 循环向量化在归纳变量化简之后、小环展开之前运行：最内层单位步长 i32 环生成 <4 x i32> 与标量尾。
// --deep-optimize 再加重内联。
void runDefaultOptimize(cminus::ir::Module& module);

// 内联之后按当前 alloca 重填 cm_function_enter 的帧字节数。
void refreshEnterFrameSizes(cminus::ir::Module& module);

// 环内入口改为由 poll/safepoint 观察取消；直线代码仍保留有副作用调用的入口。
bool relaxLoopEnters(cminus::ir::Module& module);
bool dropRedundantDirty(cminus::ir::Module& module);

} // namespace backend

#endif

#ifndef cminus_backend_Passes_DeepOptimize_h
#define cminus_backend_Passes_DeepOptimize_h

namespace cminus { namespace ir { class Module; } }

namespace backend {

// `--deep-optimize` mid-end（前端不碰）：
//
//   A) 小函数激进内联：允许多块「纯计算叶」（仅运行时桩、无堆分配）；
//      单块路径保持原逻辑；多块做 CFG 克隆。
//   B) 纯计算叶省略 cm_function_enter（保留 frame_push 供 GC 根）。
//   随后块内传播/常量折叠，供 DAG 旋转惯用法使用。
void runDeepOptimize(cminus::ir::Module& module);

} // namespace backend

#endif

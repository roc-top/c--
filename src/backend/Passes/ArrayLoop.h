#ifndef cminus_backend_Passes_ArrayLoop_h
#define cminus_backend_Passes_ArrayLoop_h

namespace cminus { namespace ir { class Module; } }

namespace backend {

// 可增长数组热环：在能证明下标始终落在当前 length/capacity 内时，
// 分出无检查快路径，让后续 LICM 和循环向量化看到不变的 data 指针。
void runArrayLoopChecks(cminus::ir::Module& module);

} // namespace backend

#endif

#ifndef cminus_backend_Passes_O2Optimize_h
#define cminus_backend_Passes_O2Optimize_h

namespace cminus { namespace ir { class Module; } }

namespace backend {

// LLVM -O2 标量中端：SimplifyCFG、IPSCCP/SCCP、GVN、跳转线程、值域、
// 再结合、循环化简/归纳/删除/展开、ADCE、DSE、尾递归成环、GlobalDCE。
// 引用槽仍留在帧上。循环向量化在归纳变量化简之后、小环展开之前单独运行。
void runO2Early(cminus::ir::Module& module);
void runO2IPO(cminus::ir::Module& module);
void runO2Middle(cminus::ir::Module& module);
void runO2Loops(cminus::ir::Module& module);
void runO2Unroll(cminus::ir::Module& module);
void runO2Late(cminus::ir::Module& module);
void runSimplifyCFG(cminus::ir::Module& module);

} // namespace backend

#endif

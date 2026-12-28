#ifndef cminus_backend_Passes_Vectorize_h
#define cminus_backend_Passes_Vectorize_h

namespace cminus { namespace ir { class Module; } }

namespace backend {

// 最内层单位步长 i32 循环：独立更新与 add/xor/and/or 规约，生成 <4 x i32>
// 向量环和标量尾。两端整数 SIMD 选择就绪后由默认管线调用。
void runLoopVectorize(cminus::ir::Module& module);

} // namespace backend

#endif

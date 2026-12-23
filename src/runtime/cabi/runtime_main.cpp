// runtime_main.cpp：可执行文件的入口，调用生成代码中的 cm_main
// 进程入口。单独成一个目标文件，放进 libcminus_rt.a 后只在链接生成的程序时被拉入。
#include "runtime_cabi.h"
#include "../AsyncPreempt.h"

// Definitions live in a separate TU: GCC/COFF must not fold weak defaults or
// carry their section offsets into references to the generated strong symbols.
#if (defined(__x86_64__) || defined(__aarch64__)) && \
    (defined(__APPLE__) || defined(__linux__) || (defined(_WIN32) && !defined(CM_WIN_NO_ASYNC_PREEMPT)))
extern "C" const CmAsyncPreemptSite cm_async_sites[];
extern "C" const volatile uint64_t cm_async_required;
extern "C" void cm_async_defaults_link(void);
#endif

// 宿主调度器通过本机 ABI 调用入口，cm_main 使用生成代码的 ABI。
static int runLanguageMain() { return cm_call_language_entry(&cm_main); }

int main(int, char**) {
#if (defined(__x86_64__) || defined(__aarch64__)) && \
    (defined(__APPLE__) || defined(__linux__) || (defined(_WIN32) && !defined(CM_WIN_NO_ASYNC_PREEMPT)))
    cm_async_defaults_link();
    return cm_rt_run_with_policy(runLanguageMain, cm_async_sites, cm_async_required);
#else
    return cm_rt_run(runLanguageMain);
#endif
}

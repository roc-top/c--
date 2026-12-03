// runtime_main.cpp：可执行文件的入口，调用生成代码中的 cm_main
// 进程入口。单独成一个目标文件，放进 libcminus_rt.a 后只在链接生成的程序时被拉入。
#include "runtime_cabi.h"
#include "../AsyncPreempt.h"

// 异步抢占的认证站点表由生成的程序提供；未生成站点时此处提供
// 只含哨兵项的弱定义（ELF/Mach-O/COFF 下强符号都会覆盖它）。
#if defined(__x86_64__) && \
    (defined(__APPLE__) || defined(__linux__) || (defined(_WIN32) && !defined(CM_WIN_NO_ASYNC_PREEMPT)))
extern "C" const CmAsyncPreemptSite cm_async_sites[] __attribute__((weak)) = {{0, 0, 0}};
#endif

int main(int, char**) {
#if defined(__x86_64__) && \
    (defined(__APPLE__) || defined(__linux__) || (defined(_WIN32) && !defined(CM_WIN_NO_ASYNC_PREEMPT)))
    return cm_rt_run_with_async_sites(cm_main, cm_async_sites);
#else
    return cm_rt_run(cm_main);
#endif
}

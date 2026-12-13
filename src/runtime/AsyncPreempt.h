#pragma once

#include <stdint.h>

// 协作切入 g0 / 栈检查用的余量。名称沿用旧异步抢占头文件，避免大范围改引用。
//
// 这个值必须显著小于 kStackMin：它是「让出之前至少要剩多少栈」。
// suspend 路径的 C++ 帧实测在 2 KB 以内，这里留 4 倍余量。
// 若它 >= kStackMin，每次安全检查都会判定余量不足并反复扩栈。
enum { CM_ASYNC_LANDING_MIN = 2048, CM_ASYNC_LANDING_RESERVE = CM_ASYNC_LANDING_MIN };

// 异步信号抢占已移除。
#define CM_ASYNC_PREEMPT 0
#define CM_ASYNC_PREEMPT_WIN 0

// 链接兼容：生成代码仍可能导出空表；运行时忽略。
struct CmAsyncPreemptSite {
    uintptr_t begin;
    uintptr_t end;
    uintptr_t landing;
};

#ifdef __cplusplus
extern "C" {
#endif
void cm_async_preempt_entry(void);
#ifdef __cplusplus
}
#endif

#pragma once

#include <stdint.h>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#if defined(__aarch64__) && defined(__linux__) && !defined(__ANDROID__)
#include <ucontext.h>
#elif defined(__aarch64__) && defined(__APPLE__) && TARGET_OS_OSX
#include <sys/ucontext.h>
#include <type_traits>
#endif

// 协作切入 g0 / 栈检查用的余量。名称沿用旧异步抢占头文件，避免大范围改引用。
//
// 这个值必须显著小于 kStackMin：它是「让出之前至少要剩多少栈」。
// suspend 路径的 C++ 帧实测在 2 KB 以内，这里留 4 倍余量。
// 若它 >= kStackMin，每次安全检查都会判定余量不足并反复扩栈。
enum { CM_ASYNC_LANDING_MIN = 2048, CM_ASYNC_LANDING_RESERVE = CM_ASYNC_LANDING_MIN };

// 异步信号抢占的落地区。x86-64 Unix 用语言栈上的保存区 + 备用信号栈接入；
// 入口检查必须至少保留这么多空闲栈，信号处理才能在任意生成指令处落地。
// 与 Stack.h 的 kGrowReserve 保持一致（由运行时静态断言检查）。
enum { CM_ASYNC_SIGNAL_RESERVE = 8192 };

// 已实现的异步抢占：x86-64 POSIX（信号）、x86-64 Windows（SuspendThread/上下文注入）、
// AArch64 POSIX（信号）和 Windows ARM64（SuspendThread/上下文注入）。
#if ((defined(__APPLE__) || defined(__linux__)) && defined(__x86_64__)) || \
    (defined(_WIN32) && defined(__x86_64__)) || \
    (defined(__aarch64__) && defined(__linux__) && !defined(__ANDROID__)) || \
    (defined(__aarch64__) && defined(__APPLE__) && TARGET_OS_OSX) || \
    (defined(_WIN32) && defined(__aarch64__))
#define CM_ASYNC_PREEMPT 1
#else
#define CM_ASYNC_PREEMPT 0
#endif
// Windows 使用 SuspendThread/GetThreadContext，而不是 POSIX 信号。
// 该宏保留给测试和诊断区分平台机制。
#define CM_ASYNC_PREEMPT_WIN 0

// 链接兼容：旧目标文件仍可能导出空站点表。
struct CmAsyncPreemptSite {
    uintptr_t begin;
    uintptr_t end;
    uintptr_t landing;
};

// 编译器为每个生成函数发射一条。运行时用它判断「当前 PC 是否在生成代码里」。
struct CmAsyncRange {
    uintptr_t start;
    uintptr_t end;
};

// 每个原始机器指令起点一条 {函数内偏移, 寄存器根掩码}；没有对应条目的 PC
// 退回整寄存器保守扫描。掩码位序与下面的 CmAsyncGprIndex 一致。
struct CmGcRootFunc {
    uintptr_t start;
    uintptr_t end;
    const uint32_t* points;
    uint64_t count;
};

// 每个根点的存活溢出槽。points 是 {u32 pcOffset, u32 offsetIndex,
// u32 offsetCount} 三元组，offsets 是 rbp 相对 int32_t 数组。指针型
// 函数只记录 AS1 指针 vreg；含 var/string/按值聚合的函数记录所有存活
// 溢出 vreg（普通标量与宽 vreg 的每个机器字），由运行时保守扫描。
struct CmGcStackRootFunc {
    uintptr_t start;
    uintptr_t end;
    const uint32_t* points;
    uint64_t count;
    const int32_t* offsets;
};

// 被中断时的整机寄存器快照。恢复并不依赖这里的 GPR 顺序做运算，
// 但 GC 会逐字扫描这些字，因此顺序在保存/恢复两端必须一致。
enum CmAsyncGprIndex {
    CM_ASYNC_GPR_RAX = 0,
    CM_ASYNC_GPR_RBX = 1,
    CM_ASYNC_GPR_RCX = 2,
    CM_ASYNC_GPR_RDX = 3,
    CM_ASYNC_GPR_RSI = 4,
    CM_ASYNC_GPR_RDI = 5,
    CM_ASYNC_GPR_RBP = 6,
    CM_ASYNC_GPR_R8 = 7,
    CM_ASYNC_GPR_R9 = 8,
    CM_ASYNC_GPR_R10 = 9,
    CM_ASYNC_GPR_R11 = 10,
    CM_ASYNC_GPR_R12 = 11,
    CM_ASYNC_GPR_R13 = 12,
    CM_ASYNC_GPR_R14 = 13,
    CM_ASYNC_GPR_R15 = 14,
    CM_ASYNC_GPR_COUNT = 15
};

#ifdef __cplusplus
#if defined(__aarch64__) && defined(__linux__) && !defined(__ANDROID__)
// AArch64 POSIX 直接保存完整 sigcontext/ucontext；落地区用 setcontext 恢复。
// 这让异步恢复不需要额外保留的寄存器，也保留 NZCV/FP/SIMD 状态。
struct alignas(16) CmAsyncContext {
    ucontext_t uc;
};
#elif defined(__aarch64__) && defined(__APPLE__) && TARGET_OS_OSX
// macOS 的 ucontext 用指针指向独立的 mcontext，需要同时保存两份。
using CmAsyncMcontext = std::remove_pointer<mcontext_t>::type;
struct alignas(16) CmAsyncContext {
    ucontext_t uc;
    CmAsyncMcontext mc;
};
#elif defined(_WIN32) && defined(__aarch64__)
// Windows ARM64：保存 CONTEXT 里的用户寄存器；落地区用 RtlRestoreContext 恢复。
struct alignas(16) CmAsyncContext {
    // 从 GetThreadContext 拿到的完整 CONTEXT 原样保留，供 RtlRestoreContext 恢复。
    // raw 的大小在 runtime_async_entry.cpp 里和 CONTEXT 做静态断言。
    alignas(16) unsigned char raw[2048];
    uint64_t x[31];
    uint64_t sp;
    uint64_t pc;
    uint32_t cpsr;
    uint32_t fpcr;
    uint32_t fpsr;
    uint32_t reserved;
    alignas(16) unsigned char v[32 * 16];
};
#else
struct alignas(16) CmAsyncContext {
    uint64_t gpr[CM_ASYNC_GPR_COUNT];
    uint64_t rsp;
    uint64_t rip;
    uint64_t rflags;
    uint32_t mxcsr;
    uint32_t reserved0;
    alignas(16) unsigned char xmm[256];
};
static_assert(sizeof(CmAsyncContext) == 416, "async context layout changed");
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif
#if defined(__aarch64__)
[[noreturn]] void cm_async_preempt_entry(CmAsyncContext*);
#else
void cm_async_preempt_entry(void);
#endif
#ifdef __cplusplus
}
#endif

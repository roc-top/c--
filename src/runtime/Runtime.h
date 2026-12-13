#pragma once
// C-- 语言运行时入口。实现按功能拆分在以下头文件中：
//   RuntimeSupport.h  基础支撑（TLS 规则、时间、执行门闩、自旋）
//   BlockPool.h       任务控制块分配池
//   Stack.h           可增长语言栈、栈帧与栈映射
//   StackSwitch.h     平台汇编栈切换
//   Heap.h            精确标记清扫垃圾回收
//   HostStack.h       宿主原生栈
//   Scheduler.h       G/M/P 协程调度器与任务组
// 保持单一聚合入口，语言 ABI 与测试代码继续 #include "Runtime.h"。
#include "RuntimeSupport.h"
#include "BlockPool.h"
#include "Stack.h"
#include "StackSwitch.h"
#include "Heap.h"
#include "HostStack.h"
#include "Scheduler.h"

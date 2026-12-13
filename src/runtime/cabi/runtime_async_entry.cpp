// 链接兼容空桩：异步信号抢占已移除，旧目标文件若仍引用此符号则安全返回。

#include "../AsyncPreempt.h"

extern "C" void cm_async_preempt_entry(void) {}

# x64 异步抢占实现约束（macOS / Linux）

状态：Intel Mac 与 Linux 的 x64 生成代码已接通异步抢占，协作安全点继续处理取消、GC 和其他需要进入运行时的情况。

## Go 对照

参考 runtime/preempt.go 的 isAsyncSafePoint、runtime/signal_unix.go 的
preemptM/doSigPreempt，以及 runtime/preempt_amd64.s 的 asyncPreempt。

https://go.dev/src/runtime/preempt.go
https://go.dev/src/runtime/signal_unix.go
https://go.dev/src/runtime/preempt_amd64.s

调度请求和信号在途状态独立。监控器设置请求，只在没有在途信号时发送。
处理器确认送达；若 PC 不安全，保留请求，后续监控周期重试。
迟到信号不能为新的时间片重新设置请求。发送失败必须撤销在途状态。

## 编译器和 GC 的适配

x64 后端把虚拟寄存器保存在栈槽中，发布的栈图覆盖引用。第一批认证区间涵盖分支，
以及只读私有栈槽、至多在最后一条指令写回一个私有栈槽的运算。若 PC 仍落在区间内，
最后一次写回尚未执行，跳板返回后可以从区间首部安全重做。硬件返回的 PC 位于指令边界。
原生调用、读写共享内存、序言、尾声和 GC 根变更不在认证表中。

生成程序在启动 worker 前交给运行时一份经链接器重定位的有序表。信号处理器只读取该表、
当前 M/G 的状态和内核上下文。它核对时间片代号、PC、栈指针对齐和栈余量后，仅修改恢复 PC。

## 注入和恢复

Darwin 通过 SA_SIGINFO 与备用信号栈取得内核上下文；Linux 的 glibc/musl 使用内嵌的
`ucontext_t.uc_mcontext.gregs`（`REG_RIP`/`REG_RSP`），其余判定与改写逻辑两端共用。
恢复 PC 指向该区间专用的跳板。
区间内尚有临时寄存器时，跳板返回后由原指令重新从栈槽建立它们。普通 ABI 调用保护被调用者
保存寄存器，栈切换还保存 MXCSR 和 x87 控制字。跳板进入现有 G 挂起路径，归还 GC 执行资格，
由 g0 将任务放回全局队列。跳板不增长语言栈。恢复可以迁移到另一个 M，现有挂起协议负责刷新 TLS。
取消仍由语言安全点传播。

## 验收

- 禁用测试程序的循环协作检查后，单 P 无调用计算循环仍能让短任务推进。
- 已认证与未认证 PC、无剩余栈、重复信号、迟到信号、信号发送失败。
- 整数、标志位、浮点/SIMD 和控制状态完整恢复。
- 抢占时引用存活、GC 请求、嵌套调用、扩栈、跨 M 恢复和取消清理。
- 1000/10000 语言协程，1/4 worker，READY 和释放阶段分别限时及重复验证。
- READY 超时单独修复并解释根因，不能靠开启异步抢占使测试偶然通过。

Windows 后续实现平台上下文适配；ARM 不在本轮范围。

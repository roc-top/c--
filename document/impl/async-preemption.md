# 异步抢占与异步 GC 交帧

状态：**x86-64 POSIX（macOS/Linux，包括 iOS 模拟器）、Windows x86-64、AArch64 Linux、AArch64 macOS 和 Windows ARM64 已实现并默认启用**。其中 x86-64 POSIX、Windows x86-64 与 AArch64 Linux 已在本机/QEMU 验证；AArch64 macOS 与 Windows ARM64 已通过原生编译和限定异步运行。macOS 完整异步套件和 Windows ARM64 的 `async_gc_deep` 仍受 GitHub ARM64 运行器容量与多 worker 偶发超时影响，详见验证与性能。AArch64 POSIX 保存完整 `ucontext_t`，Windows ARM64 保存 `CONTEXT`；所有 AArch64 落地区都在原 SP 下方构造恢复块，用 x8 作为跳转临时寄存器恢复全部 GPR（x8 除外）、SP、NZCV 和 FPSIMD。macOS AArch64 还保留 x28 作为 `LanguageFastContext` 指针，供信号处理器避开 Darwin TLV；Linux AArch64 用 initial-exec TLS，Windows ARM64 用监控线程传入的任务信息。Windows x86-64 用 SuspendThread/上下文注入。POSIX 用 SIGURG 信号，Windows 用 SuspendThread/GetThreadContext/SetThreadContext 改写目标线程上下文后进入同一落地区。当前实现用异步信号强制任务在生成代码中交帧，再配合增量标记完成 GC；它不是一次性的全进程停世界，也没有完整逐 PC 栈槽活跃图。逐 PC 寄存器根掩码已发射并用于安全点判定，逐帧静态精确帧图和逐 PC 溢出槽根表已经接入；含 var/string/按值聚合的函数按根点存活 vreg 记录 GPR，活着的宽 vreg 落在 GPR 的点才退回全 GPR，其余函数按 AS1 指针 vreg 裁剪并固定扫描被调用者保存 GPR，XMM 仍保守。独立 GC worker 已接入自动标记开始和终结的短 STW；开始边界用门闩暂停标记工作，停下任务扫描根后再放行。

## 结论

- 独立监控线程复用原有的 `sysmon_`。它按时间片、GC 代际和执行门闩请求给运行中的 M 投递 SIGURG，Windows 上则挂起目标线程并注入上下文。
- POSIX 信号处理器只校验 PC、任务、栈余量和请求位，并把完整的寄存器上下文保存到任务的 `CmAsyncContext`：x86-64 保存 GPR/XMM，AArch64 保存 `ucontext_t`；随后把执行重定向到语言栈上的共享落地区。Windows 上由监控线程挂起目标线程，读取 `CONTEXT`，用同样的条件筛掉内核/异常状态和不在生成代码内的线程，再改写入 PC/SP/参数寄存器指向落地区；Windows ARM64 保存 `CONTEXT` 的寄存器；落地区使用同一 x8 恢复块。
- 跳板调用 `Scheduler::asyncPreemptHook`：先查询当前 PC 是否命中 `cm$gc$rootfuncs` 根点；GPR 按根点掩码扫描，并固定加上被调用者保存 GPR（var/string/按值聚合函数按存活 vreg 记录，宽 vreg 落 GPR 的点仍为全 GPR）。随后沿 RBP 链用 `cm$gc$preciseframes` 扫描各语言帧的精确槽，并用 `cm$gc$stackroots` 补充逐 PC 存活溢出槽；没有根点表、帧图缺失或校验失败时回退整栈保守扫描，XMM 始终保守扫描。之后决定是否通过现有协作路径让出。x86-64 恢复时用栈上的 512 字节恢复块装回 GPR、RFLAGS、MXCSR 和 XMM；AArch64 使用 x8 恢复块恢复完整上下文。
- 有逐 PC 根表的函数只在根点（原始机器指令展开后的第一条 MC 指令）接受异步停靠；序言、尾声、寄存器分配插入的溢出访存和展开中间 PC 的信号会被忽略，等任务到下一个根点重投。没有根表的旧目标文件保留按函数区间停靠的兼容行为。运行时 C++、宿主栈和原生 FFI 代码不在生成函数区间内，仍不可异步打断。
- 生成代码删除了循环回边安全点、入口 `pollEpoch`/预算检查、分配点根扫描和栈根写 `cm_gc_stack_dirty`（仅对异步目标）。x86-64 异步目标把函数入口的栈余量/取消检查直接内联，慢路径跳到函数尾的 out-of-line stub 才调用 `cm_function_enter`/`cm_cancel_enter`；取消和显式 poll 模式的入口能力通过 `LanguageFastContext::entryLimit` 值哨兵保留。异步目标的分配缓存命中路径也直接留在语言栈上尝试，只有未命中/非法描述符才切 g0。
- 外层 GC 仍是并发、非移动的增量标记清扫；自动标记开始和终结在异步目标上都由独立 GC worker 发起有界短 STW，超时则回退协作扫描。显式回收不申请 STW。

## 监控线程与请求

`Scheduler::sysmon_` 每 1 ms 醒来一次；它除了原有的定时器、sleep 和 netpoll 收割，还做以下工作：

1. 若堆正在标记，遍历 `Machine::runningTask`；对 `frameScanEpoch` 不等于当前代际或 `rootsDirty` 仍置位的运行任务，置 `AsyncGcPublish` 请求。
2. 若存在可运行竞争，且当前任务连续运行超过 10 ms，置 `AsyncYield`；时间片由监控线程惰性武装，不依赖函数入口。
3. 若执行门闩有独占请求，给运行中的任务置 `AsyncYield`。
4. 对带请求的任务所在 M 调用 `pthread_kill(..., SIGURG)`；M 的 OS 线程句柄通过 `Machine::interruptThread` 发布，独占主线程也在 `runExclusive` 中注册。
5. 标记期调用 `heap->step(4096, false)` 推进标记工作栈，并在帧齐时调用 `tryFinishMark()`。没有这条推进，纯计算任务不分配时标记工作可能没人消费。

请求是任务上的原子位，不是信号载荷。信号迟到、重复或落在不再处于生成代码的 M 上时，处理器只做校验并忽略；下一次监控迭代会重新投递。`Machine::runningTask` 的发布/清除由末端锁 `interruptMutex_` 保护，任务切换与监控读取的代际窗口由该锁和任务状态机约束。

## 信号、上下文与恢复

### 生成的函数区间

编译器在 `MCObject` 中为每个生成函数发射一条 `cm$async$funcs` 表项（起始地址、长度），表按起始地址排序；运行时用二分查找判断 PC 是否位于生成代码中。`cm$async$func_count` 为空表时的弱默认值为 0。该表不包含 C++ 运行时函数、宿主代码或系统库。

信号处理器先在 `cm$async$funcs` 区间内找到当前函数；如果该函数有 `cm$gc$rootfuncs` 表，还要求 PC 正好命中一个根点，否则直接忽略这次信号。序言、尾声、寄存器分配插入的溢出访存和展开中间地址没有根点，不会成为停点；旧目标文件没有根表时保留区间兼容行为。命中后保存全部 GPR/XMM；交帧时按根点掩码扫描 GPR（var/string/按值聚合函数按存活 vreg 记录，宽 vreg 落 GPR 的点仍为全 GPR），并用 `cm$gc$preciseframes` 按帧扫描生成的指针/var 槽。只有根点表、帧图或帧校验缺失时才回退整栈保守扫描；XMM 仍全扫。x86 后端保证不使用 SysV 红区，恢复块可以占用原 RSP 以下的保留区。

### 信号处理器

Unix x86-64 worker 安装 `SIGURG` 的 `SA_SIGINFO|SA_ONSTACK|SA_RESTART` 处理器，每线程有 64 KiB 备用信号栈，线程启动后解除 SIGURG 屏蔽。处理器在信号上下文里完成以下检查，不调用分配器、锁或 C++ 异常：

- PC 在 `cm$async$funcs` 内；
- R15 指向当前任务的 `LanguageFastContext`，其中 `stackThread` 指向的 `StackThread` 属于同一任务，`onLanguage` 为真、不在宿主栈；
- 任务处于 `Running`，`Task::asyncRequests` 非空，M 的 `runningTask` 就是该任务；
- 中断 RSP 在任务栈内、8 字节对齐，且距栈保护区至少 `CM_ASYNC_SIGNAL_RESERVE`（8192 字节；记录在 `kGrowReserve`）。

通过后，处理器把 RAX/RBX/RCX/RDX/RSI/RDI/RBP/R8–R15、RSP、RIP、RFLAGS、MXCSR 和 16 个 XMM 的 256 字节复制到 `Task::asyncContext`，然后把信号返回上下文改成：

- RIP = `cm_async_preempt_entry`；
- RSP = `(原 RSP - 512 - 256) & ~15`；
- RDI = `&Task::asyncContext`。

### 跳板与恢复块

`runtime_async_entry.cpp` 中的裸汇编入口保存 RDI 到 RBX，调用 `cm_async_preempt_hook`，返回后把 RDI 恢复为上下文指针并跳到恢复例程。

- 256 字节间隔位于恢复块和调度桥的 C++ 栈帧之间；恢复块在 `[原 RSP - 512, 原 RSP)`，最后 8 字节是原 RIP。
- Hook 在需要让出时调用现有的 `Scheduler::parkHere(Action::Preempted)`。由于 `asyncStopped` 已置位，`parkHere` 跳过常规的当前帧交帧；GC 改用整栈 + 全寄存器快照，恢复走原有的 G/M/P 栈切换路径，因此任务仍可跨 M 恢复。
- 恢复例程把 `RSP` 设为恢复块底部，依次装回 XMM、MXCSR、RFLAGS 和全部 GPR，最后把 RSP 指向块末的 8 字节槽并执行 `ret`。`ret` 同时恢复原 RIP 和原 RSP。
- 恢复块占用原 RSP 以下的保留区，而不是在语言栈上构造 Go 的 `asyncPreempt` 帧。这样 GC 不需要为异步帧生成新的栈图，栈搬迁也只会发生在任务自己的运行时入口。

### 入口与可抢占边界

- 任务在运行时 C++（`onSystem` / g0）、C ABI 桥、宿主 FFI 或系统调用中时，PC 不在函数表内，信号处理器直接返回；等它回到生成代码后再投递。
- 语言栈搬迁发生在 `cm_function_enter`/`cm_stack_check` 运行时调用内部，信号不会在搬迁过程中打断它。
- 仍不可打断的长原生调用会推迟抢占和 GC 收尾；这与当前语言“原生取消是协作式”的边界一致。
- SIGURG 若已被嵌入宿主占用，`cm_rt_run_with_policy` 在生成代码带异步函数区间时会报错退出，而不是静默运行一个没有循环探针、却无法抢占的程序。

## GC 协议

### 交帧

在异步目标（`CM_ASYNC_PREEMPT` 为真且编译器目标支持）上：

- `cm_alloc` / `cm_alloc_array` 不再调用 `publishCurrentStatepoint`；
- `cm_function_enter` / `cm_cancel_enter` 的快速路径不再读取 `pollEpoch`、预算，也不做 GC 交帧；
- 生成器不再为根槽写入发 `cm_gc_stack_dirty`（`LoopSafepoints::asyncPreempt`）；
- 默认循环回边不再生成 `cm_poll_address`/`cm_safepoint`。`--safepoints=poll|always` 仍显式生成循环检查，作为对照和兼容模式。
- 分配缓存命中时，`cm_alloc` 直接在语言栈上尝试 `Heap::tryAllocateCachedFast`，只有未命中或描述符非法才切到 g0 走完整分配；分配路径的 `preemptPoint()` 也不再进入 `safepointQuiet()`。

任务的 GC 代际由 `frameScanEpoch` 与堆的 `publishedEpoch()` 决定。监控线程发现运行任务的代际落后时，投递 `AsyncGcPublish`。信号落地区在 hook 中：

1. 读取当前堆代际；
2. 有精确根点和精确帧图时，从保存的 RBP 沿帧链扫描各语言帧的 `cm$gc$preciseframes` 槽，并对所有函数补充 `cm$gc$stackroots` 的逐 PC 活跃溢出槽；否则从保存的 RSP 到栈顶逐 8 字节保守扫描整条活跃语言栈。GPR 按根点掩码并固定加上被调用者保存 GPR 扫描（var/string/按值聚合函数按存活 vreg 记录，宽 vreg 落 GPR 的点仍退化全 GPR），XMM 始终扫描 64 位字，再加上该任务的显式 `StackFrame` 链；
3. 把候选地址批量交给 `Heap::shadeStackBatch`，刷新线程写屏障；
4. 把任务 `rootsDirty` 清零并把 `frameScanEpoch` 设为扫描开始时的代际。

如果扫描期间又开启了一个新代际，任务记录的是旧代际，会被下一次监控迭代再次选中。GC 扫描停住的异步任务时，`scanStackFrames` 和 `rootsReadyForSweep` 使用同一个 `visitAsyncRoots`/`shadeAsyncTask` 路径；正常协作挂起的任务仍按 `cm$gc$frames` 扫描。

堆字段、数组元素和全局/静态引用写继续走 `cm_store_ref` 写屏障；新分配对象直接带当前标记色。自动标记开始和终结时 GC worker 会短暂停住语言任务并补扫尚未交帧的根；正确性仍依赖每个任务每代至少被完整扫描一次，以及堆写屏障保证并发修改期间的引用不会从追踪路径消失。当前已在自动标记开始/终结处加入有界短停世界和逐 PC 根图；它们直接复用这套任务快照，不需要改变信号/上下文协议。

### 显式回收

`gcCollect()` 仍走协作的 `Heap::collect`/`Scheduler::collect`：它不使用额外 STW，先推进当前根和已有工作；运行任务由监控线程异步交帧，停住任务由扫描器读取。超过一个时间片仍有任务未交帧时本次调用返回，标记状态留给后续监控推进。

## 函数入口与取消

函数入口保留栈检查，因为扩窗和搬迁必须在分配帧之前发现。异步目标的 x86-64 快路径只做：

```text
r15 == nullptr ? slow
limit = r15->entryLimit
rsp - limit < frameBytes ? slow
return
```

`LanguageFastContext::entryLimit` 直接存下限值而不是指针，正常为 `stack.lo + kStackGuard + kGrowReserve`；绑定时和扩窗/搬栈后刷新。取消请求 `requestCancel` 用原子存储把它置为 `UINTPTR_MAX`，栈余量比较自然落到慢路径，`finishEnter` 在这里检查取消并返回待处理哨兵。这样：

- 非取消路径没有 `pollEpoch`、`seenPollEpoch`、`enterBudget`、GC 或时间片检查；
- 取消仍能在下一次函数入口被观察到，取消屏蔽窗口保持原语义；
- 大帧序言仍在 `sub rsp` 之前调用 `cm_stack_check`，函数体入口改为 `cm_cancel_enter`，只保留取消哨兵检查。

当前**没有**异步取消注入和 `asyncUnwind` 冷落地。函数在纯计算循环中既没有调用也没有显式循环安全点时，取消仍要等到下一次入口、等待或显式安全点；这保持了语言文档中“忽略取消状态的无限循环不被强行展开”的语义。需要强制及时取消的语言扩展时，再按 per-PC 清理链发射冷落地，不能只靠本轮的异步停靠协议。

`kGrowReserve` 在异步目标是 8192 字节，给恢复块和调度桥留余量；不支持异步的平台仍是 2048 字节。`CM_ASYNC_SIGNAL_RESERVE` 与前者由静态断言约束，入口检查常量随目标选择。

## 平台与能力

| 目标 | 异步抢占 | 默认循环/GC 行为 |
| --- | --- | --- |
| macOS/Linux/iOS 模拟器 x86-64 | 是 | 无循环 poll、无栈根 dirty、无分配/入口 GC 交帧；由 SIGURG 监控交帧 |
| Windows x86-64 | 是（SuspendThread/上下文注入） | 无循环 poll、无栈根 dirty、无分配/入口 GC 交帧；由监控线程挂起目标线程并注入异步落地区 |
| AArch64 Linux | 是（POSIX 信号 + x8 恢复块） | 无循环 poll、无栈根 dirty、无分配/入口 GC 交帧；进入生成代码的任务固定在当前 M 上恢复 |
| AArch64 macOS | 是（POSIX 信号 + x8 恢复块） | 无循环 poll、无栈根 dirty、无分配/入口 GC 交帧；进入生成代码的任务固定在当前 M 上恢复 |
| Windows ARM64 | 是（SuspendThread + x8 恢复块） | 无循环 poll、无栈根 dirty、无分配/入口 GC 交帧；语言栈任务固定在当前 M 上恢复 |

`CM_ASYNC_PREEMPT` 由 `AsyncPreempt.h` 按目标平台定义；x86-64 POSIX、Windows x86-64、AArch64 Linux、AArch64 macOS 和 Windows ARM64 为 1。目标支持异步时，编译器把 `LoopSafepoints::asyncPreempt` 置真，`Driver` 关闭默认回边轮询，生成器关闭根槽 dirty 调用；非异步目标关闭异步抢占，并默认在每个循环回边发射 poll。`cm$async$funcs` 表仍会被所有目标发射，运行时只在 `CM_ASYNC_PREEMPT` 为真时读取它。

## 验证与性能

- 完整套件 `ctest --test-dir build-test --output-on-failure -j 4`：**462/462 通过**，包含 `async_preempt_loop`、`async_gc_loop` 各默认/单 M 两档、`async_gc_deep` 的默认/单 M/双 M 三档，以及宽图并行标记的 `gc_parallel_mark` 两档。`async_gc_deep` 在深层调用链的自旋任务祖先帧里同时保留 `var`、`string` 和类对象根，验证精确帧栈扫描沿 RBP 链跨帧取根。
- 与同源、关闭异步的旧构建（`CM_ASYNC_PREEMPT=0`，保留旧入口/分配/循环检查）在 `CMINUS_WORKERS=1` 下交替 A/B：最终 fib36 用户 CPU 中位数从 0.3123 s 降到 0.1929 s（约 -38.2%），objects500k 从 0.1011 s 降到 0.0416 s（约 -58.9%）。绝对时间随机器状态波动，详细分步结果见性能记录。输出保持 `48` 与 `sum 2250000`。
- x86-64 异步目标的函数入口快检查已内联到生成代码，慢路径才调用运行时；大帧的 `cm_stack_check`、`cm_alloc` 和堆字段 `cm_store_ref` 仍在。测试与性能记录见 [perf-2026-12-22-intrusion.md](../perf-2026-12-22-intrusion.md)。
- AArch64 Linux 交叉编译后由 `qemu-aarch64` 运行：`async_preempt_loop`、`async_gc_loop`、`async_gc_deep`、`atomic_var`（单 worker）和 `tasks` 通过；多 worker GC 用例在任务固定到当前 M 后稳定。Windows x86-64 全量 CTest 通过，包含同一组异步用例。AArch64 macOS 与 Windows ARM64 已通过编译器/运行时编译检查，原生运行由 GitHub Actions ARM64 six-end 验证。
- GitHub Actions `Six-end extreme smoke`/`ARM64 extreme smoke` 的 `test_filter=async_` 原生运行：Linux ARM64 和 Linux x64 的 8 个异步用例全部通过；Windows ARM64 曾经 8/8 通过，复跑时 `async_gc_deep` 默认档偶发 300 秒超时（单 M 档通过）。AArch64 macOS 在 x28 上下文寄存器修复后 `async_gc_loop` 通过；`async_gc_deep` 两档单独运行时 2/2 通过，与整组 async 用例并行时默认档有超时。Linux ARM64 作业随后在独立 `runtime-test` 段错误（禁用 AArch64 异步的对照同样复现）；Windows x64 的 `async_gc_deep` 超时在本次改动前已存在，macOS x64 的 stress 段因 CI 宿主持有 SIGURG 失败。完整 six-end 还有既有的 AArch64 `await_group`/运行测试问题。

## 已知限制

- 没有完整逐 PC 栈槽活跃图；`cm$gc$preciseframes` 仍是静态槽类型图，会扫描已被释放或暂时死亡的指针槽。所有函数的 RA 溢出槽都已改为按 `cm$gc$stackroots` 的根点扫描（调用者用严格早于 return PC 的最后一个根点）；含 var/string/按值聚合的函数会记录所有存活溢出 vreg（含普通标量和宽槽），运行时保守扫描这些槽。这些函数已按逐点存活区间记录寄存器根；活着的宽 vreg 落在 GPR 的点仍退化全 GPR，生成器显式根槽仍是静态帧类型位图。XMM 仍全量保守扫描，并跳过 C++ 帧的栈槽。没有根表的旧目标文件仍回退全部 GPR 和整栈。
- 自动标记开始和终结都已由独立 GC worker 用有界 `stopTheWorld` 接入；开始边界会门闩住标记工作，终结边界在根扫描后 `finishMark`。超时会回退到协作 `rootsReadyForSweep`。原生 C++/长 FFI 调用可能让停世界等待超时。
- `async_gc_deep` 的多 worker 档在 Windows/macOS 上仍偶发超时，Linux 未复现；Windows x64 在本次改动前已有同样的 CI 超时记录。需要后续定位平台相关的多 worker 任务/GC 唤醒问题。
- 没有异步取消冷落地；取消仍在函数入口、等待和显式安全点/循环 poll 观察。完整 six-end 仍受既有的 AArch64 `await_group`/运行测试问题影响；`--safepoints=off` 时取消又回到入口/等待点观察。
- Windows ARM64 没有 SIGURG，使用外部线程挂起/上下文注入；AArch64 落地区使用 x8 恢复块，且 AArch64 在进入生成代码时固定在当前 M 上恢复；纯 C++ 的语言回调仍可迁移。若目标在异常处理或内核态会跳过本次注入并重试。POSIX 上 SIGURG 被宿主持有时，异步目标只报错，没有运行时自动降级到轮询构建。
- 任务入口快路径不再调用 `cm_function_enter`：栈/取消检查内联，只有慢路径（扩栈、取消或大帧 `cm_stack_check` 之后）才落到函数尾 stub 中的运行时调用。
- 类引用根写按标记色跳过置脏的尝试曾因编译器优化 Pass 未同步处理而回退；当前生成器不再在异步目标发射根脏调用，不再依赖该优化。

实现位置：`src/runtime/AsyncPreempt.h`、`src/runtime/Stack.h`、`src/runtime/Scheduler.h`、`src/runtime/cabi/runtime_cabi.cpp`、`src/runtime/cabi/runtime_async_entry.cpp`、`src/backend/MC/MCObject.cpp`、`src/backend/Driver.cpp`、`src/irgen/Generator.cpp/.h`。测试：`test/e2e/async_preempt_loop.c--`、`test/e2e/async_gc_loop.c--`。

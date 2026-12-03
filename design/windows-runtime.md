# Windows 运行时调整设计（x64 / MinGW UCRT）

本文是 [async-preemption-amd64.md](async-preemption-amd64.md) 的 Windows 对应篇：Unix 侧的核心机制（认证区间表 + 落地跳板 + 代际协议）保留不动，只替换传输层与 I/O 后端。ARM64、WOW64 不在本轮范围。

## 1. 现状与目标

Windows 上缺三块：

1. **异步抢占没有传输层**。`monitorLoop`（Runtime.h:4523）在 `_WIN32` 下只写 `requestedGeneration`，不发任何通知，长循环任务只能等协作安全点。Unix 用的 `pthread_kill(SIGURG)` 在 Windows 不存在等价物。
2. **网络轮询是 WSAPoll 拼凑**。EventPoller 的 Windows 分支用 WSAPoll + 自连 TCP 对唤醒；`waitNet` 因为 park-then-systemCall 的 AV 问题退化成 `poll(0) + Sleep(1ms)` 忙轮询（cabi/runtime_cabi.cpp:3807）。
3. **计时精度债**。默认系统时钟粒度 15.6ms，`sleep_for(2ms)` 实际按 15.6ms 走。

目标：Windows 达到与 Linux/macOS 相同的语义——运行超过时间片（默认 2ms 量级）的语言循环可被异步打断，I/O 等待不再忙轮询。

### 已核实的事实（决定方案边界）

- COFF 写者已支持 `RelocKind::Abs64 → IMAGE_REL_AMD64_ADDR64`（[src/backend/obj/Coff.cpp:140](../src/backend/obj/Coff.cpp#L140)），`cm_async_sites` 表在 Windows 目标上**不需要新的重定位支持**，只差 CodeGen 平台门控（[CodeGen.cpp:522](../src/backend/x64/CodeGen.cpp#L522) `asyncPreemptTarget` 目前只放行 MacOS/Linux）。
- 落地跳板是按目标 ABI 发射的（[CodeGen.cpp:82-86](../src/backend/x64/CodeGen.cpp#L82)：`landing: call cm_async_preempt; jmp 区间头`），Win64 影子空间由 `callC` 按 ABI 处理，代码本身跨平台。
- 表格式：`CmAsyncPreemptSite { begin, end, landing }`，有序、不相交、半开区间，零项结尾，链接/装载重定位后只读（[src/runtime/AsyncPreempt.h](../src/runtime/AsyncPreempt.h)）。
- `G0Thread::native_handle()` 返回 `pthread_t`（[Runtime.h:73](../src/runtime/Runtime.h#L73)），MinGW winpthreads 的 pthread_t **不是** Win32 HANDLE，传输层不能用它取线程。
- weak 表桩已存在（cabi/runtime_main.cpp:9 `cm_async_sites` weak），但 PE/COFF 的 weak 覆盖语义需在里程碑 1 里实测确认（见风险 R4）。

## 2. 阶段一：异步抢占传输层（SuspendThread 协议）

### 2.1 与 Go 的路线对比（为什么可行）

Go 在 Windows 用 `SuspendThread + GetThreadContext + SetThreadContext` 实现 `preemptM`，并解决了三个关键问题：

- **内核态窗口误抢占**：用 `CONTEXT_EXCEPTION_REQUEST` 拿回内核状态位，若 `CONTEXT_EXCEPTION_REPORTING` 未置位或 `CONTEXT_EXCEPTION_ACTIVE|CONTEXT_SERVICE_ACTIVE` 已置位则放弃（go#79249）。
- **冻结窗口锁纪律**：目标被挂起期间，抢占方不得获取目标可能持有的锁；Go 用 `suspendLock` + 锁序注解，且保持 gp 为 `_Gscanrunning` 防 ExitProcess 竞态。
- **恢复点注入**：Go 用 `pushCall` 在目标栈上压入 resumePC，让 `asyncPreempt` 可精确续跑。

我们的机制不同，可以砍掉第三块：**认证区间的语义是"此处重启区间头"，不是"恢复中断点"**。落地跳板 `call cm_async_preempt; jmp 区间头` 不需要中断点 PC——区间编译期已证明栈上无活数据、指令边界可重入。因此 SetThreadContext 只需改写 `Rip = landing`，`Rsp` 保持不动：

- SP 合法性由认证点保证（16 字节对齐、区间内），落地用 `call` 进入 C 函数即可（Win64 影子空间由发射器处理）。
- 不需要 `pushCall`/RestartAtEntry 那套 PC 回退逻辑，也没有 asyncPreempt 栈帧的保守扫描问题。
- FP 状态不丢：`SetThreadContext(CONTEXT_CONTROL)` 不动 MXCSR/x87；Win64 ABI 下控制位由被调方（cm_async_preempt 及其调用链）保序，栈切换侧已有 XMM6–15 保存（Runtime.h:2305）。

### 2.2 状态发布（Machine 新增字段）

信号处理器在 Unix 上可以直接读目标线程的 TLS；Windows 不行。原方案是发布栈上下界的原子快照，实现时改为**挂起后直接读目标 TEB**（更精确、零切换开销，且无需与切栈代码同步发布）：

```cpp
std::atomic<void*>    osThreadHandle{nullptr}; // DuplicateHandle 得到的真 HANDLE
std::atomic<uint32_t> osThreadId{0};           // 仅日志/排障
std::atomic<bool>     preemptInFlight{false};  // 防御性去重（monitor 单线程不会重入）
```

栈边界校验在冻结窗口内进行：`NtQueryInformationThread(ThreadBasicInformation)` 取目标 `TebBaseAddress`，再按公开 NT_TIB 布局读 `StackBase(+0x8)` / `StackLimit(+0x10)`。运行时每次切到语言栈都会同步维护这两个字段（`CM_WIN_TEB_APPLY_LANG_FROM_STACK`，Runtime.h:1882），所以冻结窗口内的取值即语言栈的真实边界。由于语言栈与系统栈/宿主栈区域互不重叠，即便读到的是陈旧视图（目标恰在阅读后切栈，但这在冻结窗口内不可能发生），最坏也只是**误拒**，绝不误抢；误拒下一个 tick 重试即可。

线程句柄获取（MinGW 下 pthread_t 不可用）：

```cpp
// 工作线程启动入口 run() 首部（与 tid 发布同点）
HANDLE real = nullptr;
DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(),
                &real, THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT |
                THREAD_QUERY_INFORMATION, FALSE, 0);
machine.osThreadHandle.store(real, release);
machine.osThreadId.store(GetCurrentThreadId(), release);
```

monitor 侧无需 OpenThread；句柄在 `stop()` 中 join monitor 与全部工作线程之后统一 `CloseHandle`——监视线程停止前句柄不会失效，停止后不再有 SuspendThread，避免句柄回收复用竞态。monitor 是独立 `std::thread`，永远不会成为 SuspendThread 的目标。

### 2.3 抢占流程（monitor 每 tick，逐 Machine）

前置门控与 Unix 相同：`inLanguage`、`sliceDeadlineNs` 已到期、`requestedGeneration ← sliceGeneration` 已发布。之后：

```
h = osThreadHandle.load(acquire); 若空 → 跳过（线程未就绪）

1. prev = SuspendThread(h)
   prev == -1 → 放弃本 tick（保留请求，下 tick 重试）
   prev > 0  → 线程已被第三方（调试器）挂起；照常验证，ResumeThread 一次即恢复原状

2. CONTEXT ctx{}; ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_EXCEPTION_REQUEST;
   GetThreadContext(h, &ctx) == 0 → ResumeThread(h)；放弃本 tick

3. 内核态窗口检查（go#79249）：
   (ctx.ContextFlags & CONTEXT_EXCEPTION_REPORTING) == 0
   或 (ctx.ContextFlags & (CONTEXT_EXCEPTION_ACTIVE | CONTEXT_SERVICE_ACTIVE)) != 0
   → ResumeThread(h)；放弃本 tick

4. 快照一致性：
   requestedGeneration.load(acquire) == sliceGeneration.load(acquire) 仍成立，
   inLanguage 仍为真 → 否则 ResumeThread(h)；放弃

5. 栈验证（TEB 直读，不加锁；目标已冻结，值稳定）：
   NtQueryInformationThread(ThreadBasicInformation) → TebBaseAddress
   base = *(teb+0x8); limit = *(teb+0x10)
   limit != 0 && base > limit && ctx.Rsp - limit >= kStackGuard + 4KB &&
   ctx.Rsp < base && (ctx.Rsp & 15) == 0
   否则 ResumeThread(h)；放弃

6. 区间表二分：Rip ∈ [begin, end) → 得 landing；
   查无 → ResumeThread(h)；放弃

7. SetThreadContext(h, {CONTEXT_CONTROL, Rip = landing}) == 0
   → ResumeThread(h)；放弃
   成功 → recorded（此时注入完成，落地必被执行）

8. ResumeThread(h)
```

以上第 4-7 步被实现为纯函数 `classifyWindowsPreempt(WinPreemptView)`（Runtime.h:2459），单测直接构造视图逐条验证拒绝路径。

失败一律**保留 requestedGeneration**，monitor 下个 tick 自然重试，与 Unix 处理器"失败留请求"的语义一致；协作安全点始终是兜底。成功注入后无需显式清请求：落地进入 `cm_async_preempt → suspendQuiet(Preempted)`，线程离开语言态，下一个任务分片重新推进 `sliceGeneration` 时请求自动失效。注入后到落地执行之间即便 monitor 再 tick，`Rip` 已落在跳板代码上（表外）→ 第 6 步误拒，安全。

`preemptInFlight` 在进入第 1 步前 exchange 检查、第 8 步后清除——monitor 单线程本身不会重入，这层用于防御将来多 monitor/外部触发。

### 2.4 冻结窗口的锁纪律与死锁分析

冻结窗口 = SuspendThread 与 ResumeThread 之间。窗口内只允许：内核调用（Get/SetThreadContext）+ 原子读，**不得**获取任何可能被目标持有的锁。当前 monitor 持有 `mutex_`（Runtime.h:4528）——继续允许：

- 被挂起的目标不可能再申请 `mutex_`；monitor 在窗口内不等待任何目标行为，窗口必然有界结束。
- 与 Go 的差别：Go 的 suspendG 会等目标"到达安全状态"，需要锁序注解；我们是纯机械改 PC，无等待，不引入锁序图。

需要注意的残留风险：目标可能恰在页面错误/内核服务中（第 3 步拦截）、或在持有堆锁/loader 锁时被挂起（无碍，窗口内无人依赖它推进）。落地执行在 ResumeThread 之后，由目标自己跑。

### 2.5 编译器与链接侧改动

1. `asyncPreemptTarget`（CodeGen.cpp:522）加 `|| target.os == obj::Os::Windows`。表发射、Abs64 重定位、跳板代码零改动。
2. `Runtime.h` monitorLoop 的 `#if !defined(_WIN32)` 分支补 Windows 版（2.3 流程）。
3. weak 表桩（runtime_main.cpp:9）扩到 `_WIN32`，由 `CM_WIN_NO_ASYNC_PREEMPT` 编译开关整体关闭。MinGW COFF 的 weak 覆盖已实测通过（2026-12-03：强定义对象 + weak 桩链接后，`main` 的引用解析到强符号）。
4. 链接依赖：`cabi.cmake`（WIN32）与 `Driver.cpp` 的 Windows 链接行都要加 `winmm`（timeBeginPeriod）与 `ntdll`（NtQueryInformationThread）。
5. 测试侧：`preempt_signal_test.cpp` 的 `_WIN32` 分支用 `verifyRejectedViews` 直接构造 `WinPreemptView` 覆盖拒绝路径（过期代际、代际未开始、区间末尾、余量不足、SP 不对齐、SP==栈顶、退化边界、离开语言态、接受路径），真实传输由 `verifyAsyncPreemption` 端到端覆盖（monitor 通过 SuspendThread 抢占自旋循环）。Win64 的 stackSwap 不保存 MXCSR，舍入模式断言仅 POSIX 保留。

### 2.6 Windows 特有风险清单

| # | 风险 | 处置 |
|---|------|------|
| R1 | GetThreadContext 在目标处于特定内核转换时卡住（历史问题，多与 loader 锁相关） | 第 3 步内核位拦截；实测长跑；最坏退化为协作抢占，不崩溃 |
| R2 | 安全软件/EDR 拦截 Suspend/SetContext | 返回错误按失败处理，保留请求重试 |
| R3 | 调试器已挂起线程（prev>0） | 照常验证后 Resume 一次，恢复原挂起计数 |
| R4 | COFF weak 数据覆盖语义 | **已实测通过**（强定义覆盖 weak 桩，main 引用解析到强符号） |
| R5 | 目标在 C++ 异常分发中（语言代码 chkstk/RtlRaiseException） | CONTEXT_EXCEPTION_ACTIVE 拦截；异常分发本身在语言栈上也会短暂离开认证区间（PC 在 Rtl* 中，表外误拒），双保险 |
| R6 | ExitProcess/线程自退竞态 | 工作线程不做自发 ExitProcess；停机路径先 join monitor 再收线程 |
| R7 | 落地执行前目标又被外部工具改上下文 | 窗口由我们独占（我们持有挂起计数）；Resume 后第三方再挂起也只是暂停落地执行，语义不变 |

### 2.7 阶段一验收

- Win11（MinGW UCRT x64）跑通：`runtime_async_preemption`、`runtime_async_preemption_generated`（`CMINUS_TEST_ASYNC_ONLY=1`，worker 1 与 4）、全量 ctest。
- 纯异步二进制（关协作兜底）在 Windows 上长循环可被 2ms 级打断，落地后循环从头重入并正确推进。
- macOS/Linux 全量 suites（580/552）不回归。
- 新用例：注入竞态压测（多 worker + 短时间片 + 大量抢占，零崩溃/零漏执行）、调试器模拟已挂起线程。

## 3. 阶段二：IOCP 网络轮询

### 3.1 现状债

- EventPoller Windows 分支：WSAPoll 快照轮询 + 自连 TCP 对唤醒（EventPoller.h:310-361），每次 poll 重建 entries，吞吐与延迟都被系统调用放大。
- `waitNet`（cabi/runtime_cabi.cpp:3807-3829）：`poll(0) + Sleep(1ms)` 忙轮询——每个网络等待任务每秒 1000 次空转。
- 根源：park-then-systemCall 的 AV 问题让 waitNet 放弃了 park 路径。

### 3.2 目标架构（IOCP 完成模型）

替换 EventPoller 的 Windows 内部实现，对外 API（add/remove/poll/breakWait）不变，`PollDesc` 的 rg/wg 代际机制、`suspendNetPoll`、harvest 调度链路全部复用。

```cpp
struct WaitOp {                 // 每方向一个探针
    OVERLAPPED ov;              // 必须首个字段
    PollDesc*  pd;
    short      dir;             // POLLIN / POLLOUT
    uint64_t   gen;             // 对应 rGen/wGen，过期完成直接丢弃
    WSAOVERLAPPED 兼容（overlapped I/O 走 GetQueuedCompletionStatusEx 的 lpOverlapped）
};
```

- **进程级 IOCP**：EventPoller 构造时 `CreateIoCompletionPort(INVALID_HANDLE_VALUE, ...)`。
- **关联**：`add(fd, ...)` 时 `CreateIoCompletionPort((HANDLE)fd, iocp, (ULONG_PTR)pd, 0)`。
- **就绪探针**（完成模型 vs 就绪模型的桥）：POLLIN 臂 → 零字节 `WSARecv(WSABUF{0,nullptr})`；POLLOUT 臂 → 零字节 `WSASend`。完成即"就绪"；错误完成按映射表转 revents。
- **收割**：`GetQueuedCompletionStatusEx(handle, 64, timeoutMs)` 批量取；每项解码 WaitOp*，gen 过期（重新 arm 前的旧探针）丢弃并释放；有效则按现有 harvest 路径交付 token。
- **重新武装**：任务消费就绪后再次 park 时 `suspendNetPoll` 会推进 rGen/wGen；poller 在 poll 循环里对比 pd 最近武装代际与已投递探针代际，不一致即投新探针。
- **关闭排空**：close 先 `CancelIoEx` 两方向，`ERROR_OPERATION_ABORTED` 完成不做就绪处理；PollDesc 沿用现有 `pollRetire_/pollQuarantine_` 隔离（Runtime.h:3124-3128、4476-4501），追加"最后一条完成到达才释放 fd/PollDesc"的引用计数。**这是整个阶段正确性的核心**：在完成排空前释放内存 = use-after-free。
- **唤醒**：`PostQueuedCompletionStatus(iocp, 0, kWakeKey, nullptr)`；`breakWait` 与现有语义一致。
- **超时/deadline**：`netpollDeadlineNs_` 换算成 GQCSEx 毫秒超时（向上取整）。高精度（`CreateWaitableTimerEx(HIGH_RESOLUTION)` + `NtCreateWaitCompletionPacket` 关联）列为后续增强；v1 毫秒超时配合阶段三的 `timeBeginPeriod(1)` 已优于现状。
- **waitNet 重写**：Windows 分支改为与 POSIX 结构一致——快路径（立即就绪/非阻塞成功），否则 `suspendNetPoll` park，由 netpoll 等待线程以 deadline 驱动 `poller_->poll`。删除 `Sleep(1ms)` 循环；Win64 AV 遗留问题按新结构重新实测（风险 R8）。

### 3.3 错误与状态映射

| 完成状态 | 映射 |
|---|---|
| success（含 0 字节） | arm 的方向置就绪 |
| WSAECONNRESET / WSAECONNABORTED / WSAENETRESET | POLLERR（revents 侧；events 掩码不放 POLLERR） |
| WSAESHUTDOWN / WSAEDISCON | POLLHUP |
| ERROR_OPERATION_ABORTED | 无就绪；仅计数排空 |
| 其他错误 | POLLERR，pd 进入 failed 路径（`pollFailed` 语义沿用） |

连接中 socket：非阻塞 connect 的 POLLOUT 臂由零字节 WSASend 探针覆盖（connect 完成前 send 完成会挂起，正是所需；完成结果反映 connect 成败）。

### 3.4 迁移路径（实施时修订）

实现阶段发现两个必须先解决的问题，顺序因此调整为"先 park、后 IOCP"：

1. **就绪探针的盲区**（IOCP 前必须先在 VM 实测确认）：
   - 监听套接字不存在零字节探针：零字节 WSARecv 在未连接套接字上立即以 WSAENOTCONN 失败，无法表达 accept 就绪。方案：监听 fd 走 `WSAEventSelect(FD_ACCEPT)` + `RegisterWaitForSingleObject(WT_EXECUTEONLYONCE)` 一次性回调 → `PostQueuedCompletionStatus`（带独立 key + regId 路由，过期回调丢弃）。
   - UDP 的零字节 WSARecv 可能消费数据报（需要 MSG_PEEK 零字节变体，语义未在 Winsock 实测）。
   - 零字节 WSASend 的完成时机（缓冲区满时是否仍立即完成）决定 POLLOUT 探针是否会空转。
   - 探针完成即重臂在"有数据未排空"期间会连续立即完成，产生瞬时空转批次；需要"投递后延迟重臂/按需重臂"策略。
2. **park 路径的 AV 遗留**：`waitNet` 转 park 是 IOCP 收益的前提（Windows 上轮询器只服务 `Action::Poll` 挂起者；没有 park 路径，IOCP 换了后端也没有使用者）。所以先验证 park 本身。

修订后的顺序：

1. **M3a（本次已落地，默认关闭）**：`CMINUS_WIN_POLLER=park` 环境变量切换到与 POSIX 相同的 `waitPollQuiet` 挂起路径（`waitParked`，runtime_cabi.cpp），沿用现有 WSAPoll EventPoller。默认仍是 legacy 的 `poll(0)+Sleep(1ms)`，在 VM 上 A/B 实测 AV 是否复现（风险 R8）。
2. **M3b（待 VM 验证后）**：M3a 稳定则实现 IOCP 后端（探针 + 监听回调 + regId 路由 + CancelIoEx 排空），`CMINUS_WIN_POLLER=iocp` 再 A/B，最后翻转默认值并删除旧实现与自连唤醒对（makeWakePair）。
3. 压测稳定后再删除 legacy。

### 3.5 阶段二验收

- Win11 全量 ctest；e2e 网络用例（echo 长连接、并发连接风暴、半关闭、RST 注入）零崩溃。
- 连接/关闭竞态专项：accept-close、connect-close、读等待中 close，各循环万次，ASan 风格构建（若可用）/隔离计数器零泄漏。
- 指标：无 `Sleep(1ms)`；唤醒延迟 ≤ 毫秒级（timeBeginPeriod(1) 后）；空闲进程 CPU ≈ 0。

## 4. 阶段三：小项清债

1. **计时精度**：运行时启动 `timeBeginPeriod(1)`、停机 `timeEndPeriod(1)`（winmm）；覆盖 monitor 的 2ms 采样与 GQCSEx 1ms 超时。monitor 周期改为环境变量 `CM_PREEMPT_INTERVAL_US`（默认 2000）。
2. **TEB DeallocationStack 0x1478**：启动时校验（读出值与 `VirtualQuery` 的 AllocationBase 关系），不匹配则 fail-fast 报明确错误，不再盲写未文档化偏移。Win10/11 x64 为已知支持集。
3. **boundMachine 钉扎复核**：已复核，**保留**。迁移路径（宿主持久化切换、TEB 恢复、XMM 保存）在 POSIX 上验证过，但 Win64 的 MXCSR 不随任务保存、宿主栈/TEB 的跨 M 恢复未在 VM 实测；`execute()` 处的注释已更新，等 M2 长跑通过后再评估放开。
4. **kHostStack 512KB / prepareSystemStack 64KB 预提交**：实测后按需收敛，暂不动。

## 5. 里程碑

| 里程碑 | 内容 | 出口标准 |
|---|---|---|
| M1 传输层 | CodeGen 门控、Machine 状态发布、monitor Windows 流程、weak 覆盖验证、CONTEXT 版单测 | 阶段一验收全绿；纯异步 e2e 通过 |
| M2 注入压测 | 抢占竞态压测、调试器挂起、异常中抢占用例 | 长跑零失败；R1/R5 实测记录 |
| M3a park 路径 | `CMINUS_WIN_POLLER=park` 开关 + waitNet 重构 | VM 上 A/B 实测 R8 |
| M3b IOCP | EventPoller IOCP 实现、探针/监听回调、关闭排空 | 阶段二验收全绿 |
| M4 清债 | timeBeginPeriod、TEB 校验、钉扎复核 | 阶段三验收；全平台回归 |

每一步独立可回退：M1/M2 只动抢占传输，M3 只动 I/O 后端，互不阻塞。

### 5.1 实施进度（2026-12-03）

已落地并通过本机验证（macOS 552/552；MinGW 交叉编译通过；COFF 端到端链接通过）：

- **M1 全部**：CodeGen Windows 门控、Machine 三字段、run() 句柄发布、`winPreemptMachine`（8 步协议）、stop() 句柄关闭、runtime_main weak 桩扩到 Windows、cabi.cmake / Driver.cpp 链接依赖（winmm、ntdll）。
- **M4 全部**：`timeBeginPeriod(1)/timeEndPeriod(1)`（带防重入标志）、TEB DeallocationStack 启动校验（不符 fail-fast 报错）、monitor 周期环境变量 `CM_PREEMPT_INTERVAL_US`（默认 2000us，夹取 [200, 100000]）。
- **M3a**：`CMINUS_WIN_POLLER=park` 开关与 `waitParked` 重构（默认 legacy 不变）。
- 验证证据：COFF 对象含 `cm_async_sites`（强符号，Abs64 重定位解析到 .text 内的 begin/end/landing）；与 MinGW 构建的运行时静态库链接出的 PE 中 `main` 引用强表、导入 `SuspendThread/GetThreadContext/SetThreadContext/DuplicateHandle/NtQueryInformationThread/timeBeginPeriod` 齐全。
- 单测更新：`verifyRejectedViews`（9 条拒绝/接受路径）、`verifyAsyncPreemption` 在 Windows 端到端跑 SuspendThread 传输；POSIX 断言保留。

待办（需要 Win11 虚拟机，本地无法执行）：

1. 全量 ctest + `runtime_async_preemption` / `runtime_async_preemption_generated`（`CMINUS_TEST_ASYNC_ONLY=1`，1/4 worker）。
2. `CMINUS_WIN_POLLER=park` 下跑网络 e2e（echo、并发连接、半关闭、RST），确认 R8 是否复现。
3. M2 压测长跑（含调试器挂起线程场景）。
4. 以上通过后进入 M3b（IOCP 后端）。

### 5.2 虚拟机实测记录（2026-12-03，Win11 x64 VM，MSYS2 UCRT64 g++ 16.2.0）

M1/M4 验收达成：

- 全量 ctest **540/540 通过**（ctest -j2），含 `runtime_preempt_signal`、`runtime_async_preemption`、`runtime_async_preemption_generated`（`CMINUS_TEST_ASYNC_ONLY=1`）、全部 `e2e_net_*`、`extreme_lang`、`runtime_cabi`：SuspendThread 异步抢占在真实 Windows 上工作。
- 测试侧修复：测试目标补链 winmm/ntdll；`cabi_test.cpp` 的 IO 用例改按 pid 隔离文件名（ctest -j2 并发共享固定文件名）；`extreme/run.py` 按 UTF-8 读 expect（中文 Windows 默认 cp936）；POSIX-only 用例（build 子命令、syslink）在 Windows 上不注册。
- 性能基线（`test/stress/run_baseline.py`，44/44 runs）与同场旧运行时（8ef7108）A/B：微基准全线更快（交接 -18%，GC 一轮 -72%，让出 -53%）；spawn/join 吞吐 p4 比旧运行时低 ~26%，归因实测为 monitor 2ms 轮询（`CM_PREEMPT_INTERVAL_US=100000` 后 p4 从 ~395k 回到 ~497k/s，高于旧运行时 461k/s）。后续可做自适应 monitor 唤醒优化。
- M3a park 路径实测**定位并修复一处真实缺陷**：`CMINUS_WIN_POLLER=park` 下 `e2e_net_cancel`/`e2e_net_udp` 通过，`e2e_net_tcp`/`e2e_net_tcp_1proc` 超时。最小复现（listen/accept + connect + echo）显示客户端非阻塞 connect 的 POLLOUT 与监听套接字的 accept 事件均不被唤醒，CPU 静止为休眠死锁。共享内存里程碑（`CMINUS_NET_MILE`）抓到现场轨迹：收割线程以 `WSAPoll(entry 快照, -1)` 阻塞后，新套接字经 `attachNetPoll` 加入登记表时**不打断正在进行的 WSAPoll**——该调用用的是入参快照，阻塞期间新增的 fd 不在集合里；此后所有 M 落入 `note.wait`，新 fd 的事件永远无人观察。POSIX epoll 的 `epoll_ctl ADD` 直接进内核兴趣集，无此问题。修复：`EventPoller::add` 新增条目后调用 `breakWait()` 打断当前等待，使收割循环重建集合（更新已有条目不打断）。默认 legacy `poll(0)+Sleep(1ms)` 路径不受影响。

## 6. 总验收

- Windows：全量 ctest（含 runtime/error_flow/e2e/objfmt 各标签）通过；`CMINUS_TEST_ASYNC_ONLY=1` 的生成二进制在 1/4 worker 下通过；网络压测与关闭竞态专项通过。
- macOS/Linux：现有 580/552 套件不回归。
- 文档：本文件与 async-preemption-amd64.md 交叉引用，Windows 不再是"协作抢占兜底"的唯一形态。

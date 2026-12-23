# Windows 运行时实现

Windows（x64 与 ARM64）使用与 POSIX 相同的协作式 M:N 调度、可增长语言栈和 GC。本文只记录 Windows 特有的实现约束。通用规则见 [scheduler-mn.md](scheduler-mn.md)、[growable-stack.md](growable-stack.md) 和 [gc.md](gc.md)。

## 异步抢占

Windows x86-64 和 Windows ARM64 上 `CM_ASYNC_PREEMPT` 为 1。运行时没有 POSIX 信号，监控线程使用 `OpenThread` + `SuspendThread` 挂起目标工作线程，再用 `GetThreadContext` 读取上下文，检查：

- 目标是否在 Windows 内核、异常处理或服务状态（`CONTEXT_EXCEPTION_ACTIVE`/`CONTEXT_SERVICE_ACTIVE`）；是则本次跳过；
- PC 是否在生成代码的异步区间内，栈指针是否仍在目标语言栈且有足够落地区余量；
- x86-64 上 R15 是否仍指向目标的 `LanguageFastContext`；ARM64 上用 `fastContext.stackThread` 和任务/M 信息验证。任务状态、请求位和所属 M 是否匹配。

全部通过后，监控线程把寄存器保存到目标的 `CmAsyncContext`，把线程 RIP 改写为 `cm_async_preempt_entry`、RSP 指向落地区，并安排恢复后继续执行。多次挂起用互斥锁串行化，避免两个线程互相挂起；目标线程被挂起期间不获取调度器的运行锁。任务恢复和 GC 交帧仍走与 POSIX 相同的落地区。

Windows ARM64 使用同一 SuspendThread 路径，但读取/恢复 `CONTEXT` 的 `X0..X30`、`Sp`、`Pc` 和 NEON 状态；它把目标 PC 指向 C++ 落地区（x0 传任务上下文），落地区在 `RtlRestoreContext` 中恢复原上下文。ARM64 不依赖 R15，使用 `fastContext.stackThread` 校验任务。Windows 的 go 启动、GC 握手和任务固定在线程上的约束不变。

## TEB 栈边界

Windows 的 C++ 异常分发和 `chkstk` 会读取 TEB 中的 `StackBase`、`StackLimit` 和 `DeallocationStack`。切到自定义栈（语言栈或宿主栈）时必须一并改写：

- x64 栈切换汇编在切栈后直接写 `gs:0x8`、`gs:0x10` 和 `gs:0x1478`；
- ARM64 与 C++ 路径通过 `Platform.h` 的 `setTibStackBounds` / `setTibDeallocationStack` 写入；
- `DeallocationStack` 在 Win10/11 的 x64 与 ARM64 TEB 中都是固定偏移 `0x1478`。

不维护这些字段时，C++ 异常展开会按错误的栈边界做栈探测，可能在合法的大栈上触发访问错误。

## 宿主栈与系统栈

- 每个宿主调用块带 512 KiB 栈（POSIX 为 128 KiB），外加一页保护；
- 工作线程的 g0 系统栈为 1 MiB，独立于语言栈；
- `run()` 在公布 g0 边界之前调用 `prepareSystemStack`，先写入 64 KiB 头寸，确保异常分发过程有已提交的备用栈页；
- 外部 C 调用和可能深层使用栈的运行时函数都在稳定宿主栈上执行，语言栈帧保持发布状态供 GC 扫描。

## 带栈任务固定在线程上

`execute()` 在进入语言栈之前把任务记录到所属 `Machine::boundMachine`。Windows 上正在执行语言栈或宿主栈的任务必须回到同一个 M 恢复：Win64 的 TEB、宿主栈边界和 XMM 状态没有随任务保存，跨线程恢复会破坏异常展开。任务结束或挂起时解除绑定；挂起任务让出绑定，避免容量等待者被钉在一个已经交回 P 的 M 上。

其他平台允许任务在任意 M 上恢复；Windows 的这条限制只覆盖正在执行的语言/宿主栈，不覆盖已挂起的任务。

## 栈增长与异常展开信息

x64 的 `RBP` 可能指向栈帧内部，不能直接当作帧链起点。`performGrow` 在 Win64 上使用 `RtlLookupFunctionEntry` + `RtlVirtualUnwind` 读取编译器生成的展开元数据，找到保存旧 `RBP` 的槽位并改写；对没有注册展开元数据的语言帧，退化为显式 `RBP` 链遍历。ARM64 使用标准帧记录链。

## 网络等待

`waitNet` 在 Windows 上有两条路径：

- **默认（legacy）**：非阻塞 `poll(0)` 检查后用 `Action::Sleep(1ms)` 挂起，重复直到就绪、到期或取消。这条路径在 Win11 上验证过，单 M 也能让对端任务推进。
- **`CMINUS_WIN_POLLER=park`**：使用与 POSIX 相同的挂起-唤醒路径，由 `EventPoller` 的 WSAPoll 后端收割。`EventPoller::add` 在新增条目后会打断正在进行的等待，使收割循环重建 fd 集合；否则新加入的套接字不会被观察。

两条路径都复用 `PollDesc` 的读写代际和取消检查，迟到事件不会误唤醒后续请求。

## 构建与链接

- MinGW UCRT 构建需要链接 `ws2_32`；`RtlVirtualUnwind` 等展开辅助来自系统库。
- COFF 的弱符号覆盖语义与 ELF 不同：`cm_entry_stack_budget`、`cm_async_sites` 等运行时默认值放在独立翻译单元，避免链接器把默认定义折叠进引用。
- `runtime_main.cpp` 仍按旧 ABI 接收 `cm_async_sites` / `cm_async_required`，但当前运行时不再依赖它们；新的异步能力由 `cm$async$funcs` 表（仅在 `CM_ASYNC_PREEMPT` 为 1 的平台读取）和平台宏判定。Windows x86-64 与 Windows ARM64 的 `CM_ASYNC_PREEMPT` 均为 1；Windows ARM64 的落地区使用 `RtlRestoreContext`，因此需要链接 `ntdll`。

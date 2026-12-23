# await 与调度边界

语言规则见 [并发：go 与 await](../language/07-concurrency.md)。协程 ABI 见 [coroutine 实现](../impl/coroutine.md)；调度器见 [scheduler-mn](../impl/scheduler-mn.md)。

## 工程边界

- 当前为 M:N 有栈协程；不保证完成顺序。共享数据用 [atomic](../language/08-atomic.md)。
- 任务在函数入口按约 10 ms 时间片让出；无用户 `yield`。标准 I/O 可挂起；普通 `extern` 阻塞调用不会自动异步。
- `CMINUS_WORKERS=1..256` 可限制并行 P 数，默认取 CPU 核数。
- x86-64 POSIX 与 AArch64 Linux 默认由监控线程异步抢占，Windows x86-64 默认由 SuspendThread/上下文注入异步抢占，都不依赖循环安全点；AArch64 macOS 与 Windows ARM64 同样默认异步；未接入异步的回落目标在每个循环回边 poll。显式 `--safepoints=off` 可关闭默认 poll。

```sh
CMINUS_WORKERS=4 ./app
```

示例：[await_results.c--](../examples/await_results.c--) · [timeout_cleanup.c--](../examples/timeout_cleanup.c--)。

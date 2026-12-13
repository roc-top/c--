# await 与调度边界

语言规则见 [并发：go 与 await](../language/07-concurrency.md)。协程 ABI 见 [coroutine 实现](../impl/coroutine.md)；调度器见 [scheduler-mn](../impl/scheduler-mn.md)。

## 工程边界

- 当前为 M:N 有栈协程；不保证完成顺序。共享数据用 [atomic](../language/08-atomic.md)。
- 任务在函数入口按约 10 ms 时间片让出；无用户 `yield`。标准 I/O 可挂起；普通 `extern` 阻塞调用不会自动异步。
- `CMINUS_WORKERS=1..256` 可限制并行 P 数，默认取 CPU 核数。
- 默认不在循环回边插安全点。不含调用的长循环要响应取消/让出时，用 `--safepoints=poll` 重新编译（对照构建，非默认）。

```sh
CMINUS_WORKERS=4 ./app
```

示例：[await_results.c--](../examples/await_results.c--) · [timeout_cleanup.c--](../examples/timeout_cleanup.c--)。

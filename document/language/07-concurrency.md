# 并发：go 与 await

C-- 的并发是**有栈协程**（M:N 调度）：很多任务可以复用少量操作系统线程。你不直接操作线程，只用 `go` / `await`。

## 三种写法

```cpp
go work();                 // 开火即忘：启动任务，不要结果
int r = await compute();   // 等一个调用，拿到返回值
await {
    a = go square(3);      // 清单：并行一批，一起收束
    b = go square(4);
    go work();             // 清单里也可以只要副作用
}
```

`go` **不返回**任务句柄。没有用户层的 `yield`；调度器在函数入口等安全点协作切换。

### 开火即忘与进程退出

`go work();` 且**没有**对应的 `await` 时，是后台任务：运行时不保证它会在你期望的时刻完成。父子收束关系**只由 `await` 建立**；需要等完的工作必须写成 `await`。

`main` 返回后进程**立即结束**：未完成的背景任务随进程消失，其 **`defer` 不会执行**。不要用后台 `go` 做“必须在退出前落盘”这类收尾，而应 `await` 或在本协程里 `defer`。

清单细则与边界案例还可对照 [await 专题指南](../guides/await.md)（本页只保留写业务需要的核心规则）。

### 参数上限

`go` / 单次 `await` / 清单里每一次调用，参数最多 **32** 个（含实例方法的隐藏接收者）。普通同步调用不受这个限制。

## await 清单规则

清单花括号里**只允许**：

- `go call(...);`
- `name = go call(...);`

不允许：变量声明、普通赋值、普通调用、`if` / 循环、嵌套 `await`、`try`、`defer` 等。

接收结果的变量必须**事先声明**；不能是字段或数组元素；同一清单里同一变量不能接收两次。

清单实参里**禁止读取本组接收变量**（即使变量原先有旧值也不行）。有依赖就拆成前后两批 `await`。

```cpp
int a = 0;
int b = 0;
await {
    a = go square(3);
    b = go square(4);
}
// 若第二批需要用 a，再开一个 await
```

### 统一提交

所有任务（及受管理的后代）都成功、结果转换都成功之后，才按源码顺序写回接收变量。任一失败则**本次结果赋值全部不提交**（旧值保留）。这不是通用事务：参数求值、共享对象上的修改、已经写出的文件等副作用不会回滚。

```cpp
import @std.exception;

int square(int n) { return n * n; }
int fail() { throw new Exception("failure"); }

int main() {
    int a = 7;
    int b = 8;
    await {
        a = go square(3);
        b = go square(4);
    }
    // a==9, b==16

    try {
        await {
            a = go square(5);
            b = go fail();
        }
    } catch (Exception error) {
        // a、b 仍是 9 和 16
    }
    return 0;
}
```

完整示例：[await_results.c--](../examples/await_results.c--)。

## 取消与超时

```cpp
import @std.task;
import @std.exception;

void work() {
    // 长时间工作；会在函数入口等处响应取消
}

int main() {
    Canceller c = Canceller::withTimeout(100);  // 100ms，从绑定 await 时起算
    try {
        await (c) {
            go work();
        }
    } catch (TimeoutError e) {
        println("超时");
    } catch (CancelledError e) {
        println("被取消");
    } catch (Exception e) {
        println(e.message);
    }
    return 0;
}
```

说明：

- `Canceller` 也可 `new Canceller()` 后手动 `cancel()`。`cancel()` **只发起请求、不等待**清理；重复调用没有额外效果。
- **一次性**：同一个 `Canceller` 只能绑定**一次** `await (c) { ... }`，不能查询是否已用过、不能重置或复用。后代继承取消关系；若绑定表达式求值时取消器**已经**处于取消状态，则**不启动**组内任务，在 `await` 边界直接报告取消。
- `CancelledError` 是 `Exception` 的派生类，没有特殊匹配优先级；要区分取消与别的错误时，先 `catch (CancelledError)`，再 `catch (Exception)`。取消被接受后跳过 `try` 里 `await` 之后的代码；`catch` 正常结束后继续整个 `try/catch` 之后的代码。
- 成功提交与取消**二选一**：结果先写完就不能再当取消；取消先被接受则本次结果**不提交**。真实任务错误或 defer 清理错误**优先于**单纯取消通知；取消**不撤销**任务已产生的副作用。
- 取消是**协作式**的：不会强杀卡在外部阻塞调用里的代码。
- 任务内部用普通 `catch (Exception)` **吞不掉**私有取消退出。
- 子任务未处理异常会取消同组未完成任务；边界上再抛出真实异常。

## 休眠

休眠在 `@std.time`：

```cpp
import @std.time;

void pause() {
    sleep(50);                 // 毫秒；只挂起当前任务
    int64 now = monotonicMilliseconds();
}
```

`sleep(0)` 相当于让出一次。负数抛 `RuntimeError`。任务取消时会提前结束休眠。

## 调度直觉（写业务时够用）

- 默认工作线程数约等于 CPU 核数；可用环境变量限制：`CMINUS_WORKERS=4 ./app`（范围 1–256）。
- x86-64 POSIX、Windows x86-64 和 AArch64 Linux 在有竞争时由监控线程按约 **10 ms** 时间片异步抢占；AArch64 macOS 与 Windows ARM64 同样异步抢占；未接入异步的目标在函数入口和循环安全点协作让出，无其他可运行任务时尽量不切。
- 标准库的文件/网络等待会挂起当前任务，不堵死整个进程。
- `extern` / 随意阻塞的 C 调用**不会**自动变成异步；可能占住工作线程。
- 超长且几乎不调用其他函数、也不写根槽的纯计算循环：x86-64 POSIX、Windows x86-64 和 AArch64 Linux 可被异步抢占；未接入异步的回落目标默认在每个循环回边轮询，也能在有界时间内让出，但 `--safepoints=off` 会关闭默认轮询（见设计文档）。

共享可变状态请用 [atomic](08-atomic.md)，不要假设“没有数据竞争”。

## 下一步

保护共享数据：[atomic](08-atomic.md)。

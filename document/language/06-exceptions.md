# 异常与 defer

## throw / try / catch

```cpp
import @std.exception;

void mayFail(bool bad) {
    if (bad) {
        throw new RuntimeError("出错了");
    }
}

int main() {
    try {
        mayFail(true);
        println("不会执行到这里");
    } catch (RuntimeError error) {
        println(error.message);
    } catch (Exception error) {
        println("其他异常: " ~ error.message);
    }
    return 0;
}
```

要点：

- `try` 后至少要有一个 `catch`；没有 `finally` 语法，清理用 `defer`。
- `catch` 必须写类型和变量名；按源码顺序匹配**第一个兼容类型**。把派生类写在基类前面。
- catch 正常结束后，继续执行 try/catch 后面的代码。
- 在 catch 里 **`throw;`** 重新抛出**原来的**异常对象，并保留其原始出错位置与调用链（catch 里哪怕改过 catch 变量也不改异常身份）。
- **`throw error;`**（以及 `throw new ...`）是一次**新的**抛出：记录**这次** `throw` 语句的位置，诊断上的“抛出点”会更新。
- 抛出空引用会被转成 `RuntimeError`。
- 未捕获异常会打印诊断（类型、`message`、抛出位置、调用链；来自协程时尽量保留创建来源）并以非零状态退出。这些信息由运行时附加，**不等于**程序里可读的内建“调用栈 API”。

内建异常类型（可不导入直接用；导入 `@std.exception` 更清晰）：

| 类型 | 用途 |
| --- | --- |
| `Exception` | 基类，带 `message` |
| `RuntimeError` | 一般运行时错误 |
| `TimeoutError` | await 超时 |
| `CancelledError` | 任务被取消 |

`@std.io` 还定义了 `IOError : RuntimeError`（带系统错误码 `code`）。

重抛与换新异常：

```cpp
try {
    risky();
} catch (Exception error) {
    throw error;               // 新抛出：诊断位置指向这里
    throw;                     // 原样重抛：保留 risky() 一侧的原始链
    throw new RuntimeError("包装");  // 全新异常对象
}
```

## defer：离开作用域时清理

```cpp
import @std.io;

int main() {
    Stream f = open("note.txt", "w");
    defer f.close();           // 无论后面怎样离开这个块，都会 close
    f.writeLine("hello");
    return 0;
}
```

行为细节：

- 多个 `defer` **后登记的先执行**（LIFO）。
- 普通离开、`return`、`break`、`continue`、异常退出，只要真正离开该块，就会跑到对应 defer。
- defer 里读到的是**离开时**的变量值，不是登记时的快照：

```cpp
void demo() {
    int x = 1;
    defer println(x ~ "");
    x = 2;                     // 离开时打印 2
}
```

- **`return` 先于 defer**：返回表达式先求值，再跑 defer，最后返回。
- 返回的是**对象或数组引用**时，先得到的是共享引用而不是深拷贝；defer 仍可能改引用指向的数据，调用方会看到修改后的内容。返回局部标量时，defer 改同名局部变量**一般**改不了已经算好的返回值。
- defer 可以是单条语句或 `{ ... }` 块。
- defer **不能**向外 `return` / `throw`，也不能用 break/continue 跳出外层循环；块内部自己的循环可以。
- defer 里可以调用可能失败的函数，也可以用内层 `try/catch` 处理错误；“不能向外 `throw`”不等于清理绝不会失败。
- **已有主异常**时，defer 再失败**不会覆盖**主异常；其余已登记的 defer 仍继续，新错误保留为附加诊断。
- 若本来**正常退出**，defer 失败则向仍有效的外层 `catch` 传播，**不能**回到已经退出的内层 `try`。

循环里的 defer 每轮退出执行一次：

```cpp
for (int i = 0; i < 3; i++) {
    defer println("轮次结束 " ~ i);
    // ...
}
```

## 完整小例子

```cpp
import @std.exception;

int main() {
    int cleaned = 0;
    try {
        defer { cleaned = 1; }
        throw new Exception("test");
    } catch (Exception e) {
        // cleaned 已是 1
    }
    return cleaned == 1 ? 0 : 1;
}
```

可运行示例：[exceptions.c--](../examples/exceptions.c--)、[timeout_cleanup.c--](../examples/timeout_cleanup.c--)。

## 下一步

同时跑多个任务：[并发](07-concurrency.md)。

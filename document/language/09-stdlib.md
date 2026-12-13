# 标准库速览

标准库源码在仓库 `std/` 下，通过 `import @std.xxx` 使用。下面按模块列出最常用的写法；细节以 `std/*.c--` 顶部注释为准。

## @std.io — 字节流与控制台

```cpp
import @std.io;

int main() {
    Stream f = open("report.txt", "w");
    defer f.close();
    f.writeLine("你好");
    f.flush();

    Stream in = open("report.txt", "r");
    defer in.close();
    string all = in.readAll();
    println(all);
    return 0;
}
```

常用 API：

| API | 作用 |
| --- | --- |
| `open(path, mode)` | `"r"` / `"w"` / `"a"` 等，返回 `Stream` |
| `readLine` / `read` / `readAll` | 读文本（严格 UTF-8；非法字节抛 `IOError`） |
| `write` / `writeLine` / `flush` | 写 |
| `seek` / `eof` / `close` | 定位、结束判断、关闭 |
| `stdin` / `stdout` / `stderr` | 标准流 |

`print` / `println` 是编译器内建，**不必** import。失败抛 `IOError`（带 `code`）。读等待时只挂起当前任务，可被取消。

## @std.file — 整文件便捷操作

```cpp
import @std.file;
import @std.io;    // 若要 catch IOError

int main() {
    writeFile("a.txt", "hello");
    appendFile("a.txt", "!");
    string s = readFile("a.txt");
    bool ok = exists("a.txt");
    remove("a.txt");
    return 0;
}
```

流式读写仍用 `@std.io` 的 `open`。

## @std.text — UTF-8

```cpp
import @std.text;

char bytes[] = "你好".encodeUTF8();
string s = bytes.decodeUTF8();
string nfc = s.normalizeNFC();
```

`decodeUTF8` 遇非法序列抛错；`decodeUTF8Ignore` 更宽松。

## @std.time — 休眠与单调时钟

```cpp
import @std.time;

sleep(100);
int64 t = monotonicMilliseconds();   // 网络期限用这个时钟的绝对值
```

## @std.task — 取消器

```cpp
import @std.task;

Canceller c = new Canceller();
Canceller t = Canceller::withTimeout(50);
c.cancel();
```

与 `await (c) { ... }` 配合，见 [并发](07-concurrency.md)。`sleep` 在 `@std.time`，不在本模块。

## @std.net — TCP / UDP

```cpp
import @std.net;
import @std.time;

int main() {
    TcpListener server = TcpListener::listen("127.0.0.1", 0);
    defer server.close();
    int64 port = server.localPort();

    TcpStream client = TcpStream::connect("127.0.0.1", port);
    defer client.close();
    // 数据用 char[]；文本先 @std.text 编解码
    return 0;
}
```

要点：

- TCP `read` 允许短读；空数组表示对端关闭写入。
- UDP 保留报文边界，没有 EOF。
- 期限参数是 `monotonicMilliseconds()` 的**绝对时间**；负数用于清除期限的 API。
- 完整示例：[http_server.c--](../examples/http_server.c--)。

## @std.gc — 回收与统计

```cpp
import @std.gc;

gcCollect();
GcStats s = GcStats::sample();
// s 含存活字节等统计字段（见 std/gc.c--）
```

通常不必手动调用；压力测试或诊断时有用。

## @std.random — 随机字节

```cpp
import @std.random;

char buf[] = bytes(32);    // 操作系统 CSPRNG
```

## @std.exception

重新导出 / 文档化内建异常类型，便于 `import @std.exception { Exception, RuntimeError };`。

## 资源与 GC

文件、套接字等句柄**不会**因 GC 自动关闭。模式永远是：

```cpp
Stream f = open(path, "r");
defer f.close();
```

## 更多指南

| 主题 | 文档 |
| --- | --- |
| 项目 / 依赖 | [projects.md](../guides/projects.md) |
| 文件专题 | [files.md](../guides/files.md) |
| 网络专题 | [network.md](../guides/network.md) |
| 已知问题 | [known-issues.md](../guides/known-issues.md) |
| 实现细节 | [设计文档](../design.md) |

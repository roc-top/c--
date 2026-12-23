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

## 字符串与数组扩展

按接收类型显式导入。只操作字符串时用 `import @std.string;`，只操作数组时用 `import @std.array;`。同时导入时，同名函数按接收类型重载。业务模块的导入不会替调用方导入这些函数。

- `@std.string` 提供 `string` 的编码、查找、切分、替换和规范化。
- `@std.array` 提供 `char[]` 的字节操作与解码，以及 `string[]` 的 `join`。

```cpp
import @std.string;
import @std.array;

string s = " 甲,乙,😀 ".trim();
string fields[] = s.split(",");
string line = fields.join(" / ");     // 甲 / 乙 / 😀
char data[] = line.toBytes();
int64 pos = line.indexOf("乙");       // 4 个码点
int64 offset = data.indexOf('/');     // 4 个字节
string back = data.toUTF8();
```

这些是普通标准库函数。导入后可以写 `s.contains("乙")` 或 `contains(s, "乙")`。未导入时仍可使用语言内建的 [下标、切片、长度和 dup](04-arrays-strings.md)。

| 接收类型 | 方法 | 语义 |
| --- | --- | --- |
| `string`、`char[]` | `indexOf(value)`、`indexOf(value, start)`、`lastIndexOf(value)`、`contains(value)` | 字符串查找子串，数组查找单个字节。位置从 0 开始，未找到返回 -1，负起点按 0 处理 |
| `string`、`char[]` | `startsWith(prefix)`、`endsWith(suffix)` | 参数与接收类型相同，空前缀和空后缀都匹配 |
| `string` | `trim()` | 去掉两端 ASCII 空白（空格和字节 9 至 13） |
| `string` | `split(separator)`、`replace(part, replacement)` | 从左向右匹配，不重叠。切分保留空字段，替换所有匹配。空分隔符或空查找串抛出 `RuntimeError` |
| `string[]` | `join(separator)` | 用分隔符连接各项，空数组得到空串 |
| `char[]` | `equals(other)`、`compare(other)` | 比较字节内容。`compare` 按无符号字节字典序返回 -1、0 或 1 |
| `string` | `toBytes()`、`normalizeNFC()` | 前者批量复制出独立的字节数组。后者返回 NFC 规范化文本 |
| `char[]` | `toUTF8()`、`toUTF8Ignore()` | 前者遇非法序列抛错，后者跳过非法字节 |
| `string`、`char[]` | `copyTo(dst)`、`copyTo(dst, at)` | 省略偏移时追加，指定偏移时覆盖，不自动扩容。数组还支持 `copyTo(dst, at, start, count)`，允许重叠 |

字符串位置按 Unicode 码点计算，字节数组位置按字节计算。例如 `"你a".indexOf("a")` 为 1，`"你a".toBytes().indexOf('a')` 为 3。字符串查找区分大小写，不自动规范化。空串匹配起点到末尾之间的任一位置，`lastIndexOf("")` 返回字符串长度。字节查找接受有符号 `char` 或 0 到 255 的整数。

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
    // 数据用 char[]；文本先 @std.string 和 @std.array 编解码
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
// s 含存活字节、major 触发原因、remembered 溢出、STW 延迟和 GC CPU 归因等字段
```

通常不必手动调用；压力测试或诊断时有用。`GcStats` 的字段（含暂停延迟、分代存活率、remembered 溢出和 GC CPU）见 `std/gc.c--` 与[GC 实现](../impl/gc.md#观测)。调试期可用 `CMINUS_GC_VERIFY=1` 对每轮标记做独立全图重追，并检查 C ABI 输出槽不指向堆对象。类若定义零参数、返回 `void` 的 `finalize()`，会在对象不可达后作为异步任务自动执行一次；见[类](03-classes.md)。

弱引用：

```cpp
class Box { public int value; }

Box b = new Box();
int64 h = weakCreate(b);       // 接受 var；类/数组/长字符串引用可装箱传入
var v = weakGet(h);           // 目标死亡后返回 null var
if (v != null) { Box x = (Box)v; }
weakRemove(h);
```

弱句柄不是 GC 根；只有把对象从别处强引用移除后，回收才会清除弱条目的目标。局部变量、调用参数装箱临时值或内联帧都可能暂时保留强引用，验证时可在独立函数中创建目标并返回句柄。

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

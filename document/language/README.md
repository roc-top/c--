# C-- 语言使用指南

面向第一次接触 C-- 的读者。这里只讲**怎么写程序**。

- 实现总览：[设计与实现](../design.md)
- 实现分篇：[impl/](../impl/README.md)
- 工程专题：[文档中心](../README.md)

建议按顺序阅读；每篇都有可照着改的例子。

## 阅读路线

| 顺序 | 文档 | 内容 |
| --- | --- | --- |
| 1 | [入门与基础语法](01-basics.md) | 程序结构、类型、变量、null / 数值约定 |
| 1b | [流程控制](control-flow.md) | `if` / 循环 / 范围 `for` / `break` / `continue` |
| 1c | [switch 分支匹配](switch.md) | `switch` 全规则；Unicode 集合名单 |
| 1d | [条件编译 when](when.md) | 按目标保留代码；`os` / `arch` / `feature` |
| 2 | [函数与模块](02-functions-modules.md) | 函数、重载、UFCS、`import` |
| 3 | [类与对象](03-classes.md) | 字段、构造、继承、虚方法、向下转换 |
| 4 | [数组与字符串](04-arrays-strings.md) | 定长优先、可增长数组、切片、UTF-8 |
| 5 | [动态值 var](05-var.md) | 装箱值、类型判断、动态对象 |
| 6 | [异常与 defer](06-exceptions.md) | `throw` / `catch` / `defer` |
| 7 | [并发：go 与 await](07-concurrency.md) | 协程、清单、取消、超时 |
| 8 | [atomic 隔离](08-atomic.md) | 共享数据的目标级互斥 |
| 9 | [标准库速览](09-stdlib.md) | `@std.io` / `file` / `net` / `text` 等 |

## 先跑起来

```cpp
import @std.io;

int main() {
    println("你好，C--！");
    return 0;
}
```

```sh
./build/c-- hello.c-- -o hello
./hello
```

构建步骤见 [从源码构建](../guides/build-from-source.md)，选项见 [命令行用法](../guides/command-line.md)。示例见 [examples/](../examples/README.md)。

- [C ABI](10-c-abi.md)：固定参数 extern、不透明 cptr、字节缓冲区与错误码。

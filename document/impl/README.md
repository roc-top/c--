# 实现分篇

原根目录 `design/` 已迁入此处。本目录记录编译器与运行时的设计与实现细节；面向写程序的用法见 [language/](../language/)；总览见 [design.md](../design.md)。协程调度、GC、语言栈和 Windows 运行时等篇已按当前实现改写；其余文档仍以目标规则为主。

## 值

| 文档 | 地位 | 内容 |
| --- | --- | --- |
| [composite-values.md](composite-values.md) | 设计 | 字符串、对象的布局及数组设计入口，以及 `atomic` 支持标量与数组 |
| [string.md](string.md) | 设计 | UTF-8 双字表示、内部 StringBuffer、循环快照与 GC（用法见 [language/04-arrays-strings.md](../language/04-arrays-strings.md)） |
| [object.md](object.md) | 实现 | GC 与编译器要求；语言规则见 [03-classes](../language/03-classes.md) |
| [array.md](array.md) | 设计 | 共享数组对象、扩容与屏障（用法见 [language/04-arrays-strings.md](../language/04-arrays-strings.md)） |
| [value-semantics.md](value-semantics.md) | 设计 | 后端零值与初始化落实（语言规则见 [language/01-basics.md](../language/01-basics.md)） |
| [var.md](var.md) | 实现 | 16 字节布局、GC 契约、形状/专门化与调用约定（语言见 [05-var](../language/05-var.md)） |
| [numeric-semantics.md](numeric-semantics.md) | 设计 | 整数/浮点后端与 ABI（语言约定见 [language/01-basics.md](../language/01-basics.md)） |
| [atomic.md](atomic.md) | 实现 | 冲突排队、`AtomicDomain`、分片锁与死锁边界（语言见 [08-atomic](../language/08-atomic.md)） |

数组与字符串的**语言规则**以 [language/04-arrays-strings.md](../language/04-arrays-strings.md) 为准；实现细节以 `array.md`、`string.md` 为准。其他复合值的目标规则与 `atomic.md` 冲突时，以 `composite-values.md` 为准。

## 语言

| 文档 | 地位 | 内容 |
| --- | --- | --- |
| [package.md](package.md) | 实现 | Hub、快照、锁与模块缓存；`import` 语法见 [02-functions-modules](../language/02-functions-modules.md) |
| [project-build.md](project-build.md) | 设计 | `config.json` 的结构、目标与选项、依赖来源、`cminus.lock` 与 `build` 子命令 |
| [ufcs.md](ufcs.md) | 实现 | 语义分析落盘；规则见 [02-functions-modules](../language/02-functions-modules.md) |
| [control-flow.md](control-flow.md) | 实现 | 编译器返回路径检查；规则见 [control-flow](../language/control-flow.md) |
| [switch.md](switch.md) | 索引 | 指向 [language/switch](../language/switch.md) |
| [exception.md](exception.md) | 实现 | 待处理槽、清理与 catch 持根（语言见 [06-exceptions](../language/06-exceptions.md)） |
| [coroutine.md](coroutine.md) | 实现 | 调度 ABI、栈预算与错误边界（语言见 [07-concurrency](../language/07-concurrency.md)） |

## 运行时

| 文档 | 地位 | 内容 |
| --- | --- | --- |
| [gc.md](gc.md) | 实现 | 精确、非移动、两色标记清扫：span 布局、协作收尾、写屏障、分配缓存与 `std.gc` 统计 |
| [scheduler-mn.md](scheduler-mn.md) | 实现 | G/M/P 协作调度：本地环与窃取、10 ms 时间片、执行门闩、P 交接与 GC 协调 |
| [growable-stack.md](growable-stack.md) | 实现 | 可增长语言栈：16 KiB 预算起步、256 KiB 原地扩窗、之后整块搬迁与平台状态 |
| [loop-poll.md](loop-poll.md) | 实现 | 循环安全点轮询：默认不插、`--safepoints=poll\|always` 对照与请求代号协议 |
| [async-preemption.md](async-preemption.md) | 实现 | x86-64 POSIX 异步信号抢占：监控线程、完整上下文、全栈/全寄存器 GC 交帧与平台限制 |
| [windows-runtime.md](windows-runtime.md) | 实现 | Windows 特有约束：TEB 栈边界、宿主栈、线程固定与网络等待路径 |
| [program-exit.md](program-exit.md) | 设计 | main 返回、未处理异常与外部信号时的退出语义 |

## 编译器

| 文档 | 地位 | 内容 |
| --- | --- | --- |
| [ir.md](ir.md) | 设计 | 自研 IR、类型映射、校验与 lowering 约定 |
| [io.md](io.md) | 设计 | 运行时 IO / 事件轮询与标准库衔接 |
| [build-targets.md](build-targets.md) | 设计 | platform、arch、type 对外语法，移动平台变体与 Web JavaScript 后端原则 |
| [native-backend.md](native-backend.md) | 设计 | 原生代码生成、模块目标文件、发行包链接器集成与跨平台资源 |
| [optimize.md](optimize.md) | 设计 | 默认优化与深度优化分档、寄存器分配等管线约定 |
| [backend-conformance.md](backend-conformance.md) | 评估 | 原生后端与 LLVM/clang 的逐项差距 |
| [eh-frame.md](eh-frame.md) | 设计 | 栈展开元数据：DWARF CFI 布局、FDE 回填时机、与 GC 的边界 |
| [frame-layout.md](frame-layout.md) | 设计 | 值的机器表示、调用约定、帧与栈映射、复合值进栈判定 |
| [safepoint.md](safepoint.md) | 设计 | 逐点 GC 根元数据与安全点布置策略 |

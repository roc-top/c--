# 设计文档

`design/` 只规定未来的语言、编译器与运行时设计，不以历史实现、测试记录或迁移过程决定规则。实现状态应在设计目录之外记录。

## 值

| 文档 | 地位 | 内容 |
| --- | --- | --- |
| [composite-values.md](composite-values.md) | 设计 | 字符串、对象的布局及数组设计入口，以及 `atomic` 支持标量与数组 |
| [string.md](string.md) | 设计 | UTF-8 双字表示、内部 StringBuffer、循环快照、切片、传参与 GC |
| [object.md](object.md) | 设计 | 类与构造、对象共享、参数与返回值、字段布局及 GC |
| [array.md](array.md) | 设计 | 共享数组对象、扩容、参数与返回值、数据指针缓存及结构独占 |
| [value-semantics.md](value-semantics.md) | 设计 | 零值、对象按引用比较、`char` 与 `wchar` |
| [null.md](null.md) | 设计 | 独立空值、引用赋值边界、严格比较及缺失字段区别 |
| [var.md](var.md) | 设计 | 统一动态值、16 字节布局、短字符串、共享形状与数组专门化 |
| [numeric-semantics.md](numeric-semantics.md) | 设计 | 整数提升、溢出、除零和硬件浮点 |
| [atomic.md](atomic.md) | 设计 | 标量与数组集合独占；普通访问同样遵守隔离 |

数组规则以 `array.md` 为准。其他复合值的目标规则与 `atomic.md` 冲突时，以 `composite-values.md` 为准。

## 语言

| 文档 | 地位 | 内容 |
| --- | --- | --- |
| [package.md](package.md) | 设计 | 路径即包名、`import` 与项目配置 |
| [project-build.md](project-build.md) | 设计 | `config.json` 的结构、目标与选项、依赖来源、`cminus.lock` 与 `build` 子命令 |
| [ufcs.md](ufcs.md) | 设计 | `a.f(b)` 按自由函数解析的顺序 |
| [control-flow.md](control-flow.md) | 设计 | 条件、循环、数组遍历、跳转和退出清理 |
| [switch.md](switch.md) | 设计 | 常量、范围与 Unicode 集合匹配，显式终止和严格重叠检查 |
| [exception.md](exception.md) | 设计 | 抛出与捕获、defer、异常传播、取消及运行时清理 |
| [coroutine.md](coroutine.md) | 设计 | go、await、共享数据、异常与取消 |

## 运行时

| 文档 | 地位 | 内容 |
| --- | --- | --- |
| [gc.md](gc.md) | 设计 | Go 风格并发标记清扫、混合写屏障、P 本地分配与内存调节 |
| [scheduler-mn.md](scheduler-mn.md) | 设计 | M:N 调度、任务队列、挂起恢复、栈与 GC |
| [movable-stack.md](movable-stack.md) | 设计 | 可增长语言栈：尺寸、增长与改写规则、对编译器的要求 |
| [program-exit.md](program-exit.md) | 设计 | main 返回、未处理异常与外部信号时的退出语义 |

## 编译器

| 文档 | 地位 | 内容 |
| --- | --- | --- |
| [build-targets.md](build-targets.md) | 设计 | platform、arch、type 对外语法，移动平台变体与 Web JavaScript 后端原则 |
| [native-backend.md](native-backend.md) | 设计 | 原生代码生成、模块目标文件、发行包链接器集成与跨平台资源 |
| [frame-layout.md](frame-layout.md) | 设计 | 值的机器表示、调用约定、帧与栈映射、安全点、屏障、异常展开、协程入口 |

# C-- 文档中心

首次使用按“构建编译器 → 命令行 → 入门教程”阅读；查询语法和接口时使用语言参考与专题指南。本文档描述当前仓库实现，尚未完成的功能及设备验证单独列在 [待办清单](../TODO.md)。

## 快速开始

| 任务 | 文档 |
| --- | --- |
| 安装依赖、构建和制作发行包 | [macOS / Linux / Windows 源码构建](guides/build-from-source.md) |
| 编译程序、项目构建及移动打包 | [命令行用法](guides/command-line.md) |
| 学习并运行第一个程序 | [入门教程](tutorial.md) |
| 查阅类型、表达式和语言规则 | [语言参考](reference.md) |

- [switch 分支匹配](guides/switch.md)：显式终止、范围及 Unicode 集合。

- [var 动态值](guides/var.md)：类型保留、判断、严格断言和内联数组。

## 按章节学习

1. [第 1 章：环境与第一个程序](chapters/01-getting-started.md)
2. [第 2 章：词法、类型与变量](chapters/02-lexical-types.md)
3. [第 3 章：表达式与数值转换](chapters/03-expressions.md)
4. [第 4 章：分支与全部循环形式](chapters/04-control-flow.md)
5. [第 5 章：函数、参数与 UFCS](chapters/05-functions.md)
6. [第 6 章：数组与切片](chapters/06-arrays.md)
7. [第 7 章：Unicode 文本与字节](chapters/07-strings.md)
8. [第 8 章：类、构造重载与继承](chapters/08-classes.md)
9. [第 9 章：模块、包与构建配置](chapters/09-modules.md)
10. [第 10 章：异常与资源清理](chapters/10-errors.md)
11. [第 11 章：并发、取消与共享数据](chapters/11-concurrency.md)
12. [第 12 章：输入输出、文件、网络与调试](chapters/12-library-debug.md)
13. [第 13 章：多模块项目与依赖实战](chapters/13-project-practice.md)
14. [第 14 章：共享数据、atomic 与期限](chapters/14-atomic-timeout.md)
15. [第 15 章：源码调试与故障定位](chapters/15-debugging-practice.md)

每章包含规则、使用说明与练习；按上一章/下一章顺序阅读。语言参考用于查表，专题指南用于接口细节。

## 专题指南

| 主题 | 内容 |
| --- | --- |
| [项目与依赖](guides/projects.md) | 导入根目录、配置、命名目标、依赖及缓存 |
| [原生后端与运行时](guides/native-backend.md) | 代码生成、类型、对象、数组、外部调用及运行时行为 |
| [异常与清理](guides/exceptions.md) | throw、catch、defer 和初始化失败 |
| [已知问题](guides/known-issues.md) | 尚未解决的问题：大量挂起任务的内存、扩展性、诊断信息 |
| [atomic 目标隔离](guides/atomic.md) | 目标身份、普通访问、冲突准入、多目标与死锁边界 |
| [并发与取消](guides/await.md) | go、await 清单、并发组与取消边界 |
| [文件操作](guides/files.md) | 字节读写、定位、EOF 和关闭 |
| [网络接口](guides/network.md) | TCP/UDP、显式组包、协程等待 |
| [源码调试](guides/debugging.md) | 调试信息、断点、变量和支持范围 |

## 示例与实现资料

[examples](examples/) 提供完整程序。示例的编译命令见 [命令行指南](guides/command-line.md)，运行前先准备对应平台的编译器与链接资源。

语言使用说明以本目录为入口；[design](../design/) 保存实现设计，[tools](../tools/README.md) 说明开发和发行资源工具，[TODO](../TODO.md) 记录未完成的工程能力与设备验收。

构造函数支持重载；异常、defer 与取消已实现。await 块只允许并发调用条目，不接受循环、分支或普通语句。标准 I/O 已接入协程挂起与恢复，extern 阻塞调用不会自动转为异步。


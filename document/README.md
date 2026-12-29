# C-- 文档中心

本目录只收录语言设计、语言实现与使用教程。按「构建 → 语言用法 → 命令行 / 专题」阅读即可。

## 目录怎么分

| 目录 | 职责 |
| --- | --- |
| [language/](language/README.md) | **怎么写**：语法与语义（权威） |
| [guides/](guides/build-from-source.md) | **教程与指南**：构建、命令行、网络、调试等 |
| [design.md](design.md) | **实现总览**：前端 / IR / 后端 / GC / 调度 / 栈 |
| [impl/](impl/README.md) | **实现分篇**：帧布局、优化、安全点等细则 |
| [examples/](examples/README.md) | 可编译示例 |

与代码冲突时改文档。语言规则以 `language/` 为准；实现细节以 `design.md` + `impl/` 为准。

## 设计提案

[C-- 核心语言、运行时与 UI 改造计划](proposals/core-runtime-roadmap.md) 涵盖语言与运行时、CUI 组件和视觉设计、复杂业务示例及分项验收标准。草案尚未实施。

## 快速开始

| 任务 | 文档 |
| --- | --- |
| 安装依赖、构建、发行包 | [源码构建](guides/build-from-source.md) |
| 语言怎么写 | [语言使用指南](language/README.md) |
| 编译与命令行选项 | [命令行用法](guides/command-line.md) |
| 实现总览 | [设计与实现](design.md) |

## 语言使用指南

| 顺序 | 文档 | 内容 |
| --- | --- | --- |
| 1 | [入门与基础语法](language/01-basics.md) | 程序结构、类型、变量、null / 数值约定 |
| 1b | [流程控制](language/control-flow.md) | `if` / 循环 / 范围 `for` / `break` / `continue` |
| 1c | [switch 分支匹配](language/switch.md) | 显式终止、范围及 Unicode 集合 |
| 1d | [条件编译 when](language/when.md) | 按目标保留代码 |
| 2 | [函数与模块](language/02-functions-modules.md) | 函数、重载、UFCS、`import` |
| 3 | [类与对象](language/03-classes.md) | 字段、构造、继承、虚方法、向下转换 |
| 4 | [数组与字符串](language/04-arrays-strings.md) | 定长优先、可增长数组、切片、UTF-8 |
| 5 | [动态值 var](language/05-var.md) | 装箱值、类型判断、动态对象 |
| 6 | [异常与 defer](language/06-exceptions.md) | `throw` / `catch` / `defer` |
| 7 | [并发：go 与 await](language/07-concurrency.md) | 协程、清单、取消、超时 |
| 8 | [atomic 隔离](language/08-atomic.md) | 共享数据的目标级互斥 |
| 9 | [标准库速览](language/09-stdlib.md) | `@std.io` / `file` / `net` / `text` 等 |

与语言篇重叠的旧专题页（`guides/switch`、`var`、`exceptions`、`atomic`）已改为短索引，避免双份权威。

## 专题指南

| 主题 | 内容 |
| --- | --- |
| [项目与依赖](guides/projects.md) | 导入根、配置、命名目标、依赖及缓存 |
| [原生后端与运行时](guides/native-backend.md) | 可用能力与工程行为摘要 |
| [并发与调度边界](guides/await.md) | `CMINUS_WORKERS`、安全点、阻塞调用边界 |
| [文件操作](guides/files.md) | 字节读写、定位、EOF 和关闭 |
| [网络接口](guides/network.md) | TCP/UDP、显式组包、协程等待 |
| [Android APK 打包](guides/android-apk.md) | 用 `--platform=android --type=app` 生成可在 Android 运行的控制台 APK |
| [iOS IPA 打包](guides/ios-ipa.md) | 用 `--platform=ios --type=app` 生成 IPA，并可改包信息、重签名 |
| [源码调试](guides/debugging.md) | 调试信息、断点、变量和支持范围 |
| [switch](guides/switch.md) · [var](guides/var.md) · [exceptions](guides/exceptions.md) · [atomic](guides/atomic.md) | 指向 `language/` / `impl/` 的短索引 |

## 设计与实现

- 总览：[design.md](design.md)
- 分篇：[impl/](impl/README.md)（含 IR、IO、GC、调度、帧布局、优化、安全点等）

## 示例

见 [examples/](examples/README.md)。编译命令见 [命令行指南](guides/command-line.md)。

## C ABI 与后续提案

- [C ABI 使用说明](language/10-c-abi.md)：已实现的固定参数 `extern`、`cptr`、`char[]` 与 errno。
- [C ABI 与 TUN 接入](impl/c-abi.md)：后续平台变参、结构体布局及 TUN 验收路线。

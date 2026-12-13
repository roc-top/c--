# 构建目标与对外参数

本文规定平台、架构、产物类型及 Web 后端的对外设计。项目配置中的 `args` 与直接编译使用同一套规则；参数解析、默认值和组合校验共用一份目标模型。

## 三个核心参数

| 参数 | 含义 | 取值 |
| --- | --- | --- |
| `--platform` | 程序运行的平台 | `macos`、`linux`、`windows`、`android`、`ios`、`ios-simulator`、`web` |
| `--arch` | 原生目标的 CPU 架构 | `x86_64`、`arm64` |
| `--type` | 生成的产物类型 | `obj`、`static`、`shared`、`cli`、`app` |

不增加 `--env` 或 `--target`。平台、架构和产物类型分别表达独立含义，输出文件后缀不决定产物类型。

| 产物类型 | 含义 |
| --- | --- |
| `obj` | 可重定位目标文件，供后续链接 |
| `static` | 静态库 |
| `shared` | 平台支持的动态库形式 |
| `cli` | 命令行可执行程序 |
| `app` | 平台应用，包含所需入口、资源和应用包；Web 为可部署的 Web 应用 |

`desktop` 归入 `app`。`web` 是平台，不是 `--type` 的取值。产物类型名称不意味着每个平台都支持所有类型；未定义或不支持的组合明确报错，不静默替换为其他组合。

## 平台与架构

原生平台的目标组合覆盖桌面 `macos`、`linux`、`windows` 的 x86_64/ARM64，Android 的 x86_64/ARM64、iOS 真机的 ARM64，以及 iOS 模拟器的 x86_64/ARM64。这里定义目标范围，不用于记录实现或验收状态。

`ios` 表示真机，`ios-simulator` 表示模拟器。两者即使同为 ARM64，也属于不同构建目标，分别选择 SDK、平台标识、运行时和链接资源；缓存与产物不能混用。

Android 模拟器仍使用 `--platform=android`；Linux 的 QEMU 和 Windows 虚拟机仍使用对应的操作系统平台，不新增模拟器平台名称。

不单列 `ipados` 编译平台。iPhone/iPad 的应用支持范围放在应用配置中。

## 默认值与使用方式

不指定目标参数时，保留宿主平台、宿主架构和 `cli` 的默认行为。显式选择跨平台原生目标时要求明确架构，不悄悄继承宿主 CPU 架构。

Web 不需要 CPU 架构：省略 `--arch`，显式传入原生架构时报错。`--platform=web --type=app` 表示构建浏览器应用。

```sh
# 宿主平台命令行程序
c-- main.c-- -o hello

# Windows 命令行程序
c-- main.c-- --platform=windows --arch=x86_64 --type=cli

# Android 应用
c-- main.c-- --platform=android --arch=arm64 --type=app

# iOS 真机应用
c-- main.c-- --platform=ios --arch=arm64 --type=app

# Intel Mac 上的 iOS 模拟器应用
c-- main.c-- --platform=ios-simulator --arch=x86_64 --type=app

# Web 应用
c-- main.c-- --platform=web --type=app
```

应用包名、图标、资源、权限、签名和设备支持范围放在项目配置中，避免把完整应用配置展开成大量命令行参数。常用组合声明为命名目标，日常使用 `c-- build android`、`c-- build iphone` 等命令；这些名称由项目定义。

## Web 后端原则

Web 当前设计路线是生成 JavaScript，配合必要的运行时适配和应用资源，由浏览器执行。使用 JS 的机制实现 C-- 对外承诺的语言行为，不复制原生运行时。

- 对象与数组使用合适的 JS 表示，由 JS 引擎 GC 管理。
- 异步执行优先使用 Promise、`async`/`await` 和事件循环。
- 不移植原生 GC、搬栈和 M:N 线程调度器。
- `go`、取消、任务组、异常传播和其他语言承诺仍需适配；JS 异步执行不自动等价于原生多线程并行。
- 平台能力受限时明确规定行为，不静默改变语言语义。数值、对象、异常及并发相关行为用语言测试验证。

浏览器界面预览还依赖 UI 层的 Web 实现及开发服务，生成 JS 本身不等于拥有完整的跨平台界面预览功能。

WebAssembly 是后续可讨论的后端路线，不增加本轮的对外后端选择参数。Node.js 是否作为独立运行平台也另行讨论，不把它隐含在浏览器 `web` 中。

## 内部目标与后续细化

内部目标需表达平台、架构（Web 无原生 CPU 架构）、最低系统版本和产物类型；iOS 真机与模拟器保留独立身份。由目标解析对应 ABI、文件格式、SDK、工具链和运行时。影响产物的配置及工具链信息参与缓存判断。

以下细节尚需单独商榷，不作为已确定的对外语法：

- 最低系统版本、Android API level 的参数名称、默认值与校验规则。
- SDK/NDK 路径覆盖方式及应用配置字段。
- 各平台的完整产物类型组合，特别是 Web 的其他产物形式及 iOS 动态库的封装方式。
- 开发预览、运行和打包命令的完整语法。

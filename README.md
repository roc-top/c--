# The C-- Programming Language

C-- 是一门原生编译语言，提供类与模块、动态数组、GC、协程、结构化并发、异常处理和标准库。编译器直接生成目标机器码与目标文件，再调用发行链接器生成程序。

## 开始使用

- [从源码构建编译器](document/guides/build-from-source.md)：macOS、Linux、Windows 的依赖、构建、测试与发行包制作。
- [命令行用法](document/guides/command-line.md)：源码编译、项目目标、跨平台与预留选项。
- [Android APK 打包](document/guides/android-apk.md)：用安装好的编译器生成 Android 控制台 APK。
- [iOS IPA 打包](document/guides/ios-ipa.md)：为无窗口 iOS `.app` 打包、改包信息与发行签名。
- [文档中心](document/README.md)：语言专题指南、示例与运行时说明。

当前仓库提供源码构建流程。不同平台请按构建指南准备工具链，构建成功后使用对应目录下的编译器。

保存 `hello.c--`：

```cpp
import @std.io;
int main() {
    println("你好，C--！");
    return 0;
}
```

macOS / Linux（将路径替换为实际构建目录）：

```sh
./build/c-- hello.c-- -o hello
./hello
```

Windows PowerShell：

```powershell
.\build-windows\c--.exe hello.c-- -o hello.exe
.\hello.exe
```

无参数运行 `c--` 显示帮助。编译成功通常不输出信息；编译与运行是两个独立步骤。

## 平台与发行范围

| 编译器宿主 | 构建方式 | 状态 |
| --- | --- | --- |
| macOS Intel / Apple Silicon | Apple Clang + macOS SDK | 已有构建验证 |
| Linux GNU/glibc | GCC + GNU 链接资源 | Linux 原生构建已获实机确认，含 Fedora 42 |
| Linux ARM64 | GCC + GNU 链接资源 | GitHub Actions 原生 ARM64 全量回归通过 |
| Windows x64 | MSYS2 UCRT64 / MinGW-w64 POSIX | Windows 原生构建已获实机确认 |
| Windows ARM64 | MSYS2 CLANGARM64 | GitHub Actions 原生 ARM64 全量回归通过 |

Linux、macOS、Windows 三个平台的 ARM64 均已在 GitHub Actions 原生 ARM64 运行器上完成全量回归与 `runtime` 重复压测，六端（三种系统 × x64/ARM64）HTTP 服务器集成探测亦全部通过；入口见 [arm64.yml](.github/workflows/arm64.yml)。

Windows 宿主暂不支持 MSVC；Windows ARM64 使用 MSYS2 CLANGARM64 工具链。构建成功、自动化测试通过和目标设备验收分别记录，不能相互替代。

目标程序当前支持桌面 macOS/Linux/Windows 的可执行文件（`--type=cli`，默认）以及目标文件（`--type=obj`）。没有界面时，Android 用 `--platform=android --arch=arm64` 或 `x86_64` 得到可执行文件，用 adb 运行，不打 APK；iOS 真机和模拟器用 `--type=app` 得到没有窗口的 `.app`。`--platform=ipados`、`--type=desktop`、`--type=web` 仍会报错。交叉链接需要本机的 Android NDK 或 Xcode，以及对应的 `rt/<目标>/libcminus_rt.a`。移动真机交互与 RISC-V 等架构的运行时验收仍有待办。

发行时分发 `cmake --install` 生成的完整目录，保留标准库和链接资源。普通用户编译源码不依赖仓库的 Python 脚本；移动打包仍需对应 SDK、JDK 和签名工具。详情见 [构建与发行指南](document/guides/build-from-source.md)。

## 文档导航

| 内容 | 入口 |
| --- | --- |
| 文档中心（用法 + 设计入口） | [document/](document/README.md) |
| 语言怎么写 | [语言使用指南](document/language/README.md) |
| 编译器 / 运行时实现概览 | [设计与实现](document/design.md) |
| 模块、依赖与多目标配置 | [项目指南](document/guides/projects.md) |
| 原生代码、类型和外部调用 | [原生后端与运行时](document/guides/native-backend.md) |
| 异常、defer 与清理 | [异常](document/language/06-exceptions.md) |
| go、await 与取消 | [并发](document/language/07-concurrency.md) · [调度边界](document/guides/await.md) |
| 文件与网络 | [文件](document/guides/files.md) · [网络](document/guides/network.md) |
| 源码调试 | [调试指南](document/guides/debugging.md) |
| 可编译示例 | [examples/](document/examples/README.md) |
| 设计分篇细则 | [impl/](document/impl/README.md) |

## 参与开发

修改前请先查阅 [语言使用指南](document/language/README.md) 与 [设计与实现](document/design.md)。新增功能应同步实现、回归测试与使用说明。

| 联系方式 | 信息 |
| --- | --- |
| QQ 群 | 588702081 |
| E-mail | little.c@roc.top |

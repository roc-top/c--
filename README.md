# The C-- Programming Language

C-- 是一门原生编译语言，提供类与模块、动态数组、GC、协程、结构化并发、异常处理和标准库。编译器直接生成目标机器码与目标文件，再调用发行链接器生成程序。

## 开始使用

- [从源码构建编译器](document/guides/build-from-source.md)：macOS、Linux、Windows 的依赖、构建、测试与发行包制作。
- [命令行用法](document/guides/command-line.md)：源码编译、项目目标、调试和移动打包。
- [入门教程](document/tutorial.md)：运行第一个程序并学习主要语法。
- [文档中心](document/README.md)：章节教程、语言参考和专题指南。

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

Linux、macOS、Windows 三个平台的 ARM64 均已在 GitHub Actions 原生 ARM64 运行器上完成全量回归与 `runtime` 重复压测，六端（三种系统 × x64/ARM64）HTTP 服务器集成探测亦全部通过；入口见 [arm64.yml](.github/workflows/arm64.yml)。无 ARM 硬件时可在 Intel 宿主机用 Docker/QEMU 复跑 Linux ARM64，见 [Linux ARM64 验收](test/arm64-linux/README.md)。

Windows 宿主暂不支持 MSVC；Windows ARM64 使用 MSYS2 CLANGARM64 工具链。构建成功、自动化测试通过和目标设备验收分别记录，不能相互替代。

目标程序当前支持桌面 macOS/Linux/Windows 的可执行文件（`--type=cli`，默认）以及目标文件（`--type=obj`）。Android/iOS/iPadOS 与移动打包尚未实现，`--platform=android|ios|ipados` 会报错。跨平台链接需要匹配目标的运行时、系统库和可在宿主执行的链接器；选择 `--platform` 不会自动下载这些资源。移动真机交互与 RISC-V 等架构的运行时验收仍有待办。

发行时分发 `cmake --install` 生成的完整目录，保留标准库和链接资源。普通用户编译源码不依赖仓库的 Python 脚本；移动打包仍需对应 SDK、JDK 和签名工具。详情见 [构建与发行指南](document/guides/build-from-source.md)。

## 文档导航

| 内容 | 入口 |
| --- | --- |
| 完整语言规则 | [语言参考](document/reference.md) |
| 模块、依赖与多目标配置 | [项目指南](document/guides/projects.md) |
| 原生代码、类型和外部调用 | [原生后端与运行时](document/guides/native-backend.md) |
| 异常、defer 与清理 | [异常指南](document/guides/exceptions.md) |
| go、await 与取消 | [并发指南](document/guides/await.md) |
| 文件与网络 | [文件指南](document/guides/files.md) · [网络指南](document/guides/network.md) |
| 源码断点与调试限制 | [调试指南](document/guides/debugging.md) |
| 可编译示例 | [示例目录](document/examples/) |
| IO 与标准库实现 | [IO 与 std 设计](design/io.md) |
| 开发工具 | [工具说明](tools/README.md) |
| 未完成能力与设备验证 | [待办清单](TODO.md) |

## 参与开发

修改前请先查阅当前语言规则和相关 [设计文档](design/)。新增功能应同步实现、回归测试与使用说明。

| 联系方式 | 信息 |
| --- | --- |
| QQ 群 | 588702081 |
| E-mail | little.c@roc.top |

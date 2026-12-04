# 从源码构建 c-- 编译器

[文档中心](../README.md) · [项目首页](../../README.md)

本文说明构建编译器本身、验证编译结果及制作发行包。所有构建命令均在源码根目录（含 `CMakeLists.txt`）执行。Windows/Linux 原生编译器构建已由使用者实机确认成功；这不代表所有自动化测试或移动端功能均已通过实机验收。

## 通用要求

| 构建宿主 | 工具链与依赖 | 编译器产物 |
| --- | --- | --- |
| macOS（Intel / Apple Silicon） | Apple Clang、macOS SDK、CMake 3.29+、Python 3 | `build-macos/c--` |
| Linux（GNU/glibc） | 支持 C++14 的 GCC 与标准库、GNU binutils、静态 C++/GCC 运行库、CMake 3.29+、Python 3 | `build-linux/c--` |
| Windows x64 | MSYS2 UCRT64 的 MinGW-w64 POSIX GCC、CMake 3.29+、Ninja、Python 3 | `build-windows/c--.exe` |

macOS/Linux 使用 C++14；Windows 宿主（x64 与 ARM64）使用 C++17 的文件系统支持，暂不支持 MSVC；Windows ARM64 需在 MSYS2 CLANGARM64 环境中构建。CMake 会试编译所需的 C++14 语言与标准库功能；Linux 还会检查 `libstdc++.a`、`libgcc.a`、`libgcc_eh.a`。仅安装新版 CMake 不能补齐旧编译器缺失的功能。

先检查工具版本：

```sh
cmake --version
python3 --version
```

每种宿主和工具链使用独立构建目录。更换系统或 GCC 后不要复用旧构建缓存。下面用 `-j 4` 限制并发；内存较少时可改为 `-j 2`。

## macOS

安装 Apple 命令行工具；已经安装可跳过：

```sh
xcode-select --install
```

使用 Homebrew 安装 CMake 和 Python：

```sh
brew install cmake python
```

确认 SDK 可用，再构建：

```sh
xcrun --show-sdk-path
cmake -S . -B build-macos -DCMAKE_BUILD_TYPE=Release
cmake --build build-macos -j 4
./build-macos/c-- --help
```

Intel Mac 与 M 系列 Mac 均使用上述命令，默认架构跟随构建环境。Apple Silicon 上应使用原生 ARM64 终端和工具链；需要另一架构时应另建构建目录，不能只更换汇编文件。默认最低 macOS 版本为 14.0。

运行回归测试、制作发行目录：

```sh
ctest --test-dir build-macos --output-on-failure
cmake --install build-macos --prefix dist/cminus-macos
./dist/cminus-macos/c-- --help
```

开发构建中的 SDK 路径可能是本机符号链接；分发时使用安装后的整个目录，不要直接复制开发构建目录。安装流程会收集链接器、动态库和 SDK 链接描述。

## Linux

当前发行资源流程使用 GNU/glibc 工具链。以下 Fedora 命令对应已完成构建验证的 Fedora 42 环境：

```sh
sudo dnf install -y gcc gcc-c++ make binutils cmake python3 libstdc++-static
```

Ubuntu/Debian 可安装基础依赖，但仓库中的 CMake 仍需满足 3.29+：

```sh
sudo apt update
sudo apt install -y build-essential binutils cmake python3
```

检查编译器及静态库；最后一条必须输出实际存在的完整路径，而不是只输出 `libstdc++.a`：

```sh
g++ --version
g++ -print-file-name=libstdc++.a
```

构建与验证：

```sh
cmake -S . -B build-linux -DCMAKE_BUILD_TYPE=Release
cmake --build build-linux -j 4
./build-linux/c-- --help
ctest --test-dir build-linux --output-on-failure
```

构建会自动生成当前架构的 Linux 运行时和链接资源。制作发行目录并压缩：

```sh
cmake --install build-linux --prefix dist/cminus-linux
tar -czf dist/cminus-linux.tar.gz -C dist cminus-linux
```

完整目录中包含 `c--`、标准库、目标链接器、启动文件和运行库。Linux 产物仍要求目标系统提供兼容的 glibc；在较新系统上构建成功不代表可以直接在旧版 CentOS 上运行。

### CentOS 7 等旧环境

CentOS 7 自带的 CMake 2.8/仓库中的 cmake3 3.17，以及 GCC 4.8，不能满足项目要求。需单独安装 CMake 3.29+，并启用较新的 GCC 与匹配标准库。已安装 Developer Toolset 11 时，可在当前终端执行：

```sh
source /opt/rh/devtoolset-11/enable
cmake --version
g++ --version
cmake -S . -B build-gcc11 -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER="$(command -v gcc)" \
  -DCMAKE_CXX_COMPILER="$(command -v g++)"
cmake --build build-gcc11 -j 4
```

旧版 SCL 仓库可能需要配置归档镜像；不要通过降低 `cmake_minimum_required` 或关闭测试绕过编译器能力要求。

## Windows 原生构建

使用 Windows 10 1903 或更新的 x64 系统，打开 **MSYS2 UCRT64** 终端，而非 MSYS 终端。安装依赖：

```sh
pacman -S --needed mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-cmake mingw-w64-ucrt-x86_64-ninja mingw-w64-ucrt-x86_64-python
```

确认工具来自 UCRT64 环境，例如 `which g++` 应指向 `/ucrt64/bin/g++`：

```sh
which g++ cmake python
cmake --version
g++ --version
```

在源码根目录构建：

```sh
cmake -S . -B build-windows -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-windows -j 4
./build-windows/c--.exe --help
```

构建会自动准备 Windows 运行时、启动文件、静态库、Windows 原生 `ld.exe` 和链接器需要的工具链 DLL。编译器自身静态链接 GCC/C++ 运行库。

运行 Windows 宿主冒烟测试；它覆盖发行目录搬移、中文及空格路径、标准库、生成并执行 EXE、重复覆盖输出、失败时保留旧产物和项目构建：

```sh
ctest --test-dir build-windows -R windows_host_regression --output-on-failure
```

此测试是验证步骤，不应将“构建成功”直接视为测试已通过。需要时可去掉 `-R windows_host_regression` 运行全部注册测试。

制作发行目录：

```sh
cmake --install build-windows --prefix dist/cminus-windows
```

在 PowerShell 中验证安装目录并压缩：

```powershell
.\dist\cminus-windows\c--.exe --help
Compress-Archive -Path .\dist\cminus-windows -DestinationPath .\dist\cminus-windows-x64.zip -Force
```

必须分发整个 `dist/cminus-windows`，保留 `std/` 与 `libcminus_rt.a`；仅复制 `c--.exe` 会丢失标准库和运行时。链接器使用系统自带的工具，发行包不附带链接器。发行后的普通源码编译无需安装 Python 或 GCC。

## 编译一个程序验证结果

将下面代码保存为源码根目录中的 `hello.c--`：

```cpp
int main() { return 0; }
```

macOS：

```sh
./build-macos/c-- hello.c-- -o hello
./hello
```

Linux：

```sh
./build-linux/c-- hello.c-- -o hello
./hello
```

Windows（MSYS2 UCRT64）：

```sh
./build-windows/c--.exe hello.c-- -o hello.exe
./hello.exe
```

未指定 `--platform` 时默认选择宿主平台：macOS 使用 Mach-O，Linux 使用 ELF，Windows 使用 COFF/PE，默认可执行文件名带 `.exe`。成功编译通常不输出信息。

## 原生构建与交叉编译的区别

在 Linux 上编译 Windows 应用，与构建 Windows 版编译器，是两件事：

- **Windows 应用**：Linux 编译器安装包具备 Windows 目标资源后，可运行 `c-- app.c-- --platform=windows --arch=x86_64 -o app.exe`。Linux 配置时会查找 `x86_64-w64-mingw32-g++-posix`，也可通过 `-DCMINUS_WINDOWS_CXX=/路径/编译器` 指定。
- **Windows 编译器**：Linux/macOS 安装 MinGW 后，可使用仓库的 CMake 工具链文件交叉构建 `c--.exe`：

```sh
cmake -S . -B build-windows-cross \
  -DCMAKE_TOOLCHAIN_FILE=cmake/windows-mingw-x64.cmake \
  -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF
cmake --build build-windows-cross -j 4
```

交叉构建只生成 Windows 编译器，不自动提供 Windows 原生发行链接资源。完整 Windows 发行包应按上文在 Windows 原生环境制作。Linux/macOS 链接器不能复制到 Windows 当作 `ld.exe` 使用。

macOS 上现有 Linux 资源准备脚本不能直接生成可用的 Linux 交叉链接资源；需要 Linux 目标时，可在相应架构的 Linux 主机、虚拟机或容器内构建。

Android/iOS 应用打包还需要对应 SDK、运行时、控制台桥和签名工具，不属于上述桌面编译器的基础构建依赖。

## 常见配置与构建错误

| 错误 | 处理方法 |
| --- | --- |
| CMake 版本低于 3.29 | 安装新版并检查 `which cmake` / `cmake --version`，Windows 检查是否位于 UCRT64 终端 |
| 缺少 C++14 功能或 `<shared_mutex>` | 升级编译器及匹配标准库，更换工具链后另建构建目录 |
| 缺少 `libstdc++.a` | Fedora 安装 `libstdc++-static`；其他系统安装所选工具链的静态库开发包 |
| Windows 出现 `realpath` / `readlink` / `locale_t` 未声明 | 确认已同步 Windows 适配源码，包含 `src/platform/Host.h`；在新目录重新配置 |
| 找不到系统链接器 | 按报错中的平台说明安装工具链（Linux 为 gcc/binutils 或 build-essential，macOS 为 `xcode-select --install`），确认 `cc`（Linux）或 `ld`（macOS）在 `PATH` 中 |
| macOS 提示运行库最低系统版本高于链接目标 | 统一 `CMAKE_OSX_DEPLOYMENT_TARGET`，重新配置并重编译运行时 |

`.cminus/native/` 是编译缓存，可删除后重新生成；不属于源码或编译器发行资源。项目的 `.cminus/packages/` 还可能保存依赖副本，删除后需重新准备相应依赖。

## Linux ARM64 本地模拟测试

Intel 宿主机可使用 Docker 的 ARM64/QEMU 环境，执行真实编译器与运行时测试。构建镜像、运行和代理配置见 [Linux ARM64 验收入口](../../test/arm64-linux/README.md)。构建目录与 x64 分离。Linux、macOS、Windows 三个平台的 ARM64 已由 GitHub Actions 原生 ARM64 运行器完成全量回归与稳定性复跑（见 `.github/workflows/arm64.yml`），本地 Docker/QEMU 方案仅用于无 ARM 硬件时的补充验证。

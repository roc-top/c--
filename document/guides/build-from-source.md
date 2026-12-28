# 从源码构建 c-- 编译器

[文档中心](../README.md) · [项目首页](../../README.md)

本文说明构建编译器本身、编译生成程序与制作发行包。所有构建命令均在源码根目录（含 `CMakeLists.txt`）执行。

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

未显式指定时 `CMAKE_BUILD_TYPE` 默认为 `RelWithDebInfo`；`CMINUS_WARNINGS` 默认开启编译器警告。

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

制作发行目录：

```sh
cmake --install build-macos --prefix dist/cminus-macos
./dist/cminus-macos/c-- --help
```

开发构建中的 SDK 路径可能是本机符号链接；分发时使用安装后的整个目录，不要直接复制开发构建目录。安装流程会收集链接器、动态库和 SDK 链接描述。

## Linux

当前发行资源流程使用 GNU/glibc 工具链。以下 Fedora 命令适用于 Fedora 42 环境：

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

构建：

```sh
cmake -S . -B build-linux -DCMAKE_BUILD_TYPE=Release
cmake --build build-linux -j 4
./build-linux/c-- --help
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

旧版 SCL 仓库可能需要配置归档镜像；不要通过降低 `cmake_minimum_required` 或放宽编译器能力检查绕过构建要求。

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

## 发行归档、校验与签名

`cmake --install build-<平台> --prefix dist/cminus-<平台>` 生成安装目录。常规压缩包可用 CPack 生成：

```sh
cpack --config build-macos/CPackConfig.cmake -B dist
cpack --config build-windows/CPackConfig.cmake -B dist
```

CPack 归档使用打包时的文件时间戳，适合本地验证。需要逐字节可复现的发行物时，使用仓库脚本。它固定条目顺序、所有者、权限与时间（`SOURCE_DATE_EPOCH`，未设置时为 0），并写出标准 SHA-256 校验清单：

```sh
python3 scripts/make-release.py \
  --input dist/cminus-windows \
  --name cminus-windows-x64 \
  --version 0.1.0 \
  --platform windows \
  --output dist/release
```

默认同时生成 `cminus-windows-x64.tar.gz` 与 `cminus-windows-x64.zip`，可用 `--formats zip` 或 `--formats tar.gz` 只生成一种；`--compression-level` 控制 deflate 级别。输出目录中的 `SHA256SUMS` 列出各归档的摘要，格式为 `<sha256>  <文件名>`。脚本拒绝符号链接，避免归档在解压后产生不同的目标路径。

发行包会一并准备 Android 运行时（找到 NDK 时）和 macOS 包中的 iOS 运行时（找到 Xcode 时）；配置时加 `-DCMINUS_MOBILE_RT=OFF` 可跳过移动运行时的交叉构建。

签名通过外部钩子接入选定工具，仓库不保存私钥或签名身份：

```sh
CMINUS_RELEASE_SIGN_HOOK=/path/to/sign.sh \
python3 scripts/make-release.py --input dist/cminus-macos --name cminus-macos-arm64 \
  --version 0.1.0 --platform macos --output dist/release --sign-manifest
```

钩子可以是可执行文件或 `.py` 脚本，接收归档（可加 `--sign-manifest`，再接收校验清单）作为命令行参数，并可从 `CMINUS_RELEASE_NAME`、`CMINUS_RELEASE_VERSION`、`CMINUS_RELEASE_PLATFORM` 读取本次发行信息。钩子把 `<归档>.sig`、`<清单>.asc` 等旁文件写在归档旁边；归档旁文件会自动加入 `SHA256SUMS`。例如使用环境变量指定 GPG 身份的钩子：

```sh
#!/bin/sh
set -eu
for artifact in "$@"; do
  gpg --batch --yes --detach-sign --armor \
    --local-user "${CMINUS_SIGN_KEY:?}" --output "${artifact}.asc" "${artifact}"
done
```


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

Android 可以用 `c-- --platform=android --type=app` 打成带控制台界面的 APK，见 [Android APK 打包](android-apk.md)；它需要 Android SDK、JDK 和已经准备好的 Android 运行时。iOS 的 `--type=app` 产出 IPA，并可改包信息、使用调用者提供的签名身份/provisioning profile 重签名或做 ad-hoc 签名，见 [iOS IPA 打包](ios-ipa.md)。构建桌面编译器时默认会尝试准备移动运行时，可用 `-DCMINUS_MOBILE_RT=OFF` 跳过。

## 常见配置与构建错误

| 错误 | 处理方法 |
| --- | --- |
| CMake 版本低于 3.29 | 安装新版并检查 `which cmake` / `cmake --version`，Windows 检查是否位于 UCRT64 终端 |
| 缺少 C++14 功能或 `<shared_mutex>` | 升级编译器及匹配标准库，更换工具链后另建构建目录 |
| 缺少 `libstdc++.a` | Fedora 安装 `libstdc++-static`；其他系统安装所选工具链的静态库开发包 |
| Windows 出现 `realpath` / `readlink` / `locale_t` 未声明 | 确认使用当前仓库源码并在 UCRT64 终端重新配置；Windows 适配分布在 `src/main.cpp`、`src/build/Project.cpp` 与 `src/runtime/Platform.h`，不要混用旧源码副本 |
| 找不到系统链接器 | 按报错中的平台说明安装工具链（Linux 为 gcc/binutils 或 build-essential，macOS 为 `xcode-select --install`），确认 `cc`（Linux）或 `ld`（macOS）在 `PATH` 中 |
| Windows 链接生成程序时出现大量 `std::__1` 未定义符号 | 生成程序使用的链接驱动与构建 c--/运行时的工具链不一致。若 c-- 用 CLANG64 构建，应使用 CLANG64 clang++ 链接；当前链接器会按构建编译器族选择，必要时设置 `CMINUS_WINDOWS_CXX`。 |
| macOS 提示运行库最低系统版本高于链接目标 | 统一 `CMAKE_OSX_DEPLOYMENT_TARGET`，重新配置并重编译运行时 |

`.cminus/native/` 是编译缓存，可删除后重新生成；不属于源码或编译器发行资源。项目的 `.cminus/packages/` 还可能保存依赖副本，删除后需重新准备相应依赖。

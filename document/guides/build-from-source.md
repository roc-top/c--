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

### 构建期质量门禁

构建配置里还有几个质量门禁相关选项；其中 `CMINUS_RUNTIME_SANITIZE` 会改变宿主运行时和生成程序链接参数，其余只影响编译器构建：

| 选项 | 默认 | 作用 |
| --- | --- | --- |
| `CMAKE_BUILD_TYPE` | `RelWithDebInfo` | 未显式指定时给出明确的优化 + 调试信息默认值，避免裸 `cmake -B build` 得到无优化且 `assert` 生效的构建 |
| `CMINUS_WARNINGS` | `ON` | 给编译器源文件打开 `-Wall -Wextra`，构建期暴露未使用变量、字段初始化顺序等问题 |
| `CMINUS_SANITIZE` | 空 | 为编译器主体及内部 IR 库插桩（测试工程中编译器目标直接包含 IR 源码），取值如 `address`、`undefined`、`thread` |
| `CMINUS_RUNTIME_SANITIZE` | 空 | 用 sanitizer 构建宿主 `libcminus_rt.a`，并让生成宿主程序的链接命令带同一组 `-fsanitize` 参数；取值如 `address`。生成的 C-- 源码本身不经过 clang 插桩 |

```sh
cmake -S test -B build-san -DCMINUS_SANITIZE=address,undefined
cmake --build build-san --target c-- -j 4
ASAN_OPTIONS=detect_leaks=0 ctest --test-dir build-san --output-on-failure \
  -R '^(src_|cli_|e2e_(objects|array_ops|strings|exceptions|tasks))'
```

`CMINUS_SANITIZE` 只插桩编译器，不会自动插桩生成的程序或语言运行时。`cminus_ir` 是独立静态库，根构建会单独传播同一组编译器 sanitizer 选项；否则 IR 向量/指令代码会漏检，还会造成 `container-overflow` 误报。

需要检查运行时 C++ 核心时，显式设置 `CMINUS_RUNTIME_SANITIZE=address`：

- 宿主 `libcminus_rt.a` 用 `-fsanitize=address` 构建；
- 编译器给生成的宿主程序链接命令补上同一组 `-fsanitize=address`；Linux 由系统 `cc`、Windows 由 MinGW/Clang 驱动接收，macOS 此时改走 `xcrun clang++`（`ld` 不认识 `-fsanitize`，未启用时仍直接调用 `ld`）；
- 编译器本体不被插桩，Android/iOS 交叉运行时也不随之改变；
- 生成的 C-- 源码由本项目后端直接翻译，**不经过 clang 插桩**。ASan 覆盖的是随程序链接的运行时 C++ 核心以及分配器/内存访问拦截，不是生成代码的每一帧。

```sh
cmake -S test -B build-gen-asan -DCMINUS_RUNTIME_SANITIZE=address
cmake --build build-gen-asan --target c-- cminus_rt -j 4
./test/run_generated_asan.sh
```

`test/run_generated_asan.sh` 会重新配置并编译、运行代表性生成程序；链接成功即证明生成程序的链接命令确实带有 sanitizer 参数：运行时缺少这组参数时，`libcminus_rt.a` 里的 `__asan_*` 引用会在链接阶段失败。

运行时的 sanitizer 门禁单独走 TSan/ASan 脚本：

- [test/run_gc_sanitizers.sh](../../test/run_gc_sanitizers.sh)：Heap/GC 核（remembered、old-skip、weak/finalizer）的 ASan 与 TSan 用例；
- [test/run_scheduler_sanitizers.sh](../../test/run_scheduler_sanitizers.sh)：Scheduler 的 C++ 任务/队列/stack map、默认 8 轮纯 C++ soak 与 C ABI atomic 并发 Scheduler 任务的 TSan 用例，并构建供 Linux CI 运行的 `runtime_test`；Linux CI 另跑 1000 轮 C++ soak。
- [test/run_runtime_asan_cases.sh](../../test/run_runtime_asan_cases.sh)：Linux/Windows/macOS 运行时 C++ 核心 ASan，运行 59 个 GC/Scheduler/C ABI/stack map/语言栈边界用例；脚本末尾的运行控制用例验证 macOS 的 `use_sigaltstack=0` 规避没有关闭真实越界报告。
- [test/run_generated_asan.sh](../../test/run_generated_asan.sh)：用 ASan 运行时构建并运行代表性生成 C-- 程序，覆盖生成程序链接路径；macOS 同样使用上面的 `use_sigaltstack=0` 规避选项。
- [test/run_windows_tsan_probe.sh](../../test/run_windows_tsan_probe.sh)：在 Windows 上逐个探测已安装的 Clang/GCC 驱动是否真的能编译、链接并运行 TSan；缺少 TSan 时打印明确的 `SKIP` 与工具链原因，`--require` 可把缺失变成失败。

Windows 11 x64 / MSYS2 CLANG64 上完整 440 项测试已通过，编译器 ASan、运行时 C++ 核心 ASan（59 个 `runtime_cases` 用例）和生成程序 ASan 均已接入 CI。MSYS2/Clang 当前没有可用 TSan 路径：Clang 对 Windows 目标直接拒绝 `-fsanitize=thread`，MinGW GCC/ld 则缺少 `libtsan`；`test/run_windows_tsan_probe.sh` 和 CI 的 `windows-tsan-probe`（CLANG64 与 UCRT64）会显式记录这一限制。

CI 的 [.github/workflows/sanitizers.yml](../../.github/workflows/sanitizers.yml) 在 macOS、Ubuntu 24.04 / GCC 13 和 Windows 2022 / MSYS2 CLANG64 上运行编译器 ASan/UBSan、运行时 C++ ASan、生成程序 ASan 和运行时 TSan 门禁。Linux/macOS 还运行 Heap/GC 与 Scheduler/atomic 的 ASan/TSan、逐用例独立进程 TSan 矩阵和 1000 轮纯 C++ soak；Windows 还运行运行时 C++ 核心 ASan（59 个 `runtime_cases` 用例）和生成程序 ASan。完整 `runtime_test` 在 TSan 下会触发工具自身 `DEADLYSIGNAL`（累计运行边界），只作诊断，不作为必需门禁；Linux TSan 门禁覆盖 56 个 `runtime_cases`，排除 `edgeMigration`、语言栈 `sched_soak` 和 `sched_cancel_crowd`；macOS 覆盖 53 个 `runtime_cases`，额外排除 `gc_per_g_parking`、`sched_event_waiters`、`sched_soak`、`stackful_nested` 和 `stackful_capacity_queue`。这些边界由常规/压力构建和 ASan/UBSan 覆盖。Apple Clang 16 的 TSan 在 macOS 上仍有工具内部不稳定。macOS 的完整运行时 ASan 矩阵通过 `ASAN_OPTIONS=detect_leaks=0:halt_on_error=1:use_sigaltstack=0` 规避 Apple ASan 与自定义语言栈/信号抢占的工具内部错误，已接入 CI。Windows 目前没有 TSan 路径，探测脚本会明确报告不可用；生成的 C-- 源码仍不经过 clang 插桩。Linux 另有 `stack-map-linux` job 运行 `test/bench/run_fanout_bench.py`，以 depth 8/8 worker 检查 `max-maps <= 1000`、`max-rss-mb <= 256`；depth 9（1/4 worker）检查 `max-rss-mb <= 600`，depth 10（8 worker）检查 `max-rss-mb <= 2100`，防止语言栈、任务控制块、映射或大页 RSS 回归。第一阶段结果见[生产化加固记录](../prod-hardening-2026-12-23.md)，Linux 跨平台阶段见[第二阶段记录](../prod-hardening-phase2-2026-12-23.md)。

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

运行已注册测试，确认发行目录、标准库和链接资源可用：

```sh
ctest --test-dir build-windows --output-on-failure
```

此测试是验证步骤，不应将“构建成功”直接视为测试已通过。Windows 上 `c-- build`、项目构建和直接编译的测试与 macOS/Linux 使用同一套注册；项目构建测试还需要 `PATH` 中有 `curl`、`tar` 和 `openssl`，MSYS2 中可安装 `curl`、`tar`、`openssl`。Windows 回归由 [.github/workflows/windows.yml](../../.github/workflows/windows.yml) 执行。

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

推送 `v*` 标签时，[.github/workflows/release.yml](../../.github/workflows/release.yml) 在 Linux、macOS 和 Windows 上生成这类桌面发行归档与 `SHA256SUMS` 并作为 CI 产物上传；三个任务都会用安装后的编译器构建 Android APK 冒烟，macOS 任务还生成 iOS IPA 冒烟并运行 iOS 模拟器冒烟；[.github/workflows/windows.yml](../../.github/workflows/windows.yml) 还覆盖 Windows 全量回归、安装/CPack 与 Windows 发行归档。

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

Android 可以用 `scripts/package-android.py` 打成带控制台界面的 APK，见 [Android APK 打包](android-apk.md)；它需要 Android SDK、JDK 和已经准备好的 Android 运行时。iOS 的 `--type=app` 产出无窗口 `.app`，`scripts/package-ios.py` 可以改包信息、使用调用者提供的签名身份/provisioning profile 重签名或做 ad-hoc 签名并生成 IPA，见 [iOS IPA 打包](ios-ipa.md)。构建桌面编译器时默认会尝试准备移动运行时，可用 `-DCMINUS_MOBILE_RT=OFF` 跳过。`Scheduler.h` 的 `pthread_t`/`uintptr_t` 转换已修复：Android arm64/x86_64、iOS arm64 与两个 iOS 模拟器运行时都能在本机 NDK/Xcode 上构建；发行归档现在会把已构建的 Android/iOS 运行时静态库放入 `rt/`，并用 Android arm64/x86_64 与 iOS arm64 交叉链接冒烟确认可用。但 iOS 真机/发行验收、Android 自定义 UI 与真机验收仍未完成。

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

## ARM64 回归

完整回归与稳定性复跑由 [.github/workflows/arm64.yml](../../.github/workflows/arm64.yml) 在 GitHub Actions 原生 ARM64 运行器上完成（Linux、macOS、Windows 可分别选择）。本机请在对应架构主机或交叉工具链上构建并跑 e2e；仓库不再附带 Unicorn 模拟器脚本。

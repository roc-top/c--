# Android APK 打包

`scripts/package-android.py` 可以把一个 C-- 程序打成可安装的 APK，并在其中提供一个简单的控制台界面：显示程序的 stdout/stderr，把输入发送到 stdin，程序退出后显示退出码。

## 前提

- 编译器构建时启用了移动运行时（`-DCMINUS_MOBILE_RT=ON`），并且找到 Android NDK；编译器目录下需要有 `rt/android-arm64/libcminus_rt.a` 与 `rt/android-x86_64/libcminus_rt.a`。
- 本机安装了 Android SDK（`aapt2`、`d8`、`zipalign`、`apksigner`）和 JDK（`javac`、`keytool`）。Android SDK 可用 `ANDROID_HOME` / `ANDROID_SDK_ROOT` 指定。
- Python 3。

## 打包

```sh
python3 scripts/package-android.py \
  --compiler build/c-- \
  --source hello.c-- \
  --output hello.apk \
  --package org.example.hello \
  --label "Hello C--"
```

默认生成同时包含 `arm64-v8a` 与 `x86_64` 的 universal APK。只打包一个 ABI 可加 `--arch arm64` 或 `--arch x86_64`。

脚本会：

1. 用 `c-- --type=cli --platform=android --arch=...` 生成 Android PIE 可执行文件。
2. 把它放进 `lib/<abi>/libcminus_program.so`。Android 10 及以上只允许应用从 APK 自带的 native library 目录执行二进制文件；APK 使用 `android:extractNativeLibs="true"`，安装时由系统解压到 `ApplicationInfo.nativeLibraryDir`。
3. 编译内置的 Java 控制台 Activity，生成 `classes.dex`。
4. 生成清单，用 `aapt2`、`zipalign`、`apksigner` 完成 APK 与签名。

Activity 启动程序时设置 `CMINUS_STDIO_LINE_BUFFERED=1`，让经管道输出的 stdout 按行刷新；不带换行的提示仍需程序自己 flush。

脚本会检查 Android 可执行文件的 `PT_LOAD` 对齐为至少 16 KiB。编译器自本版本起在 Android 链接时传入 `-Wl,-z,max-page-size=16384`，以兼容 Android 15 的 16 KiB 页大小设备。

## 签名

不传 `--keystore` 时使用 Android debug keystore（不存在时自动生成），适合本机和模拟器验证，不适合发布。

发布时传入自己的 keystore：

```sh
CMINUS_ANDROID_KS_PASS=... CMINUS_ANDROID_KEY_PASS=... \
python3 scripts/package-android.py \
  --compiler build/c-- --source hello.c-- --output hello-release.apk \
  --package org.example.hello \
  --keystore release.keystore --key-alias release
```

也可以使用 `--ks-pass` / `--key-pass`，但建议通过环境变量提供密码，避免出现在进程参数中。`--key-pass` 未设置时与 keystore 密码相同。

## 模拟器冒烟

可用 `test/ci/android_emulator_smoke.py` 自动验证已配置的 AVD：

```sh
python3 test/ci/android_emulator_smoke.py \
  --compiler build/c-- \
  --source test/ci/mobile_smoke.c-- \
  --expect "mobile smoke"
```

脚本默认使用名为 `cminus` 的 AVD（可用 `--avd` 指定，或通过 `CMINUS_ANDROID_AVD` 设置），必要时以无窗口模式启动模拟器，构建并安装 APK，启动 Activity，再从 UI 层级确认输出。它可以和 GitHub CI 并行在本地运行，不属于 GitHub workflow。

## 限制

- 目前支持单个 C-- 源文件入口，还没有接入 `c-- build` 的项目目标。
- APK 使用内置控制台界面，不支持自定义 Android Activity/布局；没有图标、Gradle 工程、Play Store 元数据或上传流程。
- 默认目标 SDK 为 35，最低为 24；可通过 `--min-sdk`、`--target-sdk` 调整。
- 当前已验证 x86_64 API 35 模拟器上的构建、安装、启动、输出和退出码；arm64 真机与 16 KiB 页大小设备仍需要实机验收。
- stdin 经过管道转发；交互式程序的终端能力（颜色、终端尺寸、信号）不是完整终端模拟。

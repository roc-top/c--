# Android APK 打包

`c-- --platform=android --type=app` 可以把一个 C-- 程序打成可安装的 APK，并在其中提供一个简单的控制台界面：显示程序的 stdout/stderr，把输入发送到 stdin，程序退出后显示退出码。

打包由编译器自己完成，不再需要 Python 脚本。

## 前提

- 编译器构建时启用了移动运行时（`-DCMINUS_MOBILE_RT=ON`），并且找到 Android NDK；编译器目录下需要有 `rt/android-arm64/libcminus_rt.a` 与 `rt/android-x86_64/libcminus_rt.a`。
- 本机安装了 Android SDK（`aapt2`、`d8`、`zipalign`、`apksigner`）和 JDK（`javac`、`keytool`）。Android SDK 用 `ANDROID_HOME` / `ANDROID_SDK_ROOT` 指定。真机/模拟器验收还需要 SDK 的 `platform-tools`（`adb`）和 `emulator`。

## 打包

包名、显示名、版本、图标和签名写在项目 `config.json` 的 `package` 中：

```json
{
  "package": {
    "id": "org.example.hello",
    "label": "Hello C--",
    "version": "1.2.0",
    "build": "42",
    "icon": "icon.png",
    "android": {
      "minSdk": 24,
      "targetSdk": 35
    }
  }
}
```

```sh
./build/c-- --platform=android --arch=all --type=app hello.c-- -o hello.apk
```

默认 `--arch=all` 会生成同时包含 `arm64-v8a` 与 `x86_64` 的 universal APK。只打包一个 ABI 可写 `--arch=arm64` 或 `--arch=x86_64`。

编译器会：

1. 按目标 ABI 生成 Android PIE 可执行文件。
2. 把它放进 `lib/<abi>/libcminus_program.so`。Android 10 及以上只允许应用从 APK 自带的 native library 目录执行二进制文件；APK 使用 `android:extractNativeLibs="true"`，安装时由系统解压到 `ApplicationInfo.nativeLibraryDir`。
3. 编译内置的 Java 控制台 Activity，生成 `classes.dex`。
4. 生成清单，用 `aapt2`、`zipalign`、`apksigner` 完成 APK 与签名。

Activity 启动程序时设置 `CMINUS_STDIO_LINE_BUFFERED=1`，让经管道输出的 stdout 按行刷新；不带换行的提示仍需程序自己 flush。

编译器会检查 Android 可执行文件的 `PT_LOAD` 对齐为至少 16 KiB。Android 链接时会传入 `-Wl,-z,max-page-size=16384`，以兼容 Android 15 的 16 KiB 页大小设备。

没有界面、只想用 `adb` 跑命令行程序时，继续用 `--type=cli`，不必打 APK。

## 签名

`package.android` 未写 `keystore` 时使用 Android debug keystore（不存在时自动生成），适合本机和模拟器验证，不适合发布。

发布时在配置里写自己的 keystore，密码走环境变量：

```json
{
  "package": {
    "id": "org.example.hello",
    "label": "Hello C--",
    "android": {
      "keystore": "release.keystore",
      "keyAlias": "release"
    }
  }
}
```

```sh
CMINUS_ANDROID_KS_PASS=... CMINUS_ANDROID_KEY_PASS=... \
./build/c-- --platform=android --arch=arm64 --type=app \
  hello.c-- -o hello-release.apk
```

`CMINUS_ANDROID_KEY_PASS` 未设置时与 keystore 密码相同。

## 发行签名冒烟

`test/ci/android_signing_smoke.py` 用一次性生成的临时 release keystore，让编译器走完整的发行签名路径：构建 arm64 APK，用 `apksigner` 确认 v2/v3 签名，并核对签名证书的 DN 与 SHA-256 确实来自临时密钥。临时 keystore 和密码随后删除；它证明签名路径可用，不替代正式发行密钥，也不读取生产凭据。

```sh
python3 test/ci/android_signing_smoke.py \
  --compiler build/c-- \
  --source test/ci/mobile_smoke.c-- \
  --arch arm64 \
  --output dist/android-release-smoke.apk
```

发行 CI 的 Linux/macOS/Windows 任务都会运行该检查，并上传签名后的 APK 冒烟产物。正式发行仍需要自行准备生产 keystore、alias 与密码；仓库不包含证书、密钥库或密码。

## 真机与模拟器验收

`test/ci/android_emulator_smoke.py` 让编译器构建 APK、安装到设备，并从 UI 层级确认输出。`--serial` 接受任何在线 Android 设备（真机或模拟器）的 `adb` serial；显式指定 serial 时脚本不会启动模拟器，也不会改选其他真机。省略 `--serial` 时才使用已运行的模拟器，或启动 `--avd` / `CMINUS_ANDROID_AVD` 指定的 AVD（默认 `cminus`）；此时不会自动选择真机。

```sh
python3 test/ci/android_emulator_smoke.py \
  --compiler build/c-- \
  --source test/ci/mobile_smoke.c-- \
  --serial 0011223344556677 \
  --arch arm64 \
  --expect "mobile smoke" \
  --require-page-size 16384
```

安装前脚本会打印机型、API 级别、ABI 列表、内核页大小以及设备是模拟器还是真机。请求的 ABI 不在设备支持列表，或指定了 `--require-page-size` 而设备页大小不匹配时，脚本会在安装前明确失败。

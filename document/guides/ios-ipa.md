# iOS .app 与 IPA 打包

`c-- --type=app --platform=ios --arch=arm64` 会生成一个无窗口的 `.app`，默认做 ad-hoc 签名。`scripts/package-ios.py` 可以在不修改原始 `.app` 的前提下改包信息、重新签名并生成 `.ipa`。

## 生成并打包

```sh
./build/c-- --type=app --platform=ios --arch=arm64 --no-debug-info \
  hello.c-- -o Hello.app

python3 scripts/package-ios.py \
  --app Hello.app \
  --output Hello.ipa \
  --bundle-id org.example.hello \
  --version 1.2.0 \
  --build 42 \
  --display-name "Hello C--"
```

脚本会：

1. 把 `.app` 复制到临时目录的 `Payload/<App>.app`。
2. 按参数改写 `Info.plist` 的 `CFBundleIdentifier`、`CFBundleShortVersionString`、`CFBundleVersion` 和显示名。
3. 重新签名并校验 `.app`。
4. 用 ZIP 容器写入 `Payload/`，生成 `.ipa`。

没有 `--identity` 时使用 ad-hoc 签名，只适合检查包结构或在模拟器工作流中处理，不能作为真机发行包。

## 发行签名

需要 macOS 上的 Apple 签名身份（证书在钥匙串中）和匹配的 `.mobileprovision`：

```sh
python3 scripts/package-ios.py \
  --app Hello.app --output Hello.ipa \
  --identity "Apple Distribution: Example Corp (TEAMID)" \
  --provisioning-profile Hello.mobileprovision \
  --timestamp
```

- `--provisioning-profile` 会复制为 `.app/embedded.mobileprovision`，并从 profile 的 `Entitlements` 生成签名用的 entitlements；`--entitlements` 可显式覆盖。
- 脚本会检查 profile 的 `application-identifier`（含通配符）与 `CFBundleIdentifier` 是否匹配。证书、描述文件、Team ID、App Store Connect 权限和密码都由调用者管理，不存入仓库。
- 发行/上架通常需要 `--timestamp`；它需要网络访问 Apple 时间戳服务。
- App Store 上传、TestFlight、公证（iOS 分发不使用 macOS 公证流程）和真机/模拟器上的运行时验收不在脚本范围内。

## 限制

- 目前生成的是无窗口的 `.app`，没有 iOS UI、图标、资源目录或 Xcode 工程；测试目标仍是编译器生成的控制台式程序入口。
- IPA 只做打包/重签名；没有 `xcodebuild archive`、App Store Connect API 上传或自动 provisioning。
- 模拟器目标应使用 `--platform=ios-simulator` 并另外用 `simctl` 安装，IPA 主要面向真机/分发打包。

## 模拟器冒烟

可用 `test/ci/ios_simulator_smoke.py` 自动验证模拟器路径：

```sh
python3 test/ci/ios_simulator_smoke.py \
  --compiler build/c-- \
  --source test/ci/mobile_smoke.c-- \
  --expect "mobile smoke"
```

脚本按宿主架构构建 `ios-simulator` `.app`，启动一个可用的 iPhone 模拟器，安装并通过 `simctl launch --console` 检查输出。发行工作流的 macOS 任务会运行同一检查。

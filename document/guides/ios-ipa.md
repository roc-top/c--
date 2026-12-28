# iOS IPA 打包

`c-- --type=app --platform=ios --arch=arm64` 会直接生成 IPA。编译器先打出无窗口 `.app`，再改包信息、签名，并写入 `Payload/`。

## 生成并打包

包名、显示名、版本、图标和签名写在项目 `config.json` 的 `package` 中：

```json
{
  "package": {
    "id": "org.example.hello",
    "label": "Hello C--",
    "version": "1.2.0",
    "build": "42",
    "icon": "icon.png"
  }
}
```

```sh
./build/c-- --type=app --platform=ios --arch=arm64 --no-debug-info \
  hello.c-- -o Hello.ipa
```

编译器会：

1. 生成无窗口 `.app`。
2. 把 `.app` 放到临时目录的 `Payload/<App>.app`。
3. 按 `package` 改写 `Info.plist` 的 `CFBundleIdentifier`、`CFBundleShortVersionString`、`CFBundleVersion` 和显示名；有图标时写入 `AppIcon.png`。
4. 重新签名并校验 `.app`。
5. 用 ZIP 容器写入 `Payload/`，生成 `.ipa`。

没有 `package.ios.identity` 时使用 ad-hoc 签名，只适合检查包结构或在模拟器工作流中处理，不能作为真机发行包。

## 发行签名

需要 macOS 上的 Apple 签名身份（证书在钥匙串中）和匹配的 `.mobileprovision`：

```json
{
  "package": {
    "id": "org.example.hello",
    "ios": {
      "identity": "Apple Distribution: Example Corp (TEAMID)",
      "provisioningProfile": "Hello.mobileprovision",
      "timestamp": true
    }
  }
}
```

```sh
./build/c-- --type=app --platform=ios --arch=arm64 \
  hello.c-- -o Hello.ipa
```

- `package.ios.provisioningProfile` 会复制为 `.app/embedded.mobileprovision`，并从 profile 的 `Entitlements` 生成签名用的 entitlements；`package.ios.entitlements` 可显式覆盖。
- 编译器会检查 profile 的 `application-identifier`（含通配符）与 `CFBundleIdentifier` 是否匹配。证书、描述文件、Team ID、App Store Connect 权限和密码都由调用者管理，不存入仓库。
- 发行/上架通常需要 `package.ios.timestamp`；它需要网络访问 Apple 时间戳服务。
- 编译器只负责打包与重签名，不安装或运行 app。模拟器验收见 `test/ci/ios_simulator_smoke.py`，真机验收见下一节；App Store 上传、TestFlight 和公证（iOS 分发不使用 macOS 公证流程）不在当前范围内。

## 真机验收

`test/ci/ios_device_smoke.py` 把构建、签名和真机运行串起来：用调用者提供的签名身份和 provisioning profile 写入临时 `config.json`，让编译器生成并签名 IPA，解包后通过 `xcrun devicectl device install app` 安装，再用 `xcrun devicectl device process launch --console` 启动并检查控制台输出。devicectl 支持时会加 `--terminate-existing`；`--timeout` 控制等待输出的时间。

```sh
python3 test/ci/ios_device_smoke.py \
  --compiler build/c-- \
  --source test/ci/mobile_smoke.c-- \
  --device "<devicectl identifier/UDID/设备名>" \
  --bundle-id org.example.hello \
  --identity "Apple Development: ... (TEAMID)" \
  --provisioning-profile Hello.mobileprovision \
  --expect "mobile smoke"
```

可选的 `--version`、`--build`、`--display-name`、`--entitlements`、`--timestamp` 会写入临时项目的 `package` 配置。

前置条件都是调用者的外部资产，不存入仓库：

- macOS 和 Xcode；需要 `xcrun devicectl`（Xcode 15 或更新），并且 Xcode 能支持设备的 iOS 版本。
- 钥匙串中已安装 `--identity` 对应的 Apple 签名证书；脚本用 `security find-identity -v -p codesigning` 预先检查。
- `--provisioning-profile` 与 app 的 bundle id、Team 和测试设备匹配，未过期并包含该设备。
- 设备已与这台 Mac 配对，开机解锁并信任本机，已开启开发者模式，在 CoreDevice 中可用（`xcrun devicectl list devices` 显示 tunnel 为 connected 且 Developer Disk Image 服务可用）。

脚本在构建前检查上述前置条件；缺少 macOS/devicectl、签名身份、描述文件，设备未连接/不可用，或设备报告 DDI 不可用（常见于 Xcode 不支持设备 iOS 版本）时会明确失败，不会退回 ad-hoc 签名。该脚本是本地真机验收工具，不属于 GitHub workflow；仓库不包含可用的证书、描述文件或已连接设备，因此不声称真机验收已经运行。

## 限制

- 目前生成的是无窗口应用，没有 iOS UI、资源目录或 Xcode 工程；图标可通过 `package.icon` 放入 PNG。目前目标是编译器生成的控制台式程序入口。
- IPA 只做打包/重签名；没有 `xcodebuild archive`、App Store Connect API 上传或自动 provisioning。
- 模拟器目标应使用 `--platform=ios-simulator`。模拟器安装仍使用 IPA 里的 `.app`，由验收脚本解包后交给 `simctl`。

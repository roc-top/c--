# 模块、依赖与项目构建

[文档中心](../README.md) · [发行与平台说明](../../README.md) · [import 语法](../language/02-functions-modules.md) · [包与 Hub 实现](../impl/package.md) · [项目配置设计](../impl/project-build.md)

`c-- build`、`config.json` 与项目依赖在 macOS、Linux 和 Windows 上均可用。Windows 上内部路径统一使用 `/`，配置中的 `\` 也可识别；目标默认输出为 `build/bin/<目标名>.exe`。Windows 直接从入口文件编译时也会按目标加载依赖包。远端 Hub 拉取与清单签名校验需要 `PATH` 中有 `curl`、`tar` 和 `openssl`。

## 项目根与导入

入口向上最近的 config.json 定义项目根；没有配置时入口目录为根。build 从当前目录向上找配置。无论入口位于哪个子目录，import common.math 都对应项目根下的 common/math.c--。

import common.math; 引入公开成员；as math 建立限定别名；{add,square as squared} 选择或改名；{...,square as squared} 展开其余公开成员。private 不可导入，导入不自动重新导出依赖，循环导入拒绝。同一模块别名不复制状态。

## 配置

```json
{
  "defaultTarget": "app",
  "targets": {
    "app": {
      "entry": "app.c--",
      "args": "--platform=linux --arch=x86_64 -o build/bin/app",
      "dependencies": {
        "shared": { "path": "../shared" }
      }
    },
    "report": {
      "entry": "report.c--",
      "args": "--type=obj -o build/obj/report.o"
    }
  }
}
```

顶层允许 `defaultTarget`、`targets` 与 `package`。目标只有三个字段：

| 字段 | 说明 |
| --- | --- |
| `entry` | 必填，入口源文件，相对项目根 |
| `args` | 编译选项字符串，与直接编译的选项相同，不含源文件 |
| `dependencies` | 该目标的依赖 |

严格 JSON，不写注释、尾逗号或重复键。其他字段（例如 `output`、`platform`、`link`、`type`、`check`）会报未知字段。

应用包的包名、显示名、版本、图标和签名写在顶层 `package` 中，不写进命令行或 `args`：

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
      "targetSdk": 35,
      "keystore": "release.keystore",
      "keyAlias": "release"
    },
    "ios": {
      "identity": "Apple Distribution: Example Corp (TEAMID)",
      "provisioningProfile": "Hello.mobileprovision",
      "timestamp": true
    }
  },
  "targets": {
    "android": {
      "entry": "app.c--",
      "args": "--platform=android --arch=all --type=app"
    }
  }
}
```

`package.icon` 是相对项目根的 PNG。Android 发行密码用环境变量 `CMINUS_ANDROID_KS_PASS` / `CMINUS_ANDROID_KEY_PASS`。直接编译 `--type=app` 时，也会读取入口向上找到的 `config.json` 里的 `package`。

`args` 按空白切分，每个词必须是选项。选项含义与 `c--` 直接编译相同：`--type=cli|obj|app`、`--check`、`--safepoints=poll|always`、`-o 路径`、`--platform=windows|linux|macos|android|ios|ios-simulator`、`--arch=x86_64|arm64`、`--feature=名字`、`--link=文件`。`-o` 与 `--link` 的路径相对项目根。`--type=app` 用于 Android 和 iOS：Android 打 APK，iOS 打 IPA。Android 命令行程序用 `--type=cli`。预留选项（如 `--type=desktop`）加载或构建时报“尚未实现”。

```sh
c-- build app
c-- build report app
c-- build --all
c-- build --config=ci.json app
c-- app.c--                 # 直接编译，不读取目标的 args
```

`c-- build` 只接受 `--all`、目标名与 `--config=路径`。编译选项不能写在命令行，需要写到目标的 `args` 中；多目标不能共用同一个输出路径。配置、`cminus.lock` 和远端版本清单使用同一 JSON 解析器，嵌套上限为 256 层，超限会报位置明确的错误而不是耗尽编译器栈。

直接编译时 `-o` 与 `--link` 相对当前目录。输出不得冲突或覆盖源码、配置、锁及链接输入。

## 依赖

path 相对于声明配置目录，version 从本地 Hub 精确目录解析，二选一。导入写 @shared.module；std 为保留包。递归闭包中同名包必须统一来源和版本。本地 Hub 缺该版本时自动从远端注册表拉取，先验证版本清单的 detached 签名与受信任公钥，再校验归档 SHA-256（默认 https://cminus.roc.top/，可用 CMINUS_HUB_URL 覆盖；公钥由 `CMINUS_HUB_PUBKEY_FILE` 或发行包的 `std/hub-public.pem` 提供）。锁文件快照可用时仍可离线构建；版本范围求解尚未实现。

提交 config.json 与 cminus.lock，忽略 .cminus 生成缓存。锁校验阻止已锁定版本悄悄改内容；path 源码变化后更新快照。缓存不是源码的人工编辑入口。

## 平台与选项

目标平台与架构通过 `--platform`、`--arch` 指定（或写在目标的 `args` 中）。可用组合以当前编译器 `c-- --help` 与项目 README 为准；目标资源和链接器需要另行准备。`--type=obj` 只产出目标文件，完整链接另需对应工具与运行时。

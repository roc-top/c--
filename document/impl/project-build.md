# 项目配置与 build

| 地位 | 内容 |
| --- | --- |
| 设计 | `config.json` 的结构、目标字段与 `args`、依赖解析、`cminus.lock`，以及 `build` 子命令的选择规则 |

包名与 `import` 的语法见 [package.md](package.md)。本文只规定项目配置和构建。

## 核心约定

- 目标只有三个字段：`entry`、`dependencies`、`args`。
- `args` 是一段字符串，内容与直接编译的选项集合相同（不含源文件）。
- 没有字段与 `args` 的合并；每个编译选项只在 `args` 中出现一次。
- 应用包名、显示名、版本、图标和签名写在顶层 `package`，不进入命令行或 `args`。
- `c-- build` 只接受 `--all`、目标名与 `--config=路径`。

## 项目根

项目根是最近一层包含 `config.json` 的祖先目录。

- `build` 从当前目录开始向上查找；`--config` 只改变读取的配置文件，不改变项目根。
- 直接编译源文件时，从入口文件所在目录开始向上查找。
- 找不到 `config.json` 时，项目根为入口文件所在目录，此时不存在目标与依赖。

`import a.b` 从项目根查找 `a/b.c--`。依赖包的内部导入从该包的根查找。

## config.json

配置文件是严格 JSON：不允许注释、尾逗号和重复键。顶层只允许 `defaultTarget`、`targets` 与 `package`，其他键报错。

```json
{
  "defaultTarget": "app",
  "targets": {
    "app": {
      "entry": "app.c--",
      "args": "--platform=linux --arch=x86_64 -o build/bin/app",
      "dependencies": {
        "json": { "version": "1.2.0" }
      }
    },
    "obj": {
      "entry": "app.c--",
      "args": "--type=obj -o build/obj/app.o"
    },
    "report": {
      "entry": "report.c--",
      "dependencies": {
        "shared": { "path": "../shared" }
      }
    }
  }
}
```

| 键 | 说明 |
| --- | --- |
| `defaultTarget` | 未指定目标名时使用的目标，必须存在于 `targets` 中 |
| `targets` | 目标表，键为目标名 |
| `package` | 应用包信息，见下文 |

目标名不能为空、`.`、`..`，也不能包含 `/`、`\` 或换行。

### package

`--type=app` 的包名、显示名、版本、图标和签名从这里读取。直接编译与 `c-- build` 都使用同一份配置。路径相对项目根。

| 字段 | 类型 | 说明 |
| --- | --- | --- |
| `id` | 字符串 | Android 包名或 iOS `CFBundleIdentifier`，默认 `org.cminus.app` |
| `label` | 字符串 | 显示名 |
| `version` | 字符串或数字 | Android `versionName` 或 iOS 短版本号，默认 `1.0` |
| `build` | 字符串或数字 | Android `versionCode` 或 iOS `CFBundleVersion`，默认 `1` |
| `icon` | 字符串 | PNG 图标路径 |
| `android.minSdk` | 正整数 | 默认 24 |
| `android.targetSdk` | 正整数 | 默认 35 |
| `android.keystore` | 字符串 | 发行 keystore；省略则用 debug keystore |
| `android.keyAlias` | 字符串 | keystore 密钥别名 |
| `ios.identity` | 字符串 | 签名身份；省略则 ad-hoc |
| `ios.provisioningProfile` | 字符串 | `.mobileprovision` |
| `ios.entitlements` | 字符串 | 显式 entitlements |
| `ios.timestamp` | 布尔 | 发行签名请求时间戳 |

Android SDK 用 `ANDROID_HOME` / `ANDROID_SDK_ROOT`。发行 keystore 密码用 `CMINUS_ANDROID_KS_PASS` / `CMINUS_ANDROID_KEY_PASS`，不写进配置文件。

### 目标字段

| 字段 | 类型 | 说明 |
| --- | --- | --- |
| `entry` | 字符串 | 必填，入口源文件，相对项目根 |
| `args` | 字符串 | 编译选项，见下文；缺省为空 |
| `dependencies` | 对象 | 该目标的依赖，见下文 |

出现其他字段（例如 `output`、`arch`、`platform`、`link`、`type`、`check`）直接报未知字段。

### args

`args` 的选项与直接编译相同，按空白切分；每个词必须以 `-` 开头，源文件由 `entry` 指定，因此 `args` 中不能出现位置参数。

| 选项 | 说明 |
| --- | --- |
| `--type=obj\|static\|shared\|cli\|app` | 产物类型，默认 `cli`；组合规则见 [构建目标设计](build-targets.md) |
| `--check` | 只做前端检查，不生成产物 |
| `-o 路径` | 输出路径，相对项目根 |
| `--platform=macos\|linux\|windows\|android\|ios\|ios-simulator\|web` | 运行平台，默认宿主 |
| `--arch=x86_64\|arm64` | 原生架构；宿主构建默认宿主架构，跨平台原生目标显式指定，Web 省略 |
| `--link=文件` | 额外的目标文件或静态库，可重复，相对项目根 |

平台、架构、产物类型及 Web 后端的规则以 [构建目标设计](build-targets.md) 为准。`desktop` 归入 `app`，`web` 归入平台；`ipados` 不单列编译平台。`riscv64` 不在本轮架构范围内。

约束：

- `--check` 与 `--type=obj` 不能同时使用。
- `--link` 与 `--type=obj` 不能同时使用。
- `--check` 的目标不写输出，`-o` 与 `--link` 不起作用。

### 构建类型

| `type` | 产物 | 默认输出 |
| --- | --- | --- |
| `cli` | 可执行文件 | `build/bin/<目标名>`（Windows 追加 `.exe`） |
| `obj` | 目标文件，不链接 | `build/bin/<目标名>.o` |
| `app` | Android 控制台 APK，或 iOS IPA | Android 为 `build/bin/<目标名>.apk`，iOS 为 `build/bin/<目标名>.ipa` |

直接编译时，多个源文件合并为一个 `.o`（与可执行文件相同的程序范围）。`build` 的目标只有一个入口，因此只产生一个 `.o`。

`desktop`、`web` 为预留类型，当前报“尚未实现”。`app` 用于 `android`、`ios` 和 `ios-simulator`：Android 打控制台 APK，iOS 打 IPA。Android 命令行程序用 `cli`。应用包信息写在顶层 `package`，不放在 `args` 中。桌面打包配置的位置与字段待打包功能实现时确定。

## 依赖

依赖只在目标级声明，每个目标解析自己的依赖闭包。同一个依赖要在多个目标中使用，需要在每个目标中分别声明。

每项依赖必须且只能指定一种来源：

| 来源 | 解析方式 |
| --- | --- |
| `path` | 相对于声明它的配置文件所在目录 |
| `version` | 从本地 Hub 的精确目录解析：`<hub>/<包名>/<版本>`；缺失时从远端注册表拉取 |

- Hub 位置由环境变量 `CMINUS_HUB_ROOT` 指定，未设置时为 `~/.cminus/hub`。
- 本地 Hub 缺少声明版本时，编译器读取注册表的 `packages/<包名>/<版本>.json` 与 `.json.sig`，验证清单签名和归档 SHA-256 后原子安装到 `<hub>/<包名>/<版本>/`。默认远端为 `https://cminus.roc.top/`，可用 `CMINUS_HUB_URL` 覆盖；远端必须使用 HTTPS（或本地测试的 `file://`），并配置受信任公钥。
- 锁文件中已有同版本且快照校验通过时，不访问网络，直接离线构建。
- 包名只允许字母、数字、`_` 和 `.`。`std` 为保留包名。
- 版本只接受精确值，不支持范围。
- 依赖包自己的 `config.json` 中声明的依赖会递归解析；循环依赖报错。
- 同一个构建中，同名包必须来自同一来源和版本，否则报错。

依赖内容被复制到项目的 `.cminus/packages/<包名>/<sha256>` 下，并按内容摘要校验。

### cminus.lock

`cminus.lock` 位于项目根，记录整个项目中所有目标使用的依赖闭包：

```json
{
  "format": "1",
  "packages": {
    "json": { "source": "<Hub 路径>", "version": "1.2.0", "sha256": "..." }
  }
}
```

- 同一个包名在整个项目中只能对应一个版本。
- 已锁定的版本内容改变时拒绝更新，只有 `path` 依赖的源码改变时才更新快照。
- 应提交到版本控制；`.cminus` 目录是生成缓存，应忽略。

## build 子命令

```
c-- build [目标名...] [--all] [--config=路径]
```

目标选择规则：

1. 指定了目标名：构建这些目标，按给出的顺序。
2. 指定 `--all`：构建 `targets` 中的全部目标。`--all` 不能与目标名同时使用。
3. 两者都没有：构建 `defaultTarget`。
4. 没有 `defaultTarget` 且只有一个目标：构建该目标。
5. 其余情况报错，要求指定目标。

命令行的其他选项（例如 `-o`、`--check`、`--type`、`--platform`、`--arch`、`--link`）一律报错，提示写到目标的 `args` 中。

所有目标的 `args` 在构建开始时都会校验，即使本次没有选中它；校验失败时不写入锁文件或快照。

多个目标各自在独立进程中构建。同一次构建中，两个目标的输出路径不能相同。

### 平台实现

- macOS/Linux 使用 `flock`、`posix_spawnp` 和 POSIX 目录接口。
- Windows 使用 `std::filesystem` 处理目录与路径、`CreateProcessA` 启动子进程、`LockFileEx` 持有项目构建锁、`MoveFileExA` 替换锁文件与快照等需要原子替换的文件。内部路径统一为 `/`，配置中的 `\` 在 Windows 上按分隔符处理。直接编译同样会加载目标依赖。
- 远端 Hub 拉取依赖、解压归档和校验清单签名分别调用 `curl`、`tar` 和 `openssl`；这三个命令需在 `PATH` 中。项目构建测试在 Windows 上也会运行。

## 校验

以下情况直接报错，不产生任何输出：

- 配置文件不是严格 JSON，或包含重复键。
- 出现未知字段（顶层或目标内）。
- 目标缺少 `entry`，或 `defaultTarget` 指向不存在的目标。
- 路径指向项目根之外的入口文件。
- `args` 含位置参数、预留选项、未知选项，或同时使用冲突选项。
- 依赖同时指定 `path` 和 `version`，或两者都不指定。
- 输出路径冲突或覆盖保护文件（源文件、`config.json`、`cminus.lock`、链接输入）。

## 尚未实现

- 顶层 `cliDependencies`：直接编译使用的依赖，只接受精确版本号；缺失时从 Hub 取最新版本并写回配置。
- 锁文件按目标分组，允许不同目标使用同一包的不同版本。
- 桌面与 Web 产物及其打包配置。
- Android APK 与 iOS IPA 已可由直接编译和 `c-- build` 的 `--type=app` 生成；包信息写在 `package` 中。仓库不包含证书或描述文件。

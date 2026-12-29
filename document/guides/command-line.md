# c-- 命令行用法

[文档中心](../README.md) · [从源码构建编译器](build-from-source.md) · [项目配置](projects.md)

本文说明编译器构建完成后的日常使用。示例假设 `c--` 已加入 `PATH`；否则替换为实际路径，例如 `./build-linux/c--`、`./build-macos/c--` 或 `./build-windows/c--.exe`。PowerShell 可使用 `.\build-windows\c--.exe`。

## 命令概览

```sh
c-- [选项] 源文件...
c-- build [目标名...] [--all] [--config=路径]
```

| 场景 | 命令 |
| --- | --- |
| 显示帮助 | `c--`、`c-- --help` 或 `c-- -h` |
| 编译当前宿主可执行文件 | `c-- app.c--` |
| 输出 IR 文本 | `c-- --emit-ir app.c--` |
| 指定输出 | `c-- app.c-- -o app` |
| 只生成目标文件 | `c-- --type=obj app.c--` |
| 只做前端检查 | `c-- --check app.c--` |
| 生成带循环安全点的对照构建 | `c-- --safepoints=poll app.c--` |
| 构建默认项目目标 | `c-- build` |
| 构建全部项目目标 | `c-- build --all` |

无参数启动显示帮助，退出码为 `0`。正常编译成功时不输出信息，也不会自动运行生成的程序；失败时返回非零状态并报告原因。

## 直接编译

```sh
c-- app.c--
```

未指定 `--type` 时，直接编译默认链接可执行文件（等同 `--type=cli`）。输出 IR 文本需显式使用 `--emit-ir`。

原生后端支持 macOS、Linux 和 Windows 上的 x86-64 与 arm64。生成并运行可执行文件：

```sh
c-- app.c-- -o app
./app
```

`-o` 指定完整输出路径。含空格的路径需要加引号：

```sh
c-- "my project/app.c--" -o "output/my app"
```

`-o` 与 `--link` 的相对路径以当前工作目录为基准。链接或编译失败会保留已有输出；输出不能覆盖源码或链接输入文件。

## 构建类型 `--type`

| 取值 | 产物 |
| --- | --- |
| `cli` | 可执行文件（默认；省略 `--type` 等同此项） |
| `obj` | 目标文件 `.o`，跳过链接，不能直接运行 |
| `app` | 平台应用包：Android 为 APK，iOS 为 IPA |

```sh
c-- --type=obj app.c--              # 生成 app.o（与源文件同目录）
c-- --type=obj app.c-- -o out/app.o
```

多个源文件与可执行文件一样合并为同一个程序，输出一个 `.o`，默认名取第一个源文件：

```sh
c-- --type=obj main.c-- mathx.c--    # 生成 main.o，内含两个文件
```

`--type=obj` 不能与 `--check` 同时使用。

以下类型已预留，调用时报“尚未实现”：`--type=desktop`（桌面应用）、`--type=web`（H5）。`--type=app` 用于 `android`、`ios` 和 `ios-simulator`：Android 打控制台 APK，iOS 打 IPA。Android 命令行程序仍用 `--type=cli`。包名、图标、版本和签名写在 `config.json` 的 `package` 中，见 [Android APK 打包](android-apk.md)、[iOS IPA 打包](ios-ipa.md) 与 [项目配置](projects.md)。

## 目标系统与架构

```sh
c-- app.c-- --platform=macos --arch=x86_64 -o app
```

| 参数 | 说明 |
| --- | --- |
| `--platform=macos\|linux\|windows\|android\|ios\|ios-simulator` | 目标系统，默认宿主系统。移动平台必须同时写 `--arch` |
| `--arch=x86_64\|arm64` | 目标架构，默认宿主架构。`ios` 真机只支持 `arm64` |
| `--feature=名字` | 打开 `when (feature.名字)`，可重复指定。名字必须是标识符 |

默认编译会跑对照 LLVM `-O2` 的标量中端：SimplifyCFG、未逃逸整数/浮点局部提升、IPSCCP、常量折叠、再结合、跳转线程、GVN、SCCP、死代码与死存储消除、按 `-O2` 门槛内联、循环化简与 LICM、归纳变量、死环删除、小计数环四倍展开与两块环展开、自尾递归成环和 GlobalDCE。引用局部仍留在帧槽上，保证 GC 能扫到。常量移位走立即数，常量旋转收成 `ror`/`rol`。归纳变量化简之后、小环展开之前，默认路径会对可证明独立或已规约的最内层 `i32` 循环做向量化，并保留标量尾。计数循环里把 `i32` 归纳变量转成 `double` 的用法会改成浮点归纳。`--deep-optimize` 在这条默认管线之后加重内联。SLP 向量化、PGO 和 LTO 仍未实现。

以下选项已预留，调用时报“尚未实现”：`--platform=ipados`、`--arch=riscv64`。

Android 默认产物是可执行文件，用 adb 运行；`--platform=android --type=app` 生成控制台 APK。iOS 用 `--type=app` 生成 IPA。这两类链接需要本机的 Android NDK 或 Xcode，以及对应的 `rt/<目标>/libcminus_rt.a`。可使用 `--type=obj` 跳过链接。

编译器宿主与目标程序的区别见 [源码构建指南](build-from-source.md#原生构建与交叉编译的区别)。

## 调试信息

默认输出 LLVM 调试元数据（`!dbg`），`--emit-ir` 的产物可以被 `clang -x ir` 用 `-g` 关联回 C-- 源码行。生产发布如果不需要源码级定位，可以关掉以减小产物、缩短打印阶段：

| 参数 | 行为 |
| --- | --- |
| 默认 | 输出调试元数据 |
| `-g` | 强制输出（覆盖 `CM_NO_DEBUG_INFO`） |
| `--no-debug-info` | 不输出调试元数据 |

```sh
c-- --emit-ir app.c-- --no-debug-info   # 对照用的精简 IR
```

`--no-debug-info` 与集群调试、性能对照无关的部分不受影响；`c-- build` 中写进目标的 `args` 即可，不同目标可以分别设置。默认输出调试元数据的产物在 90 万条指令的模块上约是关闭时的 2.5 倍大小。

## 前端检查

| 参数 | 行为 |
| --- | --- |
| 无额外参数 | 正常编译 |
| `--check` | 只做语法与语义检查，不生成任何产物 |

```sh
c-- --check app.c--
```

`--check` 不生成产物，因此与 `--type=obj` 不能合用，`-o` 不会生成文件，`--link` 会被拒绝。

## 警告开关

默认打开全部警告，不影响退出码。

| 参数 | 行为 |
| --- | --- |
| `-w` | 关闭全部警告 |
| `-Wall` | 打开全部警告（默认） |
| `-W<类别>` | 打开某一类 |
| `-Wno-<类别>` | 关闭某一类 |
| `-Werror` | 警告按错误处理，计入失败退出码 |

可用类别：

| 类别 | 提示内容 |
| --- | --- |
| `unused-variable` | 局部变量声明后未使用 |
| `unreachable-code` | 前一条语句已返回或跳转，后面的语句执行不到 |

```sh
c-- -Wno-unused-variable util.c--   # 关闭单类
c-- -Werror app.c--                 # CI 里把警告当错误
c-- -w app.c--                      # 全部关闭
```

类别名写错会直接报错并列出可用类别，不会静默失效——否则用户会以为警告已经关掉。

`-Werror` 时警告计入失败，并和其它错误共用「最多显示 20 条」的上限：超出后只输出一行汇总。

未使用变量与不可达代码的检查覆盖嵌套块，不只是函数顶层；落在不可达区域的声明只报不可达，不再重复报未使用。

`c-- build` 不接受这些参数，写法与其它编译选项一致：写在 `config.json` 中目标的 `args` 里，不同目标可以用不同策略。

```json
{ "targets": {
    "release": { "entry": "app/main.c--", "args": "-Werror" },
    "legacy":  { "entry": "app/main.c--", "args": "-w" }
} }
```

## 循环安全点

默认构建在函数入口让出并检查取消；写过根可见栈槽的循环在回边比较代号，变化才进入完整检查。不含函数调用、也不写根槽的长循环要到下一次调用或返回才会响应。

| 取值 | 行为 |
| --- | --- |
| `--safepoints=poll` | 所有循环头读取代号，代号变化时才进入完整检查 |
| `--safepoints=always` | 每轮执行完整检查，用于测量检查本身的上界成本 |
| `--safepoints=off` | 关闭循环检查，只靠函数入口协作 |

```sh
c-- --safepoints=poll app.c--
```

`poll` 与 `always` 是 opt-in 的对照构建。不同模式使用不同的模块缓存键，不会复用默认构建的目标文件。`c-- build` 中应写进目标的 `args`。实现细节见 [循环安全点设计](../impl/loop-poll.md)。

## 链接外部文件

```sh
c-- app.c-- --link=helper.o --link=libexample.a -o app
```

`--link=文件` 可重复指定，文件需匹配目标系统、架构及调用约定。`--link` 只用于生成可执行文件，与 `--type=obj` 同时使用时报错。

## 按项目配置构建

`c-- build` 读取项目根目录的 `config.json`。配置格式、目标字段与 `args` 写法见 [项目指南](projects.md)。macOS、Linux 和 Windows 都可以使用该子命令。

```sh
c-- build                       # 构建 defaultTarget
c-- build client                # 构建 client
c-- build server client         # 构建两个指定目标
c-- build --all                 # 构建全部目标
c-- build --config=ci.json      # 使用 ci.json 作为配置文件
```

`build` 只接受三类参数：`--all`、目标名，以及 `--config=路径`。项目根仍由当前目录向上查找 `config.json` 确定，`--config` 只改变读取的配置文件。

编译选项（`-o`、`--check`、`--type`、`--platform`、`--arch`、`--feature`、`--link`、`--safepoints`）不能直接传给 `build`，应写在目标的 `args` 中：

```json
"client": {
  "entry": "client.c--",
  "args": "--type=obj -o out/client.o"
}
```

此时 `c-- build client` 会报“c-- build 不接受 -o”，需要改写 config.json。

## 环境变量

| 变量 | 作用于 | 取值与默认 |
| --- | --- | --- |
| `CMINUS_HUB_ROOT` | `c-- build` | 依赖包的本地 Hub 目录。相对路径按当前目录解析；未设置时为 `$HOME/.cminus/hub`。 |
| `CMINUS_HUB_URL` | `c-- build` | 远端注册表地址，默认 `https://cminus.roc.top/`。远程拉取要求 HTTPS（本地测试可用 `file://`）及版本清单 detached 签名；下载后校验归档 SHA-256。可指向镜像或本地测试服务。 |
| `CMINUS_HUB_PUBKEY_FILE` | `c-- build` | 远端版本清单的受信任公钥 PEM。未设置时回退到标准库目录的 `hub-public.pem`；都没有时远端拉取失败（不跳过签名校验）。 |
| `CMINUS_HUB_INSECURE_HTTP` | `c-- build` | 设为非空且非 `0` 时允许明文 `http://` 远端地址；只用于本地测试/受信内网，会打印警告。默认拒绝明文 HTTP。 |
| `CMINUS_CACHE_DIR` | `c-- build` | 模块目标文件缓存目录。未设置时为 `<项目根>/.cminus/native`。 |
| `CMINUS_CACHE_KEEP` | `c-- build` | 模块目标文件缓存的保留个数，默认 128；超出时按修改时间删除最旧的。只接受正整数，无效值会打印警告并使用默认值。 |
| `CMINUS_WINDOWS_CXX` | 编译器（Windows 链接） | 生成程序时调用 MinGW/Clang 链接驱动的路径。默认跟随构建 c-- 时的编译器族选择 CLANG64 clang++ 或 UCRT64 g++；仅在需要显式指定链接器时设置。 |
| `CMINUS_LINK_TIMEOUT_MS` | 编译器 | 调用系统链接器的超时毫秒数，默认 600000（10 分钟），范围 1 到 86400000。超时后终止链接器并以退出码 124 报错；无效值会打印警告并使用默认值。 |
| `CMINUS_WORKERS` | 生成的程序 | 运行时工作线程数，1 到 256，默认等于 CPU 核心数。无效或超范围的值会打印警告并使用默认并发度。 |
| `CMINUS_MAIN_EXCLUSIVE` | 生成的命令行程序 | 设为 `1` 时，语言 `main` 独占调用 `cm_rt_run` 的那条线程：只在这条线程上恢复，这条线程也不运行其他任务。`0` 或未设置时 `main` 与其他任务一样可以迁移。无效值会打印警告并保持不独占。`--type=app` 的入口自己设为 `1`，运行 app 的人不用设置。 |
| `CMINUS_STDIO_LINE_BUFFERED` | 生成的程序 | 设为 `1` 时把 stdout 设为行缓冲，适用于输出经管道/Android 控制台读取的场景；未设置或为其它值时不改变 libc 的默认缓冲。 |
| `CMINUS_GC_GROWTH` | 生成的程序 | GC 目标堆的增长百分比，0 到 100000，默认 100。无效值会打印警告并使用默认值。 |
| `CMINUS_GC_BUDGET` | 生成的程序 | GC 字节预算，非负十进制整数，`0` 表示不限制。超过预算只记入 GC 统计（`overBudget`），不会终止程序；设置后分配缓存的快路径关闭。无效值会打印警告且不启用预算。 |
| `CMINUS_WATCHDOG_MS` | 生成的程序/运行时测试 | 正整数毫秒数时启用独立看门狗线程；超时后向标准错误和可选文件输出无阻塞调度器快照，默认 abort（让 CI 收集 core/LocalDump），并在退出前给出定位现场。无效值打印警告且不启用。 |
| `CMINUS_WATCHDOG_MODE` | 看门狗 | `abort`（默认）或 `exit`；`exit` 用于测试/受控退出，配合 `CMINUS_WATCHDOG_EXIT_CODE`（默认 124）使用。 |
| `CMINUS_WATCHDOG_FILE` | 看门狗 | 额外把超时快照写入该路径；写入失败仍保留标准错误输出。 |
| `CM_NO_DEBUG_INFO` | 编译器 | 设为任意非空值时关闭调试元数据，等价于 `--no-debug-info`；显式 `-g` 优先生效。 |
| `CM_IR_TIME` | 编译器 | 设置后向标准错误输出前端/降级/打印各阶段耗时与进程峰值内存，用于定位性能问题。 |
| `CM_IR_STATS` | 编译器 | 设置后输出模块统计（函数、基本块、指令、全局变量数量）。 |
| `CM_CODEGEN_CHECK` | 编译器 | 旧后端对照路径：设为非空时走一遍后端 Pass 管线。`CM_CODEGEN_OBJ`、`CM_CODEGEN_STOP_AT_FRAME` 可进一步控制产物与阶段。仅用于诊断，不是稳定接口。 |

`CMINUS_WORKERS`、`CMINUS_MAIN_EXCLUSIVE`、`CMINUS_STDIO_LINE_BUFFERED`、`CMINUS_GC_GROWTH`、`CMINUS_GC_BUDGET`、`CMINUS_WATCHDOG_MS`、`CMINUS_WATCHDOG_MODE`、`CMINUS_WATCHDOG_EXIT_CODE`、`CMINUS_WATCHDOG_FILE` 由生成的程序在启动时读取，不影响编译器本身；`CMINUS_WORKERS`、`CMINUS_MAIN_EXCLUSIVE`、`CMINUS_GC_GROWTH`、`CMINUS_GC_BUDGET`、`CMINUS_WATCHDOG_*` 会校验取值，配置写错时向标准错误打印一行警告后使用默认值或关闭对应能力，而不是静默忽略。`CMINUS_HUB_ROOT`、`CMINUS_HUB_URL`、`CMINUS_HUB_PUBKEY_FILE`、`CMINUS_HUB_INSECURE_HTTP` 与 `CMINUS_CACHE_DIR`、`CMINUS_CACHE_KEEP` 只在依赖解析与 `c-- build` 的缓存中使用。`CMINUS_WINDOWS_CXX`、`CMINUS_LINK_TIMEOUT_MS`、`CM_NO_DEBUG_INFO`、`CM_IR_TIME`、`CM_IR_STATS`、`CM_CODEGEN_CHECK` 只影响编译器进程，其中后两者只写诊断输出、不改变产物。CMake 构建变量（如 `CMINUS_STD_DIR`、`CMINUS_WARNINGS`、`CMINUS_SANITIZE`、`CMINUS_RUNTIME_SANITIZE`）属于构建过程，不是运行时环境变量，不在此列。

## 其他选项与参数写法

| 参数 | 用途 |
| --- | --- |
| `--` | 后面的参数全部作为文件名，不再解释为选项 |
| `-h`、`--help` | 显示帮助 |

常用长参数采用 `--名称=值`，输出路径使用 `-o 路径`，不要混用为 `-o=路径`。例如文件名以 `-` 开头时：

```sh
c-- -- -example.c--
```

本文多行命令使用 Bash/MSYS2 的反斜杠续行。PowerShell 应将命令写成一行，或改用反引号续行；不要直接粘贴 Bash 的续行反斜杠。

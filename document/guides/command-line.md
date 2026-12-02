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
| 编译当前平台的可执行文件 | `c-- app.c--` |
| 指定输出 | `c-- app.c-- -o app` |
| 只生成目标文件 | `c-- --type=obj app.c--` |
| 只做前端检查 | `c-- --check app.c--` |
| 构建默认项目目标 | `c-- build` |
| 构建全部项目目标 | `c-- build --all` |

无参数启动显示帮助，退出码为 `0`。正常编译成功时不输出信息，也不会自动运行生成的程序；失败时返回非零状态并报告原因。

## 直接编译

```sh
c-- app.c--
```

默认构建类型为 `cli`，生成可执行文件。输出路径是源文件去掉扩展名；没有扩展名时追加 `.out`。Windows 可执行文件再追加 `.exe`。

| 宿主 | `c-- app.c--` 的默认产物 | 格式 |
| --- | --- | --- |
| macOS | `app` | Mach-O |
| Linux | `app` | ELF |
| Windows | `app.exe` | COFF/PE |

Linux 与 Windows 目标当前标注为尚未实现，见 [目标系统与架构](#目标系统与架构)。

编译后另行执行：

```sh
./app       # macOS / Linux
./app.exe   # Windows MSYS2
```

PowerShell 使用 `.\app.exe`。程序的返回码由其 `main` 决定，与编译器的返回码分别计算。

使用 `-o` 指定完整输出名称，Windows 示例应显式带上 `.exe`：

```sh
c-- app.c-- -o output/app
c-- app.c-- -o output/app.exe
```

路径包含空格时加引号：

```sh
c-- "my project/app.c--" -o "output/my app.exe"
```

`-o` 与 `--link` 的相对路径以当前工作目录为基准。链接或编译失败会保留已有输出；输出不能覆盖源码或链接输入文件。

## 构建类型 `--type`

| 取值 | 产物 |
| --- | --- |
| `cli`（默认） | 可执行文件 |
| `obj` | 目标文件 `.o`，跳过链接，不能直接运行 |

```sh
c-- --type=obj app.c--              # 生成 app.o（与源文件同目录）
c-- --type=obj app.c-- -o out/app.o
```

多个源文件与可执行文件一样合并为同一个程序，输出一个 `.o`，默认名取第一个源文件：

```sh
c-- --type=obj main.c-- mathx.c--    # 生成 main.o，内含两个文件
```

`--type=obj` 不能与 `--check` 同时使用。

以下类型已预留，调用时报“尚未实现”：`--type=desktop`（桌面应用）、`--type=app`（移动应用）、`--type=web`（H5）。

## 目标系统与架构

```sh
c-- app.c-- --platform=macos --arch=x86_64 -o app
c-- app.c-- --platform=linux --arch=x86_64 -o app
```

| 参数 | 说明 |
| --- | --- |
| `--platform=macos\|linux` | 目标系统，默认宿主系统 |
| `--arch=x86_64` | 目标架构，默认宿主架构 |

以下选项已预留，调用时报“尚未实现”：`--platform=android`、`--platform=ios`、`--platform=ipados`、`--arch=riscv64`。

以下目标尚未实现：`--platform=windows`、`--arch=arm64`。当前版本的代码仍接受这些取值，但不保证其产物可用，文档不以它们为使用依据。

选择目标不会自动下载工具链；完整链接需要匹配目标的运行时、系统库和可在当前宿主执行的链接器。缺少目标资源时，可使用 `--type=obj` 只生成目标文件。

编译器宿主与目标程序的区别见 [源码构建指南](build-from-source.md#原生构建与交叉编译的区别)。

## 前端检查

| 参数 | 行为 |
| --- | --- |
| 无额外参数 | 正常编译 |
| `--check` | 只做语法与语义检查，不生成任何产物 |

```sh
c-- --check app.c--
```

`--check` 不生成产物，因此与 `--type=obj` 不能合用，`-o` 与 `--link` 也不起作用。

## 链接外部文件

```sh
c-- app.c-- --link=helper.o --link=libexample.a -o app
```

`--link=文件` 可重复指定，文件需匹配目标系统、架构及调用约定。`--link` 只用于生成可执行文件，与 `--type=obj` 同时使用时报错。

## 按项目配置构建

`c-- build` 读取项目根目录的 `config.json`。配置格式、目标字段与 `args` 写法见 [项目指南](projects.md)。

```sh
c-- build                       # 构建 defaultTarget
c-- build client                # 构建 client
c-- build server client         # 构建两个指定目标
c-- build --all                 # 构建全部目标
c-- build --config=ci.json      # 使用 ci.json 作为配置文件
```

`build` 只接受三类参数：`--all`、目标名，以及 `--config=路径`。项目根仍由当前目录向上查找 `config.json` 确定，`--config` 只改变读取的配置文件。

编译选项（`-o`、`--check`、`--type`、`--platform`、`--arch`、`--link`）不能直接传给 `build`，应写在目标的 `args` 中：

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
| `CMINUS_CACHE_DIR` | `c-- build` | 模块目标文件缓存目录。未设置时为 `<项目根>/.cminus/native`。 |
| `CMINUS_WORKERS` | 生成的程序 | 运行时工作线程数，1 到 256；超出范围的值忽略，默认等于 CPU 核心数。 |
| `CMINUS_GC_GROWTH` | 生成的程序 | GC 目标堆的增长百分比，0 到 100000，默认 100；超出范围的值忽略，非数字按 0 处理。 |
| `CMINUS_GC_BUDGET` | 生成的程序 | GC 字节预算，按十进制解析，`0` 表示不限制。超过预算只记入 GC 统计（`overBudget`），不会终止程序；设置后分配缓存的快路径关闭。 |

`CMINUS_WORKERS`、`CMINUS_GC_GROWTH`、`CMINUS_GC_BUDGET` 由生成的程序在启动时读取，不影响编译器本身。`CMINUS_HUB_ROOT` 与 `CMINUS_CACHE_DIR` 只在 `c-- build` 中生效。CMake 构建变量（如 `CMINUS_STD_DIR`）属于构建过程，不是运行时环境变量，不在此列。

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

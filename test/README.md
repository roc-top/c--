# C-- 测试

独立于正式发布构建：

```sh
cmake -B build-test -S test
cmake --build build-test -j
ctest --test-dir build-test --output-on-failure
```

常用过滤：

```sh
ctest --test-dir build-test -L e2e --output-on-failure
ctest --test-dir build-test -L frontend
ctest --test-dir build-test -L cli
ctest --test-dir build-test -L build
ctest --test-dir build-test -L runtime --no-tests=error
```

## 当前套件

| 标签 | 内容 |
| --- | --- |
| `e2e` | `e2e/*.c--`：`--type=cli` 编译、运行、比对 `.expect`（各用例默认工人数 + `*_1proc`） |
| `runtime` | 独立 C++ 运行时、GC、栈映射和调度测试。仅在独立测试中使用空语言帧表。 |
| `deep` | `--deep-optimize` 惯用法（如 `deep_bit_idiom_ror_rol`：汇编含 rorl/roll） |
| `frontend` | 仓库根下 `test/*.c--`：`--check`；文件名含 `_err_` 期望失败 |
| `cli` | 命令行诊断（`cli_expect.cmake`）与 UTF-8 列号 |
| `build` | `c-- build` / 直接编译夹具（非 Windows） |

## e2e 约定

- `.expect`：**第一行是退出码**，其余为 stdout 的精确字节（UTF-8）。
- 可选：`.diag`（stderr 子串）、`.stdin`、`.data`、`.expect.<HostOS>`。
- 运行器以 `--type=cli` 编译（也可省略；未指定时默认即为 cli）。
- 原生产物覆盖 macOS、Linux 和 Windows 上的 x86-64 与 arm64。

## CI 批处理与并行

- 六端 smoke 使用平台矩阵，Linux/macOS/Windows 与 x86-64/arm64 会并行启动；每个平台内部 CTest 使用 `-j 3`，而 `runtime-test` 的 100 轮重复按顺序执行，作为压力/竞态测试，不应并行化。
- sanitizer workflow 的 compiler/generated/runtime/TSan 各个 job 彼此并行；Linux runtime job 内部仍需先完成 TSan 构建，再顺序跑矩阵和长 soak。
- release workflow 的 Linux/macOS/Windows 打包 job 并行；macOS runner 容量和 TSan 构建是主要等待来源。
- 修改代码时先在本机做定向构建/测试和脚本语法检查，把多个改动合在一起，再一次性并行触发 six-end、sanitizers、release 等验证，避免每个小改动都单独等待 macOS runner。

## 目录

| 路径 | 说明 |
| --- | --- |
| `e2e/` | 语言与标准库端到端 |
| `e2e/modules/` | import 辅助，不单独注册 |
| `project_build/` 等 | 项目构建夹具 |
| `CMakeLists.txt` | 测试工程入口（含 `CMINUS_RUN_E2E` / `CMINUS_RUN_ONE` 脚本模式） |

仓库里若仍留有未接入本 `CMakeLists.txt` 的 `*_test.cpp`，属于历史/可选单元测试，不以本文件为准。

## 编译器优化回归

`ctest --test-dir build-test -R field_alias --output-on-failure` 检查同一对象经多个形参传递时的读写顺序，覆盖默认、单工作线程、深度优化、poll 和 always 模式。示例程序同时检查不同对象、零次迭代和提前退出。

`python3 test/runtime_suite.py --repeat 2` 会单独构建 Release 测试工程，运行 CTest、重复运行 runtime 标签、执行微基准与 GC 配置测试。若本地未安装可选的 test/stress 源码，脚本会明确提示并改跑仓库内的调度、GC 与栈用例。此时不包含外部百万任务和多核扩展性实验，`--tasks` 仅适用于外部 scaling 用例。

用 `python3 test/bench_compile.py build-test/c-- --baseline /path/to/old/c--` 比较两版编译器从源码到目标文件的耗时。各预热一次，交替执行，默认取 15 轮中位数；有 `resource` 计费的平台以子进程 CPU 时间为主要口径，同时报告墙钟时间；Windows 等无 CPU 计费时回退到墙钟。`--runs` 可增加/减少迭代，`--json` 可保存结果。负百分比表示耗时下降。省略 `--baseline` 可单独计时。两版应使用相同构建类型与标准库，计时期间避免同时跑其他测试。

排查编译成本可用 `build-test/c-- --time-phases --type=obj test/e2e/boundary.c-- -o /tmp/boundary.o`。阶段耗时只输出到 stderr，包含默认 mid-end 优化、IR 翻译、机器 Pass 总量、寄存器分配、指令选择、MC 编码和对象写出；不改变产物。寄存器分配是 `machine-passes` 的子项，二者不能相加。x86 的 MC 编码在对象编码阶段，AArch64 的编码发生在指令选择内。

GC 生产化观测见 `test/bench/README.md`；`python3 test/bench/run_gc_bench.py --compiler build-test/c-- --runs 5` 运行分配压力、稳态分代和 remembered 溢出三个负载。

运行时并发/GC 回归还包括：

- `runtime_cabi_atomic_stress`：C ABI 普通 append 快路径与 `atomic(arr)` 的交错压力，校验最终长度和值域；
- `runtime_sched_soak`：4 worker 下反复提交、挂起、恢复和 join 短任务的压力用例；`CMINUS_SOAK_ROUNDS=N` 可扩大手工浸泡轮数；
- `sched_cpp_soak`（CTest `runtime_sched_cpp_soak`）：纯 C++ 任务版本，覆盖定时唤醒、Await、取消清理和 worker 迁移，可通过 `CMINUS_CPP_SOAK_ROUNDS=N` 扩大；TSan 脚本默认 8 轮，Linux CI 另跑 1000 轮；
- `runtime_sched_deterministic`：单 worker 下固定 Ready 队尾顺序，锁定 C++ 任务就绪队列的确定性 FIFO 行为；
- `runtime_sigurg_default`/`runtime_sigurg_ignored`/`runtime_sigurg_custom`：分别验证 SIGURG 为 DFL/IGN 时安装运行时异步抢占处理器、自定义宿主处理器被保留并拒绝覆盖；
- `fault_injection`：用单独的 `CMINUS_RUNTIME_TESTING` 运行时逐个注入 spawn/spawn_alloc/entry/await/wait/native/native_alloc/main 故障，并验证 `CMINUS_TEST_FAULT_NTH` 与异常可恢复性；
- `diagnostics_watchdog`：验证 `CMINUS_WATCHDOG_MS` 超时输出调度器快照、写诊断文件并按测试模式退出；
- 生成的 e2e 与 `runtime_core`/`runtime_cases`/`runtime_cabi_atomic_stress` 在 CTest 中按超时自动设置 `CMINUS_WATCHDOG_MS`，运行时 watchdog 会在 CTest 强杀前 abort 并留下 core/LocalDump；
- `package_hub_signature`：远端 Hub 的 HTTPS 边界、清单签名、篡改清单/归档和缺少公钥路径；
- `json_depth_limit`：深嵌套 `config.json` 必须以诊断失败，不得栈溢出。

Sanitizer 门禁：

- `test/run_gc_sanitizers.sh`：Heap/GC 核的 ASan 与 TSan 用例；
- `test/run_scheduler_sanitizers.sh`：Scheduler 的 C++ 任务/队列/stack map、默认 8 轮纯 C++ soak（Linux CI 另跑 1000 轮）与 C ABI atomic 任务的 TSan 用例；
- `test/run_runtime_asan_cases.sh`：Linux/Windows/macOS 运行时 C++ 核心 ASan，59 个 `runtime_cases` 用例（含 `sched_deterministic`）；macOS 使用 `ASAN_OPTIONS=detect_leaks=0:halt_on_error=1:use_sigaltstack=0` 规避 Apple ASan 的工具内部错误，末尾控制用例确认真实 `heap-buffer-overflow` 仍会被报告；
- `test/run_generated_asan.sh`：用 `CMINUS_RUNTIME_SANITIZE=address` 构建 ASan 运行时并运行代表性生成 C-- 程序；生成的 C-- 源码本身不经过 clang 插桩，只覆盖运行时 C++ 核心与分配器拦截；macOS 也使用 `use_sigaltstack=0`；
- `test/run_windows_tsan_probe.sh`：Windows 上逐个探测已安装的 Clang/GCC 驱动是否支持 TSan；工具链缺少 TSan 时打印 `SKIP` 和精确原因（Clang 不支持 Windows 目标 `-fsanitize=thread`，MinGW GCC 没有 `libtsan`），TSan 脚本本身在 Windows 会立即失败并提示限制；
- Linux CI 在上述脚本后运行 `test/run_scheduler_edges_tsan.sh`：每个 Scheduler/GC/stack 用例在独立进程中用 TSan 执行，避免同一进程累计运行触发 TSan 自身崩溃。Linux 矩阵覆盖 57 个 `runtime_cases`，排除 `edgeMigration` 和语言栈 `sched_soak`；macOS 矩阵覆盖 53 个 `runtime_cases`，额外排除 `gc_per_g_parking`、`sched_event_waiters`、`sched_cancel_crowd`、`sched_soak`、`stackful_nested` 和 `stackful_capacity_queue`（Apple TSan 下仍不稳定）。这些边界仍由常规构建、ASan/UBSan 和长 soak 覆盖。完整 `runtime_test` 在 TSan 下只作诊断。

CI 配置在 `.github/workflows/sanitizers.yml`，运行 Linux（Ubuntu 24.04 / GCC 13）、macOS x86_64 与 Windows 2022 / MSYS2 CLANG64 的编译器 ASan/UBSan 以及运行时 sanitizer 门禁；Linux/macOS 运行逐边界 TSan 矩阵，Windows 运行运行时 C++ 核心 ASan、生成程序 ASan 和显式的 TSan 探测（CLANG64/UCRT64）。macOS 也运行完整的运行时 C++ ASan 矩阵。Debian 13 / GCC 14 原生 VM 的普通 `runtime_test` 通过，但完整 TSan 仍不稳定（见第二阶段记录）。Apple Clang 16 的 TSan 对自定义语言栈/异常展开和多 Scheduler 同进程组合仍会触发工具内部栈回溯崩溃，所以 macOS 保留平台排除并为工具内部信号增加有限重试。更长的常规浸泡（语言栈 1000 轮 + 纯 C++ 1000 轮）用 `test/run_long_soak.sh`；Linux CI 单独跑 1000 轮纯 C++ TSan soak，macOS TSan 默认只跑 8 轮以避开 Apple Clang 的长跑内部不稳定。`CMINUS_EDGE_ONLY=<edge>` 可用于单独重跑边界。

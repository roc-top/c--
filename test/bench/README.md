# GC 生产化基准

这些程序不在 CTest 中运行：它们是观测工具而不是通过/失败的测试。构建编译器与运行时后运行：

```sh
cmake --build build-test --target c-- cminus_rt -j 8
python3 test/bench/run_gc_bench.py --compiler build-test/c-- --runs 5 \
    --json /tmp/gc-bench.json
```

脚本按宿主平台编译三个单文件程序，并取多次运行的中位数。默认配置都是 `CMINUS_WORKERS` 明确指定、`CMINUS_GC_GROWTH=0`；增长设为 0 是为了保持 4 MiB 目标、让回收周期和以下指标稳定出现，生产默认增长仍是 100。`steady_memlimit` 额外设置 16 MiB 软内存上限。

| 负载 | 目的 |
| --- | --- |
| `gc_churn` | 高分配率；全局 holder 持续写引用/`var`/`string` 字段。观察分配压过并发标记时的首次 major、堆增长与高晋升量。 |
| `gc_steady` | 每轮加少量整数计算，让并发 GC 跟得上分配；观察多轮 minor、minor-limit major 与分代存活率。 |
| `gc_remember_storm` | 先显式 major 把 holder 提升到 old，再无分配地写 800k 次 old→old 引用，撑满 remembered 缓冲区；最后分配触发自动回收，观察 overflow 与强制 major。 |

## C-- 对照 C++ / Go（x64）

`test/bench/compare/run_compare.py` 把同一组计算、对象/`var` 和运行时负载直接对照 C++/Go：

```sh
python3 test/bench/compare/run_compare.py \
    --compiler build-eval/c-- --runs 5 --warmups 1 \
    --json /tmp/compare-final.json
```

- C-- 使用默认优化管线并加 `--no-debug-info`；C++ 使用 `g++ -O2 -std=c++17`，不再带人为的 `noinline`；Go 使用 `go build`。每个产物先预热一次，再取 5 次中位数，并逐次校验 stdout 一致。
- 对照负载包括 `loop_mix`、`loop_sum`、`array_sum`、`fib`、`call_overhead`、`object_fields`、`object_this`、`object_var`、`var_local`、`var_field_read`、`var_field_write`，运行时包括 `task_throughput`、`fanout_depth8`、`idle_waiters`。
- `fib` 会被 C-- 的递归累加器变换改写成累加环，只用来看递归优化；函数调用开销看 `call_overhead`：它让两个函数互相递归（C-- 不能内联，C++ 侧用 `noinline`）并带全局副作用，避免被累加器或常量折叠消掉。
- C++ 的 `var` 对照是普通 16 字节 tagged struct；C-- 版本保留动态 `var`、GC 和写屏障语义。`var_field_read`/`var_field_write` 的 C++ 编译器会把循环优化掉，可作为极端下界参考；判断动态 `var` 时应重点看 `object_var` 和 `var_local`。
- 本仓库的 x64 观测和解释见 [performance-evaluation-2026-12-25.md](../../document/guides/performance-evaluation-2026-12-25.md) 第 7 节。该脚本不设 pass/fail 门限，只产出可复现的样本和 JSON。

## 字段与口径

- `gc_ns` 是 `GcStats.gcCpuNanos`；`gc%` 用 `gc_ns / process_ns`。`process_ns` 是进程累计 CPU 时间。
- `start_wait`/`finish_wait` 是申请停世界（STW）前等待的时间，不是暂停本身；`pause_max_us` 列显示开始/终结 STW 成功时的最大停世界时长（微秒）。超时回退会单独计入回退计数。
- `overw`/`forced` 是 remembered 溢出事件数与因此强制升级 major 的次数；`major_reasons` 是完成轮次的原因分类。
- `live`/`target` 是 `GcStats` 快照；`GcStats` 字段是分次读取的，跨字段不保证同一瞬间。脚本会先等 `phase == 0`，但采样本身仍可能触发新一轮回收，所以把它们当作近似观测。
- 墙钟 `wall_ms` 由 Python 子进程计时，包含进程启动/退出；程序内的 `elapsed_ms` 另存于 JSON 原始记录。

## 2026-12-23 本机 5 次中位数

宿主：macOS x86_64，Apple Clang，`build-test`（RelWithDebInfo），`--no-debug-info`。这是当前机器的一次记录，不是绝对性能承诺。

| config | wall_ms | proc_ms | gc_ms | gc% | cycles | minor | major | pause max (us) start/finish | start_wait_ms | finish_wait_ms | live_mb | target_mb | overw | forced | major reasons |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| churn_1w | 1363.4 | 1078.7 | 96.9 | 9.0 | 3 | 2 | 1 | 3.3 / 40.4 | 54.9 | 87.3 | 41.8 | 41.8 | 0 | 0 | first=1 |
| churn_4w | 840.2 | 686.5 | 75.8 | 11.0 | 2 | 1 | 1 | 2.0 / 29.8 | 43.8 | 80.8 | 68.4 | 68.4 | 0 | 0 | first=1 |
| steady_1w | 1753.8 | 1578.1 | 251.5 | 15.9 | 10 | 8 | 2 | 6.2 / 68.7 | 43.4 | 40.0 | 34.1 | 14.8 | 0 | 0 | explicit=1, minor_limit=1 |
| steady_4w | 2111.2 | 1978.5 | 312.7 | 15.8 | 10 | 8 | 2 | 6.4 / 84.3 | 33.1 | 47.3 | 13.3 | 4.0 | 0 | 0 | explicit=1, minor_limit=1 |
| steady_memlimit | 1621.6 | 1623.6 | 303.0 | 18.7 | 16 | 2 | 13 | 7.6 / 84.8 | 69.8 | 87.8 | 7.6 | 4.0 | 0 | 0 | explicit=1, memory_limit=12 |
| storm_1w | 222.7 | 133.3 | 11.6 | 8.7 | 2 | 0 | 2 | 2.3 / 5.0 | 10.8 | 0.2 | 2.2 | 4.0 | 1 | 1 | explicit=1, remembered_overflow=1 |

观察：

- 高分配率 `churn` 更容易出现“标记期间出生即存活”的对象，导致 old 晋升和堆存活量明显高于稳态；`steady` 在每轮加入计算后出现 8 个 minor 和一次 minor-limit major。
- 16 MiB 软上限把稳态存活量压到约 7.6 MiB（中位数），代价是 12 次 memory-limit major 与更高的 GC CPU 占比。
- `storm` 精确验证 remembered 缓冲区溢出后，下一轮自动回收被强制升级为 major；`rememberedOverflowEvents=1`、`rememberedForcedMajors=1`。
- 本记录中 STW 成功的最大暂停在微秒量级，而等待任务停靠的 `start/finish_wait` 在几十毫秒量级；两者不能混称为暂停时间。
- 当前基准来自单机、短运行，适合比较改动方向和发现回归，不作为硬性 SLA。

## Sanitizer 与压力验证

Heap 侧的 remembered/old-skip/weak/finalizer 压力用例可在 ASan/TSan 下运行：

```sh
test/run_gc_sanitizers.sh
```

`runtime_cases` 的 Scheduler 语言栈用例会切换/搬迁自定义栈，scheduler 没有接入 TSan/ASan 的 fiber 标注，因此脚本只覆盖不改语言的 Heap/GC 核心；Scheduler 的完整行为仍由常规 `runtime_core` 和异步 e2e 覆盖。

## 生产性能基线（统一 JSON）

`test/bench/run_production_bench.py` 把 GC、调度器微基准、空闲 CPU、任务吞吐、异步抢占延迟和扇出规模收集到一个 schema 稳定的 JSON 产物中：

```sh
cmake --build build-test --target c-- runtime_bench runtime_idle_bench -j 8
python3 test/bench/run_production_bench.py \
    --compiler build-test/c-- --build build-test \
    --runs 3 --task-count 200000 \
    --focus-samples 5 --fanout-workers 4 \
    --json perf-results/production.json
```

- `results.gc`：`run_gc_bench.py` 的原始记录（每次回收的 STW max、GC CPU、存活/目标字节、remembered 统计等）。`start_max_ns`/`finish_max_ns` 是每个配置在采样运行内观察到的最大停世界暂停。
- `results.scheduler`：`runtime_bench --json` 的任务提交、唤醒、语言栈入口、原生 P 交接和 atomic 路径微基准。
- `results.idle`：256 个事件等待者下，无堆和有堆（后台 GC worker 存活）两种调度器的 3 秒窗口进程 CPU 时间；`--focus-samples` 次采样的中位数，`samples` 保存每次原始值。
- `results.task_throughput`：4 worker 下 20 万次 `await` 的墙钟、峰值 RSS 和吞吐。
- `results.async_preempt`：单 worker 下每次 50 个无回边安全点自旋任务的异步抢占，`ms_per_preemption` 是 `--focus-samples` 次采样的中位数，`samples` 保存每次墙钟；用它反映 POSIX 信号或 Windows SuspendThread 路径的延迟。
- `results.fanout`：`run_fanout_bench.py` 的 depth 8 / `--fanout-workers` worker 记录（默认 4，和 4 vCPU runner 对齐）；`--focus-samples` 决定每个配置的运行次数，Linux 带 maps/RSS，其他平台 `memory_measured` 为 false。
- `platform.cpu_count` 和 `platform.runner` 记录 CPU 数及 GitHub runner 镜像信息，便于确认跨平台数据使用同一 runner 类型和采样口径。

固定 worker 数比较时还要看 `platform.cpu_count`：本轮实测 GitHub 标准 Linux/Windows/macOS x64 runner 为 4 个逻辑 CPU，macOS ARM64 runner 为 3 个；因此 4 worker 在 macOS ARM64 上会有一个 worker 的超订阅。若要严格按可用 vCPU 对齐，应统一改用 3 worker 或换用相同 vCPU 数的 runner。

`.github/workflows/performance.yml` 在六个目标上手动触发同一采集并上传 JSON artifact（保留 90 天）。需要把历史数据接入定时任务时，可在默认分支给这个 workflow 添加 `schedule`；当前不自动占用 runner。`test/bench/compare_production_bench.py --baseline old.json --current new.json` 会按调度器、GC、空闲/吞吐/抢占等稳定字段输出变化；加 `--max-regression-percent N` 可对延迟、内存和吞吐指标设回归门限。扇出时间以 `fanout.median_seconds` 为门禁字段，`fanout.max_seconds` 保留作诊断；配置全部来自同一 workflow dispatch 时才做跨平台比较。

峰值内存是运行期采样值（Linux `/proc`、macOS `ps`、Windows `GetProcessMemoryInfo`），不是 allocator 内部统计；Linux 扇出另有精确的 `/proc/<pid>/maps` 行数门禁（见下节）。

## 扇出 await 任务规模探针

`run_fanout_bench.py` 编译一个四叉递归 fanout 程序：每个内部任务启动 4 个子任务并等待它们。depth D 产生 `(4^(D+1)-1)/3` 个任务和 `4^D` 个叶子。它不在 CTest 中运行，用来观测调度器/GC 的规模行为：

```sh
cmake --build build-test --target c-- cminus_rt -j 8
python3 test/bench/run_fanout_bench.py --compiler build-test/c-- \
    --depth 10 --workers 1,2,8 --timeout 600

# Linux 上同时采样 maps / RSS，并可设置硬门禁：
python3 test/bench/run_fanout_bench.py --compiler build-test/c-- \
    --depth 8 --workers 8 --timeout 120 --max-maps 1000 --max-rss-mb 1024
```

`--max-maps` / `--max-rss-mb` 只在提供 `/proc` 的 Linux 上生效，超过阈值时脚本退出非零。原有 CI 门禁用 depth 8 的这两项防止语言栈重新退化成每任务独立映射或重新引入大页 RSS 膨胀；它不依赖提高 `vm.max_map_count`。

`--max-scaling-ratio R` 要求至少两个 worker 数，用最大 worker 的中位数除以最小 worker 的中位数，超过阈值时退出非零；`--json` 会同时写入 `worker_medians` 与 `scaling_ratio`。这适合把“加 worker 反而更慢”的回归挡住，而不必相信单次绝对秒数。

2026-12-23 macOS x86_64 本机观测（修复 `RunQueue::stealTo` 任务溢出丢失之后）：

| 配置 | 结果 |
| --- | --- |
| depth 10 / 1 worker（1,048,576 叶子；单 worker 不触发窃取，修复前测量） | 293.41 秒，最大 RSS 约 2.76 GB，输出 `leaves 1048576` |
| depth 10 / 2 worker | 259.23 秒，最大 RSS 约 2.82 GB，输出 `leaves 1048576` |
| depth 10 / 8 worker | 268.45 秒，最大 RSS 约 2.87 GB，输出 `leaves 1048576` |
| depth 9 / 8 worker（262,144 叶子） | 20.55 秒，最大 RSS 约 762 MB |
| depth 8 / 8 worker（65,536 叶子） | 5 次均通过，约 1.6–2.0 秒，最大 RSS 约 212 MB |

高扇出多 worker 挂起的根因是工作窃取一次搬运超过目标队列容量的任务，`overflow[64]` 放满后剩余任务被丢弃；修复见 [Scheduler.h](../../src/runtime/Scheduler.h) 的 `RunQueue::stealTo` 限额。多 worker 时间仍几乎不随 worker 数改善（1/2/8 worker 分别约 293/259/268 秒），属于已知的性能问题，不是本次挂起问题的残留。

Linux x86-64 容器（栈 arena、无每任务整块 `madvise`）的新观测；这些优化只作用于 Linux，macOS 上表仍是另一组环境：

| 配置 | 结果 |
| --- | --- |
| depth 8 / 8 worker | 约 1.1 s，最大 RSS 约 0.17–0.19 GB，maps 83 |
| depth 9 / 8 worker | 约 5.1–6.3 s，最大 RSS 约 0.73–0.76 GB，maps 91 |
| depth 9 / 1,2,4,8 worker | 约 2.47 / 4.44 / 5.04 / 6.27 s |
| depth 10 / 8 worker | 约 50–52 s，最大 RSS 约 2.7–2.8 GB，maps 174 |

### 2026-12-24 运行时调度与内存收口

本轮已把异步寄存器上下文移出 `Task` 控制块（仅运行中或异步停靠时持有，按 Machine 复用），正常 group 操作走共享锁，并把每个处理器 run queue 的 push/pop/steal 串行化以修复一个槽位覆盖竞态：窃贼先发布偷走的 head 范围再读取槽位时，主人可以回绕并覆盖这些槽位，表现为任务状态停在 `Queued`、所有队列为空、worker 全部休眠。Linux x86-64、GCC 13、同一 16 vCPU 容器上的最终观测：

| 配置 | 结果 |
| --- | --- |
| depth 9 / 1,2,4,8 worker | 中位数约 **1.98 / 1.45 / 1.26 / 1.16 s**；8/1 worker 比约 **0.59** |
| depth 9 / 8 worker | 最大 RSS 约 **0.56–0.67 GB**，maps 约 86 |
| depth 10 / 8 worker | 约 **9.1 s**，最大 RSS 约 **2.19 GB**，maps 152 |
| depth 9 / 8 worker 压力 | 按 10 秒 watchdog 连续 100 次退出码 0；修复前的同配置会间歇出现所有队列为空的挂起 |

对照上一轮 Linux 记录，depth 9 的 1/2/4/8 worker 从约 2.47/4.44/5.04/6.27 秒降到约 1.98/1.45/1.26/1.16 秒，depth 10/8 worker 从约 50–52 秒降到约 9 秒，RSS 约降 20%。8 worker 的总 CPU 时间仍明显高于单 worker（本轮一次观测约 6.2 秒对 1.8 秒）；这是能效保留项，不是任务堆队列挂起。

后续把 `TaskCtx` 的未处理错误和 catch 错误状态改为按需分配后，同机 `depth 9`/8 worker 对照的峰值 RSS 从约 0.60–0.62 GB 降到约 0.55–0.59 GB；失败任务和 catch 路径仍由完整回归覆盖。

CI 的 `stack-map-linux` job 现在除 depth 8 映射/RSS 门禁外，还运行 depth 9 的 1/4 worker 扩展比门禁（`--max-scaling-ratio 1.75`、RSS 900 MiB）和 depth 10/8 worker 的 RSS 门禁（2600 MiB）。GitHub 标准 `ubuntu-24.04` runner 只有 4 vCPU；在该环境上 8 worker 是超订阅，实测会比 1 worker 慢（约 2.69 秒对 1.46 秒），所以门禁只比较 1 与 4，扩展数据仍由 `performance.yml` 的 1,2,4,8 worker 记录保存。

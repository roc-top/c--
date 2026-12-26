# c-- 编译器与生成产物性能评估

日期：2026-12-25  
分支：`codex/prod-hardening-phase2-20261224`（评估基线 `2684bc0`）  
运行时验证基线：`9992428`；其后提交只涉及 TSan 矩阵、CI 门禁和文档。

后续更新（2026-12-25）：代码基线 `43db473`（包含 `dde45f7`），新增后端阶段计时、CPU 口径编译基准、统一产物采样和 GC worker 空闲等待修复；新增实测见第 6 节。第 1–5 节保留为前一轮基线。

## 结论摘要

- 编译器时间主要花在对象生成，前端/IR 不是瓶颈：Linux 上 `boundary` 的 `--check` 约 6 ms、`--emit-ir` 约 28 ms，而 `--type=obj` 约 1.9 s。后续编译器性能工作应优先做 backend/MC 对象生成剖析。
- 生成产物在 Linux 本机的任务吞吐为约 **151k tasks/s**（4 worker，20 万任务），`async_preempt` 约 **11.6 ms/次**；GC 测试中 GC CPU 占比约 **6–15%**，最大 finish STW 暂停在本地 5 次中位数下小于 **0.5 ms**。
- 六端 CI artifact 显示平台差异明显：同一套 4 vCPU 标准 runner 上，任务吞吐约 80k–151k tasks/s，异步抢占约 10.6–18.1 ms/次；macOS x64 的 depth-8 fanout 8.1 s 明显偏慢，Windows 的空转 CPU/部分 RSS 指标不可用。
- `depth 10` 的剩余 GB 级 RSS 主要来自挂起语言栈常驻页，不是 `Task` 控制块；这仍是下一阶段的内存主项。
- 后续更新（第 6 节）进一步定位：x86-64 的 `boundary` 成本主要在 `RAGreedy` 寄存器分配，AArch64 主要在 `mid-end`；GC worker 的空闲轮询已修复，六端标准化采样和六端完整回归均已通过。旧报告中的“4 vCPU 标准 runner”假设应更新为：Linux/Windows/macOS x64 为 4 个逻辑 CPU，macOS ARM64 为 3 个。

## 1. 环境和版本

| 项目 | 值 |
| --- | --- |
| Linux 评估机 | x86_64 容器，16 逻辑 CPU（Intel i9-9880H），8 GiB 内存，Linux 6.12.76-linuxkit |
| Linux 编译器 | GCC 13.3.0，CMake 3.31.10，Release |
| macOS 评估机 | macOS 14.8.4 x86_64，16 逻辑 CPU |
| macOS 编译器 | Apple Clang 16.0.0，Release |
| 编译器源码 | 当前分支 `2684bc0` |
| 产物性能 CI | Performance workflow，run [51769284363](https://github.com/roc-top/c--/actions/runs/51769284363)，runtime 基线 `9992428` |

本报告是本机/标准 runner 的一次观测，不是跨机器 SLA。本机容器与其他进程共享宿主 CPU，短任务波动明显；文中的每个本地数字都注明采样次数或 range。

## 2. 编译器性能

### 2.1 端到端对象编译

`test/bench_compile.py --type=obj`（默认带调试元数据），10 次中位数，单位 ms：

| case | Linux x86_64 | macOS x86_64 |
| --- | ---: | ---: |
| boundary | 1854.0 | 1413.5 |
| syntax_cover | 478.8 | 451.7 |
| recursion | 20.0 | 21.3 |
| opt_codegen | 19.9 | 21.6 |

`boundary`/`syntax_cover` 是约 12 KiB 的多特性源文件；`recursion`/`opt_codegen` 是 4 KiB 小文件，时间主要包含进程启动和代码生成。

### 2.2 阶段拆分

Linux 上使用 `--check`、`--emit-ir`、`--type=obj`、`--type=obj --no-debug-info`，每项预热 1 次后取 5 次中位数；峰值 RSS 由 `wait4` 的 `ru_maxrss` 取得：

| case | check ms | IR ms | object ms | object no-debug ms | 峰值 RSS MB |
| --- | ---: | ---: | ---: | ---: | ---: |
| boundary | 5.9 | 28.4 | 1968.0 | 2052.6 | 36.4 |
| syntax_cover | 7.2 | 20.7 | 484.8 | 419.3 | 25.1 |
| recursion | 4.8 | 7.4 | 13.5 | 13.5 | 13.2 |
| opt_codegen | 4.9 | 7.2 | 13.9 | 14.1 | 13.2 |
| frontend_stress | 5.6 | 10.0 | 56.7 | 59.5 | 13.2 |
| wide_combo | 5.1 | 13.2 | 177.6 | 179.4 | 13.9 |

对象生成占 `boundary` 编译时间的约 99%，`syntax_cover` 约 96%，`frontend_stress` 约 82%。编译器峰值 RSS 在 13–36 MB 范围。

观察：

- `--no-debug-info` 在 Linux ELF 产物上没有带来稳定的编译时间或产物大小收益；`boundary` 两种对象大小约 2,062,776 / 2,062,824 字节，且检查到的对象/可执行文件没有 `.debug_*` 段。这个标志的实际效果值得编译器侧单独确认。
- 本机与旧提交 `33f7eb7` 的交错 A/B 结果不稳定：小文件的 20 ms 级中位数在重复运行中会出现约 2 倍摆动，因此本报告不把这类 A/B 当作编译器回归结论；需要专用 runner 或基于 CPU 时间的更多采样才能稳定测出小幅差异。

## 3. 生成产物性能

### 3.1 本地 Linux x86_64（Release）

`run_production_bench.py`，GC 5 次中位数、其余阶段单次；任务吞吐使用 4 worker、20 万任务；fanout 为 depth 8 / 8 worker。

GC：

| config | wall ms | gc_ms | gc% | finish STW max us | start STW max us | live MB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| churn_1w | 2273.7 | 104.4 | 6.4 | 153.3 | 0.0 | 87.9 |
| churn_4w | 2286.6 | 99.6 | 6.0 | 45.5 | 0.0 | 87.9 |
| steady_1w | 4056.5 | 308.2 | 8.2 | 415.9 | 0.0 | 162.5 |
| steady_4w | 4506.4 | 301.1 | 7.8 | 298.4 | 24.3 | 149.1 |
| steady_memlimit | 5424.7 | 1000.7 | 14.2 | 164.7 | 27.5 | 76.1 |
| storm_1w | 270.1 | 23.2 | 15.3 | 11.9 | 2.5 | 2.2 |

其他产物指标：

| 指标 | 结果 |
| --- | --- |
| idle CPU（256 waiters，3 s 窗口） | 66.1 ms（无堆）/ 133.5 ms（有堆） |
| task throughput（4 worker，200k） | 151,118 tasks/s；1.323 s；峰值 RSS 14.0 MB |
| async_preempt（50 次） | 11.57 ms/次 |
| fanout depth 8 / 8 worker | 0.307 s；峰值 RSS 136.9 MB；maps 84 |
| generated SHA-256 microbenchmark（200k 次 compress，自定义补充） | 193.7 ms wall / 208.8 ms CPU；峰值 RSS 11.4 MB；可执行文件约 1.27 MB |

SHA 是一个补充性的生成代码 CPU 负载（从 `opt_sha256` 的 `compress` 提取并循环），不是仓库固有 CI 基准；由于宿主负载，其单次观测范围约 182–253 ms。

### 3.2 六端 CI artifact（4 vCPU 标准 runner，GC 3 次）

来自 [Performance run 51769284363](https://github.com/roc-top/c--/actions/runs/51769284363) 的 `production-*` artifact：

| target | task throughput | async ms/preempt | idle 无堆/有堆 ms | fanout depth8 s | fanout RSS MB |
| --- | ---: | ---: | ---: | ---: | ---: |
| Linux x86_64 | 132.0k tasks/s | 15.62 | 16.5 / 46.3 | 0.716 | 139.2 |
| Linux ARM64 | 86.7k | 10.64 | 9.0 / 30.3 | 0.661 | 145.2 |
| macOS x86_64 | 79.9k | 18.06 | 90.4 / 81.2（含噪声） | 8.513 | 不测 |
| macOS ARM64 | 150.8k | 12.99 | 10.3 / 19.2 | 1.460 | 不测 |
| Windows x64 | 131.5k | 16.05 | 不可用 / 不可用 | 3.427 | 不测 |
| Windows ARM64 | 116.5k | 16.37 | 不可用 / 15.6 | 1.445 | 不测 |

说明：

- 这些 runner 是 4 vCPU，fanout 的 8 worker 属于超订阅；时间不能直接与本机 16 vCPU 容器比较。
- Windows x64 的 `idle` 两个值都是 0，表示该平台没有有效测量；macOS x64 的 `idle_with_heap` 低于 `idle_no_heap`，属于测量噪声。
- CI 中 GC 的 `steady_1w` GC CPU 占比约 4.7–22.5%，`steady_memlimit` 约 4.4–18.7%；Windows runner 的 GC wall 时间明显更长（部分配置约 10–22 s），不宜用它们判断架构优劣。
- 同一套代码在本机与 CI Linux 上数值差异大（如 fanout 0.307 s 对 0.716 s、idle 66/133 ms 对 16.5/46.3 ms），主要是 runner 硬件与共享宿主负载差异；要看趋势应在同一类 runner 上连续采集。

### 3.3 与阶段内旧提交 `33f7eb7` 的参考

本地同一容器、同一配置各 5 次 GC/一次其他阶段的对照中，比较稳的差异是：

- fanout depth 8 / 8 worker 峰值 RSS：约 152.6 MB → 136.9 MB；
- task throughput：约 148.7k → 151.1k tasks/s；
- idle with heap：约 139.2 ms → 133.5 ms；
- async preempt：约 11.63 → 11.57 ms。

GC 的 wall/GC CPU 中位数受本机共享负载影响很大，未据此判定回归；编译器 A/B 的短任务波动同样不足以支持结论。

## 4. 瓶颈判断与建议

1. **编译器瓶颈在对象生成，不在前端。** 建议在 backend 的寄存器分配、指令选择、MC 编码和对象写出之间加可选计时，先定位 `boundary` 的约 2 s 成本；再决定是优化 codegen 还是对象写出。
2. **编译器基准需要专用测量方式。** 20 ms 级用例在当前共享宿主机上噪声过大；建议在安静 runner 上使用 CPU 时间、更多迭代和较大语料，并记录 p90/峰值 RSS。可把 `test/bench_compile.py` 接入独立、非阻塞的性能 workflow，而不是只看单次墙钟时间。
3. **确认 `--no-debug-info` 的实际语义。** 当前 Linux 对象/可执行文件没有可观测的调试段，关闭它也没有稳定收益；如果这是预期行为，应修正帮助文本或增加针对 debug 元数据的回归检查。
4. **产物侧优先看 GC 后台 CPU 和异步抢占延迟。** 空闲有堆时进程 CPU 约为无堆时的 2–2.8 倍（本机与 Linux CI 都可见）；`async_preempt` 约 10–18 ms/次，若服务对尾延迟敏感，应单独测分布并优化唤醒/抢占路径。
5. **跨平台结果需要按 runner 归一化。** macOS x64 的 fanout 8.5 s、Windows 的空转 CPU 缺失、Windows runner 的 GC wall 偏大，都是平台/测量缺口；下一轮评估应固定 runner 类型和 worker 数。
6. **内存主项仍是语言栈。** 之前的 depth-10 采样显示语言栈预留约 52 GiB 虚拟地址空间、RSS 约 1.95 GB；继续缩小 `Task` 不是主要方向，应研究减少同时挂起的语言栈或每任务栈用量。

## 5. 复现入口

- 编译器：`python3 test/bench_compile.py build-eval/c-- --runs 10`；阶段拆分见 `--check`、`--emit-ir`、`--type=obj`、`--type=obj --no-debug-info`。
- 产物：`python3 test/bench/run_production_bench.py --compiler build-eval/c-- --build build-eval --runs 5 --task-count 200000`。
- 六端 CI：`performance.yml` 的 `performance-*` artifacts；本次来自 run 51769284363。
- 补充 SHA 微基准源码和本地 JSON 为 `/tmp` 临时文件，未提交到仓库；正式 CI 可增加一个生成代码 CPU 基准后再固化为回归门禁。

## 6. 2026-12-25 后续更新：阶段定位、标准化采样与 GC 空闲修复

代码基线 `43db473`（基于 `dde45f7`）。本轮性能采集在临时分支 `f41b0b3` 上运行：该分支只把本分支的 `performance.yml` 复制为 `six-end.yml`，生产代码与 `43db473` 相同；`compile-*.json`/`production-*.json` 的 `git_sha` 因此是 `f41b0b3`。CI run：[51787549130](https://github.com/roc-top/c--/actions/runs/51787549130)。

六个目标使用 GitHub 标准 runner；实际 `cpu_count`、`ImageOS`、`ImageVersion` 已写入每个生产 JSON 的 `platform` 字段：Linux x64/ARM64、Windows x64/ARM64 和 macOS x64 均为 4 个逻辑 CPU，macOS ARM64 为 3 个。本轮统一口径为：GC 3 次、focus 5 次、fanout depth 8 / 4 worker、任务吞吐 4 worker / 20 万、编译基准 20 次中位数。编译器基准和生产指标来自同一次采集；macOS ARM64 首次排队 job 被取消，重跑 attempt 2 通过，最终该 run 六端全部成功。

### 6.1 编译器阶段计时

新增默认关闭的 `--time-phases`：报告只写 stderr，不改变产物，输出 `mid-end`、`ir-translate`、`machine-passes`、`register-allocation`、`instruction-selection`、`mc-encoding` 和 `object-write`。`mid-end` 是默认优化管线；`register-allocation` 是 `machine-passes` 的子项，不能相加；AArch64 的字编码发生在指令选择内，`mc-encoding` 列只统计选择后的对象编码/布局。新增 `cli_time_phases` CTest 检查完整阶段输出，并确认不污染 stdout。

下表为每个目标一次 `--no-debug-info` 阶段计的墙钟毫秒数（单次值，受 runner 调度影响，不用于跨平台绝对比较）：

| target | mid-end | ir-translate | machine-passes | register-allocation | instruction-selection | mc-encoding | object-write |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Linux x64 | 115.5 | 12.0 | 553.1 | 531.8 | 8.5 | 16.0 | 2.0 |
| Linux ARM64 | 107.4 | 9.3 | 29.3 | 17.8 | 1.0 | 0.4 | 0.4 |
| macOS x64 | 287.3 | 22.7 | 1914.5 | 1860.6 | 27.7 | 42.6 | 41.1 |
| macOS ARM64 | 117.1 | 10.4 | 32.9 | 20.5 | 1.0 | 0.1 | 0.4 |
| Windows x64 | 236.5 | 17.3 | 765.1 | 731.9 | 18.1 | 28.7 | 2.2 |
| Windows ARM64 | 175.1 | 12.3 | 43.5 | 25.7 | 1.0 | 0.1 | 0.7 |

对应 20 次中位数编译时间（CPU / 墙钟，单位 ms；Windows 没有可用的子进程 CPU 计时，只报墙钟）：

| target | boundary | syntax_cover | recursion | opt_codegen |
| --- | ---: | ---: | ---: | ---: |
| Linux x64 | 730.0 / 765.4 | 209.1 / 214.1 | 5.0 / 7.4 | 5.2 / 7.4 |
| Linux ARM64 | 165.5 / 214.0 | 65.8 / 113.7 | 3.0 / 3.2 | 3.4 / 7.3 |
| macOS x64 | 2038.0 / 2158.0 | 537.2 / 634.1 | 13.4 / 30.1 | 14.4 / 25.7 |
| macOS ARM64 | 196.0 / 204.4 | 78.8 / 79.9 | 6.0 / 7.0 | 6.5 / 7.6 |
| Windows x64 | — / 1071.8 | — / 323.4 | — / 14.2 | — / 15.1 |
| Windows ARM64 | — / 264.9 | — / 117.5 | — / 16.1 | — / 16.5 |

观察：

- x64 的 `boundary` 成本集中在寄存器分配：Linux x64 为 531.8 ms、macOS x64 为 1860.6 ms、Windows x64 为 731.9 ms，均占各自 `machine-passes` 的约 96–97%。ARM64 上 RA 只占 `machine-passes` 的约六成，最大项是 `mid-end`（Linux ARM64 107.4 ms、macOS ARM64 117.1 ms、Windows ARM64 175.1 ms）。
- 前端/IR 与指令选择、MC 编码、对象写出都不是 `boundary` 的主要成本；macOS x64 的 MC 编码/写出约 43/41 ms，仍远小于 RA。下一步若优化编译器，应先剖析 x86 `RAGreedy`，而不是继续优化指令选择或 writer。
- 之前共享容器上的“boundary 约 2 s”不能直接当作安静 runner 的结论：本轮 macOS x64 标准 runner 的 boundary CPU 仍约 2.04 s，Linux x64 约 0.73 s，Linux ARM64 约 0.17 s。编译基准已改为 20 次、CPU 时间为主要口径，Windows 回退墙钟。

### 6.2 GC 后台空闲 CPU

`gcWorkerLoop` 以前每 1 ms 醒来并检查堆；堆即使完全空闲，也会额外消耗 CPU。现在 GC worker 在无工作时等待条件变量（50 ms 安全超时），由 1 ms 的调度监控线程在发现标记、清扫、终结器或停世界检查点工作时唤醒，仍保留原有的 GC 响应路径。

同一 Linux 容器、3 秒窗口、256 个 waiter、3 次中位数的 A/B：

| runtime | idle_no_heap ms | idle_with_heap ms |
| --- | ---: | ---: |
| 修复前（`build-linux`） | 68.7 | 133.9 |
| 修复后 | 68.6 | 78.3 |

修复后的完整本地 production bench 中，无堆/有堆分别为 72.1 / 72.4 ms；在有堆时已接近无堆。CI 的 5 次中位数见 6.3 节。Windows 的进程 CPU 记账在 3 秒窗口内低于一个约 15.6 ms 的 tick 时读数为 0，因此 Windows 的 0 是分辨率问题，不等于与 POSIX 的绝对 CPU 相同。

### 6.3 统一口径下的产物指标

本轮统一采用 focus 5 次中位数、fanout depth 8 / 4 worker，并记录 runner 信息。异步抢占每次采样包含 50 次无安全点自旋；括号内为 5 次采样的 p90。

| target | task throughput (tasks/s) | async median (p90) ms | idle 无堆/有堆 ms | fanout depth8 / 4 worker s |
| --- | ---: | ---: | ---: | ---: |
| Linux x64 | 194,065 | 10.68 (10.71) | 18.5 / 23.9 | 0.203 |
| Linux ARM64 | 131,002 | 10.60 (10.61) | 4.9 / 7.3 | 0.203 |
| macOS x64 | 100,137 | 17.20 (19.09) | 32.7 / 38.4 | 2.581 |
| macOS ARM64 | 200,492 | 13.39 (14.05) | 12.8 / 12.1 | 0.921 |
| Windows x64 | 133,674 | 15.95 (18.14) | 0 / 0* | 1.766 |
| Windows ARM64 | 72,807 | 16.13 (16.77) | 0 / 0* | 1.618 |

\* Windows idle 低于进程 CPU 记账分辨率，见 6.2。Linux x64/ARM64 的 fanout 峰值 RSS 分别约 130–146 MB 和 130–166 MB；其他平台未采样。worker 数在 task/fanout 上固定为 4，但标准 macOS ARM64 runner 只有 3 个逻辑 CPU；这是本轮无法消除的 runner 硬件差异（没有 4 vCPU 的标准 macOS ARM64 runner），应在吞吐和 fanout 比较中计入，严格按可用 vCPU 对齐时可在下一轮改用 3 worker。

异步抢占的稳定值接近 10 ms 时间片：`kSliceNs` 为 10 ms，监控线程只在任务竞争且时间片到期后投递异步让出。Linux 两种架构的中位数/p90 几乎重合（10.60–10.71 ms）；Windows 约 16 ms、macOS x64 约 17 ms，额外差异来自各自的 SuspendThread/信号和调度路径，而不是尾部抖动。旧 CI 中 Linux x64 的 15.62 ms 是单次观测，新的 5 次采样显示中位数 10.68 ms。

macOS x64 fanout 的旧 8.5 s 是 8 worker 超订阅下的单次值；统一为 4 worker/5 次后中位数 2.58 s。本机同一时段交替 A/B（旧提交 `bc89fe9` 与当前 `43db473` 各 5 次）为 1.96 s 对 1.71 s，没有发现当前调度/GC 修复导致 macOS x64 回归；本机历史上 1.21–2.7 s 的范围说明共享宿主负载波动很大。它仍明显慢于 Linux/Windows，因此不能再把旧 8.5 s 归因于任务调度回归：macos-15-intel runner 的 CPU 与 macOS x64 调度开销仍是主要解释，后续需用专门的 macOS x64 runner 复测。旧 CI 的 macOS x64 idle_with_heap 低于无堆的倒挂也消失，新中位数为 32.7 / 38.4 ms。

### 6.4 内存：语言栈页粒度与空闲页实验

当前 Linux x64 CI 的 depth 10 / 8 worker fanout：约 11.00 s、峰值 RSS 约 1.60 GB、maps 138（本地 16 vCPU 容器一次测得约 7.88 s、1.73 GB，maps 149）。上一轮记录约 1.95 GB，差异来自本轮 scheduler/GC 修复及采样环境，不能单独归因于内存改动。

进一步检查 fanout 任务帧：生成的 `cm$tree` 帧约 288 B；`cm_group_wait`、`waitGroupChildren`、`suspendLanguage`、`suspendQuiet`、`parkHere` 等运行时 await/挂起帧各约 0.1–0.4 KiB，合计约 1.3 KiB，已经小于一个 4 KiB 页。前次采样约 20.8 万个并发挂起栈，仅页粒度下限就约 0.83 GiB；继续压小帧到一页以内对 RSS 帮助有限。

同日试验对 Linux arena 中超出 8 块缓存的空闲栈在 `release` 时 `madvise` 丢弃 16 KiB 常驻页：depth 10 / 8 worker 的峰值 RSS 仅从约 1.84 GB 降到约 1.76 GB，但运行时间从约 8.6 s 恶化到 107.9 s，已回退。结论是空闲栈保留页是复用性能取舍，不是主要优化方向；继续降低语言栈内存需要减少同时挂起的栈数量，或把挂起栈搬到可压缩/可回收的表示，而不是继续缩小单个 `Task`。

### 6.5 验证与复现

- Linux 完整 CTest：**470/470**；macOS 本机完整 CTest：**472/472**；新增 `cli_time_phases` 通过。
- Scheduler TSan 门禁（`test/run_scheduler_sanitizers.sh`）：通过。
- 六端性能 CI：run [51787549130](https://github.com/roc-top/c--/actions/runs/51787549130) attempt 2 全部成功（macOS ARM64 首次排队 job 被取消后重跑成功）。
- 六端完整回归：run [51789268500](https://github.com/roc-top/c--/actions/runs/51789268500) 全部成功（code `43db473`，`repeat=10`、`tasks=100000`、完整 CTest + runtime smoke/HTTP）。
- 复现：
  - 阶段计时：`build-eval/c-- --time-phases --type=obj test/e2e/boundary.c-- -o /tmp/boundary.o`
  - 编译基准：`python3 test/bench_compile.py build-eval/c-- --runs 20`
  - 产物：`python3 test/bench/run_production_bench.py --compiler build-eval/c-- --build build-eval --runs 3 --focus-samples 5 --fanout-workers 4 --task-count 200000`

## 7. 2026-12-25 x64 极端优化：对象/var 产物与任务运行时

本轮只做本机 x64；ARM 改在下一阶段。本机 Linux 容器为 x86_64（16 逻辑 CPU，Intel i9-9880H，8 GiB 内存），编译器和运行时均为 Release。最终对照使用 `test/bench/compare/run_compare.py`：C-- 用默认 O2 管线并加 `--no-debug-info`，C++ 用 `g++ -O2 -std=c++17`，Go 用默认 `go build`，每个产物预热 1 次后取 5 次中位数，输出一致才计入。

### 7.1 产物优化

1. **循环外局部对象的非空事实**：初始化自 `new` 且函数内从未改绑的局部引用，在跨基本块时继续被视为非空；字段/方法访问只在可能为空时才发空检查。`object_fields` 的循环内空判断消失后，默认 O2 能继续做循环优化。
2. **非逃逸局部对象标量替换**：无基类、无构造器、无字段初始化器、无 finalizer，且只作为直接字段读写基址的局部对象，不再分配堆对象，字段直接成为帧槽。`var` 字段因此走栈根直接写，跳过运行时调用；类和字段的 GC 生命周期仍由现有帧根/位图机制负责。
3. **无 atomic 程序的 var 写快路径**：整程序没有 `atomic` 且没有 extern 时，`cm_var_store_noatomic` 在“新旧值都不是 GC 引用”的情况下只做 16 字节槽的条纹锁替换，不拿堆锁、不切系统栈；任一值是引用时回退到原有 `storeValue`/`onSystem` 写屏障路径。16 字节槽仍由 `SlotAccess` 保证与根扫描互斥。
4. **IR 块内转发与聚合折简**：对地址未逃逸的 alloca 做同块 store→load 转发，并折简 `extractvalue(insertvalue(...), k)`，让 SCCP 看到已知的 var tag；随后删除只剩 store 的 alloca。引用槽只有在能证明所有 store 的 tag 都是编译期非引用表示时才删除，标量槽直接删除；`var_local`/`object_var` 的循环因此消掉了 tag 检查与重复 var 槽访问。
5. **整数转换折简**：O2 现在把 `trunc(sext/zext(x))` 在目标宽度不超过 `x` 时直接改写成对 `x` 的截断；等宽时整条转换消失。`var` 装箱/拆箱经过 i64 载荷后留下的符号扩展链因此被消掉，`var_local`/`object_var` 的循环不再逐值做冗余 64 位扩展再截回 32 位。

### 7.2 运行时优化

1. **单 await 不唤醒空闲 worker**：`await f(...)` 生成的单个任务在提交后父任务会立即挂起并让出 P，因此不再为它调用 `wakeAnySleeper`。父任务让出的 P 会直接运行本地队列里的子任务；fanout/显式任务组仍保留正常唤醒。
2. **sysmon 事件驱动空闲等待**：当没有任务正在 `execute()` 时，sysmon 用条件变量等待（10 ms 上限），任务开始执行时由执行计数从 0→1 立即唤醒，之后恢复 1 ms 监控节奏；无执行者时跳过无意义的机器锁扫描。调度器停止时也唤醒 sysmon 退出。
3. **组子任务内联存储**：`GroupCtx` 的前 4 个子任务引用直接内联，超过 4 个才退回向量。fanout 的典型组不再为 `children.reserve(4)` 每次额外分配 64 字节。
4. **减少句柄复制**：`cm_await` 直接引用句柄槽；`cm_group_wait`/`cm_group_abort` 不再先拷贝一份 `shared_ptr<GroupCtx>`。
5. **Task 回调去弱引用原子**：普通 C ABI 任务的 resume/completion 回调直接携带 `TaskCtx*`，`parentGroup` 也改为由父组保活的原生指针；父 group/await 在调度器 Task 完成回调之后才释放子 TaskCtx，因此不会出现悬垂。分离任务仍由回调捕获强引用；消除了每任务每次 resume 的 weak_ptr 计数。
6. **sleep 定时器快路径**：维护 `sleepTimerCount_` 原子计数，函数入口在无竞争且无 sleep 定时器时不读时钟、不拿 `timerMutex_` 收割。`takeDueSleepers` 等实际路径仍保留原锁和重验。
7. **标量单 await 融合**：当被 await 函数的参数和结果都是纯标量（且参数记录不超过 64 字节）时，编译器把参数记录放在父任务栈上，由 `cm_await_call_scalar` 复制进 `ScalarTaskCtx` 的内联区；子任务结果直接按值返回。这样每个 await 不再分配 GC 参数对象、不登记 argRoot、不分配任务句柄包装，也不再调用 `cm_task_release`。
8. **标量 await 组融合**：`cm_group_go_scalar` 以同样方式派发纯标量组任务并返回子任务令牌；`cm_group_wait` 成功后、`cm_group_commit` 前，`cm_group_result_scalar` 按令牌读取标量结果。fanout 等常见组任务的每个子任务因此跳过 GC 参数对象和 argRoot 登记；混合组仍对非标量条目走原路径。
9. **首个等待者内联**：`Task` 现在内联保存第一个 waiter，只有同一依赖存在并发多等待者时才分配溢出向量。单 await 和 fanout 的常见父子等待因此不再为 `unique_ptr<vector>` 和 waiter 缓冲区各做一次堆分配；溢出路径由 `runtime_multi_await` 覆盖。
10. **任务发布改为每机器自旋锁**：`runningTask` 的绑定/解绑原来每个任务都拿一次全局 `interruptMutex_`，并和监控/GC 线程竞争。现在改为每台 `Machine` 一个 `SpinLock`；监控只在这个短窗口内读取或清除任务、写异步请求和抬代号，`hasRunCompetition` 移到临界区外。稳定负载下交错 A/B：task 272.4→253.2 ms、fanout 209.4→183.2 ms（约 7.1% / 12.5%）；同时移除了 `bindStack`/`unbindStack` 每任务两次 pthread mutex。
11. **任务完成后延迟发布 retired**：`execute` 原来先 `task->selfHandle()` 锁一次弱自句柄保活，`finishTask` 又立刻把任务挂到 retired；现在把 retired 发布和 host join 通知移到 frame-scan 互斥释放之后，整段 execute 由 `live_` 的强引用保活，不再需要每任务一次 weak_ptr 加锁。交错 A/B：task 232.7→229.0 ms、fanout 154.9→146.6 ms（约 1.6% / 5.4%）。后续 TSan 发现发布 retired 后仍读取 `task->joinWaiters` 与任务析构竞争；现在在发布前读取该标志，发布后不再访问 Task。
12. **sysmon 执行计数并入 worldState**：`execute` 原来同时维护 `worldState_` 低位的执行入口数和另一个全局 `executing_` 计数；两者语义重合。现在 sysmon 直接看 `worldState_` 低位，首次 0→1 时唤醒 sysmon，删除 `executing_` 的每任务 fetch_add/fetch_sub。交错 A/B：task 203.4→203.5 ms（基本持平）、fanout 141.7→135.5 ms（约 4.4%），fanout CPU 454.8→427.4 ms（约 6.0%）。
13. **缩小 TaskCtx**：把仅非标量参数和 catch 才用的 `Heap::Root argRoot` 与 `held` 从每个 `TaskCtx` 移到按需分配的 `TaskAux`。fast bundle 因此少 32 字节；标量任务不产生额外分配。交错 A/B：task 202.4→202.1 ms（CPU 约 -0.9%）、fanout 137.0→130.9 ms（约 -4.5%），fanout CPU 445.6→422.5 ms（约 -5.2%）。
14. **通用任务回调延迟分配**：`Scheduler::Task` 不再为每个任务内联两个 `std::function` 和一个 `cleanup` 包装；通用任务按需分配一个 `Callbacks` 对象，标量 fast 任务只保留 24 字节裸回调字段。固定 4 核、随机顺序 25 轮 tournament 中，`TaskCtx` 瘦身后 task 237.0→236.5 ms（持平）、fanout 187.4→180.9 ms（约 -3.5%），fanout CPU 580.9→563.7 ms（约 -3.0%）。代价是通用（非 fast）任务多一次 `Callbacks` 分配。
15. **等待者登记复用 selfWeak**：`suspendAwait` 原来每次登记等待者都先 `task->selfHandle()` 做一次弱→强锁，再拿临时 Handle 构造 `weak_ptr`。现在直接复制任务已有的 `selfWeak`，栈式任务列表也直接存 `selfWeak`，省掉临时强引用计数。固定 4 核、随机顺序 31 轮 A/B：task 245.3→236.7 ms（约 -3.5%，CPU 249.8→241.5 ms）、fanout 177.8→175.6 ms（约 -1.2%，CPU 基本持平）。
16. **fast TaskCtx 不再保存第二份弱引用**：TaskCtx 原来另存一份指向同一 Scheduler::Task 的 `weakHandle`，Task 自身又存 `selfWeak`。现在 TaskCtx 只存裸 Task 指针，需要 Handle 时复用 `Task::selfWeak.lock()`；同时提交时把临时 Handle 移入 `submitPrepared`。固定 4 核、随机顺序 31 轮 A/B：task 214.0→208.1 ms（约 -2.8%，CPU 218.3→212.4 ms）、fanout 167.1→165.7 ms（约 -0.8%，CPU 516.5→509.1 ms）。
17. **waitChildComplete 的 fast 完成检查**：fast 子任务以 `TaskCtx::done` 作为等待者可见完成点；父任务被唤醒后先在语言栈读取该原子标志，已完成就直接退出等待循环，不再为读取同一个状态切到 system 栈。固定 4 核、随机顺序 25 轮 A/B：task 218.6→216.0 ms（约 -1.2%，CPU 223.3→220.0 ms）；fanout 主等待走 `waitGroupChildren`，测得的 fanout 波动视为噪声。
18. **live_ 登记锁改为自旋锁**：`live_` 的全局登记/退休摘除原来使用 `std::mutex`，每任务提交都要争用一次 futex 锁。现在改为 `sync::SpinLock`，并给 `SpinLock` 补上 `try_lock` 供统计快照使用；GC/STW 扫描和 shutdown 临界区仍在锁内。固定 4 核、随机顺序 31 轮 A/B：task 222.6→216.2 ms（约 -2.9%，CPU 227.8→221.0 ms）、fanout 179.3→156.7 ms（约 -12.6%，CPU 558.4→524.1 ms）。
19. **live_ 按 worker 分片**：fast C ABI 任务按提交 worker 的 `Processor::index` 登记到 16 个分片之一，通用/宿主任务走独立全局分片；退休链表也分片，提交只 drain 所属分片。GC 栈扫描改为逐分片原地扫描，避免为一次扫描复制全部 Handle。固定 4 核、随机顺序 25 轮 A/B（基线为全局 selfWeak/spinlock 版本）：task 190.6→189.8 ms（约 -0.4%，CPU 195.0→193.5 ms）、fanout 121.1→117.9 ms（约 -2.6%，CPU 402.8→381.4 ms，约 -5.3%）。此前先做的“快照复制 Handle 再扫描”版本会让 task 回退，改为原地分片扫描后消失。
20. **组等待改为等待最后启动的未完成子任务**：原来 `waitGroupChildren`/隐式组等待取第一个未完成子任务作为依赖，四个并行子任务依次完成时父任务会被多次唤醒并反复扫描。现在取最后一个未完成子任务；最后一个通常最晚完成，父任务通常一次唤醒即可收尾。固定 4 核、随机顺序 25 轮 A/B：task 232.3→230.3 ms（约 -0.9%，CPU 237.2→234.8 ms）、fanout 147.3→136.0 ms（约 -7.7%，CPU 485.7→431.4 ms，约 -11.2%）。子任务失败仍会立即设置组失败并取消其他子任务，父任务的取消/超时检查仍走原路径。
21. **组任务/GroupCtx 线程本地对象池**：fanout 每个组节点都会分配 `FastTaskBundle` 和 `GroupCtx`，并在组关闭时释放；profile 中 malloc/free 及堆扩展 mprotect 仍占 spawn 的显著部分。现在组任务的 fast bundle 和 GroupCtx 走线程本地空闲链（每组/每任务控制块大小独立、每线程上限 256 块、线程退出归还），单 await 任务仍走默认分配器以避免 task 回退；sanitizer 构建自动回退到默认分配器。固定 4 核、随机顺序 31 轮 A/B：task 225.9→225.9 ms（CPU 230.8→230.6 ms，持平）、fanout 144.7→140.8 ms（约 -2.7%，CPU 463.6→459.2 ms，约 -0.9%）。
22. **activeGroups 小容器内联**：组持有任务的 `activeGroups` 原来总是从 `std::vector` 首次分配；每个组持有者通常只有一个活动组。现在前两个条目内联，只有嵌套超过容量才分配溢出向量，关闭组时用内联 erase 路径。固定 4 核、随机顺序 31 轮 A/B：task 230.5→228.7 ms（约 -0.8% wall，CPU 约 -0.4%）、fanout 133.7→133.1 ms（wall 基本持平，CPU 440.9→429.7 ms，约 -2.5%）。
23. **runningTask 改读侧计数协议**：`bindStack`/`unbindStack` 原来每个任务各拿一次 `Machine::interruptLock`，sysmon 读取当前任务也拿这把锁。现在 `bindStack` 以 seq_cst 发布 `runningTask`，监控读者先增加 `runningTaskReaders` 再读取；`unbindStack` 清空后等待读者归零才返回。固定 4 核、随机顺序 31 轮 A/B：task 210.0→206.7 ms（约 -1.6%，CPU 213.6→210.7 ms，约 -1.4%）、fanout 113.6→113.5 ms（基本持平）。
24. **对象池跨线程兜底与 TaskAux 池**：线程本地对象缓存上限收到 64，满/空时经有界无锁 MPMC 队列在 worker 间复用；同时给 `TaskAux` 增加类级 `operator new/delete`，复用其对象内存而不改变 `TaskCtx` 字段类型。固定 4 核、随机顺序 31 轮 A/B：task 212.4→210.8 ms（约 -0.8%，CPU 216.9→215.3 ms）、fanout 115.7→113.9 ms（约 -1.6%，CPU 372.5→371.3 ms）。此前全局互斥池让 fanout 回退，已改为无锁队列；自定义 `unique_ptr` deleter 版本让 task 回退，已改为类级 new/delete。
25. **RunQueue 自旋锁**：每 P 本地运行队列的互斥锁改为 `sync::SpinLock`，临界区仍是短 push/pop/steal；`std::lock` 使用已有的 `try_lock` 做双队列加锁。固定 4 核、随机顺序 31 轮 A/B：task 219.4→217.6 ms（约 -0.8%，CPU 224.0→222.3 ms）、fanout 116.9→115.4 ms（约 -1.3%，CPU 384.1→376.6 ms，约 -2.0%）。
26. **异步抢占信号延迟保存 XMM**：`asyncPreemptSignal` 原来在 `asyncRequests`、断言安全 PC、任务/栈状态等校验之前就复制 256 字节 XMM 上下文；现在只提前保存 GPR/标量上下文，XMM 延迟到所有校验通过后再直接写入任务异步上下文。保留 GPR 提取顺序，避免 task 热路径回退。固定 4 核、随机顺序 31 轮 A/B：task 231.2→227.9 ms（约 -1.4%，CPU 236.5→233.5 ms）、fanout 133.3→130.0 ms（约 -2.5%，CPU 434.4→422.4 ms，约 -2.8%）。
27. **单 await 父字段移入 TaskAux**：`TaskCtx::singleAwaited` 只属于带单 await 的父任务，却被每个叶任务携带 16 字节。移到按需分配的 TaskAux 后，叶任务控制块再小 16 字节；父任务首次单 await 时分配一次并复用。两轮 31 轮 A/B：task 217.1→214.5 ms、再测 213.9→214.2 ms；fanout 121.9→122.7 ms、再测 129.8→129.4 ms，整体视为持平，保留为叶任务瘦身。
28. **fast 等待依赖复用控制块别名**：`waitChildComplete`、`waitGroupChildren` 和取消遍历原来通过 `Task::selfWeak.lock()` 构造 Action 依赖 Handle。fast 子任务的 TaskCtx 与 Task 在同一控制块内，父/组已经持有 TaskCtx 强引用，因此改用 `shared_ptr` aliasing 构造同一个控制块的 Task Handle，省掉弱引用加锁。组等待只额外做一次强引用；101 轮固定核随机顺序 A/B：task 213.5→211.0 ms（约 -1.2%，CPU 217.8→216.4 ms）、fanout 132.9→132.1 ms（约 -0.6%，CPU 435.0→433.1 ms）。
29. **完成路径单 waiter 内联**：`finishTask` 原来先把所有被唤醒的 waiter Handle 收集进 `std::vector<Handle>`，最常见的单 waiter 路径因此每个任务都多一次 malloc/free。现在把第一个 waiter 内联在栈对象里，只有多个 waiter 时才落到 vector。101 轮固定核随机顺序 A/B：task 219.7→215.9 ms（约 -1.7%，CPU 224.4→220.6 ms）、fanout 140.6→138.8 ms（约 -1.3%，CPU 458.0→457.4 ms）。
30. **正常完成路径跳过空取消调用**：`runSpawnedTask`、`completeSpawnedTask` 和隐式组正常路径原来无论 `toCancel` 是否为空都调用 `applyCancels`。现在空 vector 直接跳过。61 轮固定核随机顺序 A/B（基线为第 29 项）：task 214.4→212.6 ms（约 -0.8%，CPU 218.8→216.6 ms）、fanout 152.3→149.7 ms（约 -1.7%，CPU 501.9→488.4 ms）。
31. **Task 弱自引用延迟初始化**：`submitPrepared` 原来给每个任务都执行一次 `selfWeak = task`，但叶任务从不主动等待，只有会等待、park、睡眠或进入 stackful 调度的任务才需要它。现在首次需要时从 live 分片的 `liveShard/liveIndex` 取回自己的强 Handle 再建立弱引用；隐式组等待也改成用 TaskCtx 共享指针构造 aliasing Handle，去掉不再需要的裸 Task 路径。101 轮固定核随机顺序 A/B：task 176.1→172.4 ms（约 -2.1%，CPU 180.9→176.9 ms）、fanout 101.0→101.4 ms（约 +0.4%，基本持平）；另一组 61 轮为 task 210.0→202.7 ms、fanout 133.5→134.1 ms。
32. **fast 任务专用提交路径**：`submitPrepared` 即使对 fast 任务也要经过三个空的 `std::function` 参数、`callbacks` 分支、`capacityPending` 设置和通用关闭路径。新增 `submitFast`，只做 fast 任务需要的 owner/state/live_ 登记和队列投递。101 轮固定核随机顺序 A/B：task 204.0→201.2 ms（约 -1.4%，CPU 208.8→205.8 ms）、fanout 131.7→132.2 ms（约 +0.4%，基本持平）。
33. **异步信号延迟 GPR 提取**：在 XMM 保存已经延后之后，`asyncPreemptSignal` 还先提取 RDX/RSI 等全部 GPR，再检查安全 PC、任务状态和 `asyncRequests`。现在只先取 PC/SP/R15 做全部校验，校验通过后才提取其余寄存器和 XMM；未落地的信号不再做寄存器复制。101 轮固定核随机顺序 A/B：task 200.9→200.5 ms（约 -0.2%，CPU 206.2→205.6 ms）、fanout 136.9→136.4 ms（约 -0.4%，CPU 447.1→445.0 ms）。
34. **fast 提交不再返回 Handle**：`submitFast` 只返回成功与否；live_ 已持有强引用，父任务持有 TaskCtx。正常的 fast spawn 不再把提交 Handle 保留到函数末尾，只有 pre-cancelled 路径才从 TaskCtx 控制块临时构造 Handle。101 轮 A/B（基线为第 33 项）：task 208.9→206.7 ms（约 -1.1%，CPU 213.4→211.0 ms）、fanout 136.3→136.0 ms（基本持平）。
35. **fast 任务池改为 chunk 批量分配**：fanout 同时存活大量任务，池空时原来每个任务仍走一次 `malloc`/`free`，profile 中 `operator new`/`malloc` 和堆扩展 `mprotect` 占 spawn 的显著部分。现在线程本地 Bump 一次申请 64 个块切分，空池才批量申请；复用仍走 TLS 64 块缓存、全局无锁队列和溢出回收池；`hasFree` 标记使未发生过释放的路径（task）完全跳过池检查。101 轮固定核随机顺序 A/B：task 197.0→196.7 ms（约 -0.2%，CPU 201.6→201.2 ms）、fanout 127.8→120.5 ms（约 -5.7%，CPU 417.4→390.2 ms，约 -6.5%）。同一进程连续执行两次 `tree(8)` 结果均为 65536，峰值 RSS 129548 KB，相对单次的 122408 KB 未翻倍，说明回收路径生效。chunk 为进程生命周期持有，峰值 fast 对象数决定常驻内存；线程退出时丢弃其 TLS 残余块；sanitizer 构建仍回退默认分配器。
36. **spawn 组登记与句柄发布合并为一次共享锁**：`spawnTaskInternal` 原来在提交前拿共享锁登记 `group->children`/父任务 `singleAwaited`，提交后再拿一次共享锁发布 fast 句柄或通用 Handle；task 和 fanout 每种 spawn 因此两次读锁。现在提交成功后在同一个共享锁内完成组登记、`singleAwaited` 写入和句柄发布，超过 4 个内联槽的组才在提交前预登记以避免发布阶段分配；父 TaskAux 在锁外预分配、锁内发布。取消与发布由现有的 `preCancelled` 复查和共享/独占锁顺序兜底。101 轮固定核随机顺序 A/B：task 174.6→171.5 ms（约 -1.8%，CPU 178.7→175.3 ms）、fanout 108.8→106.6 ms（约 -2.0%，CPU 347.4→340.6 ms）。
37. **栈池空闲块保留最小入口窗口**：任务栈归还时原来统一缩到 `kStackMin`（16 KiB）；下一次任务入口又要扩到最小入口窗口（含保护区和增长储备，约 26 KiB），在支持撤销提交的平台上每个任务多一次 `madvise` 和再扩窗。现在池释放只缩到 `kStackMinWindow`，运行期超过该窗口的页仍回收；机器缓存本来已经如此。101 轮固定核随机顺序 A/B：task 199.2→198.5 ms（约 -0.35%，CPU 204.6→203.7 ms）、fanout 124.5→120.9 ms（约 -2.9%，CPU 398.7→384.8 ms，约 -3.5%）。fanout 峰值 RSS 141788→133844 KB，task 11444→11412 KB；空闲池块因此每块多保留约 10 KiB，目前没有自动收缩策略。32 块和 512 块保留上限版本都使 fanout 回退，已撤回。
38. **栈池空闲链改用自旋锁**：`StackPool::mu` 原来用 `std::mutex`，所有任务的栈块借还都要经过 futex 锁。临界区只做空闲链表和 retire 列表增删，现改为 `sync::SpinLock`；arena 创建涉及 64 MiB 的 mmap，移到静态函数局部 `std::mutex`，避免长临界区占用自旋锁。101 轮固定核随机顺序 A/B：task 200.0→197.4 ms（约 -1.3%，CPU 204.1→201.6 ms）、fanout 122.1→112.6 ms（约 -7.8%，CPU 389.6→363.0 ms，约 -6.8%）。arena 锁放对象字段和静态局部的直接 101 轮 A/B 基本等价，最终选择静态局部以避免改变 `StackPool` 对象布局。
39. **首个活动组内联到 TaskCtx**：fanout 每个组持有任务都在 `cm_group_begin` 时通过 `TaskAux::activeGroups` 保存自己的组，而 TaskAux 还包含 defer、argRoot、singleAwaited 等字段，实际只用到 64 字节的 activeGroups。现在 `TaskCtx` 内联一个 `activeGroup`，首个活动组直接放在这里；只有嵌套组或 defer 需要第二条链时才分配 TaskAux，取消/关闭时按原有顺序遍历 activeGroup 和 aux 链。101 轮 A/B：task 196.0→196.7 ms（+0.35%，噪声范围，CPU 200.5→200.9 ms）、fanout 112.5→109.3 ms（约 -2.8%，CPU 362.7→355.8 ms）。fanout 峰值 RSS 127148→124776 KB，task 11436→11396 KB；TaskCtx 增加 16 字节，但组持有任务不再需要 TaskAux，净内存下降。
40. **单 await 任务也使用 chunk 池**：第 21 项的 fast 对象池只覆盖组任务，单 await 的 `FastTaskBundle` 仍走默认 `make_shared`/`free`。第 35 项把池改成 chunk 批量切块后，单 await 也走 `FastTaskAllocator<FastTaskBundle>`；任务完成后块回到 TLS 缓存，避免重复 `malloc/free`，sanitizer 构建仍回退默认分配器。101 轮固定核随机顺序 A/B：task 191.7→189.2 ms（约 -1.3%，CPU 196.4→193.9 ms）、fanout 109.3→108.1 ms（约 -1.1%，CPU 354.6→352.3 ms）。task 峰值 RSS 11420→11444 KB，增量约一个 64 块 chunk。
41. **组等待常见路径不再额外切 system 栈**：`waitGroupChildren` 在无 deadline、无取消的常见路径上也先 `onSystem` 扫描 `group->children` 再挂起。现在先在语言栈完成只读扫描；找到最后一个未完成子任务后直接构造 Await Action 并挂起，取消、deadline、stopped 等需要修改组状态的路径仍走原 onSystem 逻辑。101 轮固定核随机顺序 A/B：task 179.1→178.4 ms（约 -0.4%，CPU 183.5→182.7 ms）、fanout 95.7→95.5 ms（约 -0.2%，CPU 321.1→316.9 ms，约 -1.3%）。
42. **`cm_group_wait` 正常空收尾跳过 system 调用**：`cm_group_wait` 在 `waitGroupChildren` 返回后，即使组没有失败、没有 deadline、没有 canceller，也总是 `onSystem` 做一次空收尾。现在先在语言栈判断 `failure.empty()`、`hasDeadline` 和 `canceller`；都不需要处理时直接返回，失败/deadline/canceller 路径保留原逻辑。101 轮固定核随机顺序 A/B：task 183.2→183.9 ms（约 +0.4%，布局噪声）、fanout 106.4→105.4 ms（约 -0.9%，CPU 344.5→341.1 ms，约 -1.0%）。
43. **C ABI 等待改用裸依赖，去掉每次 await 的 Handle 别名**：C ABI 等待子任务时，父 `TaskAux`/组已经持有子 `TaskCtx` 强引用，Action 再持一份 `Handle` 是多余的。新增 `Action::AwaitRaw`，把裸 `Task*` 复用 Action 的 8 字节 `delay` 槽（不增加 Task/Action 大小），C ABI 的 5 处等待改为 `AwaitRaw`；通用 C++ API 的等待仍保留 `Handle` 所有权。101 轮固定核随机顺序 A/B：task 196.7→194.6 ms（约 -1.1%，CPU 201.2→198.9 ms，约 -1.1%）、fanout 109.7→110.0 ms（约 +0.3%，CPU 355.6→355.6 ms）。
44. **单 await 子任务由父 aux 独占所有权**：`cm_await_call_scalar` 的 spawn 把子 `TaskCtx` move 进父 `TaskAux::singleAwaited`，并向等待方返回裸指针；等待期间不再由调用方局部和父 aux 各持一份强引用。清理阶段先读完结果/错误、最后才重置 aux，且校验槽位仍指向同一子任务。101 轮固定核随机顺序 A/B：task 169.4→166.1 ms（约 -1.9%，CPU 173.2→169.7 ms，约 -2.0%）、fanout 88.0→87.5 ms（约 -0.6%，CPU 280.8→280.2 ms，约 -0.2%）。
45. **组子任务发布时 move 进组向量**：组常见情况（不超过 4 个内联槽）在提交成功后发布子任务时，把 `TaskCtx` move 进 `group->children` 并给 `cm_group_go_scalar` 返回裸 token，不再同时由 spawn 局部和组向量各持一份强引用；超过内联槽、需要提交前预登记的组仍走原 copy 路径。101 轮固定核随机顺序 A/B：fanout 89.1→88.3 ms（约 -0.9%，CPU 285.2→284.1 ms，约 -0.4%）、task 167.3→167.6 ms（约 +0.2%，布局噪声）。
46. **`submitFast` 把 Handle move 进 live_ 登记表**：`submitFast` 只返回 bool，但原来把参数 `Handle` 复制进 live_ 后，参数自身还持有一份强引用直到返回。现在先取裸 `Task*`，把 Handle move 进 live_，后续队列投递全部使用裸指针，每次 fast 提交少一次强引用加/减。101 轮固定核随机顺序 A/B：task 166.8→165.0 ms（约 -1.1%，CPU 170.7→168.9 ms，约 -1.1%）、fanout 88.7→89.1 ms（约 +0.5%，CPU 285.8→285.7 ms，基本持平）。
47. **`callOnSystem` 删除未使用的 callee-saved clobber**：POSIX x86-64 的栈切换汇编只使用 `rbx/r13`，但 clobber 列表还声明了未使用的 `r12/r14/r15`；这些寄存器由被调用的 `fn/getter` 按 ABI 保持。删除后调用点可减少 callee-saved 寄存器保存。101 轮固定核随机顺序 A/B：task 167.2→165.0 ms（约 -1.3%，CPU 170.6→168.6 ms，约 -1.2%）、fanout 87.8→88.5 ms（约 +0.8%，CPU 283.5→282.3 ms，约 -0.4%）。
48. **fast 任务提交优先放入 `runnext`**：`submitFast` 在本 P 上提交子任务时，原先直接 `runq.push_back` 并取队列锁。现在先尝试无锁 `putRunnext`，只有槽位已占用时才回退 `runq`；这对刚 spawn、马上会被运行的单 await 和组子任务都提高了本地优先级并减少一次队列锁。101 轮固定核随机顺序 A/B：task 166.1→163.3 ms（约 -1.7%，CPU 169.8→166.9 ms，约 -1.7%）、fanout 87.0→77.3 ms（约 -11.1%，CPU 279.9→255.4 ms，约 -8.7%）。
49. **调度循环减少对共享 `awake_` 的写入**：`run` 循环原先每个 worker 每轮都把 `self->p` 无条件写进全局 `awake_`，多 worker 下持续争用同一缓存行。现在当没有空闲 P（`idlePCount == 0`）时，只在 `awake_` 为空时发布；存在空闲 P 时仍保持原行为，确保外部提交仍能找到活跃 P。101 轮固定核随机顺序 A/B：fanout 72.7→60.3 ms（约 -17.1%，CPU 241.6→200.6 ms，约 -17.0%）、task 162.9→162.7 ms（约 -0.1%，CPU 166.3→166.0 ms，约 -0.2%）。
50. **单 await 父登记改用每 TaskAux 自旋锁**：单 await 的 spawn 原先每次都要拿全局 `g_groupMutex` 共享锁来发布父 `TaskAux::singleAwaited`。现在 `TaskAux` 自带自旋锁保护 `singleAwaited`；父 aux 已存在且无组时，spawn/清理/取消遍历只拿该父任务的小锁，不再碰全局组锁。仅有组登记或父 aux 尚未创建时才走 `g_groupMutex`。101 轮固定核随机顺序 A/B：task 163.9→162.1 ms（约 -1.1%，CPU 167.8→165.7 ms，约 -1.3%）、fanout 57.3→57.2 ms（约 -0.2%，CPU 191.5→191.7 ms，基本持平）。
51. **单 await 首次检查并入 spawn system 调用**：`cm_await_call_scalar` 在 spawn 返回后的同一个 `onSystem` lambda 里完成取消/待处理异常检查（必要时向子任务传播取消），并让 `waitChildComplete` 首次跳过重复的 system 栈检查；子任务完成仍由循环顶 fast done 快路径和 `suspendAwait` 保证。101 轮固定核随机顺序 A/B：task 162.3→160.7 ms（约 -1.0%，CPU 165.6→164.1 ms，约 -0.9%）、fanout 56.9→57.0 ms（约 +0.2%，CPU 191.3→192.3 ms，约 +0.5%）。
52. **正常标量 await cleanup 不再切 system 栈**：成功路径的 result 读取、`observed` 标记和错误/取消状态检查都在语言栈完成；已完成的子任务暂时留在父 `TaskAux::singleAwaited`，由下一次 spawn 的 onSystem 或父任务完成时的 onSystem 统一释放。失败/取消路径仍走原 onSystem cleanup。101 轮固定核随机顺序 A/B：task 161.2→158.5 ms（约 -1.7%，CPU 164.7→162.1 ms，约 -1.6%）、fanout 56.9→57.3 ms（约 +0.7%，CPU 191.5→192.3 ms，约 +0.4%）。
53. **本地提交统计改为每 P 计数器**：`localSubmits_` 原先在每次本地提交（fast 单 await/组子任务）上做全局原子 `fetch_add`，所有 worker 争用同一缓存行；它只用于统计。现在计入 `Processor::localSubmits`，`stats()`/诊断时按 P 求和。101 轮两轮固定核 A/B：fanout 均约 -1.7%（CPU 约 -2%）；task 一轮 195.6→186.6 ms（-4.6%），另一轮 186.0→185.0 ms（-0.5%）。

### 7.3 本机 Linux x64 当前对照（5 次中位数；第 53 项后）

下表是当前代码最近一次完整对照；第 11–15 项的交错 A/B 见 7.2。整机绝对时延仍有波动，最近多次运行的 task 约为 1.8–2.0× Go、fanout 约为 4.2–4.8× Go；优化决策以固定核 tournament 与同条件 A/B 为准。单位为毫秒（wall/CPU 时间；CPU 为子进程累计用户+系统时间）。`object_var`/`var_local` 的 C++ 对照是普通 16 字节 tagged struct；C-- 版本保留动态 var、GC 和内存语义。`var_field_read`/`var_field_write` 的 C++ 编译器把整个循环优化掉了，只能作为“C++ 允许死代码消除后”的极端下界，不是同等工作量目标。

| benchmark | C-- wall | C++ wall | C-- / C++ | 说明 |
| --- | ---: | ---: | ---: | --- |
| loop_mix | 80.61 | 73.80 | 1.09× | 通用循环 |
| loop_sum | 43.80 | 54.15 | 0.81× | 当前管线更快 |
| array_sum | 9.86 | 40.52 | 0.24× | C-- 数组求和显著更快 |
| fib | 33.01 | 200.31 | 0.16× | 递归累加器变换；不是函数调用基准 |
| call_overhead | 68.50 | 50.73 | 1.35× | 互递归 + noinline；真实函数调用 |
| object_fields | 18.89 | 19.38 | 0.97× | 类型化对象字段 |
| object_this | 19.74 | 19.30 | 1.02× | 方法内字段访问 |
| object_var | 12.82 | 8.70 | 1.47× | 动态 var 字段 |
| var_local | 11.61 | 8.63 | 1.34× | 局部 var |

| runtime benchmark | C-- | Go | C-- / Go |
| --- | ---: | ---: | ---: |
| task_throughput（4 worker，20 万 await） | 149.47 ms wall / 154.22 ms CPU | 100.58 ms wall / 107.64 ms CPU | 1.49× wall |
| fanout_depth8（4 worker） | 53.90 ms wall / 185.52 ms CPU | 25.69 ms wall / 84.55 ms CPU | 2.10× wall |
| idle_waiters（256 个等待任务，3 s 窗口 CPU） | 41.99 ms | 27.89 ms | 1.51× CPU |

结果解释：

- 通用计算/循环已与 C++ 持平，`object_fields`/`object_this` 在 1.0× 附近；整数转换折简后 `object_var` 从最初约 **1.1 s** 降到最近约 **12–17 ms**（约 1.2–1.4×），`var_local` 从约 **43 ms** 降到 **12–17 ms**（约 1.2–1.4×）。整机繁忙时 C-- 和 C++ 的绝对时延同时上升，纯 C++ 比例也随运行波动。
- `fib` 会被 O2 的递归累加器变换降成累加环，C++ 侧没有对应变换，因此它只作为递归优化展示。真正的函数调用开销由 `call_overhead` 衡量：互相递归、C++ 侧 `noinline`、带全局副作用防止常量消除；最近多次约为 **1.2–1.6×** wall（CPU 约 1.4–1.8×），单次整机波动会影响该纯 CPU 基准。
- 任务吞吐已从约 **1.31 s（旧）** 降到最近的 **0.20–0.24 s**，较第一轮 x64 记录（`c8b4e4e` 的 329.93 ms）继续下降。标量融合、首个 waiter 内联、标量 fast path 原型、每机器任务发布自旋锁、worldState 计数合并、Task 瘦身、等待者复用 selfWeak 的 A/B 分别见上文与 7.5/7.7 节；当前全量 harness 的 task 约 201–237 ms、fanout 约 103–172 ms，任务吞吐在 1.6–2.0× Go，fanout 为 3.3–4.8× Go。剩余差距主要在每任务的 `TaskCtx`/`Scheduler::Task` 控制块、`live_` 登记、调度提交/完成/等待路径和组控制块，而不是单次 `await` 唤醒延迟或语言栈切换。
- fanout 仍慢于 Go（最近完整运行约 3.3–4.8 倍）。这里不能把差距简单归因于“Go 栈上、C-- 堆上”：`go build -gcflags=-m` 显示两个 Go 基准里的 `wg`/`results` 闭包变量都逃逸到了堆。Go 的 WaitGroup 本体仍只是原子计数和信号量；C-- 每个组节点有带取消/超时/失败状态和 activeGroups 登记的 `GroupCtx`、4 个任务的两层控制块（`TaskCtx` + `Scheduler::Task`）及语言栈。继续缩小需要改任务/组控制块和调度热路径，不能靠标量参数记录的局部快路径解决。
- 作为旁证，独立 C++ Scheduler 微基准（`runtime_bench`，不经过 C ABI/TaskCtx/GroupCtx）单次参考中，“提交并等待 1 个空任务”约 4460 ns、“批量提交空任务”约 2200 ns/任务、“任务内本地提交”约 1750 ns/任务，而语言栈入口约 158 ns。该微基准包含宿主 join 等不同口径，不能直接当作 C-- await 成本，但说明 `Scheduler::Task` 的提交/等待/生命周期本身已是微秒级，语言栈切换不是主要来源。
- `idle` 的剩余差距来自调度器本身仍需要周期检查定时器和异步抢占；在“没有可执行任务”的窗口已不再每秒 1000 次加锁扫描。`runtime_idle_bench` 的有堆窗口和 Go 的测量定义也不完全相同，上表只作运行时空闲 CPU 的同机参考。

### 7.4 验证

- Linux 完整 CTest：**475/475**；macOS x64 本机完整 CTest：**477/477**（新增 `e2e_stack_object`/`_1proc`、`e2e_group_scalar_result`/`_1proc` 和 `runtime_multi_await`；前者覆盖标量单 await/组的 int/float/double/bool/char、无参、void、var 接收和失败回滚，后者覆盖首个 waiter 内联加 15 个溢出等待者）。
- Scheduler TSan 门禁（`test/run_scheduler_sanitizers.sh`，包含 `multi_await`）：通过。
- 生成代码 ASan 门禁（`test/run_generated_asan.sh`，已把 `group_scalar_result` 纳入默认集合）：21/21 通过；运行时 ASan 门禁（`test/run_runtime_asan_cases.sh`）：全部通过并验证了存活控制用例。
- 标量 fast path 原型（7.5 节）、每机器任务发布自旋锁（第 10 项）、retired 延迟发布（第 11 项，含 TSan 暴露的 joinWaiters 发布顺序修复）、sysmon 执行计数合并（第 12 项）、TaskCtx 瘦身（第 13 项）、通用 Task 回调延迟分配（第 14 项）、等待者复用 selfWeak（第 15 项）、fast TaskCtx 去重弱引用（第 16 项）、waitChildComplete fast 完成检查（第 17 项）、live_ 登记锁自旋化（第 18 项）、live_ worker 分片（第 19 项）、组等待最后未完成子任务选择（第 20 项）、组任务/GroupCtx 对象池（第 21 项）、activeGroups 内联（第 22 项）、runningTask 读侧计数协议（第 23 项）、对象池跨线程兜底/TaskAux 池（第 24 项）、RunQueue 自旋锁（第 25 项）、异步信号延迟 XMM 保存（第 26 项）、单 await 父字段移入 TaskAux（第 27 项）、fast 等待依赖复用控制块别名（第 28 项）、完成路径单 waiter 内联（第 29 项）、正常完成跳过空取消调用（第 30 项）、Task 弱自引用延迟初始化（第 31 项）、fast 任务专用提交路径（第 32 项）、异步信号延迟 GPR 提取（第 33 项）、fast 提交不再返回 Handle（第 34 项）、fast 任务池 chunk 批量分配（第 35 项）、spawn 组登记/句柄发布合并为一次共享锁（第 36 项）、栈池空闲块保留最小入口窗口（第 37 项）、栈池空闲链改自旋锁（第 38 项）、首个活动组内联到 TaskCtx（第 39 项）、单 await 任务使用 chunk 池（第 40 项）、组等待常见路径语言栈直扫（第 41 项）、`cm_group_wait` 空收尾跳过 system 调用（第 42 项）、C ABI 等待改用裸依赖（第 43 项）和单 await 子任务由父 aux 独占所有权（第 44 项）和组子任务发布时 move 进组向量（第 45 项）和 `submitFast` 把 Handle move 进 live_ 登记表（第 46 项）和 `callOnSystem` 删除未使用的 callee-saved clobber（第 47 项）和 fast 任务提交优先放入 `runnext`（第 48 项）和减少调度循环对共享 `awake_` 的写入（第 49 项）和单 await 父登记改用每 TaskAux 自旋锁（第 50 项）和单 await 首次检查并入 spawn system 调用（第 51 项）和正常标量 await cleanup 不切 system 栈（第 52 项）和本地提交统计改为每 P 计数器（第 53 项）同样通过了上述 Linux/macOS CTest、TSan、生成代码 ASan 和运行时 ASan 门禁。TaskAux 的首次分配在 catch/defer 路径也改为在 `g_groupMutex` 下发布，避免与取消遍历并发读写指针。对象池在 sanitizer 构建中自动回退到默认分配器，release 与 macOS CTest 覆盖池路径。
- 复现：
  - 对照：`python3 test/bench/compare/run_compare.py --compiler build-eval/c-- --runs 5 --warmups 1 --json /tmp/compare-final.json`
  - C++/Go 对照源码和 harness 在 `test/bench/compare/`；除函数调用开销基准 `call_overhead` 外，C++ 没有加 `noinline`，以便允许真实优化。

### 7.5 标量 fast path 原型（实验）

范围严格限制在编译器生成的标量任务，即 `spawnTaskInternal` 使用内联参数记录（单 await 与普通 await 组）且非 detached 的路径：

1. `TaskCtx`（`ScalarTaskCtx`）和 `Scheduler::Task` 合并到同一个 `FastTaskBundle` 分配块，只保留一个 shared_ptr 控制块；`TaskCtx` 只保存裸 `Task` 指针（后续第 16 项进一步去掉了独立的 `weakHandle`），避免“TaskCtx 在控制块内又强引用该控制块”的环。
2. `Scheduler::Task` 去掉 `enable_shared_from_this`，改为显式弱自句柄；标量任务的 resume/completion 使用裸函数指针和同一个上下文，跳过 `std::function` 的构造与间接调用。
3. 普通（非标量）任务、显式任务句柄、C ABI `cm_go`/`cm_go_awaited` 路径继续走原有实现；取消、失败、GC 根和语言栈语义不改。

同一时段、同一容器内交错 A/B（9 次中位数；基线为 `9fdda24` 编译产物）：

| 基准 | 原型前 | 原型 | 降低 |
| --- | ---: | ---: | ---: |
| `task_throughput` wall / CPU | 237.4 ms / 244.9 ms | 227.5 ms / 233.7 ms | 4.2% / 4.6% |
| `fanout_depth8` wall / CPU | 195.9 ms / 615.4 ms | 166.9 ms / 553.0 ms | 14.8% / 10.1% |

这个结果说明控制块合并和去 `std::function` 有效，但仍是有限原型：`Scheduler::Task` 中保留的空 `std::function` 成员、`live_` 的 shared_ptr 登记、通用 `GroupCtx`/activeGroups 和 C ABI 组调用都还在，也没有实现 Go 式单 goroutine 对象。后续若要继续，应优先处理普通组对象和 `live_`/控制块生命周期，而不是继续改单个编译器的局部指令。原型之后又合入了通用的每机器任务发布自旋锁（7.2 节第 10 项），其后的全量数据见 7.3；retired 延迟发布（第 11 项）的 A/B 见 7.2。

### 7.6 未采纳的实验（2026-12-26）

以下原型均在同一容器做过交错 A/B，因变慢或收益不足没有进入当前分支：

- `FastTaskBundle` 改用调度器每 P 块缓存分配器：task 247.9→251.2 ms、fanout 178.8→206.0 ms，变慢；跨 P 分配/释放和缓存策略不如 malloc tcache。
- 本地 `RunQueue` 从 mutex 改为自旋锁：早期 A/B task 仅约 1.4%、fanout 约 0.6%，后续稳定复测变为持平/小幅回退；未保留。
- `live_` 按 16 分片并加入提交中的任务计数：task 218.4→231.4 ms，fanout wall 157.6→151.4 ms 但 CPU 更差；计数和分片开销抵消了锁竞争收益，已撤回。
- 等待子任务/组完成的常见路径搬出 `onSystem`：task 227.8→232.0 ms、fanout 150.2→155.4 ms；没有稳定收益，已撤回。
- 每机器语言栈缓存从 1 块扩到 4 块：没有稳定收益且增加保留内存，已撤回。
- 每机器语言栈缓存扩到 4 块并保留已提交窗口：17 次 A/B 中 task 243.9→250.6 ms、fanout 191.2→182.5 ms；fanout 受益但 task 回退，未保留。
- 组句柄 `shared_ptr` 槽位内联到 `TaskAux`：task 225.7→225.4 ms、fanout 169.0→169.2 ms，没有收益，已撤回。
- `run` 循环中 `awake_` 改为仅当前值不同时写：task 214.3→217.0 ms、fanout 161.1→166.6 ms，变慢，已撤回。
- 普通无 canceller 组内嵌 `GroupCtx` 到 TaskAux、非拥有 shared_ptr 句柄：fanout 232.5→231.7 ms，基本持平；未保留。
- fast TaskCtx 去掉 `weakHandle`、保存裸 Task 指针并用父 shared_ptr 构造别名的 Handle：task 250.6→260.5 ms、fanout 198.3→204.4 ms，均变慢；未保留。
- 用每机器 busy 计数替代 `worldState_` 活动计数（同时驱动 STW 与 sysmon）：稳定负载 A/B task 220.0→228.2 ms、fanout 179.5→181.2 ms，变慢；未保留。
- 将 `implicitGroup` 从 TaskCtx 移到 TaskAux：join 热路径多一次 aux 判空，task 221.8→226.3 ms、fanout 167.6→172.2 ms，变慢；未保留。
- fast 任务的等待依赖改为裸 `Task*`（Action 新增 dependencyRaw）：task 持平，但 fanout 172.0→181.2 ms、CPU 547.4→567.3 ms，变慢；未保留。
- 语言栈最小窗口改为 8 KiB 或 32 KiB：8 KiB 时 fanout 179.6→188.5 ms，32 KiB 时 173.0→185.8 ms；两个方向都回退，保持 16 KiB。
- fast Task 发布改成原子裸指针并跳过提交后的第二把 `g_groupMutex` 共享锁：task 基本持平、fanout 160.9→163.5 ms，变慢；未保留。
- 分片 live 的 retired drain 和登记合并到同一把分片锁：task 仅约 0.7% 改善、fanout 约 0.9% 回退，收益不稳定；撤回，保留 drain 与登记分开的短临界区。
- fast task 对象池用于全部 fast 任务（不区分单 await/组）：task 199.3→201.1 ms、fanout 112.3→110.3 ms；单 await 没有收益，改为只对组任务和 GroupCtx 使用。
- `waitChildComplete` 跳过首次 system 栈状态检查：task 237.2→238.3 ms，未获得稳定收益；撤回。
- fast 单 await 的 Action 依赖改为裸 `Task*`：task 210.1→210.5 ms、fanout 112.6→112.2 ms；Action 变大抵消了去掉 Handle 的收益，撤回。
- 对象池改为全局互斥后备：fanout 113.4→116.4 ms，互斥开销抵消跨线程复用收益；改为无锁队列。
- TaskAux 池通过自定义 `unique_ptr` deleter 接入：task 209.8→211.6 ms、fanout 116.3→112.5 ms，task 回退；改为类级 `operator new/delete`。
- RunQueue 的 `empty`/`size` 改成无锁读取：fanout 约 -0.8%，但两轮 task A/B 均回退约 0.3–0.7%；近似空队列干扰 task 的 park 判断，未保留。
- 把通用任务 Scheduler Handle 移入 TaskAux：task 两轮 A/B 基本持平，fanout 两轮分别回退约 1.3%/0.9%，已撤回。
- 绑定任务时把机器时间片重置为未设置：task 约 -0.4%、fanout 约 +0.4%，不具稳定收益，已撤回。
- 单 await 的 FastTaskBundle 也走对象池：task 约 -0.4%，fanout 两轮约 +2.8%，已撤回。
- 给组 `cm_group_wait`/`cm_group_commit` 也加空 `applyCancels` 跳过：任务路径的同类判断有收益，但组路径 61 轮 A/B fanout 149.7→168.7 ms，已撤回。
- Task 增加 `selfWeakReady` 一次性标志，避免每次 `expired()`：101 轮 task/fanout 均约 +0.7%，已撤回。
- 通用/组任务仍提交时初始化 `selfWeak`，仅组外 fast 单 await 子任务懒初始化：fanout 与全懒初始化持平且 task 更慢，保留全懒初始化。
- 把 `runSpawnedTask` 正常路径的 `done` 发布合并进 `finishTask`：task 约 +0.4%、fanout 约 +1.0%，已撤回。
- 移除每任务 busy 计数、改用 `worldState_` 驱动 stop：101 轮 task 约 +0.6%、fanout 约持平，已撤回。
- 把 Task 的弱自引用改为惰性 `SelfLink` 对象：task 持平，fanout 两轮约 +0.4~1.4%，已撤回。
- 单 await 的 FastTaskBundle 控制块复用：复用命中接近 100%，但 101 轮 task 约 +4.3%、fanout 约 +0.5%；drain/回收检查与重建成本高于一次分配，已撤回。
- `worldState_` 入口改用 `fetch_add`、Task `waitLock` 改为自旋后回退让出、`suspendAwait` 增加完成依赖快路径、跳过 `!inLanguage` 的抢占信号、将抢占时间片调到 20 ms、把 `unhandled` 移入 TaskAux、以及 complete 阶段 `done` 去重写入：这些改动均未得到稳定的 task/fanout 双端收益，已逐项撤回。
- Waiter 改存父任务强 Handle、纯 31 轮初测有收益，但 101 轮 task/fanout 完全持平；它还会延长取消后的父任务生命周期，已撤回。
- 取消 `taskFinished` 的 `noinline`（fanout 约 +3.8%）、在热等待循环内联 fast `done` 检查（task +0.6%、fanout +1.1%）、把标量 await 正常清理移到语言栈（task +1.1%、fanout -0.3%）、把 TLS 对象缓存降到 16（task +1.8%、fanout +4.7%），以及 256 块批量切块（task +1.3%，改用 64 块后消失）：均未保留。
- 每机器缓存 4 个栈（fanout 约 -1%，task 回退）、32 块或 512 块窗口保留上限（fanout 均回退）：均未保留；最终只采用空闲栈池统一保留最小入口窗口。
- `wakeMachine` 在目标未 sleeping 且无 poll waiter 时跳过 `sleepMu`：31 轮 task 约 -1.6%、fanout 约 -1.3%，但 101 轮 task/fanout 完全持平，已撤回。
- 把 `TaskCtx::implicitGroup` 移入 TaskAux：31 轮 fanout 约 -2.9%，但 101 轮 task 约 +1.3%、fanout 持平，已撤回。
- 让单 await 子任务由父字段独占、去掉调用方局部强引用（task 约 +1.0%、fanout 持平）；把通用 `Scheduler::Handle` 从 TaskCtx 移入 TaskAux（task 约 +4.1%、fanout 约 -2.5%）；把 `activeGroup` 移到 TaskCtx 尾部以恢复热字段偏移（task/fanout 均略回退）；在 `waitChildComplete` 跳过首次 onSystem 检查（task 约 +0.75%、fanout 持平）：均已撤回。
- `frameScanState` 改为写者位 + 执行者 `fetch_add`（task 约 +1.2%、fanout 约 +3.9%）；把 retired drain 与 live 登记合并到同一 shard 锁（101 轮两端均持平）：均未保留。
- live 退休列表改为每 64 次提交批量 drain：task 189.9→194.9 ms、fanout 104.3→102.9 ms；滞留 retired 任务让 task 明显回退，撤回。
- live 分片数从 16 降到 8：task 188.3→188.8 ms、fanout 104.2→103.1 ms，收益不稳定，保留 16。
- `driveLanguage` 在 `parked.kind == Done` 时跳过其余 Action 字段搬运：31 轮初测 task 约 -3.8%，101 轮 task/fanout 均完全持平；未保留。
- 组等待从后向前找第一个未完成子任务（等价于原来的“最后一个未完成”）：101 轮 task 约 +0.25%、fanout 约 +0.24%，未保留。
- `callOnSystem` 的 POSIX x86-64 汇编减少 callee-saved clobber / 合并 getter 调用：101 轮 task 约 +0.4~0.5%、fanout -0.6~+0.6%，方向不稳定且改动栈切换汇编风险高；未保留。
- `Task` 内嵌的 `Action parkedAction` 改为按需分配、无载荷动作只留 `parkedKind`：101 轮 task 约 -0.4%、fanout 约 +0.6%，CPU 分别约 -0.2%/-0.6%；收益不足且所有挂起任务多一次分配，未保留。
- x86-64 异常检查改为读取 `LanguageFastContext` 内的异常镜像单次装载（运行时同步 `SingleError` 主槽）：31 轮 task 约 +1.2%、fanout 约 -0.2%、`call_overhead` 约 -0.7%，但 `var_local`/`object_var` 分别约 +18%/+13%；仅保留运行时镜像、改回旧的两次装载时仍约 +5.7%/+6.2%，撤回。
- 生成函数整段 64 字节对齐：31 轮 `call_overhead` 约 -8.2%，但 fanout 约 +1.1%、task 约 +0.2%；32 字节对齐时 `call_overhead` 约 +11.4%。收益高度依赖具体函数布局，整段对齐同时增加代码体积，未保留。
- await/spawn 热路径用固定字长分支替代 libc `memcpy/memset`：101 轮 task 约 -0.2%、fanout 约 +0.5%（CPU fanout 约 -0.3%），两端均无可复现收益，撤回。
- 组等待循环把 `nextChild` 由 `shared_ptr` 局部副本改为引用 `group->children` 元素：101 轮 task 约 +0.1%、fanout 完全持平，撤回。
- fast 任务由 `fastBundle` 初始强引用 move 给 `fastTaskHandle`、再构造 `child` 别名：31 轮 task 约 +0.3%、fanout 约 +1.8%，未进入 101 轮即撤回。
- 单 await 跳过 `publishWork`（含按 `runnext` 成功定向）：101 轮 task 收益在 ±0.5% 内、fanout 约 +0.4%，未能稳定复现，撤回；会削弱 `cm_go_awaited` 在 spawn 后父任务继续运行时的并行唤醒。
- 组等待优先选择第一个未完成子任务（配合 `runnext`）：31 轮 fanout 约 +13%，明显回退，撤回，保留“最后未完成”。
- 组任务在 `runnext` 非空时跳过失败 CAS：101 轮 task 约 +1.2%、fanout 约 +0.4%，撤回。
- 小函数（指令数 ≤128）64 字节对齐：101 轮 call/对象基准混合，task/fanout 无稳定收益，撤回全局对齐实验。
- `drainInbox` 在 inbox 为空时先 load 再决定是否 exchange：31 轮 task/fanout 都约 +1%，撤回。
- `fastBundle` 初始强引用 move 给 `fastTaskHandle`：101 轮 task/fanout 均持平，撤回。
- `pollLocal` 先取 `runnext` 再 drain inbox：31 轮 task 持平、fanout 约 +2.3%，撤回。
- `cm_await_call_scalar` 去掉每次 await 前的 result 预清零、失败路径再保持零：31 轮 task 约 +0.7%、fanout 约 +1.8%，撤回。
- 正常 `cm_group_commit` 的收尾延后到父任务完成/下一次 group begin：额外 TaskCtx/GroupCtx 字段版本 101 轮 fanout 约 -0.35%、task 约 +0.25%；复用 activeGroup 版本 101 轮 fanout 约 +1.4%、task 约 +0.1%；均未保留。
- 把 `steals`/`globalPulls` 也迁到每 P 计数器并把本地计数改成普通 load/store：101 轮 task 约 +1.0%、fanout 约 +2.6%，只保留 `localSubmits` 的每 P 计数，撤回其余部分。
- 测量注意：`var_local`/`object_var` 的紧循环对生成函数起始地址的模 32/64 对齐非常敏感；即使只改运行时或增加异常镜像、不改变循环指令，链接布局变化也可能造成约 5%~15% 的整程序时间摆动。后续评估这类循环基准时，应结合大量随机顺序轮次，并考虑消除或控制函数对齐变量，不能把单轮小差异当作代码生成收益。

### 7.7 固定 CPU 核的分阶段 tournament（2026-12-26）

为降低前几轮观察到的整机时延漂移，所有二进制固定到 4 个逻辑 CPU（`taskset -c 0-3`、`CMINUS_WORKERS=4`），每轮随机顺序运行，取 25 轮中位数；`task_throughput` 使用 `CMINUS_GC_GROWTH=100`。阶段依次为：fast 原型（`fastbundleB3`）→ 每机器自旋锁（`intspin2`）→ retired 延迟发布（`retireguard`）→ worldState 计数合并（`world`）→ TSan 修复后的 retire 版本（`retirefix`）→ TaskCtx 瘦身（`slim`）→ Task 回调延迟分配（`callbacks`）。

| 阶段 | task wall (ms) | fanout wall (ms) |
| --- | ---: | ---: |
| fast 原型 | 260.5 | 220.9 |
| + 每机器任务发布自旋锁 | 247.5 | 188.9 |
| + retired 延迟发布 | 243.6 | 193.5 |
| + worldState 执行计数合并 | 237.7 | 194.1 |
| + retireTask 竞态修复 | 240.5 | 192.6 |
| + TaskCtx 冷字段移入 TaskAux | 237.0 | 187.4 |
| + 通用任务回调延迟分配 | 236.5 | 180.9 |

自旋锁和 worldState 合并的收益最明确；retireTask 修复是正确性必需项，性能大致中性；TaskCtx 瘦身和回调延迟分配在固定核 tournament 中继续改善 fanout、task 基本持平。未固定核的单次运行仍有明显波动，因此最终解释以该 tournament 和交错 A/B 为主，7.3 的完整 harness 作为当前绝对数参考。

等待者登记复用 `selfWeak`（第 15 项）随后单独做了 31 轮固定核随机顺序 A/B（基线为 callbacks 阶段）：task 245.3→236.7 ms、fanout 177.8→175.6 ms；这一项不受上述 tournament 的二进制阶段影响。

fast TaskCtx 去掉第二份弱引用（第 16 项）另做 31 轮固定核随机顺序 A/B（基线为 selfWeak 阶段）：task 214.0→208.1 ms、fanout 167.1→165.7 ms。waitChildComplete 的 fast done 快速检查（第 17 项）再以上一版为基线做 25 轮 A/B：task 218.6→216.0 ms；fanout 主等待走 `waitGroupChildren`，该轮 fanout 差异按噪声处理。

`live_` 登记锁自旋化（第 18 项）以第 17 项版本为基线做 31 轮固定核随机顺序 A/B：task 222.6→216.2 ms、fanout 179.3→156.7 ms；CPU 同步下降。该改动涉及 GC/STW 扫描和 shutdown 的同一把锁，Linux/macOS CTest、TSan 和两套 ASan 门禁均通过。

`live_` worker 分片（第 19 项）以第 18 项版本为基线做 25 轮固定核随机顺序 A/B：task 190.6→189.8 ms、fanout 121.1→117.9 ms（CPU 402.8→381.4 ms）。GC 栈扫描采用逐分片原地扫描；先验证过的“先复制全部 Handle 再扫描”版本会造成 task 回退，因此未采用。

组等待改为选择最后启动的未完成子任务（第 20 项）以第 19 项版本为基线做 25 轮固定核随机顺序 A/B：task 232.3→230.3 ms、fanout 147.3→136.0 ms（CPU 485.7→431.4 ms）。

组任务/GroupCtx 对象池（第 21 项）以第 20 项版本为基线做 31 轮固定核随机顺序 A/B：task 225.9→225.9 ms、fanout 144.7→140.8 ms（CPU 463.6→459.2 ms）。

activeGroups 内联小容器（第 22 项）以第 21 项版本为基线做 31 轮固定核随机顺序 A/B：task 230.5→228.7 ms、fanout 133.7→133.1 ms（CPU 440.9→429.7 ms）。

runningTask 读侧计数协议（第 23 项）以第 22 项版本为基线做 31 轮固定核随机顺序 A/B：task 210.0→206.7 ms、fanout 113.6→113.5 ms（CPU 213.6→210.7 ms）。

对象池跨线程无锁兜底和 TaskAux 类级池（第 24 项）以第 23 项版本为基线做 31 轮固定核随机顺序 A/B：task 212.4→210.8 ms、fanout 115.7→113.9 ms（CPU 216.9→215.3 ms、372.5→371.3 ms）。

RunQueue 自旋锁（第 25 项）以第 24 项版本为基线做 31 轮固定核随机顺序 A/B：task 219.4→217.6 ms、fanout 116.9→115.4 ms（CPU 224.0→222.3 ms、384.1→376.6 ms）。

异步抢占信号延迟 XMM 保存（第 26 项）以第 25 项版本为基线做 31 轮固定核随机顺序 A/B：task 231.2→227.9 ms、fanout 133.3→130.0 ms（CPU 236.5→233.5 ms、434.4→422.4 ms）。

单 await 父字段移入 TaskAux（第 27 项）的 A/B 在两轮 31 轮中基本持平，作为叶任务控制块瘦身保留。fast 等待依赖复用控制块别名（第 28 项）以第 27 项版本为基线做 101 轮固定核随机顺序 A/B：task 213.5→211.0 ms、fanout 132.9→132.1 ms（CPU 217.8→216.4 ms、435.0→433.1 ms）。

完成路径单 waiter 内联（第 29 项）以第 28 项版本为基线做 101 轮固定核随机顺序 A/B：task 219.7→215.9 ms、fanout 140.6→138.8 ms（CPU 224.4→220.6 ms、458.0→457.4 ms）。正常完成跳过空 `applyCancels`（第 30 项）以第 29 项版本为基线做 61 轮 A/B：task 214.4→212.6 ms、fanout 152.3→149.7 ms（CPU 218.8→216.6 ms、501.9→488.4 ms）。

Task 弱自引用延迟初始化（第 31 项）以第 30 项版本为基线做 101 轮固定核随机顺序 A/B：task 176.1→172.4 ms、fanout 101.0→101.4 ms（CPU 180.9→176.9 ms、327.9→331.1 ms）。

fast 任务专用提交路径（第 32 项）以第 31 项版本为基线做 101 轮固定核随机顺序 A/B：task 204.0→201.2 ms、fanout 131.7→132.2 ms（CPU 208.8→205.8 ms、433.1→434.5 ms）。

异步信号延迟 GPR 提取（第 33 项）以第 32 项版本为基线做 101 轮固定核随机顺序 A/B：task 200.9→200.5 ms、fanout 136.9→136.4 ms（CPU 206.2→205.6 ms、447.1→445.0 ms）。fast 提交不再返回 Handle（第 34 项）以第 33 项版本为基线做 101 轮 A/B：task 208.9→206.7 ms、fanout 136.3→136.0 ms（CPU 213.4→211.0 ms、445.2→447.1 ms）。

fast 任务池 chunk 批量分配（第 35 项）以第 34 项版本为基线做 101 轮 A/B：task 197.0→196.7 ms、fanout 127.8→120.5 ms（CPU 201.6→201.2 ms、417.4→390.2 ms）。

spawn 组登记与句柄发布合并为一次共享锁（第 36 项）以第 35 项版本为基线做 101 轮 A/B：task 174.6→171.5 ms、fanout 108.8→106.6 ms（CPU 178.7→175.3 ms、347.4→340.6 ms）。

栈池空闲块保留最小入口窗口（第 37 项）以第 36 项版本为基线做 101 轮 A/B：task 199.2→198.5 ms、fanout 124.5→120.9 ms（CPU 204.6→203.7 ms、398.7→384.8 ms）。

栈池空闲链改自旋锁（第 38 项）以第 37 项版本为基线做 101 轮 A/B：task 200.0→197.4 ms、fanout 122.1→112.6 ms（CPU 204.1→201.6 ms、389.6→363.0 ms）。

首个活动组内联到 TaskCtx（第 39 项）以第 38 项版本为基线做 101 轮 A/B：task 196.0→196.7 ms、fanout 112.5→109.3 ms（CPU 200.5→200.9 ms、362.7→355.8 ms）。

单 await 任务使用 chunk 池（第 40 项）以第 39 项版本为基线做 101 轮 A/B：task 191.7→189.2 ms、fanout 109.3→108.1 ms（CPU 196.4→193.9 ms、354.6→352.3 ms）。

组等待常见路径语言栈直扫（第 41 项）以第 40 项版本为基线做 101 轮 A/B：task 179.1→178.4 ms、fanout 95.7→95.5 ms（CPU 183.5→182.7 ms、321.1→316.9 ms）。

`cm_group_wait` 空收尾跳过 system 调用（第 42 项）以第 41 项版本为基线做 101 轮 A/B：task 183.2→183.9 ms、fanout 106.4→105.4 ms（CPU 188.0→188.3 ms、344.5→341.1 ms）。

C ABI 等待改用裸依赖（第 43 项）以第 42 项版本为基线做 101 轮 A/B：task 196.7→194.6 ms、fanout 109.7→110.0 ms（CPU 201.2→198.9 ms、355.6→355.6 ms）。

单 await 子任务由父 aux 独占所有权（第 44 项）以第 43 项版本为基线做 101 轮 A/B：task 169.4→166.1 ms、fanout 88.0→87.5 ms（CPU 173.2→169.7 ms、280.8→280.2 ms）。

组子任务发布时 move 进组向量（第 45 项）以第 44 项版本为基线做 101 轮 A/B：fanout 89.1→88.3 ms、task 167.3→167.6 ms（CPU 285.2→284.1 ms、171.1→171.0 ms）。

`submitFast` 把 Handle move 进 live_ 登记表（第 46 项）以第 45 项版本为基线做 101 轮 A/B：task 166.8→165.0 ms、fanout 88.7→89.1 ms（CPU 170.7→168.9 ms、285.8→285.7 ms）。

`callOnSystem` 删除未使用的 callee-saved clobber（第 47 项）以第 46 项版本为基线做 101 轮 A/B：task 167.2→165.0 ms、fanout 87.8→88.5 ms（CPU 170.6→168.6 ms、283.5→282.3 ms）。

fast 任务提交优先放入 `runnext`（第 48 项）以第 47 项版本为基线做 101 轮 A/B：task 166.1→163.3 ms、fanout 87.0→77.3 ms（CPU 169.8→166.9 ms、279.9→255.4 ms）。

调度循环减少共享 `awake_` 写入（第 49 项）以第 48 项版本为基线做 101 轮 A/B：fanout 72.7→60.3 ms、task 162.9→162.7 ms（CPU 241.6→200.6 ms、166.3→166.0 ms）。

单 await 父登记改用每 TaskAux 自旋锁（第 50 项）以第 49 项版本为基线做 101 轮 A/B：task 163.9→162.1 ms、fanout 57.3→57.2 ms（CPU 167.8→165.7 ms、191.5→191.7 ms）。

单 await 首次检查并入 spawn system 调用（第 51 项）以第 50 项版本为基线做 101 轮 A/B：task 162.3→160.7 ms、fanout 56.9→57.0 ms（CPU 165.6→164.1 ms、191.3→192.3 ms）。

正常标量 await cleanup 不切 system 栈（第 52 项）以第 51 项版本为基线做 101 轮 A/B：task 161.2→158.5 ms、fanout 56.9→57.3 ms（CPU 164.7→162.1 ms、191.5→192.3 ms）。

本地提交统计改为每 P 计数器（第 53 项）以第 52 项版本为基线做两轮 101 次 A/B：fanout 均约 -1.7%；task 195.6→186.6 ms（-4.6%）与 186.0→185.0 ms（-0.5%）。

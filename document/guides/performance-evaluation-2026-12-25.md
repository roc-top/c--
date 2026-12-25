# c-- 编译器与生成产物性能评估

日期：2026-12-25  
分支：`codex/prod-hardening-phase2-20261224`（评估基线 `2684bc0`）  
运行时验证基线：`9992428`；其后提交只涉及 TSan 矩阵、CI 门禁和文档。

## 结论摘要

- 编译器时间主要花在对象生成，前端/IR 不是瓶颈：Linux 上 `boundary` 的 `--check` 约 6 ms、`--emit-ir` 约 28 ms，而 `--type=obj` 约 1.9 s。后续编译器性能工作应优先做 backend/MC 对象生成剖析。
- 生成产物在 Linux 本机的任务吞吐为约 **151k tasks/s**（4 worker，20 万任务），`async_preempt` 约 **11.6 ms/次**；GC 测试中 GC CPU 占比约 **6–15%**，最大 finish STW 暂停在本地 5 次中位数下小于 **0.5 ms**。
- 六端 CI artifact 显示平台差异明显：同一套 4 vCPU 标准 runner 上，任务吞吐约 80k–151k tasks/s，异步抢占约 10.6–18.1 ms/次；macOS x64 的 depth-8 fanout 8.1 s 明显偏慢，Windows 的空转 CPU/部分 RSS 指标不可用。
- `depth 10` 的剩余 GB 级 RSS 主要来自挂起语言栈常驻页，不是 `Task` 控制块；这仍是下一阶段的内存主项。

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

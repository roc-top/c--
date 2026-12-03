# Runtime stress probes

Build separately to avoid changing regular CTest execution time:

```sh
c++ -O2 -std=c++14 -pthread test/stress/scaling.cpp -o /tmp/runtime-scaling
c++ -O2 -std=c++14 -pthread test/stress/gc.cpp -o /tmp/runtime-gc
/tmp/runtime-scaling 1 1000000
/tmp/runtime-scaling 8 1000000
/tmp/runtime-gc
```

Scaling measures host-submitted empty tasks and heap stores to independent slots.
Task bodies increment one shared atomic counter; this contributes contention, so
scheduler-only cost cannot be isolated from this test alone. Store test uses one
read-only rooted referent. These probes report aggregate wall time, not sampled
lock contention, RSS, or latency percentiles. GC builds a million-node reachable
chain and then drops it. Managed heap access is serialized during collection.

Observed on 2026-11-30 in the Codex execution environment (x86_64; CPU quota and
physical topology unavailable):

| Probe | 1 P/thread | 8 P/threads |
|---|---:|---:|
| Million empty tasks | 879709 tasks/s | 502608 tasks/s |
| Independent reference stores | 101378412 stores/s | 13208709 stores/s |

Million live nodes: 18.100–18.772 ms per collect (3 rounds).
Million dead nodes: 76.070 ms to collect. These timings do not establish hardware
limits and do not constitute a latency SLA.

Release CTest: 22/24 passed. cross_scheduler segfaulted; shutdown failed its
cleanup==100 assertion. Correctness takes priority over throughput tuning.

Code findings: Heap's global SpinLock serializes allocation, load, barriers, and
collection; collect holds it across all tracing and sweeping. Scheduler's single
mutex serializes all P queues, stealing and completion, with a separate live-task
mutex. AtomicDomain release scans all held targets and waiting requests. Sweep
budgets count freed objects, not inspected slots, so mostly-live spans can defeat
the intended bounded assist work. Spans are retained until heap destruction;
reclamation of objects does not return their pages to the OS.

cross_scheduler: submit treats any worker TLS as its own and enqueues into the
foreign P while holding the destination scheduler's mutex. stop permits workers
to exit before all waiting tasks have been requeued for cleanup. These diagnoses
are based on code and failing cases, not a recorded debugger trace.

Run the bounded full suite with `test/run_runtime.sh /tmp/cminus-runtime-suite`.
Alternatively use `python3 test/runtime_suite.py --build /tmp/cminus-runtime-suite
--repeat 30 --tasks 1000000` (one command line). It runs Release CTest,
repeated runtime cases, microbenchmarks, a 1/2/4/8-P scaling matrix, million-node
GC and GC setting boundaries. Each subprocess has a timeout; failures do not
skip later probes. Logs and summary.json go to BUILD/suite-logs. The script exits
nonzero if any probe fails. The latest retained run is in latest-results/.

## 协程改造前后基准

运行 `python3 test/stress/run_baseline.py --out <新结果目录>`，默认每组重复三次。
各平台串行运行，使用相同编译器、优化参数和资源配置；每次选择新的结果目录。
Windows 使用 UCRT64 环境并设置 `CXX=g++`。ARM 不包含在当前基线范围内。

测试覆盖 1000/10000 个协程、1/4 个 worker、正常唤醒与取消；另测运行时微基准、
100000 个任务的调度吞吐、百万对象 GC 和扩栈耗时。每个样本独立进程运行。
内存输出区分栈容量、进程当前 RSS 和操作系统峰值 RSS，并分别记录任务完成但保留句柄、
释放句柄、销毁调度器后的 RSS。RSS 包含测试用的句柄/唤醒回调和分配器保留空间，
不能把残留 RSS 直接判定为泄漏，也不能将栈容量当作物理内存。

`metadata.json` 保存源码指纹、编译器和平台信息；`results.jsonl` 保存命令、状态、
耗时及原始输出；`summary.json` 列出失败项目。比较时取三次中位数，同时保留最小/最大值。

`run_language_pressure.py --before <最初编译器> --after <当前编译器> --out <新目录>`
补测真实生成的语言程序：1000/10000个go任务、1/4 worker，各3次，前后版本交替运行。
任务通过原子计数报告就绪，sleep轮询释放信号；主任务从stdin等待外部统一释放。
记录进程启动到READY、释放到DONE、READY时整个进程RSS。该程序包含定时器、原子访问
与stdio，其耗时不等价于纯调度基准，也不直接测每任务栈容量。

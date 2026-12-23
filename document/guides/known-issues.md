# 已知问题

本页记录当前版本已确认、尚未解决的问题。已修复的问题不在此列。

## 1. 大量挂起任务的内存占用仍高

本轮检查当前运行时路径，未发现每个挂起任务都会分配宿主栈的调用点（`takeHost` 当前不在任务生命周期路径）；主要成本是语言栈、任务控制块和 GC 存活对象。

- Linux x86-64 上，修复栈 arena、关闭透明大页并去掉每任务整块 `madvise` 后：`depth 9`（349,525 个任务、8 worker）最大 RSS 约 **0.73–0.76 GB**；`depth 10`（1,048,576 叶子、1,398,101 个任务、8 worker）最大 RSS 约 **2.7–2.8 GB**、`/proc/<pid>/maps` 行数 174。
- 内存仍随并发挂起任务数增长，百万任务仍是 GB 级；早期 `fanout_d10` 16 worker 的 4.5–5.7 GB 记录没有在同一环境重测。
- 空闲栈块保留最小窗口页以复用，进程空闲时不会立即把页归还系统；这是避免每任务 `madvise` 的取舍。
- 计划：用固定挂起任务数的微基准拆分语言栈、Task 控制块、GC 存活对象和分配器保留量，再决定是否进一步缩栈或复用任务块。

## 2. 工作线程增多后变慢

栈 arena 修复后，`depth 9`（349,525 个任务）的实测反而不随 worker 数改善：

- Linux x86-64 上去掉每任务整块 `madvise` 后，`depth 9` 的 1/2/4/8 worker：**2.47 / 4.44 / 5.04 / 6.27 秒**；系统时间、上下文切换仍随 worker 数快速上升。macOS 没有 Linux 栈 arena，仍需单独测量。

单 worker 最快说明任务创建/完成路径仍存在随并发放大的调度、分配或 GC 开销；这是性能收口保留项，当前用户已确认本轮可暂不处理，不阻塞其余项。

## 3. 大规模扇出耗时长

- Linux x86-64 上 `depth 10`（约 100 万叶子、139.8 万个任务，8 worker）：**约 50–52 秒，最大 RSS 约 2.7–2.8 GB，maps 174**；此前的 macOS 记录约 268 秒，不能用这组 Linux 数字替代。
- 相比修复前记录（8 worker 约 268 秒），栈映射与 THP 修复大幅降低了时间；但绝对耗时长，且 worker 扩展性仍未解决。

## 4. 一个编译单元最多 255 个源文件

源文件编号用 1 字节保存（每个语法节点都要存它，加宽会让所有节点变大），
所以整个编译单元最多容纳 255 个 `.c--` 文件。超过时报告
`一个编译单元最多包含 255 个源文件（当前已超出）`，并提示用 `c-- build`
按目标拆分。注意这是**总文件数**，不是同时打开数：即使源文件已经解析完，
它占用的编号也会保留到本次编译结束。

## 5. Windows 运行时 sanitizer：C++ 核心 ASan 已建立，TSan 与生成程序 ASan 仍缺

Windows 11 x64 / MSYS2 CLANG64 上：

- 编译器 ASan：219 项 compiler/CLI/e2e 测试通过，已接入 CI。
- 运行时 C++ 核心 ASan：`test/run_runtime_asan_cases.sh` 用 ASan 构建 `runtime_cases`，运行 58 个 GC/Scheduler/C ABI/stack map/语言栈边界用例（含 `stackful_capacity_queue`/`stackful_nested`）；新增 `runtime-sanitizer-windows` CI job，Linux CI 也运行同一脚本。
- 自定义语言栈直接访问栈内存的 `fabricateEntry` 与 `visitLanguageStack` 在 ASan 下会被误判为 `stack-buffer-underflow`；已用 `CM_NO_RAW_STACK_ASAN` 关闭这两个栈内建函数的地址插桩，其余运行时逻辑仍由 ASan 检查。
- MSYS2/Clang 当前没有可用 TSan 路径。
- 用 ASan 运行时链接生成 C-- 程序尚未打通：当前生成的链接命令没有带 `-fsanitize=address`，代表性 e2e 在链接阶段以未定义 `__asan_stack_malloc_6`/`__asan_stack_free_6` 等失败；编译器 ASan 只插桩编译器，不插桩生成代码。

因此 Windows 门禁覆盖正常构建的完整测试、编译器 ASan 和运行时 C++ 核心 ASan；TSan 和生成程序 ASan 仍未建立。

## 6. 完整 runtime_test 不能稳定跑在 TSan 下

Ubuntu 24.04 / GCC 13 容器中，稳定的 Scheduler TSan 门禁（`sched_inbox_backlog`、`stack_map_edges`、`sched_cpp_soak` 与 `runtime_cabi_atomic_stress`）通过；但完整 `runtime_test` 在 TSan 下会触发工具自身 `DEADLYSIGNAL`/nested bug（已定位到 `edgeGcPerGParking` 等累积边界），日志没有数据竞争报告。完整 `runtime_test` 在 TSan 下只作诊断，不作为必需 CI 门禁；Linux 改用逐用例独立进程 TSan 矩阵、Scheduler TSan 稳定门禁、1000 轮 C++ soak、常规运行时测试和并发压力用例覆盖并发路径。Linux 矩阵覆盖 56 个 `runtime_cases`（排除 `edgeMigration` 和语言栈 `sched_soak`），3 轮通过并接入 CI；修复前会间歇挂起的 `stackful_capacity_queue`/`stackful_nested` 已纳入。macOS 矩阵覆盖 52 个 `runtime_cases`，额外排除 `gc_per_g_parking`、`sched_event_waiters`、`sched_cancel_crowd`、`sched_soak`、`stackful_nested`、`stackful_capacity_queue`；Apple TSan 下 `stackful_capacity_queue` 仍会间歇挂起。

## 7. macOS 完整 runtime ASan 矩阵会触发 ASan 工具内部错误

Apple Clang 16 上给 `runtime_cases` 构建 ASan 后运行完整的 58 个运行时用例，其中 38 个以 `AddressSanitizer: CHECK failed: sanitizer_common.cpp:81 "((0 && \"unable to unmmap\")) != (0)"` 结束，随后是空栈和模块映射，不是内存错误报告。现有的 Heap GC ASan 用例仍通过，编译器 ASan 也不受影响。该现象与 macOS Apple Clang 的 ASan 运行时和自定义栈/线程生命周期的交互有关；当前 macOS 运行时 ASan 门禁只保留 Heap GC 用例，不把完整 `runtime_cases` ASan 矩阵接入 CI。

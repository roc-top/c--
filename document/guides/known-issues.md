# 已知问题

本页记录当前版本已确认、尚未解决的问题。已修复的问题不在此列。

## 1. 大量挂起任务的内存占用仍高

主要成本是语言栈、任务控制块和 GC 存活对象。本轮把异步寄存器上下文从每个 `Task` 中移出（仅运行中或异步停靠时持有，并按 Machine 复用），并把 `Task` 控制块从 1312 字节降到 896 字节；`TaskCtx::unhandled` 与 `held` 错误状态改为只在错误/catch 路径按需分配；隐式 group 仍按需创建。随后又移除了 `Task` 内嵌的 `StackFrame`，并把只被显式 `await` 使用的等待者向量改为按需分配。

- Linux x86-64 上，修复栈 arena、关闭透明大页并去掉每任务整块 `madvise` 后：`depth 9`（349,525 个任务、8 worker）最大 RSS 约 **0.56–0.67 GB**；`depth 10`（1,048,576 叶子、1,398,101 个任务、8 worker）最大 RSS 约 **2.19 GB**、`/proc/<pid>/maps` 行数 152。上一轮记录分别为 0.73–0.76 GB 和 2.7–2.8 GB（maps 174）。
- 同机同配置对照（`depth 9`、8 worker，各 3 次）：按需错误状态把最大 RSS 从约 **0.60–0.62 GB** 降到约 **0.55–0.59 GB**；这是控制块与 allocator 保留量的下降，语言栈仍是剩余大头。
- 本轮再把 `TaskCtx` 的 `activeGroups`、`deferStack`、`deferFree` 三条向量移到首次使用才分配的 `TaskAux`，每个任务控制块再少 64 字节。Linux Release 容器中 `depth 9`（349,525 个任务）8 worker 峰值 RSS 测得约 **0.53–0.57 GB**（同环境此前约 **0.55–0.59 GB**）；任务/defer/group 定向回归通过。
- 接着把 `SingleError` 的 origin/trace/root 放进按需 `ErrorDetail`，并把 secondary 错误向量也改为按需；异常指针仍内联作为调度器根槽。Linux Release 同机 A/B：1 worker 峰值 RSS 约 **537 -> 521 MB**，median 时间约 **1.83 -> 1.79 s**；8 worker 时间约 **1.24 -> 1.20 s**（RSS 噪声较大）。错误传播、defer、group e2e 回归通过。
- 生成代码已不再在函数入口调用 `cm_frame_push`；本轮移除了任务控制块里内嵌的那一格 112 字节 `StackFrame`，仍显式发布帧的外部调用者改用按需 `frameFree` 池。同一 Linux Release 容器中 `depth 9` 1 worker 峰值 RSS 约 **521 -> 495 MB**；8 worker 约 **486–524 MB**。frame/GC/栈迁移定向回归通过。
- 等待者向量也改为按需分配后，Linux CI 的内存门禁按新基线收紧：depth 8/8 worker `max-rss-mb <= 512`（实测约 143–153 MB），depth 9/1,4 worker `<= 700`（实测约 495–536 MB），depth 10/8 worker `<= 2300`（实测约 1.95–1.96 GB，maps 146）。所有映射门禁仍为 `max-maps <= 1000`。
- 最新 CI stack-map 实测（代码 `9992428`）：depth 8/8 worker **153.7 MB**（maps 86），depth 9/1,4 worker **467–483 MB**（maps 67–73），depth 10/8 worker **1680.9 MB**（maps 135）。门禁据此进一步收紧为 **256 / 600 / 2100 MB**，映射上限仍为 1000。
- C ABI 任务之前让三个 `std::function` 回调各自捕获 `weak` 与 `keep` 两个 `shared_ptr`（普通任务 `keep` 为空，闭包仍超过小对象缓冲并触发堆分配）。现在任务体、清理和完成回调拆成静态函数，普通任务只捕获 `weak_ptr`、分离任务只捕获强引用；参数根槽重置并入完成回调，通用 cleanup 回调改为按需保存。Linux Release 中 `depth 9` 1 worker 峰值 RSS 约 **495 -> 475 MB**，8 worker 约 **465–489 MB**；清理/取消/异常定向回归通过。
- `Action` 的 `registerWake` 只在 `Park` 动作需要，改为按需 `unique_ptr` 后，`Task::parkedAction` 也缩小；`Action` 变成只移动类型。Linux Release `depth 9` 1 worker 峰值 RSS 进一步约 **475 -> 470 MB**；8 worker 约 **475–487 MB**。
- `depth 10` / 8 worker `MEMTRACE` 采样（`stackRes` 为预留地址空间）：堆 GC span 约 62 MB、任务池约 569 MB、语言栈预留约 52 GiB，进程 RSS 仍约 1.95 GB；语言栈常驻页已成为剩余大头。进一步降低需要减少同时挂起的栈数量或降低每任务栈用量，继续缩小单个 `Task` 已不是主要手段。
- 2026-12-25 进一步检查帧占用：生成的 fanout 函数帧约 288 B；运行时 `cm_group_wait`、`waitGroupChildren`、`suspendLanguage`、`suspendQuiet`、`parkHere` 等 await/挂起路径各帧约 0.1–0.4 KiB，合计约 1.3 KiB，已经小于一个 4 KiB 页。前次采样约 20.8 万个并发挂起栈，仅页粒度下限就约 0.83 GiB；继续把帧压到一页以内对 RSS 帮助有限，下一步必须减少同时挂起的栈数量，或把挂起栈搬到可压缩/可回收的表示。
- 同日实验：对 Linux arena 中超出 8 块缓存的空闲栈，在 `release` 时 `madvise` 丢弃 16 KiB 常驻页。depth 10 / 8 worker 的峰值 RSS 仅从约 1.84 GB 降到约 1.76 GB，但运行时间从约 8.6 s 恶化到 107.9 s，已回退。空闲栈保留页是复用性能取舍，不是主要优化方向。
- 内存仍随并发挂起任务数增长，百万任务仍是 GB 级；早期 `fanout_d10` 16 worker 的 4.5–5.7 GB 记录没有在同一环境重测。
- 空闲栈块保留最小窗口页以复用，进程空闲时不会立即把页归还系统；这是避免每任务 `madvise` 的取舍。
- 计划：用固定挂起任务数的微基准拆分语言栈、Task 控制块、GC 存活对象和分配器保留量，再决定是否进一步缩栈或复用任务块。

## 2. 多 worker 的调度 CPU 开销仍高

上一轮 `depth 9` 的 1/2/4/8 worker 为 **2.47 / 4.44 / 5.04 / 6.27 秒**，worker 越多越慢。本轮把正常 group 路径改为共享锁、把 run queue 的 push/pop/steal 串行化到每个处理器，并回收异步上下文后，同一深度当前约为 **1.98 / 1.45 / 1.26 / 1.16 秒**（1/2/4/8 worker），8 worker 已快于单 worker。

但 8 worker 的总 CPU 时间仍约为单 worker 的 3.5 倍（本轮一次观测约 **6.2 秒对 1.8 秒**），包括任务窃取、GC 协作和唤醒开销。这不是挂起或反向扩展，而是吞吐/能效上的剩余成本；macOS 与 Windows 也仍需按各自运行环境单独测量。

`ubuntu-24.04` 标准 runner 只有 4 vCPU；在该环境上 8 worker 属于超订阅，实测约 2.69 秒对单 worker 1.46 秒。CI 的扩展门禁因此比较 1 与 4 worker（本地 16 vCPU 容器仍记录 1/2/4/8）；生产环境也不应配置超过可用 CPU 的 worker 数。

- 2026-12-25：有堆空闲 CPU 先通过让 GC worker 无工作时等待条件变量下降（同一容器 3 秒窗口：133.9 → 78.3 ms）；随后又让 sysmon 在没有任务执行时用条件变量长等待（任务开始时立即唤醒），并跳过无执行者时的机器锁扫描。同一 Linux x64 容器 256 个等待任务、3 秒窗口的进程 CPU 从约 105 ms 降到约 32 ms（Go 对照约 22 ms）。定时器和异步抢占仍需周期检查，这一步不再需要每秒 1000 次加锁扫描。另，本轮实测标准 macOS ARM64 runner 只有 3 个逻辑 CPU，跨平台 worker 对比不能假设六端都是 4 vCPU。
- 本机 x64 的新对照见 `performance-evaluation-2026-12-25.md` 第 7 节：通用循环已与 C++ 持平，`object_var` 约 1.2–1.4 倍、`var_local` 约 1.1–1.4 倍，任务吞吐约 1.6–2.0 倍 Go，扇出约 2.9–4.8 倍 Go，空闲 CPU 约 1.3–1.8 倍 Go；`fib` 被递归累加器优化改写，函数调用开销改由 `call_overhead` 衡量（约 1.2–1.6 倍 C++）。任务运行时经历了多轮结构优化：组子任务内联/减少 shared_ptr 拷贝/Task 回调去 weak_ptr 原子/sleep 定时器无锁计数，标量单 await 与标量 await 组的参数/结果融合（去掉常见标量任务的 GC 参数对象、argRoot 和任务句柄包装），首个等待者内联，TaskCtx/Task 控制块的冷字段和通用回调延迟分配，等待者登记复用 selfWeak，live_ 登记锁自旋化和 worker 分片，组等待选择最后未完成子任务，组任务/GroupCtx 的线程本地对象池与跨线程无锁兜底、TaskAux 池，activeGroups 内联小容器，runningTask 读侧计数协议，RunQueue 自旋锁，异步信号延迟 GPR/XMM 保存，单 await 父字段移入 TaskAux，fast 等待依赖复用控制块别名，完成路径单 waiter 内联，正常完成跳过空取消调用，Task 弱自引用延迟初始化，fast 任务专用提交路径，fast 提交不再返回 Handle，fast 任务池按 64 块 chunk 批量分配，spawn 组登记/句柄发布合并为单锁，栈池空闲块保留最小入口窗口，栈池空闲链改自旋锁，首个活动组内联到 TaskCtx，单 await 任务使用 chunk 池，组等待常见路径语言栈直扫，以及 `cm_group_wait` 空收尾跳过 system 调用。chunk 池为进程生命周期持有，峰值 fast 对象数决定常驻内存；栈池空闲块也统一保留最小入口窗口（每块约多 10 KiB）；两者后续都需要补收缩策略。任务/组控制块和调度热路径仍是 Go 对标的剩余主项，尚未收口；本轮不把 x64 结果外推到 ARM。
- 2026-12-26：标量任务 fast path 原型已在当前分支落地（`FastTaskBundle` 合并 `TaskCtx`+`Scheduler::Task`、弱自句柄、裸 resume/completion 回调），同一时段交错 A/B 为 task 237.4→227.5 ms、fanout 195.9→166.9 ms；随后 runningTask 发布改为每机器自旋锁，稳定负载 A/B 为 task 272.4→253.2 ms、fanout 209.4→183.2 ms；再把 retired 发布推迟到 frame-scan 互斥释放之后，去掉 execute 每任务一次 weak 自句柄加锁，A/B 为 task 232.7→229.0 ms、fanout 154.9→146.6 ms；把 sysmon 执行计数并入 `worldState_`，删除每任务 `executing_` 的 fetch_add/fetch_sub，A/B 为 task 203.4→203.5 ms、fanout 141.7→135.5 ms；把 `argRoot`/`held` 移出每个 TaskCtx 到按需 TaskAux，A/B 为 task 202.4→202.1 ms、fanout 137.0→130.9 ms；把通用任务的 `std::function` 回调包装改为按需 Callbacks，fast 任务只留裸回调，固定 4 核随机顺序 tournament 中 task 237.0→236.5 ms、fanout 187.4→180.9 ms；等待者登记改为直接复制 Task::selfWeak，31 轮固定核 A/B 为 task 245.3→236.7 ms、fanout 177.8→175.6 ms；fast TaskCtx 去掉第二份 weakHandle，31 轮 A/B 为 task 214.0→208.1 ms、fanout 167.1→165.7 ms；waitChildComplete 增加 fast done 快速检查，25 轮 A/B task 218.6→216.0 ms；live_ 登记锁改为自旋锁，31 轮 A/B task 222.6→216.2 ms、fanout 179.3→156.7 ms；live_ 按 worker 分片并把 GC 栈扫描改为逐分片原地扫描，25 轮 A/B task 190.6→189.8 ms、fanout 121.1→117.9 ms；组等待选择最后未完成子任务，25 轮 A/B task 232.3→230.3 ms、fanout 147.3→136.0 ms；组任务/GroupCtx 对象池，31 轮 A/B task 225.9→225.9 ms、fanout 144.7→140.8 ms；activeGroups 内联小容器，31 轮 A/B task 230.5→228.7 ms、fanout 133.7→133.1 ms（CPU 440.9→429.7 ms）；runningTask 读侧计数协议，31 轮 A/B task 210.0→206.7 ms、fanout 113.6→113.5 ms；对象池跨线程无锁兜底和 TaskAux 池，31 轮 A/B task 212.4→210.8 ms、fanout 115.7→113.9 ms；RunQueue 自旋锁，31 轮 A/B task 219.4→217.6 ms、fanout 116.9→115.4 ms；异步信号延迟 XMM 保存，31 轮 A/B task 231.2→227.9 ms、fanout 133.3→130.0 ms；单 await 父字段移入 TaskAux 基本持平；fast 等待依赖复用控制块别名，101 轮 A/B task 213.5→211.0 ms、fanout 132.9→132.1 ms；完成路径单 waiter 内联，101 轮 A/B task 219.7→215.9 ms、fanout 140.6→138.8 ms；正常完成跳过空取消调用，61 轮 A/B task 214.4→212.6 ms、fanout 152.3→149.7 ms；Task 弱自引用延迟初始化，101 轮 A/B task 176.1→172.4 ms、fanout 101.0→101.4 ms；fast 任务专用提交路径，101 轮 A/B task 204.0→201.2 ms、fanout 131.7→132.2 ms；异步信号延迟 GPR 提取，101 轮 A/B task 200.9→200.5 ms、fanout 136.9→136.4 ms；fast 提交不再返回 Handle，101 轮 A/B task 208.9→206.7 ms、fanout 136.3→136.0 ms；fast 任务池 chunk 批量分配，101 轮 A/B task 197.0→196.7 ms、fanout 127.8→120.5 ms（CPU 417.4→390.2 ms）；spawn 组登记/句柄发布单锁，101 轮 A/B task 174.6→171.5 ms、fanout 108.8→106.6 ms（CPU 178.7→175.3 ms、347.4→340.6 ms）；栈池空闲块保留最小入口窗口，101 轮 A/B task 199.2→198.5 ms、fanout 124.5→120.9 ms（CPU 204.6→203.7 ms、398.7→384.8 ms）；栈池空闲链改自旋锁，101 轮 A/B task 200.0→197.4 ms、fanout 122.1→112.6 ms（CPU 204.1→201.6 ms、389.6→363.0 ms）；首个活动组内联到 TaskCtx，101 轮 A/B task 196.0→196.7 ms、fanout 112.5→109.3 ms（CPU 200.5→200.9 ms、362.7→355.8 ms）；单 await 任务使用 chunk 池，101 轮 A/B task 191.7→189.2 ms、fanout 109.3→108.1 ms（CPU 196.4→193.9 ms、354.6→352.3 ms）；组等待常见路径语言栈直扫，101 轮 A/B task 179.1→178.4 ms、fanout 95.7→95.5 ms（CPU 183.5→182.7 ms、321.1→316.9 ms）；`cm_group_wait` 空收尾跳过 system 调用，101 轮 A/B task 183.2→183.9 ms、fanout 106.4→105.4 ms（CPU 188.0→188.3 ms、344.5→341.1 ms；C ABI 等待改用裸依赖（`AwaitRaw` 复用 Action 的 delay 槽，不增加大小），101 轮 A/B task 196.7→194.6 ms、fanout 109.7→110.0 ms（CPU 201.2→198.9 ms、355.6→355.6 ms）；单 await 子任务改由父 `TaskAux::singleAwaited` move 独占，101 轮 A/B task 169.4→166.1 ms、fanout 88.0→87.5 ms（CPU 173.2→169.7 ms、280.8→280.2 ms）；组子任务发布时 move 进 `group->children`，101 轮 A/B fanout 89.1→88.3 ms、task 167.3→167.6 ms（CPU 285.2→284.1 ms、171.1→171.0 ms）；`submitFast` 把 Handle move 进 `live_` 登记表，101 轮 A/B task 166.8→165.0 ms、fanout 88.7→89.1 ms（CPU 170.7→168.9 ms、285.8→285.7 ms）；`callOnSystem` 删除未使用的 callee-saved clobber，101 轮 A/B task 167.2→165.0 ms、fanout 87.8→88.5 ms（CPU 170.6→168.6 ms、283.5→282.3 ms）；fast 任务提交优先放入 `runnext`，101 轮 A/B task 166.1→163.3 ms、fanout 87.0→77.3 ms（CPU 169.8→166.9 ms、279.9→255.4 ms）；调度循环在无空闲 P 时仅在 `awake_` 为空时发布，101 轮 A/B fanout 72.7→60.3 ms、task 162.9→162.7 ms（CPU 241.6→200.6 ms、166.3→166.0 ms）；单 await 父登记改用每 TaskAux 自旋锁，101 轮 A/B task 163.9→162.1 ms、fanout 57.3→57.2 ms（CPU 167.8→165.7 ms、191.5→191.7 ms）；单 await 首次取消检查并入 spawn 的 system 调用，101 轮 A/B task 162.3→160.7 ms、fanout 56.9→57.0 ms（CPU 165.6→164.1 ms、191.3→192.3 ms）；正常标量 await cleanup 移到语言栈、子任务释放延后到下一次 spawn，101 轮 A/B task 161.2→158.5 ms、fanout 56.9→57.3 ms（CPU 164.7→162.1 ms、191.5→192.3 ms）；本地提交统计改为每 P 计数器，101 轮两轮 fanout 均约 -1.7%，task 约 -0.5%~-4.6%。TSan 还发现了 retired 发布后仍读取 `joinWaiters` 的释放后使用竞态，已改为发布前读取；TaskAux 首次分配在 catch/defer 路径也加了 group 锁，避免与取消遍历并发。它只覆盖非 detached 的内联标量任务；通用 `GroupCtx`/activeGroups、`live_` 的 shared_ptr 登记和 C ABI 组调用仍在，尚未达到 Go 式单控制块模型。整机绝对基准会随时段波动，后续需在稳定环境复测后再决定是否扩大原型范围。

## 3. 大规模扇出耗时长

- Linux x86-64 上 `depth 10`（约 100 万叶子、139.8 万个任务，8 worker）：上一轮约 **50–52 秒、最大 RSS 约 2.7–2.8 GB、maps 174**；本轮实测约 **9.1 秒、最大 RSS 约 2.19 GB、maps 152**。
- 此前的 macOS 记录约 268 秒，不能用这组 Linux 数字替代；depth 10 的 1/2/4 worker 及 macOS/Windows 数据仍需单独补齐。绝对耗时已大幅下降，但百万任务仍是秒级和 GB 级。

## 4. 一个编译单元最多 255 个源文件

源文件编号用 1 字节保存（每个语法节点都要存它，加宽会让所有节点变大），
所以整个编译单元最多容纳 255 个 `.c--` 文件。超过时报告
`一个编译单元最多包含 255 个源文件（当前已超出）`，并提示用 `c-- build`
按目标拆分。注意这是**总文件数**，不是同时打开数：即使源文件已经解析完，
它占用的编号也会保留到本次编译结束。

## 5. Windows 运行时 sanitizer：生成程序 ASan 已建立，TSan 仍缺

Windows 11 x64 / MSYS2 CLANG64 上：

- 编译器 ASan：219 项 compiler/CLI/e2e 测试通过，已接入 CI。
- 运行时 C++ 核心 ASan：`test/run_runtime_asan_cases.sh` 用 ASan 构建 `runtime_cases`，脚本包含 59 个 GC/Scheduler/C ABI/stack map/语言栈边界用例（含 `stackful_capacity_queue`/`stackful_nested`）；新增 `runtime-sanitizer-windows` CI job，Linux/macOS CI 也运行同一脚本。macOS 上用 `ASAN_OPTIONS=detect_leaks=0:halt_on_error=1:use_sigaltstack=0` 规避 Apple ASan 与自定义语言栈/信号抢占的工具内部 `failed to munmap`；脚本末尾的控制用例仍能报告真实的 `heap-buffer-overflow`。
- 自定义语言栈直接访问栈内存的 `fabricateEntry`、`visitLanguageStack`，以及栈搬迁时的整块语言栈复制在 ASan 下会被误判为 `stack-buffer-underflow`；已用 `CM_NO_RAW_STACK_ASAN` 关闭 `fabricateEntry`、`visitLanguageStack` 和复制辅助 `copyRawStack` 的地址插桩（`relocateStack` 通过它做 volatile 字节复制，避开 `memcpy` 拦截器），其余运行时逻辑仍由 ASan 检查。
- 生成程序 ASan 已打通：设置 `CMINUS_RUNTIME_SANITIZE=address` 会用 ASan 构建宿主 `libcminus_rt.a`，并让编译器在生成宿主程序的链接命令里带 `-fsanitize=address`；Linux 由 `cc`、Windows 由 MinGW/Clang 驱动接收，macOS 此时改走 `xcrun clang++`。生成的 C-- 源码仍不经过 clang 插桩，ASan 只覆盖运行时 C++ 核心和分配器/内存访问拦截。`test/run_generated_asan.sh` 运行代表性生成程序，CI 的 `generated-asan` job 覆盖 Linux/macOS/Windows。
- MSYS2/Clang 当前没有可用 TSan 路径：Clang 对 `x86_64-w64-windows-gnu` 目标报 `unsupported option '-fsanitize=thread' for target`；MinGW GCC 能接收编译选项，但工具链不带 `libtsan`，链接报 `cannot find -ltsan`。已增加 `test/run_windows_tsan_probe.sh` 与 CI 的 `windows-tsan-probe`（CLANG64/UCRT64），显式打印 `SKIP` 和具体原因；TSan 脚本在 Windows 会直接失败并说明限制。

因此 Windows 门禁覆盖正常构建的完整测试、编译器 ASan、运行时 C++ 核心 ASan 和生成程序 ASan；TSan 仍未建立，但缺失会被探测脚本和 CI 显式记录，不再静默省略。

## 6. 完整 runtime_test 不能稳定跑在 TSan 下

Ubuntu 24.04 / GCC 13 容器中，稳定的 Scheduler TSan 门禁（`sched_inbox_backlog`、`stack_map_edges`、`sched_deterministic`、`multi_await`、`sched_cpp_soak` 与 `runtime_cabi_atomic_stress`）通过；但完整 `runtime_test` 在 TSan 下会触发工具自身 `DEADLYSIGNAL`/nested bug（已定位到 `edgeGcPerGParking` 等累积边界），日志没有数据竞争报告。完整 `runtime_test` 在 TSan 下只作诊断，不作为必需 CI 门禁；Linux 改用逐用例独立进程 TSan 矩阵、Scheduler TSan 稳定门禁、1000 轮 C++ soak、常规运行时测试和并发压力用例覆盖并发路径。Linux 矩阵覆盖 57 个 `runtime_cases`（排除 `edgeMigration`、语言栈 `sched_soak` 和 `sched_cancel_crowd`），此前全矩阵 3 轮通过并接入 CI；新增 `multi_await` 已先通过 Scheduler TSan 稳定门禁。修复前会间歇挂起的 `stackful_capacity_queue`/`stackful_nested` 已纳入。macOS 矩阵覆盖 54 个 `runtime_cases`，额外排除 `gc_per_g_parking`、`sched_event_waiters`、`sched_soak`、`stackful_nested`、`stackful_capacity_queue`；Apple TSan 下 `stackful_capacity_queue` 仍会间歇挂起。Windows 没有可用 TSan 工具链，由 `test/run_windows_tsan_probe.sh` 显式记录。逐用例矩阵还会偶发 TSan 工具内部 hang；`run_scheduler_edges_tsan.sh` 为每条用例新增可配置的 120 秒超时（`CMINUS_TSAN_CASE_TIMEOUT`），超时与 TSan 内部信号一样最多重试三次，避免单条用例占满整个 120 分钟 CI job。

`sched_cancel_crowd` 在 TSan 的自定义语言栈上会集中触发工具自身 `FuncEntry`/`DEADLYSIGNAL`（本地约 1/10，CI 曾连续三次失败），日志没有数据竞争报告，因此 Linux 也将其移出逐用例 TSan 矩阵；该场景仍由常规 `runtime_test`、ASan 和并发取消测试覆盖。

`run_scheduler_sanitizers.sh` 的稳定 TSan 门禁也出现了同样的工具内部 `DEADLYSIGNAL`（一次发生在 `runtime_cabi_atomic_stress`），自身测试内容和数据竞争报告均未失败。该脚本现在对每个用例（含 `runtime_cabi_atomic_stress` 与 `sched_cpp_soak`）加 120/300 秒超时和最多三次重试；只重试超时或 TSan 内部信号，真实数据竞争报告与断言失败仍立即失败。

## 7. 移动端发行签名与真机验收尚未完成

`Scheduler.h` 的 `pthread_t`/`uintptr_t` 转换已修复，Android arm64/x86_64、iOS arm64 和两个 iOS 模拟器运行时都能通过本机 NDK/Xcode 构建。

- Android 现在可以通过 `scripts/package-android.py` 打成可安装的控制台 APK：包含清单、内置 Java 控制台 Activity、Android 运行时与可执行文件，走 `aapt2`/`d8`/`zipalign`/`apksigner`，并支持 debug keystore 或用户提供的发行 keystore。x86_64 API 35 模拟器已验证安装、启动、输出与退出码，`test/ci/android_emulator_smoke.py` 可重复该检查；还没有自定义 Android UI、图标、Gradle/Play Store 上传流程或 arm64 真机验收。
- iOS 的 `--type=app` 生成无窗口 `.app`，`scripts/package-ios.py` 可以改写包信息、用调用者提供的签名身份与 provisioning profile 重签名，或做 ad-hoc 签名，并生成 `.ipa`。iPhone 16 / iOS 18.3 / x86_64 模拟器已验证安装、启动和输出，发行 CI 也在 macOS arm64 runner 上通过 `simctl` 模拟器冒烟；仓库不包含发行证书、描述文件或 App Store Connect 凭据，还没有真机验收、图标/资源目录或 App Store 上传流程。
- 发行归档启用 `-DCMINUS_MOBILE_RT=ON`，会把已构建的 Android arm64/x86_64 运行时放入 Linux/Windows/macOS 包，并在 macOS 包中放入 iOS arm64 与两个模拟器运行时；发行任务还会做 Android/iOS 交叉链接冒烟，三个 runner 都构建 Android APK 冒烟，macOS runner 还构建 iOS IPA 冒烟。

## 8. Windows COFF 展开表（x64 已生成，ARM64 仍未生成）

生成代码的 `.eh_frame` 已在 ELF 与 Mach-O 上生成并由 CI 验证；Windows COFF 使用 `.pdata`/`.xdata`，不是 `.eh_frame`。x64 COFF 现在为每个生成函数写入 RUNTIME_FUNCTION 与 UNWIND_INFO：`push rbp`、固定栈分配、`mov` 保存的 callee-saved 寄存器，以及可被 Windows 识别的 `lea rsp,[rbp]; pop rbp; ret` 尾声。目标文件已用 `llvm-readobj --unwind` 检查，并通过 `lld-link` 生成带函数表的 PE；x64 侧的原生调试器/采样逐帧回溯不再缺少展开元数据。大帧序言里 `cm_stack_check` 的临时参数 push/pop 和 STACK_PROBE 循环内部仍没有逐指令展开码（进入函数体后的最终栈帧和尾声是正确的）。Windows ARM64 COFF 仍未生成 ARM64 展开表。

## 9. macOS AArch64 lldb 在 FFI 系统栈断点处停止回溯

生成代码的 `.eh_frame` 在 macOS AArch64 上通过对象校验和 `_Unwind_Backtrace` 实测；但在 C FFI 回调里用 lldb 断下时，lldb 的栈回溯停在 `cm_ffi_thunk`/`callGeneratedFfiThunkRaw` 一带，看不到语言栈上的生成帧。该断点位于 `callOnSystem` 的系统栈，lldb 没有沿用 libgcc 的 x29 CFA 桥接。进一步在生成函数 `cm$eh_recursive_walk` 入口以 `n == 0` 条件断点停下时，lldb 仍只显示 6 个递归帧（`_Unwind_Backtrace` 显示 7 个），说明 AArch64 macOS 上 lldb 自身未能完整解开生成帧链；x86-64 macOS 的对应断点实测显示完整 7 帧。AArch64 的 `eh_frame_unwind` 因此保留 `_Unwind_Backtrace` 实测并跳过 lldb 断点回退验证。

## 10. 已修复：GC 标记开始窗口的根丢失竞态

在 `macos-15-intel` runner 上重复运行 100 轮 `runtime-test` 的 six-end 任务中，曾观测到 `edgeStackSafepointCollect` 的 `heap.objects() == 0` 断言失败；其中一次产生了 3.18 GB core dump，写 core 超过 smoke 的 120 秒超时，表面上是“超时”。后续用全量 edge 压力复现了同类的 `edgeStackMap` 失败：`heap.memStats()` 显示 `roots=1`、native 根槽非空，但 `heap.objects()` 为 0。在标记开始窗口加诊断后确认，根扫描时 GC 的 `phase_` 已经从 `Mark` 变成了 `Sweep`。

根因是 `beginLocked` 在根尚未导入时先发布 `Phase::Mark`，随后临时释放堆锁等待 mutator 退出；此时 GC worker 看到空的标记工作栈就开始收尾，导致已注册的 native 根在着色前被清扫。修复为在 `finishMark`、mark 空栈判定以及分配路径的早停判断中都要求 `markBeginComplete_` 为真，禁止在根/栈导入完成前进入 Sweep。旧代码在单独循环 `edgeStackMap` 时约 1.3 万至 3 万轮复现一次；修复后同样循环 200,000 轮通过。

`arm64_smoke.py` 仍关闭 100 轮 runtime-test 子进程的 core dump，避免再次写出多 GB core；其余 edge 测试保留根数量和阶段诊断。`edgeGcPBuffer` 测试本身依赖手动标记保持到屏障写入结束，后台 worker 可能合法地提前结束空标记；该测试现在用 `Heap::setManualMarkHold` 显式保持标记到屏障写入完成，不再依赖调度时序。

另有一次 `edgeStackSafepointCollect` 在 join 后第一次显式 `heap.collect()` 留下 1 个对象，紧接着第二次 collect 清为 0。协作式显式回收的注释本来就允许在帧未交齐时只推进一个时间片，因此该测试改为在有界次数内继续推进显式回收（最多 16 次）并保留最终必须为 0 的断言，不再把正常的分片回收误报成根泄漏。

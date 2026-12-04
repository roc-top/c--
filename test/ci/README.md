# ARM64 三端手动极限冒烟

GitHub Actions → ARM64 extreme smoke → Run workflow，选择包含最新代码和此
workflow 的分支；platform 可选 all 或单独 linux/macos/windows。只允许手动触发，不设定时、push 或 PR 触发。
默认运行时重复 100 次、每组压力样本 100 万任务；可调整到 1–1000 次、1–100 万任务。
`test_filter` 留空时运行全量；定位单个用例时可填写 CTest 正则，例如
`^runtime_stackful_capacity_queue$`。挂起的容量队列会由 LLDB 在 8 秒后暂停，
保存活线程栈和寄存器；Windows ARM64 还保留原始帧指针链供展开失败时参考。

三端独立运行：Linux Ubuntu 24.04 ARM64 / GCC，macOS 15 ARM64 / Apple Clang，
Windows 11 ARM64 / MSYS2 CLANGARM64。Windows 使用原生 ARM64 Clang/MinGW ABI，
不使用 x64 模拟构建。脚本拒绝非 ARM64 Python。任一端失败不取消其他端。

采用 RelWithDebInfo（优化和调试符号），串行运行完整 CTest（包含 extreme_lang），
再对全部 runtime/runtime_* 测试执行 until-fail 重复。单个测试失败仍继续后续阶段。
另跑 1/2/4/8 worker 调度与引用写入压力、百万对象 GC、三组扩栈边界探针，
以及 GC 参数边界。单进程和阶段均有超时；超时与启动失败计入失败。
项目现有测试可能按平台跳过不支持的功能，必须对照 test-inventory.log 和配置日志
解读覆盖范围；通过不能证明支持了未注册测试。极限用例中的 SKIP 也需单独检查。

每端 artifact 保留 14 天，包括：

- environment.json、源码快照 source.tar.gz、工具版本与每条命令的完整合并输出。
- summary.json：命令、额外环境、退出码/超时、耗时；JUnit 全量和重复测试报告。
- 测试清单、失败用例列表、CTest 日志、CMake 配置日志/缓存和 compile_commands.json。
- 编译器、运行时测试可执行文件/库及独立压力探针（含调试符号），生成代码测试产物。
- replay-failures.sh：在对应源码根目录的 ci-results/ 下还原 artifact 后执行。
- dumps/：Linux/macOS core、Windows WER 完整转储（仅在操作系统实际生成时存在）。

最多五个失败 CTest 命令（优先全量回归的首次失败）及失败的独立压力探针还会通过可用的 GDB/LLDB 自动重跑，收集线程栈和寄存器。
调试器重跑改变时序；没有生成 dump 或调试器受系统限制，不表示原始崩溃不存在。
日志明确保留原始失败；调试重跑通过不会掩盖它。超时会终止进程树。

本地准备相同平台和工具链，在源码根目录执行：

```sh
# Windows 在 MSYS2 CLANGARM64 shell；Linux CXX=g++，macOS/Windows CXX=clang++。
CXX=clang++ python3 test/ci/arm64_smoke.py --repeat 100 --tasks 1000000
# 或从 artifact 的 summary.json 复制单条失败命令；先按 configure/build 日志重建。
bash ci-results/replay-failures.sh
```

源码快照对应被测提交，不包含凭据或未提交工作区文件。
日志中路径为 GitHub 机器路径；复跑脚本会改成仓库相对路径。
转储可能很大，分析时必须使用同一次运行的二进制及调试符号。

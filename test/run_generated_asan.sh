#!/usr/bin/env bash
# 生成 C-- 程序 + ASan 运行时的门禁。
#
# 生成的 C-- 源码由 c-- 自己的后端翻译，不经过 clang 插桩；这里验证的是另一
# 条链路：宿主 libcminus_rt.a 用 CMINUS_RUNTIME_SANITIZE=address 构建，
# 编译器据此在生成程序的链接命令里补上 -fsanitize=address。缺少该链接参数时
# 运行时的 __asan_* 引用会直接链接失败，因此成功构建并运行就是该模型的回归。
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
cd "$root"

build="${CMINUS_GENERATED_ASAN_BUILD:-build-generated-asan}"
cmake -S test -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DCMINUS_RUNTIME_SANITIZE=address
cmake --build "$build" --target c-- cminus_rt --parallel 2

case "$(uname -s 2>/dev/null || echo unknown)" in
    Darwin)
        # 与 run_runtime_asan_cases.sh 相同：只关闭 ASan 的备用信号栈。
        export ASAN_OPTIONS=detect_leaks=0:halt_on_error=1:use_sigaltstack=0
        ;;
    *)
        export ASAN_OPTIONS=detect_leaks=0:halt_on_error=1
        ;;
esac

# 代表性生成程序：对象/数组/字符串/异常/任务、异步 GC 深度用例、栈增长和
# 弱引用终结器路径；每个用例同时覆盖默认多 worker 与单 worker 变体。
tests="${CMINUS_GENERATED_ASAN_TESTS:-^(e2e_(tasks|tasks_fail|group_scalar_result|array_ops|strings|exceptions|objects|async_gc_deep|var_stack_poll|gc_weak_finalizer))(_1proc|_2proc|_fail|_fail_1proc)?$}"
ctest --test-dir "$build" --output-on-failure -j 2 --timeout 300 -R "$tests"

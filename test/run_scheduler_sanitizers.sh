#!/usr/bin/env bash
# Scheduler/GC 运行时的 TSan 门禁。
#
# 说明：这套脚本在 macOS Apple Clang 16 上只运行稳定子集；Linux CI 另外会运行
# test/run_scheduler_edges_tsan.sh 逐边界独立 TSan 矩阵和 1000 轮纯 C++
# Scheduler soak。门禁覆盖 C++ 任务/队列、stack map、默认 8 轮 C++ soak 以及
# 触发 Scheduler 任务的 C ABI atomic 回归。完整 runtime_test 在 TSan 下只作诊断。
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
cd "$root"

case "$(uname -s 2>/dev/null || echo unknown)" in
    MINGW*|MSYS*|CYGWIN*)
        echo "TSan 在 Windows/MSYS2 上没有可用工具链（MSYS2 Clang 对 Windows 目标不支持 -fsanitize=thread，MinGW GCC 没有 libtsan）。" >&2
        echo "Windows 覆盖改由 test/run_runtime_asan_cases.sh 与 test/run_generated_asan.sh 提供；TSan 门禁只在 Linux/macOS 运行。" >&2
        exit 1
        ;;
esac
if [ "${OS:-}" = "Windows_NT" ]; then
    echo "TSan 在 Windows 上没有可用工具链；TSan 门禁只在 Linux/macOS 运行。" >&2
    exit 1
fi

build=build-scheduler-tsan
cmake -S test -B "$build" -DCMAKE_BUILD_TYPE=Debug \
    -DCMAKE_CXX_FLAGS="-fsanitize=thread -fno-omit-frame-pointer" \
    -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread" >/dev/null
cmake --build "$build" --target runtime_test runtime_cases runtime_cabi_atomic_stress -j 8 >/dev/null

export TSAN_OPTIONS=halt_on_error=1
for case in sched_inbox_backlog stack_map_edges sched_deterministic; do
    "./$build/runtime_cases" "$case"
done
# 默认只跑 8 轮以规避 Apple Clang TSan 长跑时工具自身的崩溃；Linux CI 另有
# 1000 轮长 soak 步骤。
CMINUS_CPP_SOAK_ROUNDS="${CMINUS_CPP_SOAK_ROUNDS:-8}" "./$build/runtime_cases" sched_cpp_soak
"./$build/runtime_cabi_atomic_stress"

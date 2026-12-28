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
case_timeout="${CMINUS_TSAN_CASE_TIMEOUT:-120}"
soak_timeout="${CMINUS_TSAN_SOAK_TIMEOUT:-300}"

# TSan 在自定义语言栈/fiber 上偶发自己触发 DEADLYSIGNAL。只重试这种工具
# 内部信号崩溃和超时；真实的 TSan 数据竞争报告和断言失败立即退出。
run_with_timeout() {
    local limit="$1" log="$2"; shift 2
    if command -v timeout >/dev/null 2>&1; then
        timeout --kill-after=5 "${limit}s" "$@" >"$log" 2>&1
        return $?
    fi
    python3 - "$limit" "$log" "$@" <<'PY'
import os
import signal
import subprocess
import sys

limit = float(sys.argv[1])
log = sys.argv[2]
command = sys.argv[3:]
with open(log, "wb") as out:
    child = subprocess.Popen(command, stdout=out, stderr=subprocess.STDOUT,
                             start_new_session=True)
    try:
        rc = child.wait(timeout=limit)
    except subprocess.TimeoutExpired:
        try:
            os.killpg(child.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        child.wait()
        sys.exit(124)
if rc < 0:
    sys.exit(128 - rc)
sys.exit(rc)
PY
}

run_tsan_step() {
    local label="$1" limit="$2"; shift 2
    local attempt log rc
    for attempt in 1 2 3; do
        log="$(mktemp "${TMPDIR:-/tmp}/cminus-tsan.XXXXXX")"
        set +e
        run_with_timeout "$limit" "$log" "$@"
        rc=$?
        set -e
        cat "$log"
        if [ "$rc" -eq 0 ]; then
            rm -f "$log"
            return 0
        fi
        if grep -qE 'WARNING: ThreadSanitizer: (data race|lock-order-inversion)|SUMMARY: ThreadSanitizer: (data race|lock-order-inversion)' "$log"; then
            rm -f "$log"
            return "$rc"
        fi
        if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ]; then
            rm -f "$log"
            echo "retry $label after timeout (attempt $attempt, limit ${limit}s)" >&2
            continue
        fi
        if grep -qE 'ThreadSanitizer:DEADLYSIGNAL|ThreadSanitizer: CHECK failed|nested bug in the same thread|SUMMARY: ThreadSanitizer: SEGV|==[0-9]+==ERROR: ThreadSanitizer: SEGV' "$log"; then
            rm -f "$log"
            echo "retry $label after TSan internal signal (attempt $attempt)" >&2
            continue
        fi
        rm -f "$log"
        return "$rc"
    done
    return 1
}

for case in sched_inbox_backlog stack_map_edges sched_deterministic multi_await; do
    run_tsan_step "case $case" "$case_timeout" "./$build/runtime_cases" "$case"
done
# 默认只跑 8 轮以规避 Apple Clang TSan 长跑时工具自身的崩溃；Linux CI 另有
# 1000 轮长 soak 步骤。
run_tsan_step "case sched_cpp_soak" "$soak_timeout" \
    env CMINUS_CPP_SOAK_ROUNDS="${CMINUS_CPP_SOAK_ROUNDS:-8}" \
    "./$build/runtime_cases" sched_cpp_soak
run_tsan_step "runtime_cabi_atomic_stress" "$soak_timeout" \
    "./$build/runtime_cabi_atomic_stress"

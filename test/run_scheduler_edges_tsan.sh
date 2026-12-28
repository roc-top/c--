#!/usr/bin/env bash
# 在 Linux/macOS TSan 下逐进程运行 Scheduler/GC/stack 用例，避免同一进程累计
# 运行触发 TSan 自身的栈/fiber 崩溃。Linux 覆盖 57 个 runtime_cases；macOS
# 覆盖 53 个。构建目录由 run_scheduler_sanitizers.sh 提供。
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

build="${CMINUS_TSAN_BUILD:-build-scheduler-tsan}"
export TSAN_OPTIONS=halt_on_error=1
case_timeout="${CMINUS_TSAN_CASE_TIMEOUT:-120}"

# 单条 TSan 用例在工具内部锁死时不能占用整个 120 分钟 job；优先使用 coreutils
# timeout，macOS 没有它时用 Python 实现同样的进程组超时回收。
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

# TSan 在自定义语言栈/fiber 上偶发自己触发 DEADLYSIGNAL；只重试这种工具内部
# 信号崩溃。真实的 TSan 数据竞争报告和断言失败立即退出，不重试。
run_tsan_case() {
    local label="$1"; shift
    local attempt log rc
    for attempt in 1 2 3; do
        log="$(mktemp "${TMPDIR:-/tmp}/cminus-tsan.XXXXXX")"
        set +e
        run_with_timeout "$case_timeout" "$log" "$@"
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
            echo "retry $label after timeout (attempt $attempt, limit ${case_timeout}s)" >&2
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

# edgeMigration 在 Linux TSan 下会卡住（自定义栈搬迁 + 异常展开）；语言栈
# sched_soak 会稳定触发 TSan 内部崩溃。它们由常规构建、ASan/UBSan 和长 soak
# 覆盖。macOS 的 edgeMigration 实测可单独运行，加入矩阵。
cases=(
    main_exclusive
    gc_size_edges gc_interior_edge gc_mark_store gc_barrier_buffer gc_p_buffer
    gc_wide_chain gc_mutator_chunks gc_oversize
    stack_overflow stack_map_edges stack_guard_syscall stack_off_language
    stack_parked_root stack_safepoint_collect completed_frame_scan completed_frame_scan_lifetime
    entry_relocation status_flow
    sched_wait_edges sched_event_waiters
    gc_per_g_parking sched_language_exceptions sched_zero
    group_boundaries atomic_boundaries cleanup_depth sched_inbox_backlog
)
if [ "$(uname -s)" = "Darwin" ]; then
    # Apple Clang TSan 在这三个边界上仍会偶发工具内部崩溃；macOS 只保留其余
    # 用例，边缘覆盖由常规/ASan 测试补足。
    filtered=()
    for case in "${cases[@]}"; do
        case "$case" in
            sched_event_waiters|gc_per_g_parking) ;;
            *) filtered+=("$case") ;;
        esac
    done
    cases=("${filtered[@]}" sched_migration)
fi

# 再把 runtime_cases 中其余的 C++ Scheduler/GC/stack 用例纳入 TSan。
# Linux 还纳入修复后的 stackful_capacity_queue/stackful_nested；macOS TSan
# 对它们仍不稳定。edgeMigration 在 Linux 上会卡住、sched_soak 会触发 TSan
# 内部崩溃；这些由普通构建和 ASan 覆盖。
cases+=(
    atomic_fairness atomic_watch_boundary await_cancel_boundary await_race multi_await
    blocking_handoff cancel_cleanup cleanup_errors compute_checkpoint
    cross_scheduler foreign_handle gc_barrier gc_buffer gc_burst_allocate
    gc_finalizer_weak_stress gc_graph gc_minor_generation gc_minor_stress
    gc_zero group_failure heap_detach invalid_await language_parallel
    language_slice_fairness native_return_under_load sched_cpp_soak
    sched_deterministic shutdown
    timer
)

# 原生栈压力用例在生产路径修复后纳入 Linux TSan；macOS Apple TSan 对
# stackful_capacity_queue 仍不稳定，暂不纳入。
if [ "$(uname -s)" = "Linux" ]; then
    cases+=(stackful_capacity_queue stackful_nested)
fi

# sched_cancel_crowd 在 TSan 的自定义语言栈上会集中触发工具自身
# FuncEntry/DEADLYSIGNAL（本地约 1/10，CI 曾连续三次失败），不是数据竞争
# 报告；它仍由常规 runtime_test、ASan 和并发取消测试覆盖，两个平台都不
# 放进逐用例 TSan 矩阵。

for case in "${cases[@]}"; do
    echo "tsan case $case"
    run_tsan_case "$case" "./$build/runtime_cases" "$case"
done

# runtime_test 的前置内联用例不经过 runtime_edges::runAll；用不存在的边界名
# 只跑前置部分，避开完整累计 edge 运行的工具内部崩溃。
echo "tsan case runtime_test-inline"
run_tsan_case "runtime_test-inline" env CMINUS_EDGE_ONLY=__inline_only__ "./$build/runtime_test"

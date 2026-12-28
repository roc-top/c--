#!/usr/bin/env bash
# Windows/Linux/macOS 运行时 C++ 核心的 ASan 门禁。
# 覆盖 GC、Scheduler/C++ 任务、C ABI、stack map 和语言栈边界；生成的 C-- 程序
# 本身不插桩，编译器 ASan 是另一个 CI job。
#
# macOS/Apple Clang 16 上必须设置 ASAN_OPTIONS=...:use_sigaltstack=0：运行时用
# SIGURG 做异步抢占且使用自定义语言栈，ASan 若把备用信号栈也接管，会在这类
# 栈搬迁里以工具内部 failed to munmap / CHECK failed 结束。关闭 sigaltstack
# 只影响 ASan 自己的信号栈，不关闭堆/栈越界报告；脚本末尾的运行控制用例会
# 验证同一组选项仍能报告真实的 heap-buffer-overflow。
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
cd "$root"

build="${CMINUS_RUNTIME_ASAN_BUILD:-build-runtime-asan}"
cmake -S test -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DCMAKE_CXX_FLAGS="-fsanitize=address -fno-omit-frame-pointer" \
    -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address"
cmake --build "$build" --target runtime_cases --parallel 2

exe="./$build/runtime_cases"
if [ ! -x "$exe" ] && [ -x "$exe.exe" ]; then
    exe="$exe.exe"
fi
host="$(uname -s 2>/dev/null || echo unknown)"
case "$host" in
    Darwin)
        export ASAN_OPTIONS=detect_leaks=0:halt_on_error=1:use_sigaltstack=0
        ;;
    *)
        export ASAN_OPTIONS=detect_leaks=0:halt_on_error=1
        ;;
esac

run_asan_case() {
    local target="$1" case_name="$2"
    if command -v timeout >/dev/null 2>&1; then
        timeout 60s "$target" "$case_name"
    elif command -v gtimeout >/dev/null 2>&1; then
        gtimeout 60s "$target" "$case_name"
    elif command -v python3 >/dev/null 2>&1; then
        python3 - "$target" "$case_name" <<'PY'
import subprocess
import sys

try:
    raise SystemExit(subprocess.call(sys.argv[1:], timeout=60))
except subprocess.TimeoutExpired:
    print("runtime ASan case timed out after 60s: " + " ".join(sys.argv[1:]), file=sys.stderr)
    raise SystemExit(124)
PY
    else
        echo "warning: no timeout tool available; running without timeout" >&2
        "$target" "$case_name"
    fi
}

cases=(
    atomic_boundaries atomic_fairness atomic_watch_boundary await_cancel_boundary
    await_race multi_await blocking_handoff cancel_cleanup cleanup_depth cleanup_errors
    compute_checkpoint cross_scheduler entry_relocation foreign_handle
    gc_barrier gc_barrier_buffer gc_buffer gc_burst_allocate
    gc_finalizer_weak_stress gc_graph gc_interior_edge gc_mark_store
    gc_minor_generation gc_minor_stress gc_mutator_chunks gc_oversize
    gc_p_buffer gc_per_g_parking gc_size_edges gc_wide_chain gc_zero
    group_boundaries group_failure heap_detach invalid_await language_parallel
    language_slice_fairness main_exclusive native_return_under_load
    sched_cancel_crowd sched_cpp_soak sched_deterministic sched_event_waiters
    sched_inbox_backlog sched_language_exceptions sched_migration sched_soak sched_wait_edges
    sched_zero shutdown stack_guard_syscall stack_map_edges stack_off_language
    stack_overflow stack_parked_root stack_safepoint_collect completed_frame_scan completed_frame_scan_lifetime stackful_nested
    stackful_capacity_queue status_flow timer
)

for case in "${cases[@]}"; do
    echo "ASan case $case"
    run_asan_case "$exe" "$case"
done

# ASan 存活控制：同样的编译器和 ASAN_OPTIONS 必须报告一个明确的堆越界。
# 防止平台规避选项（例如 macOS 的 use_sigaltstack=0）意外把真实错误一起关掉。
control_dir="$build/asan-control"
mkdir -p "$control_dir"
cat > "$control_dir/control.cpp" <<'CPP'
int main() {
    int* p = new int[4];
    p[0] = 1;
    volatile int x = p[4];
    delete[] p;
    return x == 0 ? 0 : 0;
}
CPP
cxx="$(sed -n 's/^CMAKE_CXX_COMPILER:FILEPATH=//p' "$build/CMakeCache.txt" | head -n 1)"
if [ -z "$cxx" ]; then
    cxx="${CXX:-c++}"
fi
"$cxx" -O0 -g -fsanitize=address -fno-omit-frame-pointer \
    "$control_dir/control.cpp" -o "$control_dir/control"
control="$control_dir/control"
if [ ! -x "$control" ] && [ -x "$control.exe" ]; then
    control="$control.exe"
fi
set +e
"$control" >/dev/null 2>"$control_dir/control.log"
control_rc=$?
set -e
if [ "$control_rc" -eq 0 ]; then
    echo "ERROR: ASan control case unexpectedly passed; ASan is not active" >&2
    exit 1
fi
if ! grep -q 'heap-buffer-overflow' "$control_dir/control.log"; then
    echo "ERROR: ASan control case did not report heap-buffer-overflow" >&2
    cat "$control_dir/control.log" >&2
    exit 1
fi
echo "ASan control case reported heap-buffer-overflow as expected"

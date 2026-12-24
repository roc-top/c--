#!/usr/bin/env bash
# Windows/Linux 运行时 C++ 核心的 ASan 门禁。
# 覆盖 GC、Scheduler/C++ 任务、C ABI、stack map 和语言栈边界；生成的 C-- 程序
# 本身不插桩，编译器 ASan 是另一个 CI job。macOS 的完整运行时 ASan 矩阵受
# Apple ASan 工具内部错误阻断，不调用此脚本。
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
export ASAN_OPTIONS=detect_leaks=0:halt_on_error=1

cases=(
    atomic_boundaries atomic_fairness atomic_watch_boundary await_cancel_boundary
    await_race blocking_handoff cancel_cleanup cleanup_depth cleanup_errors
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
    stack_overflow stack_parked_root stack_safepoint_collect stackful_nested
    stackful_capacity_queue status_flow timer
)

for case in "${cases[@]}"; do
    echo "ASan case $case"
    timeout 60s "$exe" "$case"
done

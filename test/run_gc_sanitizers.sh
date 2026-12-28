#!/usr/bin/env bash
# Build the Heap-only GC runtime cases with ASan/TSan and run them.
#
# Keep the Heap/old-skip/remembered/weak/finalizer core separate from the
# Scheduler/language-stack gate. Some exception/stack-relocation combinations
# still trigger sanitizer-runtime internal failures; the scheduler scripts and
# docs track those exclusions explicitly.
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
cd "$root"

cases=(gc_graph gc_barrier gc_burst_allocate gc_minor_generation gc_minor_stress gc_finalizer_weak_stress)

build_and_run() {
    local san="$1" build="$2"
    cmake -S test -B "$build" -DCMAKE_BUILD_TYPE=Debug \
        -DCMAKE_CXX_FLAGS="-fsanitize=$san -fno-omit-frame-pointer" \
        -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=$san" >/dev/null
    cmake --build "$build" --target runtime_cases -j 8 >/dev/null
    for case in "${cases[@]}"; do
        if [ "$san" = address ]; then
            ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 "./$build/runtime_cases" "$case"
        else
            TSAN_OPTIONS=halt_on_error=1 "./$build/runtime_cases" "$case"
        fi
    done
}

build_and_run address build-gc-asan

windows_host=0
case "$(uname -s 2>/dev/null || echo unknown)" in
    MINGW*|MSYS*|CYGWIN*) windows_host=1 ;;
esac
if [ "${OS:-}" = "Windows_NT" ]; then
    windows_host=1
fi
if [ "$windows_host" -eq 1 ]; then
    echo "SKIP: TSan 在 Windows/MSYS2 上没有可用工具链；已运行 Heap/GC 的 ASan 部分。" >&2
    echo "Windows 运行时 TSan 未建立；完整覆盖由 test/run_runtime_asan_cases.sh 和 test/run_generated_asan.sh 提供。" >&2
else
    build_and_run thread build-gc-tsan
fi

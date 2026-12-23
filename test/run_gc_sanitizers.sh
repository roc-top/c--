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
build_and_run thread build-gc-tsan

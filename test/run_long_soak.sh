#!/bin/sh
# Longer, non-TSan Scheduler soak: language-stack tasks plus the pure-C++ task
# variant. TSan's stable C++ soak lives in run_scheduler_sanitizers.sh.
set -eu
root="$(cd "$(dirname "$0")/.." && pwd)"
cd "$root"

build=build-long-soak
cmake -S test -B "$build" -DCMAKE_BUILD_TYPE=Debug >/dev/null
cmake --build "$build" --target runtime_cases --parallel 8 >/dev/null

export CMINUS_SOAK_ROUNDS=1000
export CMINUS_CPP_SOAK_ROUNDS=1000
"./$build/runtime_cases" sched_soak
"./$build/runtime_cases" sched_cpp_soak

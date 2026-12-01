#!/bin/sh
# 测量运行时各路径的单次耗时，按从慢到快打印，用来看瓶颈在哪。
# 不参与 ctest / check。正确性仍用 test/runtime_test.cpp。
set -eu
root=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
out=${1:-"$root/build-test/runtime_bench"}
mkdir -p "$(dirname "$out")"
unset CMINUS_GC_GROWTH CMINUS_GC_BUDGET
c++ -std=c++14 -O2 -pthread -o "$out" "$root/test/runtime_bench.cpp"
exec "$out"

#!/bin/sh
# CMake 会保持 Release 断言启用。每个子进程都有超时限制。
set -eu
root=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
build=${1:-"$root/build-runtime-tests"}
exec python3 "$root/test/runtime_suite.py" --build "$build"

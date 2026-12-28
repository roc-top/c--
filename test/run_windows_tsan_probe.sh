#!/usr/bin/env bash
# Windows/MSYS2 TSan 可用性探测。
#
# MSYS2/Clang 目前对 Windows 目标不支持 -fsanitize=thread，MinGW GCC 也没有
# 随工具链提供 libtsan；Windows 上运行 TSan 会失败或缺少运行时。这个脚本用
# 已安装的 Windows C++ 驱动逐个编译、链接并运行一个最小竞态程序，显式输出
# 不可用原因（或可用路径），不再让“没有 TSan 门禁”看起来像已有覆盖。
#
# 默认行为：没有可用 TSan 时打印 SKIP 并返回 0，供 CI 记录诊断。
# --require：没有可用 TSan 时返回非 0，供以后真正接入门禁时使用。
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
cd "$root"

require=0
for arg in "$@"; do
    case "$arg" in
        --require) require=1 ;;
        --help|-h)
            echo "usage: $0 [--require]"
            exit 0
            ;;
        *)
            echo "unknown argument: $arg" >&2
            exit 2
            ;;
    esac
done

host="$(uname -s 2>/dev/null || echo unknown)"
case "$host" in
    MINGW*|MSYS*|CYGWIN*) ;;
    *)
        if [ "${OS:-}" != "Windows_NT" ]; then
            echo "SKIP: Windows TSan probe only runs on Windows (host=$host)"
            exit 0
        fi
        ;;
esac

work="${CMINUS_TSAN_PROBE_WORKDIR:-${TMPDIR:-/tmp}/cminus-tsan-probe.$$}"
mkdir -p "$work"
trap 'rm -rf "$work"' EXIT

cat > "$work/tsan_probe.cpp" <<'CPP'
#include <thread>
int shared = 0;
int main() {
    std::thread worker([] { shared++; });
    shared++;
    worker.join();
    return shared == 2 ? 0 : 1;
}
CPP

available=""
probe() {
    local driver="$1" log="$work/probe.log"
    echo "== TSan probe: $driver"
    "$driver" --version 2>&1 | head -n 1 || true
    if "$driver" -std=c++14 -fsanitize=thread -fno-omit-frame-pointer -pthread \
        "$work/tsan_probe.cpp" -o "$work/tsan_probe.exe" >"$log" 2>&1; then
        set +e
        "$work/tsan_probe.exe" >>"$log" 2>&1
        run_rc=$?
        set -e
        if grep -q 'WARNING: ThreadSanitizer: data race' "$log"; then
            echo "SUPPORTED: $driver compiled, linked and reported the TSan data race"
            available="$driver"
        elif [ "$run_rc" -eq 0 ]; then
            echo "UNSUPPORTED: $driver ran the TSan probe without reporting its deliberate data race"
        else
            echo "UNSUPPORTED: $driver compiled but the TSan probe failed to run (exit $run_rc)"
            sed -n '1,4p' "$log"
        fi
    else
        echo "UNSUPPORTED: $driver cannot build the TSan probe"
        sed -n '1,4p' "$log"
    fi
    if [ -n "$available" ]; then
        return 0
    fi
    return 1
}

candidates=()
if [ -n "${CMINUS_TSAN_PROBE_CXX:-}" ]; then
    candidates=("$CMINUS_TSAN_PROBE_CXX")
else
    for name in clang++ clang++.exe g++ g++.exe c++ c++.exe; do
        if command -v "$name" >/dev/null 2>&1; then
            candidates+=("$(command -v "$name")")
        fi
    done
    for path in \
        "C:/msys64/clang64/bin/clang++.exe" \
        "C:/msys64/ucrt64/bin/g++.exe" \
        "C:/msys64/mingw64/bin/g++.exe"; do
        if [ -f "$path" ]; then
            seen=0
            for existing in "${candidates[@]:-}"; do
                [ "$existing" = "$path" ] && seen=1
            done
            [ "$seen" -eq 0 ] && candidates+=("$path")
        fi
    done
fi

if [ "${#candidates[@]}" -eq 0 ]; then
    echo "SKIP: no Windows C++ driver was found to probe for TSan"
    [ "$require" -eq 1 ] && exit 1
    exit 0
fi

for driver in "${candidates[@]}"; do
    if probe "$driver"; then
        break
    fi
done

if [ -n "$available" ]; then
    echo "RESULT: TSan is available via $available"
    echo "注意: 本仓库当前没有接入 Windows TSan 门禁；接入前请先在 sanitizers.yml 增加并验证。"
    exit 0
fi

cat <<'EOF'
SKIP: TSan is unavailable on Windows with the installed toolchains.
  - MSYS2/Clang (CLANG64/CLANGARM64): clang rejects -fsanitize=thread for the
    x86_64-w64-windows-gnu target ("unsupported option '-fsanitize=thread' for
    target").
  - MinGW GCC (UCRT64/MINGW64): the compiler accepts the flag but the toolchain
    ships no libtsan, so linking fails with "cannot find -ltsan".
  Windows coverage remains: normal full tests, compiler ASan, runtime C++ core
  ASan (test/run_runtime_asan_cases.sh), and generated-program ASan
  (test/run_generated_asan.sh). TSan gates run on Linux/macOS only.
EOF
if [ "$require" -eq 1 ]; then
    echo "ERROR: --require requested a usable Windows TSan toolchain" >&2
    exit 1
fi
exit 0

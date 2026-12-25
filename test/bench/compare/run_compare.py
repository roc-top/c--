#!/usr/bin/env python3
"""Build and compare the C-- comparison workloads against C++ and Go.

The script compiles every source itself, verifies that the expected output
matches, alternates variant order between rounds, and reports the median wall
time and child CPU time.  It is intentionally self-contained so the baseline
can be reproduced on another x86-64 machine without the production CI driver.
"""
from __future__ import annotations

import argparse
import datetime
import json
import os
import platform
import resource
import shutil
import statistics
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]


def exe(name: str) -> str:
    return name + (".exe" if os.name == "nt" else "")


def run(command, *, cwd: Path | None = None, env: dict[str, str] | None = None,
        timeout: float = 300.0):
    child_env = os.environ.copy()
    if env:
        child_env.update(env)
    started = datetime.datetime.now(datetime.timezone.utc)
    before = resource.getrusage(resource.RUSAGE_CHILDREN)
    proc = subprocess.run(
        [str(part) for part in command],
        cwd=str(cwd or ROOT), env=child_env,
        stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        text=True, encoding="utf-8", errors="replace", timeout=timeout,
    )
    after = resource.getrusage(resource.RUSAGE_CHILDREN)
    elapsed = (datetime.datetime.now(datetime.timezone.utc) - started).total_seconds()
    cpu = (after.ru_utime - before.ru_utime) + (after.ru_stime - before.ru_stime)
    return proc, elapsed, cpu


def first_line(text: str) -> str:
    return text.splitlines()[0] if text else ""


def find_compiler(explicit: str | None) -> Path:
    if explicit:
        path = Path(explicit).expanduser()
        if not path.is_absolute():
            path = Path.cwd() / path
        if not path.is_file():
            raise SystemExit(f"compiler not found: {path}")
        return path.resolve()
    preferred = ["build-macos-eval", "build-test", "build-eval"] \
        if platform.system() == "Darwin" else ["build-eval", "build-test", "build-macos-eval"]
    candidates = [
        Path(os.environ.get("CMINUS_COMPILER", "")) if os.environ.get("CMINUS_COMPILER") else None,
    ] + [ROOT / directory / exe("c--") for directory in preferred]
    for candidate in candidates:
        if candidate and candidate.is_file():
            return candidate
    raise SystemExit(
        "c-- compiler not found; pass --compiler PATH "
        "(e.g. --compiler build-eval/c--)")


def git_commit() -> str:
    try:
        result = subprocess.run(
            ["git", "rev-parse", "HEAD"], cwd=ROOT,
            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
            text=True, check=True)
        return result.stdout.strip()
    except Exception:
        return "unknown"


def bytes_stdout(proc) -> str:
    if isinstance(proc.stdout, bytes):
        return proc.stdout.decode("utf-8", "replace")
    return proc.stdout


def bytes_stderr(proc) -> str:
    if isinstance(proc.stderr, bytes):
        return proc.stderr.decode("utf-8", "replace")
    return proc.stderr


class Bench:
    def __init__(self, name: str, variants: dict[str, Path | str],
                 envs: dict[str, dict[str, str]] | None = None,
                 expected: str | None = None):
        self.name = name
        self.variants = variants
        self.envs = envs or {}
        self.expected = expected


NATIVE = [
    Bench("loop_mix", {"c--": "loop_mix.c--", "c++": "loop_mix.cpp"}),
    Bench("loop_sum", {"c--": "loop_sum.c--", "c++": "loop_sum.cpp"}),
    Bench("array_sum", {"c--": "array_sum.c--", "c++": "array_sum.cpp"}),
    Bench("fib", {"c--": "fib.c--", "c++": "fib.cpp"}),
    Bench("call_overhead", {"c--": "call_overhead.c--", "c++": "call_overhead.cpp"}),
    Bench("object_fields", {"c--": "object_fields.c--", "c++": "object_fields.cpp"}),
    Bench("object_this", {"c--": "object_this.c--", "c++": "object_this.cpp"}),
    Bench("object_var", {"c--": "object_var.c--", "c++": "object_var.cpp"}),
    Bench("var_local", {"c--": "var_local.c--", "c++": "var_local.cpp"}),
    Bench("var_field_read", {"c--": "var_field_read.c--", "c++": "var_field_read.cpp"}),
    Bench("var_field_write", {"c--": "var_field_write.c--", "c++": "var_field_write.cpp"}),
]

RUNTIME = [
    Bench("task_throughput",
          {"c--": "task_throughput.c--", "go": "go_task_throughput.go"},
          envs={"c--": {"CMINUS_WORKERS": "4", "CMINUS_GC_GROWTH": "100"}}),
    Bench("fanout_depth8",
          {"c--": "fanout_depth8.c--", "go": "go_fanout.go"},
          envs={"c--": {"CMINUS_WORKERS": "4"}}),
    Bench("idle_waiters",
          {"c--": "idle_waiters.c--", "go": "go_idle.go"},
          envs={"c--": {"CMINUS_WORKERS": "2"}}),
]


def compile_variant(name: str, variant: str, source: Path, scratch: Path,
                    compiler: Path, cxx: str, go: str) -> Path:
    binary = scratch / f"{name}.{variant}.bin{'.exe' if os.name == 'nt' else ''}"
    if variant == "c--":
        command = [compiler, "--no-debug-info", source, "-o", binary]
    elif variant == "c++":
        command = [cxx, "-O2", "-std=c++17", source, "-o", binary]
    elif variant == "go":
        command = [go, "build", "-o", binary, source]
    else:
        raise SystemExit(f"unknown variant: {variant}")
    env = {"GO111MODULE": "off", "CGO_ENABLED": "0"} if variant == "go" else None
    proc, _, _ = run(command, cwd=source.parent, env=env, timeout=600)
    if proc.returncode != 0:
        raise SystemExit(
            f"compile failed for {name}/{variant}:\n"
            f"stdout:\n{bytes_stdout(proc)}\nstderr:\n{bytes_stderr(proc)}")
    return binary


def measure(bench: Bench, binaries: dict[str, Path], runs: int, warmups: int):
    variant_names = list(bench.variants)
    expected = bench.expected
    for variant in variant_names:
        env = bench.envs.get(variant, {})
        proc, _, _ = run([binaries[variant]], env=env, timeout=300)
        if proc.returncode != 0:
            raise SystemExit(
                f"{bench.name}/{variant} failed during warmup rc={proc.returncode}\n"
                f"{bytes_stdout(proc)}\n{bytes_stderr(proc)}")
        if expected is None:
            expected = bytes_stdout(proc)
        if bytes_stdout(proc) != expected:
            raise SystemExit(
                f"{bench.name}/{variant} output mismatch during warmup\n"
                f"expected:\n{expected}\nactual:\n{bytes_stdout(proc)}")

    samples = {variant: {"wall_ms": [], "cpu_ms": []} for variant in variant_names}
    for round_index in range(runs):
        order = variant_names if round_index % 2 == 0 else list(reversed(variant_names))
        for variant in order:
            env = bench.envs.get(variant, {})
            proc, wall, cpu = run([binaries[variant]], env=env, timeout=300)
            if proc.returncode != 0:
                raise SystemExit(
                    f"{bench.name}/{variant} failed rc={proc.returncode}\n"
                    f"{bytes_stdout(proc)}\n{bytes_stderr(proc)}")
            if bytes_stdout(proc) != expected:
                raise SystemExit(
                    f"{bench.name}/{variant} output mismatch\n"
                    f"expected:\n{expected}\nactual:\n{bytes_stdout(proc)}")
            samples[variant]["wall_ms"].append(wall * 1000.0)
            samples[variant]["cpu_ms"].append(cpu * 1000.0)

    result = {"variants": {}}
    for variant in variant_names:
        result["variants"][variant] = {
            "samples": samples[variant],
            "median": {
                "wall_ms": statistics.median(samples[variant]["wall_ms"]),
                "cpu_ms": statistics.median(samples[variant]["cpu_ms"]),
            },
        }
    return result


def describe_host() -> dict[str, object]:
    try:
        load = list(os.getloadavg())
    except Exception:
        load = []
    return {
        "platform": platform.platform(),
        "machine": platform.machine(),
        "processor": platform.processor(),
        "cpu_count": os.cpu_count(),
        "load_average": load,
    }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", help="path to the c-- compiler")
    parser.add_argument("--cxx", default=os.environ.get("CXX", "g++"))
    parser.add_argument("--go", default=os.environ.get("GO", "go"))
    parser.add_argument("--runs", type=int, default=5)
    parser.add_argument("--warmups", type=int, default=1)
    parser.add_argument("--json", type=Path, help="write the full sample set here")
    parser.add_argument("--skip-native", action="store_true")
    parser.add_argument("--skip-runtime", action="store_true")
    parser.add_argument("--only", action="append", default=[],
                        help="only benchmarks whose name contains one of these")
    args = parser.parse_args()

    if args.runs < 1 or args.warmups < 0:
        parser.error("--runs must be positive and --warmups non-negative")

    compiler = find_compiler(args.compiler)
    if not args.skip_native and shutil.which(args.cxx) is None:
        parser.error(f"C++ compiler not found: {args.cxx}")
    if not args.skip_runtime and shutil.which(args.go) is None:
        parser.error(f"Go compiler not found: {args.go}")

    def selected(items):
        if not args.only:
            return items
        return [item for item in items
                if any(needle in item.name for needle in args.only)]

    benches = []
    if not args.skip_native:
        benches.extend(selected(NATIVE))
    if not args.skip_runtime:
        benches.extend(selected(RUNTIME))

    with tempfile.TemporaryDirectory(prefix="cminus-compare-") as temp:
        scratch = Path(temp)
        build_root = scratch

        binaries: dict[str, dict[str, Path]] = {}
        for bench in benches:
            binaries[bench.name] = {}
            for variant, filename in bench.variants.items():
                source = HERE / filename
                binaries[bench.name][variant] = compile_variant(
                    bench.name, variant, source, build_root,
                    compiler, args.cxx, args.go)

        report = {
            "schema_version": 1,
            "generated_at": datetime.datetime.now(datetime.timezone.utc).isoformat(),
            "commit": git_commit(),
            "compiler": str(compiler),
            "cxx": args.cxx,
            "go": args.go,
            "host": describe_host(),
            "runs": args.runs,
            "warmups": args.warmups,
            "benchmarks": {},
        }
        for bench in benches:
            report["benchmarks"][bench.name] = measure(
                bench, binaries[bench.name], args.runs, args.warmups)

        print(f"{'benchmark':<22} {'variant':<7} {'wall ms':>12} {'cpu ms':>12}")
        print("-" * 57)
        for bench in benches:
            entry = report["benchmarks"][bench.name]["variants"]
            for variant, variant_entry in entry.items():
                med = variant_entry["median"]
                print(f"{bench.name:<22} {variant:<7} "
                      f"{med['wall_ms']:>12.2f} {med['cpu_ms']:>12.2f}")
            if "c--" in entry:
                for other in entry:
                    if other == "c--":
                        continue
                    c = entry["c--"]["median"]
                    o = entry[other]["median"]
                    wall_ratio = c["wall_ms"] / o["wall_ms"] if o["wall_ms"] else 0.0
                    cpu_ratio = c["cpu_ms"] / o["cpu_ms"] if o["cpu_ms"] else 0.0
                    print(f"{'':<22} c--/{other:<3} wall x{wall_ratio:.2f} "
                          f"cpu x{cpu_ratio:.2f}")
            print()

        if args.json:
            args.json.parent.mkdir(parents=True, exist_ok=True)
            args.json.write_text(
                json.dumps(report, ensure_ascii=False, indent=2) + "\n",
                encoding="utf-8")
            print(f"wrote {args.json}")
    return 0


if __name__ == "__main__":
    sys.exit(main())

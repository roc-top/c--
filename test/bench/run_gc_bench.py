#!/usr/bin/env python3
"""Run the GC production benchmarks and print median machine-readable metrics.

The benchmarks are intentionally outside CTest: they are observational, not
pass/fail tests.  Build the compiler and runtime first, then run for example:

    python3 test/bench/run_gc_bench.py --compiler build-test/c-- --runs 5
"""
from __future__ import annotations

import argparse
import json
import os
import platform
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SOURCES = {
    "gc_churn": ROOT / "test" / "bench" / "gc_churn.c--",
    "gc_steady": ROOT / "test" / "bench" / "gc_steady.c--",
    "gc_remember_storm": ROOT / "test" / "bench" / "gc_remember_storm.c--",
}


def host_target() -> tuple[str, str]:
    system = platform.system()
    machine = platform.machine().lower()
    if machine in ("x86_64", "amd64"):
        arch = "x86_64"
    elif machine in ("arm64", "aarch64"):
        arch = "arm64"
    else:
        raise SystemExit(f"unsupported host architecture: {machine}")
    if system == "Darwin":
        return "macos", arch
    if system == "Linux":
        return "linux", arch
    if system == "Windows":
        return "windows", arch
    raise SystemExit(f"unsupported host platform: {system}")


def parse_metrics(stdout: str) -> dict[str, str]:
    metrics: dict[str, str] = {}
    for line in stdout.splitlines():
        fields = line.split()
        if not fields or fields[0] != "bench":
            continue
        for field in fields[1:]:
            if "=" in field:
                key, value = field.split("=", 1)
                metrics[key] = value
    if "cycles" not in metrics:
        raise RuntimeError(f"benchmark produced no metrics:\n{stdout[-4000:]}")
    return metrics


def compile_benchmarks(compiler: Path, outdir: Path) -> dict[str, Path]:
    target, arch = host_target()
    suffix = ".exe" if platform.system() == "Windows" else ""
    binaries: dict[str, Path] = {}
    for name, source in SOURCES.items():
        binary = outdir / (name + suffix)
        command = [
            str(compiler), "--type=cli", f"--platform={target}", f"--arch={arch}",
            "--no-debug-info", str(source), "-o", str(binary),
        ]
        subprocess.run(command, check=True, timeout=180)
        binaries[name] = binary
    return binaries


def run_once(binary: Path, env_updates: dict[str, str]) -> dict[str, str]:
    env = os.environ.copy()
    env.update(env_updates)
    started = time.perf_counter_ns()
    proc = subprocess.run(
        [str(binary)], env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        text=True, timeout=300,
    )
    wall_ns = time.perf_counter_ns() - started
    if proc.returncode != 0:
        raise RuntimeError(
            f"{binary.name} exited {proc.returncode}\nstdout:\n{proc.stdout[-4000:]}\nstderr:\n{proc.stderr[-4000:]}"
        )
    metrics = parse_metrics(proc.stdout)
    metrics["wall_ns"] = str(wall_ns)
    # The program itself reports elapsed_ms; keep both for transparency.
    return metrics


def median(records: list[dict[str, str]], key: str) -> float:
    return statistics.median(int(record[key]) for record in records)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", type=Path, default=ROOT / "build-test" / "c--")
    parser.add_argument("--runs", type=int, default=5)
    parser.add_argument("--json", type=Path, help="also write raw JSON records")
    args = parser.parse_args()
    if args.runs < 1:
        parser.error("--runs must be positive")
    compiler = args.compiler.resolve()
    if not compiler.is_file():
        parser.error(f"compiler not found: {compiler}")

    # Churn is the high-pressure case (first major + heap growth).  Steady
    # adds arithmetic so GC can keep up and generation survival/limits show.
    # Storm drives the remembered buffer past its per-P cap.
    configs = {
        "churn_1w": ("gc_churn", {"CMINUS_WORKERS": "1", "CMINUS_GC_GROWTH": "0"}),
        "churn_4w": ("gc_churn", {"CMINUS_WORKERS": "4", "CMINUS_GC_GROWTH": "0"}),
        "steady_1w": ("gc_steady", {"CMINUS_WORKERS": "1", "CMINUS_GC_GROWTH": "0"}),
        "steady_4w": ("gc_steady", {"CMINUS_WORKERS": "4", "CMINUS_GC_GROWTH": "0"}),
        "steady_memlimit": (
            "gc_steady",
            {"CMINUS_WORKERS": "1", "CMINUS_GC_GROWTH": "0", "CMINUS_GC_MEMLIMIT": str(16 * 1024 * 1024)},
        ),
        "storm_1w": ("gc_remember_storm", {"CMINUS_WORKERS": "1", "CMINUS_GC_GROWTH": "0"}),
    }

    with tempfile.TemporaryDirectory(prefix="cminus-gc-bench-") as scratch:
        binaries = compile_benchmarks(compiler, Path(scratch))
        all_records: dict[str, list[dict[str, str]]] = {}
        print("config              wall_ms proc_ms  gc_ms  gc%  cycles minor major  pause_max_us  start_wait_ms finish_wait_ms  live_mb target_mb  overw  forced  major_reasons")
        for config, (source, env) in configs.items():
            records = [run_once(binaries[source], env) for _ in range(args.runs)]
            all_records[config] = records
            med = {key: median(records, key) for key in records[0] if key != "name"}
            gc_share = 100.0 * med["gc_ns"] / med["process_ns"] if med["process_ns"] else 0.0
            reasons = []
            for key in ("first", "explicit", "minor_limit", "memory_limit", "remembered_overflow"):
                if int(med.get(key, "0")):
                    reasons.append(f"{key}={int(med[key])}")
            print(
                f"{config:20} {med['wall_ns']/1e6:7.1f} {med['process_ns']/1e6:7.1f} "
                f"{med['gc_ns']/1e6:6.1f} {gc_share:5.1f} "
                f"{int(med['cycles']):6d} {int(med['minor']):5d} {int(med['major']):5d} "
                f"{med['start_max_ns']/1e3:7.1f}/{med['finish_max_ns']/1e3:7.1f} "
                f"{med['start_wait_ns']/1e6:10.1f} {med['finish_wait_ns']/1e6:11.1f} "
                f"{med['live_bytes']/1048576:8.1f} {med['target_bytes']/1048576:9.1f} "
                f"{int(med['overflow_events']):6d} {int(med['forced_majors']):7d} "
                f"{','.join(reasons) or '-'}"
            )
        if args.json:
            args.json.write_text(json.dumps(all_records, indent=2, ensure_ascii=False) + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())

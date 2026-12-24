#!/usr/bin/env python3
"""Run the await-group fanout scale probe and report wall time / timeouts.

The probe builds a 4-ary task tree: each internal task starts four children and
waits for them, so depth D creates (4^(D+1)-1)/3 tasks and 4^D leaves.  It is an
observational scale probe, not part of CTest.  Build the compiler first:

    python3 test/bench/run_fanout_bench.py --compiler build-test/c-- \
        --depth 10 --workers 1 --timeout 600

On Linux it also samples /proc/<pid>/maps and VmRSS; --max-maps / --max-rss-mb
turn those into hard gates (used by CI).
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

TEMPLATE = """\
int tree(int d) {
    if (d == 0) { return 1; }
    int a = 0;
    int b = 0;
    int c = 0;
    int e = 0;
    await {
        a = go tree(d - 1);
        b = go tree(d - 1);
        c = go tree(d - 1);
        e = go tree(d - 1);
    }
    return a + b + c + e;
}
int main() { println("leaves " ~ tree(__DEPTH__)); return 0; }
"""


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


def parse_workers(raw: str) -> list[int]:
    workers = []
    for part in raw.split(","):
        value = int(part)
        if value < 1:
            raise ValueError("worker count must be positive")
        workers.append(value)
    return workers


def sample_linux(pid: int) -> tuple[int, int]:
    """Return (mapping count, VmRSS KiB) for a live process."""
    maps = 0
    rss_kb = 0
    try:
        with open(f"/proc/{pid}/maps", "r", encoding="utf-8", errors="ignore") as f:
            maps = sum(1 for _ in f)
    except OSError:
        pass
    try:
        with open(f"/proc/{pid}/status", "r", encoding="utf-8", errors="ignore") as f:
            for line in f:
                if line.startswith("VmRSS:"):
                    rss_kb = int(line.split()[1])
                    break
    except (OSError, ValueError, IndexError):
        pass
    return maps, rss_kb


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", type=Path, default=ROOT / "build-test" / "c--")
    parser.add_argument("--depth", type=int, default=10)
    parser.add_argument("--workers", default="1", help="comma-separated worker counts")
    parser.add_argument("--runs", type=int, default=1)
    parser.add_argument("--timeout", type=float, default=600.0, help="seconds per run")
    parser.add_argument("--sample-interval", type=float, default=0.02,
                        help="seconds between /proc samples on Linux")
    parser.add_argument("--max-maps", type=int, default=0,
                        help="fail if max /proc/<pid>/maps lines exceeds this (Linux)")
    parser.add_argument("--max-rss-mb", type=float, default=0.0,
                        help="fail if max VmRSS exceeds this many MiB (Linux)")
    parser.add_argument("--max-scaling-ratio", type=float, default=0.0,
                        help="fail if largest-worker median / smallest-worker median "
                             "seconds exceeds this ratio (needs at least two worker counts)")
    parser.add_argument("--json", type=Path, help="write per-run records as JSON")
    args = parser.parse_args()
    if (args.depth < 0 or args.runs < 1 or args.timeout <= 0 or
            args.sample_interval <= 0 or args.max_maps < 0 or args.max_rss_mb < 0 or
            args.max_scaling_ratio < 0):
        parser.error("depth/runs/timeout/sampling/threshold out of range")
    compiler = args.compiler.resolve()
    if not compiler.is_file():
        parser.error(f"compiler not found: {compiler}")
    workers = parse_workers(args.workers)
    if args.max_scaling_ratio and len(set(workers)) < 2:
        parser.error("--max-scaling-ratio requires at least two distinct worker counts")
    measure = platform.system() == "Linux"
    if (args.max_maps or args.max_rss_mb) and not measure:
        print("--max-maps/--max-rss-mb require Linux /proc metrics", file=sys.stderr)
        return 2

    target, arch = host_target()
    print(f"fanout depth={args.depth} leaves={4 ** args.depth} "
          f"total_tasks={(4 ** (args.depth + 1) - 1) // 3}")
    failed = False
    records = []
    with tempfile.TemporaryDirectory(prefix="cminus-fanout-") as scratch:
        directory = Path(scratch)
        source = directory / "fanout.c--"
        binary = directory / ("fanout" + (".exe" if platform.system() == "Windows" else ""))
        source.write_text(TEMPLATE.replace("__DEPTH__", str(args.depth)), encoding="utf-8")
        subprocess.run([
            str(compiler), "--type=cli", f"--platform={target}", f"--arch={arch}",
            "--no-debug-info", str(source), "-o", str(binary),
        ], check=True, timeout=180)
        for worker_count in workers:
            for run in range(1, args.runs + 1):
                env = os.environ.copy()
                env["CMINUS_WORKERS"] = str(worker_count)
                started = time.monotonic()
                proc = subprocess.Popen(
                    [str(binary)], env=env, stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE, text=True,
                )
                max_maps = 0
                max_rss_kb = 0
                timed_out = False
                while proc.poll() is None:
                    if time.monotonic() - started > args.timeout:
                        proc.kill()
                        timed_out = True
                        break
                    if measure:
                        maps, rss_kb = sample_linux(proc.pid)
                        max_maps = max(max_maps, maps)
                        max_rss_kb = max(max_rss_kb, rss_kb)
                    time.sleep(args.sample_interval)
                out, err = proc.communicate()
                elapsed = time.monotonic() - started
                leaves = out.strip().splitlines()
                output = leaves[-1] if leaves else "<no output>"
                metrics = ""
                if measure:
                    metrics = (f" maps={max_maps}"
                               f" max_rss_mb={max_rss_kb / 1024.0:.1f}")
                if timed_out:
                    print(f"workers={worker_count} run={run} TIMEOUT "
                          f"sec={elapsed:.2f}{metrics}")
                    records.append({"workers": worker_count, "run": run,
                                    "timed_out": True, "ok": False,
                                    "seconds": elapsed, "max_maps": max_maps,
                                    "max_rss_kb": max_rss_kb,
                                    "output": "TIMEOUT"})
                    failed = True
                    continue
                ok = proc.returncode == 0 and output == f"leaves {4 ** args.depth}"
                print(f"workers={worker_count} run={run} rc={proc.returncode} "
                      f"sec={elapsed:.2f}{metrics} out={output}")
                records.append({"workers": worker_count, "run": run,
                                "rc": proc.returncode, "timed_out": False,
                                "ok": ok and not (measure and args.max_maps and max_maps > args.max_maps)
                                      and not (measure and args.max_rss_mb and
                                               max_rss_kb / 1024.0 > args.max_rss_mb),
                                "seconds": elapsed, "max_maps": max_maps,
                                "max_rss_kb": max_rss_kb, "output": output})
                if not ok:
                    failed = True
                    if err:
                        print(err[-2000:], file=sys.stderr)
                if measure and args.max_maps and max_maps > args.max_maps:
                    print(f"max maps {max_maps} exceeds limit {args.max_maps}",
                          file=sys.stderr)
                    failed = True
                if (measure and args.max_rss_mb and
                        max_rss_kb / 1024.0 > args.max_rss_mb):
                    print(f"max RSS {max_rss_kb / 1024.0:.1f} MiB exceeds limit "
                          f"{args.max_rss_mb} MiB", file=sys.stderr)
                    failed = True
    worker_medians = {}
    scaling_ratio = None
    for worker_count in sorted(set(workers)):
        samples = [r["seconds"] for r in records
                   if r.get("workers") == worker_count and not r.get("timed_out")
                   and r.get("rc") == 0 and r.get("output") == f"leaves {4 ** args.depth}"]
        if samples:
            worker_medians[str(worker_count)] = statistics.median(samples)
    if len(worker_medians) >= 2:
        lo = min(int(k) for k in worker_medians)
        hi = max(int(k) for k in worker_medians)
        scaling_ratio = worker_medians[str(hi)] / worker_medians[str(lo)]
        print(f"worker medians: {worker_medians}; "
              f"scaling {hi}/{lo} = {scaling_ratio:.3f}")
        if args.max_scaling_ratio and scaling_ratio > args.max_scaling_ratio:
            print(f"worker scaling ratio {scaling_ratio:.3f} exceeds limit "
                  f"{args.max_scaling_ratio}", file=sys.stderr)
            failed = True
    elif args.max_scaling_ratio:
        print("not enough successful worker counts to check scaling", file=sys.stderr)
        failed = True
    if args.json:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(json.dumps({
            "schema_version": 1,
            "depth": args.depth,
            "memory_measured": measure,
            "worker_medians": worker_medians,
            "scaling_ratio": scaling_ratio,
            "records": records,
        }, indent=2) + "\n", encoding="utf-8")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())

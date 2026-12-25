#!/usr/bin/env python3
"""Collect the production performance/resource baseline as one JSON artifact.

The script is a collector, not a hard gate: GC pauses/live bytes come from
run_gc_bench.py, runtime microbenchmarks from runtime_bench, idle CPU from
runtime_idle_bench, task throughput from a generated await workload, async
preemption latency from a generated no-safe-point spin workload, and scaling/RSS
from run_fanout_bench.py.  Stable keys and schema_version make artifacts from
different runs or machines directly comparable.
"""
from __future__ import annotations

import argparse
import ctypes
import datetime as _datetime
import json
import os
import platform
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

if hasattr(sys.stdout, "reconfigure"):
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
if hasattr(sys.stderr, "reconfigure"):
    sys.stderr.reconfigure(encoding="utf-8", errors="replace")

ROOT = Path(__file__).resolve().parents[2]
BENCH = Path(__file__).resolve().parent
IS_WINDOWS = os.name == "nt" or sys.platform.startswith("win")
EXE = ".exe" if IS_WINDOWS else ""


def exe(name: str) -> str:
    return name + EXE


def run_command(command: list[str], *, env: dict[str, str] | None = None,
                timeout: float = 600.0) -> subprocess.CompletedProcess[str]:
    child_env = os.environ.copy()
    if env:
        child_env.update(env)
    return subprocess.run(
        [str(part) for part in command], cwd=ROOT, env=child_env,
        text=True, encoding="utf-8", errors="replace",
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=timeout,
    )


def require_ok(result: subprocess.CompletedProcess[str], name: str) -> None:
    if result.returncode == 0:
        return
    raise RuntimeError(
        f"{name} exited {result.returncode}\n"
        f"stdout:\n{result.stdout[-4000:]}\nstderr:\n{result.stderr[-4000:]}"
    )


# ---- cross-platform peak RSS sampling ------------------------------------
_kernel32 = None
_psapi = None
_memory_counters = None


def _init_windows_memory() -> None:
    global _kernel32, _psapi, _memory_counters
    if _kernel32 is not None:
        return
    class PROCESS_MEMORY_COUNTERS(ctypes.Structure):
        _fields_ = [
            ("cb", ctypes.c_uint32),
            ("PageFaultCount", ctypes.c_uint32),
            ("PeakWorkingSetSize", ctypes.c_size_t),
            ("WorkingSetSize", ctypes.c_size_t),
            ("QuotaPeakPagedPoolUsage", ctypes.c_size_t),
            ("QuotaPagedPoolUsage", ctypes.c_size_t),
            ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t),
            ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
            ("PagefileUsage", ctypes.c_size_t),
            ("PeakPagefileUsage", ctypes.c_size_t),
        ]
    _memory_counters = PROCESS_MEMORY_COUNTERS
    _kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    _psapi = ctypes.WinDLL("psapi", use_last_error=True)
    _kernel32.OpenProcess.argtypes = [ctypes.c_uint32, ctypes.c_int, ctypes.c_uint32]
    _kernel32.OpenProcess.restype = ctypes.c_void_p
    _kernel32.CloseHandle.argtypes = [ctypes.c_void_p]
    _kernel32.CloseHandle.restype = ctypes.c_int
    _psapi.GetProcessMemoryInfo.argtypes = [
        ctypes.c_void_p, ctypes.c_void_p, ctypes.c_uint32]
    _psapi.GetProcessMemoryInfo.restype = ctypes.c_int


def _windows_peak_rss(pid: int) -> int:
    try:
        _init_windows_memory()
        # PROCESS_QUERY_INFORMATION | PROCESS_VM_READ
        handle = _kernel32.OpenProcess(0x0400 | 0x0010, False, int(pid))
        if not handle:
            handle = _kernel32.OpenProcess(0x1000, False, int(pid))
        if not handle:
            return 0
        try:
            counters = _memory_counters()
            counters.cb = ctypes.sizeof(counters)
            if not _psapi.GetProcessMemoryInfo(
                    handle, ctypes.byref(counters), counters.cb):
                return 0
            return int(counters.PeakWorkingSetSize)
        finally:
            _kernel32.CloseHandle(handle)
    except Exception:
        return 0


def _unix_rss(pid: int) -> int:
    if sys.platform.startswith("linux"):
        try:
            with open(f"/proc/{pid}/status", "r", encoding="utf-8", errors="ignore") as f:
                for line in f:
                    if line.startswith("VmRSS:"):
                        return int(line.split()[1]) * 1024
        except (OSError, ValueError, IndexError):
            return 0
    if sys.platform == "darwin":
        try:
            result = subprocess.run(
                ["ps", "-o", "rss=", "-p", str(pid)],
                text=True, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                timeout=5,
            )
            value = int(result.stdout.strip().split()[0])
            return value * 1024
        except (OSError, ValueError, IndexError, subprocess.TimeoutExpired):
            return 0
    return 0


def peek_rss(pid: int) -> int:
    return _windows_peak_rss(pid) if IS_WINDOWS else _unix_rss(pid)


def run_measured(command: list[str], *, env: dict[str, str] | None = None,
                 timeout: float = 300.0, sample_memory: bool = False) -> dict:
    child_env = os.environ.copy()
    if env:
        child_env.update(env)
    started = time.monotonic()
    proc = subprocess.Popen(
        [str(part) for part in command], cwd=ROOT, env=child_env,
        text=True, encoding="utf-8", errors="replace",
        stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    )
    peak = 0
    timed_out = False
    out = ""
    err = ""
    if sample_memory:
        while proc.poll() is None:
            now = time.monotonic()
            if now - started > timeout:
                proc.kill()
                timed_out = True
                break
            peak = max(peak, peek_rss(proc.pid))
            time.sleep(0.02)
        out, err = proc.communicate()
    else:
        try:
            out, err = proc.communicate(timeout=timeout)
        except subprocess.TimeoutExpired:
            proc.kill()
            out, err = proc.communicate()
            timed_out = True
    elapsed = time.monotonic() - started
    return {
        "returncode": proc.returncode,
        "timed_out": timed_out,
        "wall_ms": elapsed * 1000.0,
        "peak_rss_mb": peak / 1048576.0 if peak else None,
        "stdout": out,
        "stderr": err,
    }


def require_run(result: dict, name: str) -> None:
    if result["timed_out"] or result["returncode"] != 0:
        raise RuntimeError(
            f"{name} returncode={result['returncode']} timed_out={result['timed_out']}\n"
            f"stdout:\n{result['stdout'][-4000:]}\nstderr:\n{result['stderr'][-4000:]}"
        )


def parse_bench_line(text: str) -> dict[str, str]:
    fields: dict[str, str] = {}
    for line in text.splitlines():
        if not line.startswith("bench "):
            continue
        for item in line.split()[1:]:
            if "=" in item:
                key, value = item.split("=", 1)
                fields[key] = value
    if not fields:
        raise RuntimeError(f"benchmark produced no metrics:\n{text[-4000:]}")
    return fields


def compile_source(compiler: Path, source: Path, binary: Path) -> None:
    result = run_command(
        [compiler, "--type=cli", "--no-debug-info", source, "-o", binary],
        timeout=180,
    )
    require_ok(result, f"compile {source.name}")


def git_sha() -> str | None:
    env = os.environ.get("GITHUB_SHA")
    if env:
        return env
    try:
        result = run_command(["git", "rev-parse", "HEAD"], timeout=15)
        return result.stdout.strip() if result.returncode == 0 else None
    except Exception:
        return None


def collect(args: argparse.Namespace) -> dict:
    compiler = args.compiler.resolve()
    if not compiler.is_file():
        raise SystemExit(f"compiler not found: {compiler}")
    build = args.build.resolve() if args.build else compiler.parent
    results: dict[str, object] = {}
    errors: list[dict[str, str]] = []

    def stage(name: str, function) -> None:
        print(f"::group::{name}", flush=True)
        try:
            value = function()
            results[name] = value
            print(f"{name}: ok", flush=True)
        except Exception as error:
            errors.append({"stage": name, "error": str(error)})
            print(f"{name}: FAILED: {error}", file=sys.stderr, flush=True)
        finally:
            print("::endgroup::", flush=True)

    if args.workdir is not None:
        args.workdir.mkdir(parents=True, exist_ok=True)
        scratch = Path(tempfile.mkdtemp(prefix="cminus-production-bench-", dir=args.workdir))
    else:
        scratch = Path(tempfile.mkdtemp(prefix="cminus-production-bench-"))
    try:
        def gc_stage():
            if args.skip_gc:
                return {"skipped": True}
            output = scratch / "gc.json"
            result = run_command([
                sys.executable, BENCH / "run_gc_bench.py",
                "--compiler", compiler, "--runs", args.runs, "--json", output,
            ], timeout=600)
            require_ok(result, "run_gc_bench.py")
            return json.loads(output.read_text(encoding="utf-8"))

        def scheduler_stage():
            binary = build / exe("runtime_bench")
            if not binary.is_file():
                raise RuntimeError(f"missing benchmark binary: {binary}")
            result = run_command(
                [binary, "--json"],
                env={"CMINUS_WATCHDOG_MS": "180000"}, timeout=300,
            )
            require_ok(result, "runtime_bench --json")
            return json.loads(result.stdout)

        def idle_stage():
            binary = build / exe("runtime_idle_bench")
            if not binary.is_file():
                raise RuntimeError(f"missing benchmark binary: {binary}")
            samples = []
            for _ in range(args.focus_samples):
                result = run_command(
                    [binary], env={"CMINUS_WATCHDOG_MS": "60000"}, timeout=120,
                )
                require_ok(result, "runtime_idle_bench")
                samples.append({
                    key: float(value)
                    for key, value in parse_bench_line(result.stdout).items()
                })
            metrics = {
                key: statistics.median(sample[key] for sample in samples)
                for key in samples[0]
            }
            metrics["samples"] = samples
            return metrics

        def throughput_stage():
            source = scratch / "task_throughput.c--"
            binary = scratch / exe("task_throughput")
            source.write_text(
                "int identity(int n) { return n; }\n"
                f"int main() {{ for (int i = 0; i < {args.task_count}; i++) {{ "
                "int r = await identity(i); if (r != i) { return 1; } } return 0; }\n",
                encoding="utf-8",
            )
            compile_source(compiler, source, binary)
            result = run_measured(
                [binary], timeout=300, sample_memory=True,
                env={"CMINUS_WORKERS": "4", "CMINUS_GC_GROWTH": "100",
                     "CMINUS_WATCHDOG_MS": "180000"},
            )
            require_run(result, "task throughput")
            result["tasks"] = args.task_count
            result["workers"] = 4
            result["tasks_per_sec"] = (
                args.task_count / (result["wall_ms"] / 1000.0)
                if result["wall_ms"] > 0 else 0.0
            )
            result.pop("stdout", None)
            return result

        def async_stage():
            source = BENCH / "async_preempt.c--"
            binary = scratch / exe("async_preempt")
            compile_source(compiler, source, binary)
            samples = []
            for _ in range(args.focus_samples):
                result = run_measured(
                    [binary], timeout=180, sample_memory=False,
                    env={"CMINUS_WORKERS": "1", "CMINUS_GC_GROWTH": "100",
                         "CMINUS_WATCHDOG_MS": "120000"},
                )
                require_run(result, "async preemption")
                samples.append({
                    "wall_ms": result["wall_ms"],
                    "peak_rss_mb": result["peak_rss_mb"],
                })
            wall_ms = statistics.median(sample["wall_ms"] for sample in samples)
            rss = [sample["peak_rss_mb"] for sample in samples
                   if sample["peak_rss_mb"] is not None]
            return {
                "returncode": 0,
                "timed_out": False,
                "wall_ms": wall_ms,
                "peak_rss_mb": statistics.median(rss) if rss else None,
                "stderr": "",
                "iterations": 50,
                "workers": 1,
                "ms_per_preemption": wall_ms / 50.0,
                "samples": samples,
            }

        def fanout_stage():
            if args.skip_fanout:
                return {"skipped": True}
            output = scratch / "fanout.json"
            result = run_command([
                sys.executable, BENCH / "run_fanout_bench.py",
                "--compiler", compiler, "--depth", "8",
                "--workers", str(args.fanout_workers),
                "--runs", str(args.focus_samples),
                "--timeout", "120", "--sample-interval", "0.05",
                "--json", output,
            ], timeout=300)
            require_ok(result, "run_fanout_bench.py")
            fanout = json.loads(output.read_text(encoding="utf-8"))
            fanout["configured_workers"] = args.fanout_workers
            return fanout

        stage("gc", gc_stage)
        stage("scheduler", scheduler_stage)
        stage("idle", idle_stage)
        stage("task_throughput", throughput_stage)
        stage("async_preempt", async_stage)
        stage("fanout", fanout_stage)
    finally:
        # The caller keeps the scratch directory when a stage failed so CI can
        # upload the generated binaries/logs; it is removed on success.
        pass
    report = {
        "schema_version": 1,
        "created_utc": _datetime.datetime.now(_datetime.timezone.utc).isoformat(),
        "git_sha": git_sha(),
        "platform": {
            "system": platform.system(),
            "release": platform.release(),
            "machine": platform.machine(),
            "cpu_count": os.cpu_count(),
            "python": platform.python_version(),
            "runner": {
                key: os.environ.get(key)
                for key in ("GITHUB_RUN_ID", "RUNNER_OS", "RUNNER_ARCH",
                            "ImageOS", "ImageVersion")
                if os.environ.get(key)
            },
        },
        "compiler": str(compiler),
        "build": str(build),
        "config": {
            "gc_runs": args.runs,
            "task_count": args.task_count,
            "task_workers": 4,
            "async_preempt_iterations": 50,
            "fanout_depth": 8,
            "fanout_workers": args.fanout_workers,
            "focus_samples": args.focus_samples,
        },
        "results": results,
        "errors": errors,
    }
    return report, scratch


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", type=Path,
                        default=ROOT / "build-test" / exe("c--"))
    parser.add_argument("--build", type=Path,
                        help="build directory containing runtime_bench/runtime_idle_bench")
    parser.add_argument("--runs", type=int, default=3)
    parser.add_argument("--focus-samples", type=int, default=3,
                        help="idle/async/fanout samples per configuration")
    parser.add_argument("--fanout-workers", type=int, default=4,
                        help="fixed fanout workers for cross-platform comparison")
    parser.add_argument("--task-count", type=int, default=200000)
    parser.add_argument("--json", type=Path,
                        default=ROOT / "perf-results" / "production-bench.json")
    parser.add_argument("--workdir", type=Path,
                        help="parent directory for kept scratch artifacts on failure")
    parser.add_argument("--skip-gc", action="store_true")
    parser.add_argument("--skip-fanout", action="store_true")
    args = parser.parse_args()
    if args.runs < 1 or args.task_count < 1 or args.focus_samples < 1 or args.fanout_workers < 1:
        parser.error("runs, task-count, focus-samples and fanout-workers must be positive")

    report, scratch = collect(args)
    args.json.parent.mkdir(parents=True, exist_ok=True)
    args.json.write_text(
        json.dumps(report, indent=2, ensure_ascii=False) + "\n",
        encoding="utf-8",
    )
    print(f"production benchmark report: {args.json}", flush=True)
    for key, value in report["results"].items():
        if key == "gc":
            continue
        print(f"  {key}: {json.dumps(value, ensure_ascii=False)[:300]}", flush=True)
    if report["errors"]:
        print(f"benchmark scratch kept at {scratch}", file=sys.stderr, flush=True)
        print(f"{len(report['errors'])} benchmark stages failed", file=sys.stderr, flush=True)
        return 1
    shutil.rmtree(scratch, ignore_errors=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())

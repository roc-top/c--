#!/usr/bin/env python3
"""Compare two run_production_bench.py JSON artifacts."""
from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

if hasattr(sys.stdout, "reconfigure"):
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
if hasattr(sys.stderr, "reconfigure"):
    sys.stderr.reconfigure(encoding="utf-8", errors="replace")


def to_float(value):
    try:
        return float(value)
    except (TypeError, ValueError):
        return None


def median(values: list[float]) -> float:
    ordered = sorted(values)
    return ordered[len(ordered) // 2]


def extract_metrics(report: dict) -> dict[str, float]:
    result = report.get("results", {})
    metrics: dict[str, float] = {}
    gc = result.get("gc")
    if isinstance(gc, dict):
        for config, records in gc.items():
            if not isinstance(records, list) or not records:
                continue
            for key in records[0]:
                if key == "name":
                    continue
                values = [to_float(record.get(key)) for record in records]
                values = [value for value in values if value is not None]
                if values:
                    metrics[f"gc.{config}.{key}"] = median(values)
    scheduler = result.get("scheduler", {}).get("samples", [])
    for sample in scheduler:
        name = sample.get("name")
        if not isinstance(name, str):
            continue
        for field in ("ns", "ops_per_sec", "objects"):
            value = to_float(sample.get(field))
            if value is not None:
                metrics[f"scheduler.{name}.{field}"] = value
    idle = result.get("idle", {})
    if isinstance(idle, dict):
        for key, value in idle.items():
            number = to_float(value)
            if number is not None:
                metrics[f"idle.{key}"] = number
    for section in ("task_throughput", "async_preempt"):
        data = result.get(section, {})
        if not isinstance(data, dict):
            continue
        for key in ("wall_ms", "peak_rss_mb", "tasks_per_sec",
                    "ms_per_preemption", "tasks", "iterations"):
            number = to_float(data.get(key))
            if number is not None:
                metrics[f"{section}.{key}"] = number
    fanout = result.get("fanout", {})
    records = fanout.get("records", []) if isinstance(fanout, dict) else []
    if records:
        seconds = [to_float(record.get("seconds")) for record in records]
        seconds = [value for value in seconds if value is not None]
        if seconds:
            metrics["fanout.median_seconds"] = median(seconds)
            metrics["fanout.max_seconds"] = max(seconds)
        if fanout.get("memory_measured"):
            metrics["fanout.max_maps"] = float(max(
                int(record.get("max_maps", 0)) for record in records))
            metrics["fanout.max_rss_mb"] = max(
                int(record.get("max_rss_kb", 0)) for record in records) / 1024.0
    return metrics


def is_gated(key: str) -> bool:
    if key.startswith("gc.") and key.rsplit(".", 1)[-1] in (
            "start_max_ns", "finish_max_ns", "gc_ns", "live_bytes",
            "target_bytes", "wall_ns"):
        return True
    return key in {
        "idle.idle_no_heap_ns",
        "idle.idle_with_heap_ns",
        "task_throughput.wall_ms",
        "task_throughput.peak_rss_mb",
        "task_throughput.tasks_per_sec",
        "async_preempt.wall_ms",
        "async_preempt.ms_per_preemption",
        "fanout.median_seconds",
        "fanout.max_maps",
        "fanout.max_rss_mb",
    }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--baseline", type=Path, required=True)
    parser.add_argument("--current", type=Path, required=True)
    parser.add_argument("--max-regression-percent", type=float, default=None,
                        help="gate selected latency/memory/throughput metrics")
    args = parser.parse_args()
    baseline = json.loads(args.baseline.read_text(encoding="utf-8"))
    current = json.loads(args.current.read_text(encoding="utf-8"))
    old = extract_metrics(baseline)
    new = extract_metrics(current)
    if baseline.get("config") != current.get("config"):
        print("warning: benchmark configuration differs between artifacts; "
              "only same-config ratios are meaningful", file=sys.stderr)
    keys = sorted(set(old) & set(new))
    print(f"baseline: {baseline.get('git_sha')} {baseline.get('platform')}")
    print(f"current:  {current.get('git_sha')} {current.get('platform')}")
    regressions = []
    print(f"{'metric':64} {'baseline':>14} {'current':>14} {'delta':>10}")
    for key in keys:
        if not args.max_regression_percent and not is_gated(key):
            continue
        before, after = old[key], new[key]
        if before == 0:
            delta = 0.0 if after == 0 else float("inf")
        else:
            delta = (after - before) / abs(before) * 100.0
        print(f"{key:64} {before:14.3f} {after:14.3f} {delta:9.2f}%")
        if args.max_regression_percent is None or not is_gated(key):
            continue
        if key == "task_throughput.tasks_per_sec":
            if before > 0 and after < before * (1.0 - args.max_regression_percent / 100.0):
                regressions.append((key, delta))
        elif after > before * (1.0 + args.max_regression_percent / 100.0):
            regressions.append((key, delta))
    if args.max_regression_percent is not None and regressions:
        print("regressions over threshold:", file=sys.stderr)
        for key, delta in regressions:
            print(f"  {key}: {delta:+.2f}%", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())

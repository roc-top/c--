#!/usr/bin/env python3
"""Time direct source-to-object builds. No linking or program execution.

CPU time is reported as the primary metric when the platform exposes child
rusage; wall time remains available for comparison and is the fallback on
platforms without resource accounting.
"""
import argparse
import json
from pathlib import Path
from statistics import median
import subprocess
import tempfile
from time import perf_counter_ns

try:
    import resource
except ImportError:  # pragma: no cover - Windows
    resource = None


def child_cpu_seconds():
    if resource is None:
        return None
    usage = resource.getrusage(resource.RUSAGE_CHILDREN)
    return usage.ru_utime + usage.ru_stime


def run_once(command):
    cpu_before = child_cpu_seconds()
    start = perf_counter_ns()
    subprocess.run(command, check=True, timeout=120)
    wall_ms = (perf_counter_ns() - start) / 1e6
    cpu_after = child_cpu_seconds()
    cpu_ms = None
    if cpu_before is not None and cpu_after is not None:
        cpu_ms = (cpu_after - cpu_before) * 1000.0
    return wall_ms, cpu_ms


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('compiler', type=Path)
    parser.add_argument('--baseline', type=Path)
    parser.add_argument('--runs', type=int, default=15)
    parser.add_argument('--json', type=Path)
    args = parser.parse_args()
    if args.runs < 1:
        parser.error('--runs must be positive')
    compilers = [args.compiler.resolve()]
    if args.baseline:
        compilers.insert(0, args.baseline.resolve())
    sources = Path(__file__).resolve().parent / 'e2e'
    results = {}
    with tempfile.TemporaryDirectory() as scratch:
        for case in ('boundary', 'syntax_cover', 'recursion', 'opt_codegen'):
            wall_samples = [[] for _ in compilers]
            cpu_samples = [[] for _ in compilers]
            for iteration in range(args.runs + 1):
                order = range(len(compilers))
                for i in reversed(order) if iteration % 2 else order:
                    command = [compilers[i], '--type=obj', sources / (case + '.c--'),
                               '-o', Path(scratch) / f'case{i}.o']
                    wall_ms, cpu_ms = run_once(command)
                    if iteration:
                        wall_samples[i].append(wall_ms)
                        if cpu_ms is not None:
                            cpu_samples[i].append(cpu_ms)
            rows = []
            for i, compiler in enumerate(compilers):
                row = {
                    'compiler': str(compiler),
                    'wall_ms': median(wall_samples[i]),
                    'cpu_ms': median(cpu_samples[i]) if cpu_samples[i] else None,
                }
                rows.append(row)
            results[case] = rows
            if cpu_samples[-1]:
                detail = f'cpu {rows[-1]["cpu_ms"]:.2f} ms (wall {rows[-1]["wall_ms"]:.2f} ms)'
                if args.baseline:
                    change = 100 * (rows[1]['cpu_ms'] / rows[0]['cpu_ms'] - 1)
                    detail = f'{rows[0]["cpu_ms"]:.2f} -> {detail} ({change:+.1f}%)'
            else:
                detail = f'wall {rows[-1]["wall_ms"]:.2f} ms'
                if args.baseline:
                    change = 100 * (rows[1]['wall_ms'] / rows[0]['wall_ms'] - 1)
                    detail = f'{rows[0]["wall_ms"]:.2f} -> {detail} ({change:+.1f}%)'
            print(f'{case:16} {detail}', flush=True)
    if args.json:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(
            json.dumps({'runs': args.runs, 'results': results}, indent=2) + '\n',
            encoding='utf-8')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())

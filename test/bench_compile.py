#!/usr/bin/env python3
"""Time direct source-to-object builds. No linking or program execution."""
import argparse
from pathlib import Path
from statistics import median
import subprocess
import tempfile
from time import perf_counter_ns


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('compiler', type=Path)
    parser.add_argument('--baseline', type=Path)
    parser.add_argument('--runs', type=int, default=7)
    args = parser.parse_args()
    if args.runs < 1:
        parser.error('--runs must be positive')
    compilers = [args.compiler.resolve()]
    if args.baseline:
        compilers.insert(0, args.baseline.resolve())
    sources = Path(__file__).resolve().parent / 'e2e'
    with tempfile.TemporaryDirectory() as scratch:
        for case in ('boundary', 'syntax_cover', 'recursion', 'opt_codegen'):
            samples = [[] for _ in compilers]
            for iteration in range(args.runs + 1):
                order = range(len(compilers))
                for i in reversed(order) if iteration % 2 else order:
                    command = [compilers[i], '--type=obj', sources / (case + '.c--'),
                               '-o', Path(scratch) / f'case{i}.o']
                    start = perf_counter_ns()
                    subprocess.run(command, check=True, timeout=120)
                    elapsed = (perf_counter_ns() - start) / 1e6
                    if iteration:
                        samples[i].append(elapsed)
            times = [median(group) for group in samples]
            detail = f'{times[-1]:.2f} ms'
            if args.baseline:
                change = 100 * (times[1] / times[0] - 1)
                detail = f'{times[0]:.2f} ms -> {detail} ({change:+.1f}%)'
            print(f'{case:16} {detail}', flush=True)


if __name__ == '__main__':
    main()

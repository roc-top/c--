#!/usr/bin/env python3
"""Regression for the runtime watchdog: a stuck program dumps state and exits."""
from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SOURCES = Path(__file__).with_name("quick.c--"), Path(__file__).with_name("hang.c--")


def compile_program(compiler: Path, source: Path, output: Path) -> None:
    result = subprocess.run(
        [str(compiler), "--type=cli", str(source), "-o", str(output)],
        cwd=ROOT, text=True, encoding="utf-8", errors="replace",
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=120,
    )
    if result.returncode != 0:
        raise RuntimeError(
            f"compilation failed for {source.name} exit={result.returncode}\n"
            f"{result.stdout}\n{result.stderr}"
        )


def run_program(binary: Path, env_updates: dict[str, str], timeout: float) -> tuple[int, str, str]:
    env = os.environ.copy()
    for key in ("CMINUS_WATCHDOG_MS", "CMINUS_WATCHDOG_MODE",
                "CMINUS_WATCHDOG_EXIT_CODE", "CMINUS_WATCHDOG_FILE"):
        env.pop(key, None)
    env.update(env_updates)
    proc = subprocess.run(
        [str(binary)], cwd=ROOT, env=env, text=True, encoding="utf-8",
        errors="replace", stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        timeout=timeout,
    )
    return proc.returncode, proc.stdout, proc.stderr


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", type=Path, required=True)
    parser.add_argument("--workdir", type=Path)
    args = parser.parse_args()
    compiler = args.compiler.resolve()
    if not compiler.is_file():
        parser.error(f"compiler not found: {compiler}")

    if args.workdir is not None:
        args.workdir.mkdir(parents=True, exist_ok=True)
        scratch = Path(tempfile.mkdtemp(prefix="watchdog-", dir=args.workdir))
    else:
        scratch = Path(tempfile.mkdtemp(prefix="cminus-watchdog-"))
    try:
        quick = scratch / ("quick" + (".exe" if os.name == "nt" else ""))
        hang = scratch / ("hang" + (".exe" if os.name == "nt" else ""))
        compile_program(compiler, SOURCES[0], quick)
        compile_program(compiler, SOURCES[1], hang)

        rc, out, err = run_program(quick, {"CMINUS_WATCHDOG_MS": "5000"}, 20)
        if rc != 0 or "quick-ok" not in out or "WATCHDOG" in err:
            raise RuntimeError(
                f"quick program failed rc={rc}\nstdout:\n{out}\nstderr:\n{err}"
            )

        report = scratch / "watchdog.log"
        rc, out, err = run_program(hang, {
            "CMINUS_WATCHDOG_MS": "300",
            "CMINUS_WATCHDOG_MODE": "exit",
            "CMINUS_WATCHDOG_EXIT_CODE": "124",
            "CMINUS_WATCHDOG_FILE": str(report),
        }, 20)
        if rc != 124:
            raise RuntimeError(
                f"hang program exit={rc}, expected watchdog exit 124\n"
                f"stdout:\n{out}\nstderr:\n{err}"
            )
        for marker in ("CMINUS WATCHDOG TIMEOUT", "world_state=", "sleepers="):
            if marker not in err:
                raise RuntimeError(
                    f"watchdog stderr missing {marker!r}\n{err}"
                )
        if not report.is_file() or "CMINUS WATCHDOG TIMEOUT" not in report.read_text(
                encoding="utf-8", errors="replace"):
            raise RuntimeError(f"watchdog report missing or incomplete: {report}")
        print("watchdog diagnostics passed", flush=True)
    finally:
        success = sys.exc_info()[0] is None
        if success:
            shutil.rmtree(scratch, ignore_errors=True)
        else:
            print(f"watchdog test artifacts kept at {scratch}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())

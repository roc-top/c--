#!/usr/bin/env python3
"""Build a fault-injection runtime and assert every testFault() site is recoverable.

The regular compiler links the production runtime (no fault hooks).  This test
copies the compiler into a private directory next to the CMINUS_RUNTIME_TESTING
runtime archive, so the copied compiler picks up those test-only hooks.
"""
from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
PROGRAM = Path(__file__).with_name("program.c--")


def run_case(binary: Path, site: str | None, nth: int | None = None) -> tuple[int, str, str]:
    env = os.environ.copy()
    env["CMINUS_WORKERS"] = "1"
    env.pop("CMINUS_TEST_FAULT", None)
    env.pop("CMINUS_TEST_FAULT_NTH", None)
    if site is not None:
        env["CMINUS_TEST_FAULT"] = site
    if nth is not None:
        env["CMINUS_TEST_FAULT_NTH"] = str(nth)
    proc = subprocess.run(
        [str(binary)], env=env, cwd=ROOT, text=True, encoding="utf-8",
        errors="replace", stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        timeout=45,
    )
    return proc.returncode, proc.stdout, proc.stderr


def check_case(name: str, rc: int, out: str, err: str, *,
               expected_rc: int, contains: tuple[str, ...] = (),
               stderr_contains: tuple[str, ...] = ()) -> None:
    failures = []
    if rc != expected_rc:
        failures.append(f"exit {rc}, expected {expected_rc}")
    for item in contains:
        if item not in out:
            failures.append(f"stdout missing {item!r}")
    for item in stderr_contains:
        if item not in err:
            failures.append(f"stderr missing {item!r}")
    if failures:
        raise RuntimeError(
            f"{name}: " + "; ".join(failures) +
            f"\nstdout:\n{out}\nstderr:\n{err}"
        )


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", type=Path, required=True)
    parser.add_argument("--fault-library", type=Path, required=True)
    parser.add_argument("--workdir", type=Path)
    args = parser.parse_args()
    compiler = args.compiler.resolve()
    fault_library = args.fault_library.resolve()
    if not compiler.is_file():
        parser.error(f"compiler not found: {compiler}")
    if not fault_library.is_file():
        parser.error(f"fault runtime library not found: {fault_library}")

    if args.workdir is not None:
        args.workdir.mkdir(parents=True, exist_ok=True)
        scratch = Path(tempfile.mkdtemp(prefix="fault-", dir=args.workdir))
    else:
        scratch = Path(tempfile.mkdtemp(prefix="cminus-fault-"))

    try:
        local_compiler = scratch / compiler.name
        shutil.copy2(compiler, local_compiler)
        # The driver always looks for libcminus_rt.a beside the compiler binary.
        shutil.copy2(fault_library, scratch / "libcminus_rt.a")
        binary = scratch / ("fault-program" + (".exe" if os.name == "nt" else ""))
        build = subprocess.run(
            [str(local_compiler), "--type=cli", str(PROGRAM), "-o", str(binary)],
            cwd=ROOT, text=True, encoding="utf-8", errors="replace",
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=120,
        )
        if build.returncode != 0:
            raise RuntimeError(
                f"fault program compilation failed exit={build.returncode}\n"
                f"{build.stdout}\n{build.stderr}"
            )

        cases = [
            ("baseline", None, None, 0, ("spawn1-ok 7", "spawn2-ok 7",
                                         "sleep-ok", "exists-ok false", "done"), ()),
            ("spawn", "spawn", None, 0,
             ("spawn1-caught coroutine submission failed", "spawn2-ok 7",
              "sleep-ok", "done"), ()),
            ("spawn_alloc", "spawn_alloc", None, 0,
             ("spawn1-caught coroutine creation failed", "spawn2-ok 7",
              "done"), ()),
            ("spawn_nth2", "spawn", 2, 0,
             ("spawn1-ok 7", "spawn2-caught coroutine submission failed",
              "done"), ()),
            ("entry", "entry", None, 0,
             ("spawn1-caught native coroutine operation failed",
              "spawn2-ok 7", "done"), ()),
            ("await", "await", None, 0,
             ("spawn1-caught scheduler wait failed", "spawn2-ok 7", "done"), ()),
            ("wait", "wait", None, 0,
             ("spawn1-ok 7", "spawn2-ok 7",
              "sleep-caught scheduler wait failed", "done"), ()),
            ("native", "native", None, 0,
             ("exists-caught native operation failed", "done"), ()),
            ("native_alloc", "native_alloc", None, 0,
             ("exists-caught", "bad_alloc", "done"), ()),
            ("main", "main", None, 1, ("done",),
             ("uncaught RuntimeError: main coroutine operation failed",)),
        ]
        for name, site, nth, expected_rc, contains, stderr_contains in cases:
            rc, out, err = run_case(binary, site, nth)
            check_case(name, rc, out, err, expected_rc=expected_rc,
                       contains=contains, stderr_contains=stderr_contains)
            print(f"fault case {name} passed", flush=True)
        print("fault injection passed", len(cases), "cases", flush=True)
    finally:
        # Keep the directory on failure for artifact collection; remove it on
        # success so repeated CI test directories stay small.
        success = sys.exc_info()[0] is None
        if success:
            shutil.rmtree(scratch, ignore_errors=True)
        else:
            print(f"fault test artifacts kept at {scratch}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())

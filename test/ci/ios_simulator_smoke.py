#!/usr/bin/env python3
"""Build a C-- iOS simulator app, install it, and verify its console output."""

from __future__ import annotations

import argparse
import json
import pathlib
import platform
import plistlib
import shutil
import subprocess
import sys
import tempfile
import time
import zipfile


def fail(message: str) -> "NoReturn":
    print(f"ios-simulator-smoke: {message}", file=sys.stderr)
    raise SystemExit(1)


def run(command: list[str], what: str, *, timeout: int = 120,
        check: bool = True) -> subprocess.CompletedProcess[str]:
    try:
        result = subprocess.run(command, text=True, capture_output=True, timeout=timeout)
    except subprocess.TimeoutExpired:
        fail(f"{what} timed out after {timeout}s")
    except OSError as error:
        fail(f"{what}: {error}")
    if check and result.returncode != 0:
        detail = (result.stdout or "") + (result.stderr or "")
        print(detail, file=sys.stderr, end="" if detail.endswith("\n") else "\n")
        fail(f"{what} failed with exit code {result.returncode}")
    return result


def find_simctl() -> pathlib.Path:
    xcrun = shutil.which("xcrun")
    if not xcrun:
        fail("xcrun not found; install Xcode")
    return pathlib.Path(xcrun)


def select_device(simctl: pathlib.Path, requested: str | None) -> tuple[str, bool]:
    result = run([str(simctl), "simctl", "list", "devices", "available", "-j"],
                 "list simulators")
    try:
        data = json.loads(result.stdout)
    except json.JSONDecodeError as error:
        fail(f"invalid simctl device list: {error}")
    devices = []
    for runtime, entries in data.get("devices", {}).items():
        for device in entries:
            if not device.get("isAvailable"):
                continue
            if requested and device.get("udid") != requested and device.get("name") != requested:
                continue
            if not requested and not device.get("name", "").startswith("iPhone"):
                continue
            devices.append((runtime, device))
    if not devices:
        fail("no available iPhone simulator" + (f" matching {requested}" if requested else ""))
    # Prefer an already booted simulator; otherwise the newest runtime.
    devices.sort(key=lambda item: (item[1].get("state") == "Booted",
                                  item[0], item[1].get("name", "")), reverse=True)
    runtime, device = devices[0]
    print(f"using simulator: {device['name']} ({device['udid']}, {runtime}, {device.get('state')})")
    return device["udid"], device.get("state") != "Booted"


def build_app(compiler: str, source: pathlib.Path, temp: pathlib.Path) -> tuple[pathlib.Path, str]:
    arch = platform.machine().lower()
    if arch not in ("arm64", "x86_64"):
        fail(f"unsupported host architecture: {arch}")
    ipa = temp / "ios-sim-smoke.ipa"
    result = run([
        compiler, "--type=app", "--platform=ios-simulator", f"--arch={arch}",
        "--no-debug-info", str(source), "-o", str(ipa),
    ], "build iOS simulator IPA", timeout=180)
    if result.stdout:
        print(result.stdout, end="")
    if result.stderr:
        print(result.stderr, end="", file=sys.stderr)
    unpacked = temp / "unpacked"
    unpacked.mkdir()
    with zipfile.ZipFile(ipa) as archive:
        archive.extractall(unpacked)
    apps = sorted((unpacked / "Payload").glob("*.app"))
    if len(apps) != 1:
        fail("simulator IPA does not contain exactly one Payload/*.app")
    app = apps[0]
    info = plistlib.loads((app / "Info.plist").read_bytes())
    bundle = info.get("CFBundleIdentifier")
    if not isinstance(bundle, str) or not bundle:
        fail("simulator Info.plist has no CFBundleIdentifier")
    return app, bundle


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", default="c--")
    parser.add_argument("--source", default="test/ci/mobile_smoke.c--", type=pathlib.Path)
    parser.add_argument("--expect", default="mobile smoke")
    parser.add_argument("--device", help="simulator udid or name")
    args = parser.parse_args()

    source = args.source
    if not source.is_file():
        fail(f"C-- source not found: {source}")
    compiler = args.compiler
    if not pathlib.Path(compiler).is_file():
        found = shutil.which(compiler)
        if not found:
            fail(f"compiler not found: {compiler}")
        compiler = found
    simctl = find_simctl()
    udid, booted = select_device(simctl, args.device)
    try:
        if booted:
            run([str(simctl), "simctl", "boot", udid], "boot simulator", timeout=120)
        run([str(simctl), "simctl", "bootstatus", udid, "-b"],
            "wait for simulator boot", timeout=300)
        with tempfile.TemporaryDirectory(prefix="cminus-ios-sim-") as temporary:
            app, bundle = build_app(compiler, source, pathlib.Path(temporary))
            run([str(simctl), "simctl", "install", udid, str(app)],
                "install simulator app", timeout=120)
            last = None
            for attempt in range(3):
                console = "--console-pty" if attempt == 2 else "--console"
                last = run([
                    str(simctl), "simctl", "launch", console,
                    "--terminate-running-process", udid, bundle,
                ], "launch simulator app", timeout=120, check=False)
                captured = (last.stdout or "") + (last.stderr or "")
                if last.returncode == 0 and args.expect in captured:
                    break
                if attempt < 2:
                    time.sleep(1)
            else:
                detail = (last.stdout or "") + (last.stderr or "")
                if detail:
                    print(detail, file=sys.stderr, end="" if detail.endswith("\n") else "\n")
                if last.returncode != 0:
                    fail(f"launch simulator app failed with exit code {last.returncode}")
                fail(f"simulator output did not contain {args.expect!r}")
    finally:
        if booted:
            subprocess.run([str(simctl), "simctl", "shutdown", udid],
                           text=True, capture_output=True)
    print("PASS: iOS simulator app launched and produced expected output")


if __name__ == "__main__":
    main()

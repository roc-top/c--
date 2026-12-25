#!/usr/bin/env python3
"""Build an Android APK and verify its console output on a running emulator.

The emulator/AVD is a local prerequisite (see document/guides/android-apk.md).
This script is intentionally not part of the GitHub workflow: it can run
alongside CI while iterating on mobile packaging.
"""

from __future__ import annotations

import argparse
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
import time


def fail(message: str) -> "NoReturn":
    print(f"android-emulator-smoke: {message}", file=sys.stderr)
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


def find_sdk(explicit: str | None) -> pathlib.Path:
    candidates: list[pathlib.Path] = []
    if explicit:
        candidates.append(pathlib.Path(explicit))
    for variable in ("ANDROID_HOME", "ANDROID_SDK_ROOT"):
        value = os.environ.get(variable)
        if value:
            candidates.append(pathlib.Path(value))
    candidates.extend([
        pathlib.Path.home() / "Library" / "Android" / "sdk",
        pathlib.Path.home() / "Android" / "Sdk",
        pathlib.Path("/usr/local/lib/android/sdk"),
        pathlib.Path("/opt/android-sdk"),
    ])
    for candidate in candidates:
        if (candidate / "platform-tools" / "adb").is_file():
            return candidate
    fail("Android SDK with platform-tools not found; set ANDROID_HOME or pass --android-home")


def adb_args(sdk: pathlib.Path, serial: str | None) -> list[str]:
    adb = sdk / "platform-tools" / "adb"
    return [str(adb), *(["-s", serial] if serial else [])]


def select_or_start_emulator(sdk: pathlib.Path, avd: str,
                             serial: str | None) -> tuple[str, subprocess.Popen | None]:
    adb = adb_args(sdk, serial)
    devices = run(adb + ["devices"], "adb devices").stdout
    for line in devices.splitlines():
        parts = line.split()
        if len(parts) >= 2 and parts[1] == "device" and parts[0].startswith("emulator-"):
            return parts[0], None
    if serial:
        fail(f"emulator {serial} is not running")
    emulator = sdk / "emulator" / "emulator"
    if not emulator.is_file():
        fail("Android emulator binary not found")
    print(f"starting AVD {avd} (headless)")
    process = subprocess.Popen([
        str(emulator), "-avd", avd, "-no-window", "-no-audio", "-no-boot-anim",
        "-gpu", "swiftshader_indirect", "-no-snapshot", "-accel", "on",
    ], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    deadline = time.monotonic() + 240
    while time.monotonic() < deadline:
        devices = run(adb + ["devices"], "adb devices", check=False).stdout
        for line in devices.splitlines():
            parts = line.split()
            if len(parts) >= 2 and parts[1] == "device" and parts[0].startswith("emulator-"):
                run(adb + ["-s", parts[0], "wait-for-device"], "wait for emulator", timeout=60)
                return parts[0], process
        if process.poll() is not None:
            fail("emulator exited before becoming available")
        time.sleep(2)
    process.terminate()
    fail("timed out waiting for emulator")


def wait_for_boot(sdk: pathlib.Path, serial: str) -> None:
    adb = adb_args(sdk, serial)
    deadline = time.monotonic() + 240
    while time.monotonic() < deadline:
        result = run(adb + ["shell", "getprop", "sys.boot_completed"],
                     "query emulator boot state", check=False)
        if result.returncode == 0 and result.stdout.strip() == "1":
            return
        time.sleep(2)
    fail("timed out waiting for emulator boot")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", default="c--")
    parser.add_argument("--source", default="test/ci/mobile_smoke.c--", type=pathlib.Path)
    parser.add_argument("--package", default="org.cminus.emulatorsmoke")
    parser.add_argument("--label", default="C-- Emulator Smoke")
    parser.add_argument("--expect", default="mobile smoke")
    parser.add_argument("--arch", choices=("arm64", "x86_64"), default="x86_64")
    parser.add_argument("--avd", default=os.environ.get("CMINUS_ANDROID_AVD", "cminus"))
    parser.add_argument("--serial", help="use this emulator serial")
    parser.add_argument("--android-home", help="Android SDK path")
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
    sdk = find_sdk(args.android_home)
    package_script = pathlib.Path(__file__).resolve().parents[2] / "scripts" / "package-android.py"
    if not package_script.is_file():
        fail(f"Android packager not found: {package_script}")

    serial = None
    started: subprocess.Popen | None = None
    try:
        serial, started = select_or_start_emulator(sdk, args.avd, args.serial)
        wait_for_boot(sdk, serial)
        adb = adb_args(sdk, serial)
        with tempfile.TemporaryDirectory(prefix="cminus-android-emu-") as temporary:
            apk = pathlib.Path(temporary) / "smoke.apk"
            run([sys.executable, str(package_script),
                 "--compiler", compiler, "--source", str(source),
                 "--output", str(apk), "--arch", args.arch,
                 "--package", args.package, "--label", args.label],
                "build Android APK", timeout=300)
            run(adb + ["install", "-r", str(apk)], "install APK", timeout=180)
            run(adb + ["shell", "am", "force-stop", args.package],
                "stop previous app", timeout=60)
            run(adb + ["shell", "am", "start", "-W", "-n",
                       f"{args.package}/org.cminus.runner.RunnerActivity"],
                "launch app", timeout=60)
            deadline = time.monotonic() + 60
            latest = ""
            while time.monotonic() < deadline:
                dump = run(adb + ["shell", "uiautomator", "dump",
                                  "/sdcard/cminus-window.xml"], "dump UI", timeout=30)
                if dump.returncode == 0:
                    latest = run(adb + ["shell", "cat", "/sdcard/cminus-window.xml"],
                                 "read UI", timeout=30).stdout
                    if args.expect in latest:
                        print(f"PASS: Android emulator showed {args.expect!r}")
                        return
                time.sleep(1)
            fail(f"UI did not contain {args.expect!r}: {latest[-1000:]}")
    finally:
        if started is not None:
            subprocess.run(adb_args(sdk, serial) + ["emu", "kill"],
                           text=True, capture_output=True)


if __name__ == "__main__":
    main()

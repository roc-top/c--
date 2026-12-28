#!/usr/bin/env python3
"""Build an Android APK and verify its console output on an Android device.

Without --serial the script uses a running emulator or starts the configured
AVD (a local prerequisite; see document/guides/android-apk.md). With --serial
it targets exactly that online device, physical or emulator, and never starts
an emulator or selects another physical device.
"""

from __future__ import annotations

import argparse
import json
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
import time


ABI_BY_ARCH = {"arm64": "arm64-v8a", "x86_64": "x86_64"}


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


def running_devices(sdk: pathlib.Path) -> dict[str, str]:
    devices = run(adb_args(sdk, None) + ["devices"], "adb devices").stdout
    states: dict[str, str] = {}
    for line in devices.splitlines():
        parts = line.split()
        if len(parts) >= 2 and not line.startswith(("List of devices", "*")):
            states[parts[0]] = parts[1]
    return states


def select_or_start_emulator(sdk: pathlib.Path, avd: str,
                             serial: str | None) -> tuple[str, subprocess.Popen | None]:
    if serial:
        states = running_devices(sdk)
        if serial not in states:
            fail(
                f"Android device {serial} is not connected; "
                "check 'adb devices' and the USB/network connection"
            )
        if states[serial] != "device":
            fail(
                f"Android device {serial} is {states[serial]}, not ready; "
                "unlock the device and authorize USB debugging"
            )
        return serial, None

    for candidate, state in running_devices(sdk).items():
        if state == "device" and candidate.startswith("emulator-"):
            return candidate, None

    adb = adb_args(sdk, None)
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
                     "query device boot state", check=False)
        if result.returncode == 0 and result.stdout.strip() == "1":
            return
        time.sleep(2)
    fail("timed out waiting for device boot")


def getprop(adb: list[str], name: str) -> str:
    result = run(adb + ["shell", "getprop", name],
                 f"read device property {name}", timeout=30, check=False)
    return result.stdout.strip() if result.returncode == 0 else ""


def query_page_size(adb: list[str]) -> int | None:
    for name in ("PAGE_SIZE", "PAGESIZE"):
        result = run(adb + ["shell", "getconf", name],
                     "query device page size", timeout=30, check=False)
        text = result.stdout.strip()
        if result.returncode == 0 and text.isdigit():
            return int(text)
    return None


def print_device_properties(sdk: pathlib.Path, serial: str, arch: str,
                            require_page_size: int | None) -> None:
    adb = adb_args(sdk, serial)
    manufacturer = getprop(adb, "ro.product.manufacturer")
    model = getprop(adb, "ro.product.model")
    api = getprop(adb, "ro.build.version.sdk")
    release = getprop(adb, "ro.build.version.release")
    abi_list = getprop(adb, "ro.product.cpu.abilist")
    if not abi_list:
        abi_list = ",".join(filter(None, (
            getprop(adb, "ro.product.cpu.abi"),
            getprop(adb, "ro.product.cpu.abilist32"),
            getprop(adb, "ro.product.cpu.abilist64"),
        )))
    page_size = query_page_size(adb)
    is_emulator = serial.startswith("emulator-") or (
        getprop(adb, "ro.kernel.qemu") == "1" or getprop(adb, "ro.boot.qemu") == "1")
    kind = "emulator" if is_emulator else "physical"
    device_model = " ".join(filter(None, (manufacturer, model))) or "(unknown)"
    page_text = f"{page_size} bytes" if page_size is not None else "unknown"

    print(f"Device: {serial} ({kind})")
    print(f"  model: {device_model}")
    print(f"  API level: {api or 'unknown'} (Android {release or 'unknown'})")
    print(f"  ABIs: {abi_list or '(unknown)'}")
    print(f"  page size: {page_text}")

    requested_abi = ABI_BY_ARCH[arch]
    available_abis = [item.strip() for item in abi_list.split(",") if item.strip()]
    if requested_abi not in available_abis:
        fail(
            f"device {serial} does not support {requested_abi} (needed for --arch {arch}); "
            f"device ABIs: {', '.join(available_abis) or '(unknown)'}"
        )
    if require_page_size is not None:
        if page_size is None:
            fail(
                f"cannot determine the page size of device {serial}; "
                f"--require-page-size {require_page_size} cannot be verified"
            )
        if page_size != require_page_size:
            fail(
                f"device {serial} uses {page_size}-byte pages, "
                f"not the required {require_page_size}-byte pages"
            )
        print(f"  required page size: {require_page_size} bytes (matched)")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", default="c--")
    parser.add_argument("--source", default="test/ci/mobile_smoke.c--", type=pathlib.Path)
    parser.add_argument("--package", default="org.cminus.emulatorsmoke")
    parser.add_argument("--label", default="C-- Emulator Smoke")
    parser.add_argument("--expect", default="mobile smoke")
    parser.add_argument("--arch", choices=("arm64", "x86_64"), default="x86_64")
    parser.add_argument("--avd", default=os.environ.get("CMINUS_ANDROID_AVD", "cminus"))
    parser.add_argument("--serial",
                        help="serial of a running Android device (physical or emulator); "
                             "never starts an emulator")
    parser.add_argument("--require-page-size", type=int,
                        help="require this device page size in bytes, e.g. 16384")
    parser.add_argument("--android-home", help="Android SDK path")
    args = parser.parse_args()

    if args.require_page_size is not None and args.require_page_size <= 0:
        fail("--require-page-size must be a positive byte count")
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

    serial = None
    started: subprocess.Popen | None = None
    try:
        serial, started = select_or_start_emulator(sdk, args.avd, args.serial)
        wait_for_boot(sdk, serial)
        print_device_properties(sdk, serial, args.arch, args.require_page_size)
        adb = adb_args(sdk, serial)
        with tempfile.TemporaryDirectory(prefix="cminus-android-emu-") as temporary:
            temp = pathlib.Path(temporary)
            apk = temp / "smoke.apk"
            project = temp / "project"
            project.mkdir()
            app_source = project / "app.c--"
            shutil.copy(source, app_source)
            (project / "config.json").write_text(json.dumps({
                "package": {
                    "id": args.package,
                    "label": args.label,
                }
            }, indent=2) + "\n", encoding="utf-8")
            os.environ["ANDROID_HOME"] = str(sdk)
            run([compiler, "--type=app", "--platform=android", f"--arch={args.arch}",
                 "--no-debug-info", str(app_source), "-o", str(apk)],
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
                        print(f"PASS: Android device {serial} showed {args.expect!r}")
                        return
                time.sleep(1)
            fail(f"UI did not contain {args.expect!r}: {latest[-1000:]}")
    finally:
        if started is not None:
            subprocess.run(adb_args(sdk, serial) + ["emu", "kill"],
                           text=True, capture_output=True)


if __name__ == "__main__":
    main()

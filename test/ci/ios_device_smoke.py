#!/usr/bin/env python3
"""Build, sign, install, and launch a C-- app on a paired iOS device.

This is a local real-device acceptance harness, not a CI job: it requires
macOS with Xcode (xcrun devicectl), a paired and available iOS device, an
Apple signing identity in the keychain, and a provisioning profile matching
the app and device. The repository contains none of those external assets.
Without them the script fails with the missing prerequisite instead of
falling back to ad-hoc signing.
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
import zipfile


def fail(message: str) -> "NoReturn":
    print(f"ios-device-smoke: {message}", file=sys.stderr)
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


def show_output(result: subprocess.CompletedProcess[str]) -> None:
    detail = (result.stdout or "") + (result.stderr or "")
    if detail:
        print(detail, file=sys.stderr, end="" if detail.endswith("\n") else "\n")


def require_macos() -> None:
    if sys.platform != "darwin" or os.name != "posix":
        fail("iOS device acceptance requires macOS with Xcode (xcrun devicectl)")


def find_xcrun() -> pathlib.Path:
    found = shutil.which("xcrun")
    if not found:
        fail("xcrun not found; install Xcode and select it with xcode-select")
    return pathlib.Path(found)


def require_devicectl(xcrun: pathlib.Path) -> str:
    result = run([str(xcrun), "devicectl", "--version"],
                 "query xcrun devicectl", check=False, timeout=30)
    if result.returncode != 0:
        show_output(result)
        fail("xcrun devicectl is unavailable; install Xcode 15 or newer and "
             "select it with xcode-select")
    version = (result.stdout or result.stderr or "").strip()
    return version.splitlines()[0] if version else "unknown"


def xcode_version() -> str:
    xcodebuild = shutil.which("xcodebuild")
    if not xcodebuild:
        return "unknown"
    result = run([xcodebuild, "-version"], "query Xcode version",
                 check=False, timeout=30)
    lines = (result.stdout or "").strip().splitlines()
    return lines[0] if result.returncode == 0 and lines else "unknown"


def require_codesigning_identity(identity: str) -> None:
    security = shutil.which("security")
    if not security:
        fail("macOS security tool not found; cannot check signing identities")
    result = run([security, "find-identity", "-v", "-p", "codesigning"],
                 "list code signing identities", check=False, timeout=60)
    output = (result.stdout or "") + (result.stderr or "")
    if result.returncode != 0:
        show_output(result)
        fail("cannot inspect the keychain for code signing identities")
    if identity in output:
        return
    names = []
    for line in output.splitlines():
        if ' "' in line and line.rstrip().endswith('"'):
            names.append(line.rsplit('"', 2)[1])
    available = "; ".join(names) if names else "none"
    fail(f"signing identity not found in the keychain: {identity!r}; "
         f"valid codesigning identities: {available}")


def list_devices(xcrun: pathlib.Path, temp: pathlib.Path) -> list[dict]:
    path = temp / "coredevice-devices.json"
    result = run([
        str(xcrun), "devicectl", "list", "devices", "--json-output", str(path),
    ], "list CoreDevice devices", check=False, timeout=60)
    if result.returncode != 0:
        show_output(result)
        fail("cannot list CoreDevice devices; check that Xcode is selected and "
             "the device is paired with this Mac")
    if not path.is_file():
        fail("xcrun devicectl did not write its device list")
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as error:
        fail(f"invalid devicectl device list: {error}")
    devices = (data.get("result") or {}).get("devices")
    if not isinstance(devices, list):
        fail("devicectl device list has no result.devices array")
    return devices


def device_match_keys(device: dict) -> set[str]:
    hardware = device.get("hardwareProperties") or {}
    properties = device.get("deviceProperties") or {}
    connection = device.get("connectionProperties") or {}
    values = [
        device.get("identifier"),
        hardware.get("udid"),
        hardware.get("serialNumber"),
        properties.get("name"),
    ]
    for hostname in connection.get("potentialHostnames") or []:
        values.append(hostname)
    return {str(value).casefold() for value in values if value is not None}


def describe_device(device: dict) -> str:
    hardware = device.get("hardwareProperties") or {}
    properties = device.get("deviceProperties") or {}
    connection = device.get("connectionProperties") or {}
    return (
        f"{properties.get('name', '(unknown)')} "
        f"(identifier={device.get('identifier')}, udid={hardware.get('udid')}, "
        f"tunnelState={connection.get('tunnelState')})"
    )


def select_device(devices: list[dict], requested: str) -> dict:
    if not devices:
        fail("no paired iOS devices found; connect a device, trust this Mac, and "
             "pair it in Xcode")
    matches = [device for device in devices
               if requested.casefold() in device_match_keys(device)]
    if not matches:
        available = "; ".join(describe_device(device) for device in devices)
        fail(f"no paired iOS device matches {requested!r}; available: {available}")
    if len(matches) > 1:
        available = "; ".join(describe_device(device) for device in matches)
        fail(f"device selector {requested!r} is ambiguous; use an identifier or "
             f"UDID: {available}")
    return matches[0]


def require_available(device: dict, xcode: str) -> None:
    hardware = device.get("hardwareProperties") or {}
    properties = device.get("deviceProperties") or {}
    connection = device.get("connectionProperties") or {}
    name = properties.get("name", "(unknown)")
    identifier = device.get("identifier")
    os_version = properties.get("osVersionNumber", "unknown")
    tunnel = connection.get("tunnelState")
    pairing = connection.get("pairingState")
    developer_mode = properties.get("developerModeStatus")

    if hardware.get("platform") not in (None, "iOS"):
        fail(f"device {name!r} ({identifier}) is not an iOS device: "
             f"platform={hardware.get('platform')}")
    if pairing is not None and pairing != "paired":
        fail(f"device {name!r} ({identifier}) is not paired with this Mac: "
             f"pairingState={pairing}; pair it in Xcode")
    if tunnel is not None and tunnel != "connected":
        fail(
            f"iOS device {name!r} ({identifier}) is unavailable: "
            f"tunnelState={tunnel}, pairingState={pairing}, "
            f"developerModeStatus={developer_mode}, iOS {os_version}. "
            "Connect and unlock the device, trust this Mac, enable Developer Mode, "
            f"and ensure the installed Xcode ({xcode}) supports iOS {os_version}."
        )
    if developer_mode is not None and developer_mode != "enabled":
        fail(f"Developer Mode is not enabled on iOS device {name!r} ({identifier}): "
             f"developerModeStatus={developer_mode}")
    if properties.get("ddiServicesAvailable") is False:
        fail(
            f"iOS device {name!r} ({identifier}) reports Developer Disk Image "
            f"services unavailable (ddiServicesAvailable=false) on iOS {os_version}; "
            f"ensure the installed Xcode ({xcode}) supports that iOS version and "
            "the device has finished preparing for development"
        )
    print(f"Device: {name} ({identifier}; iOS {os_version}; "
          f"tunnelState={tunnel}; developerMode={developer_mode})")


def launch_supports_terminate_existing(xcrun: pathlib.Path) -> bool:
    result = run([
        str(xcrun), "devicectl", "device", "process", "launch", "--help",
    ], "query devicectl launch options", check=False, timeout=30)
    return (result.returncode == 0 and
            "--terminate-existing" in ((result.stdout or "") + (result.stderr or "")))


def run_launch(command: list[str], what: str,
               timeout: int) -> tuple[subprocess.CompletedProcess[str], bool]:
    try:
        result = subprocess.run(command, text=True, capture_output=True, timeout=timeout)
        return result, False
    except subprocess.TimeoutExpired as error:
        stdout = error.stdout or ""
        stderr = error.stderr or ""
        if isinstance(stdout, bytes):
            stdout = stdout.decode("utf-8", errors="replace")
        if isinstance(stderr, bytes):
            stderr = stderr.decode("utf-8", errors="replace")
        return subprocess.CompletedProcess(command, 124, stdout, stderr), True
    except OSError as error:
        fail(f"{what}: {error}")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", default="c--", help="c-- compiler executable")
    parser.add_argument("--source", default="test/ci/mobile_smoke.c--",
                        type=pathlib.Path, help="C-- source file")
    parser.add_argument("--expect", default="mobile smoke",
                        help="expected substring in the device console output")
    parser.add_argument("--device", required=True,
                        help="devicectl device identifier, UDID, serial number, or name")
    parser.add_argument("--bundle-id", required=True,
                        help="CFBundleIdentifier of the app")
    parser.add_argument("--identity", required=True,
                        help="Apple signing identity installed in the keychain")
    parser.add_argument("--provisioning-profile", required=True, type=pathlib.Path,
                        help=".mobileprovision matching the app, team, and device")
    parser.add_argument("--entitlements", type=pathlib.Path,
                        help="explicit entitlements plist (default: profile entitlements)")
    parser.add_argument("--version", help="rewrite CFBundleShortVersionString")
    parser.add_argument("--build", help="rewrite CFBundleVersion")
    parser.add_argument("--display-name", help="rewrite CFBundleDisplayName/CFBundleName")
    parser.add_argument("--timestamp", action="store_true",
                        help="request a trusted timestamp for release signing")
    parser.add_argument("--timeout", type=int, default=120,
                        help="seconds to wait for process launch --console (default: 120)")
    args = parser.parse_args()

    if args.timeout <= 0:
        fail("--timeout must be positive")
    require_macos()
    xcrun = find_xcrun()
    require_devicectl(xcrun)
    xcode = xcode_version()
    if not args.provisioning_profile.is_file():
        fail(f"provisioning profile not found: {args.provisioning_profile}")
    require_codesigning_identity(args.identity)

    source = args.source
    if not source.is_file():
        fail(f"C-- source not found: {source}")
    compiler = args.compiler
    if not pathlib.Path(compiler).is_file():
        found = shutil.which(compiler)
        if not found:
            fail(f"compiler not found: {compiler}")
        compiler = found
    with tempfile.TemporaryDirectory(prefix="cminus-ios-device-") as temporary:
        temp = pathlib.Path(temporary)
        device = select_device(list_devices(xcrun, temp), args.device)
        require_available(device, xcode)
        terminate_existing = launch_supports_terminate_existing(xcrun)
        if not terminate_existing:
            print("note: this devicectl launch does not support --terminate-existing")

        ipa = temp / "ios-device-smoke.ipa"
        project = temp / "project"
        project.mkdir()
        app_source = project / "app.c--"
        shutil.copy(source, app_source)
        ios_package = {
            "identity": args.identity,
            "provisioningProfile": str(args.provisioning_profile.resolve()),
        }
        if args.entitlements:
            ios_package["entitlements"] = str(args.entitlements.resolve())
        if args.timestamp:
            ios_package["timestamp"] = True
        package_config = {
            "id": args.bundle_id,
            "ios": ios_package,
        }
        if args.version:
            package_config["version"] = args.version
        if args.build:
            package_config["build"] = args.build
        if args.display_name:
            package_config["label"] = args.display_name
        (project / "config.json").write_text(
            json.dumps({"package": package_config}, indent=2) + "\n", encoding="utf-8")
        packaged = run([
            compiler, "--type=app", "--platform=ios", "--arch=arm64",
            "--no-debug-info", str(app_source), "-o", str(ipa),
        ], "sign and package iOS IPA", timeout=600)
        if packaged.stdout:
            print(packaged.stdout, end="")

        unpacked = temp / "unpacked"
        unpacked.mkdir()
        with zipfile.ZipFile(ipa) as archive:
            names = set(archive.namelist())
            expected_info = "Payload/ios-device-smoke.app/Info.plist"
            if expected_info not in names:
                fail(f"signed IPA is missing {expected_info}")
            archive.extractall(unpacked)
        signed_app = unpacked / "Payload" / "ios-device-smoke.app"
        if not signed_app.is_dir():
            fail("unpacked signed IPA has no Payload/ios-device-smoke.app bundle")

        installed = run([
            str(xcrun), "devicectl", "device", "install", "app",
            "--device", args.device, str(signed_app),
        ], "install app on device", check=False, timeout=180)
        if installed.returncode != 0:
            show_output(installed)
            fail(
                f"installing {args.bundle_id} on {args.device} failed; ensure the "
                "device is unlocked and trusted, Developer Mode is enabled, the "
                "provisioning profile includes this device, and the installed Xcode "
                f"({xcode}) supports the device's iOS version"
            )

        launch = [
            str(xcrun), "devicectl", "device", "process", "launch", "--console",
        ]
        if terminate_existing:
            launch.append("--terminate-existing")
        launch += ["--device", args.device, args.bundle_id]
        result, timed_out = run_launch(launch, "launch app on device", args.timeout)
        detail = (result.stdout or "") + (result.stderr or "")
        if timed_out:
            if args.expect in detail:
                print(
                    f"note: launch console timed out after {args.timeout}s, "
                    f"but {args.expect!r} was already observed"
                )
                print(f"PASS: iOS device {args.device} launched {args.bundle_id} "
                      f"and showed {args.expect!r}")
                return
            if detail:
                print(detail, file=sys.stderr,
                      end="" if detail.endswith("\n") else "\n")
            fail(
                f"launch console timed out after {args.timeout}s without "
                f"{args.expect!r}; the app may still be running on the device"
            )
        if result.returncode != 0:
            if detail:
                print(detail, file=sys.stderr,
                      end="" if detail.endswith("\n") else "\n")
            fail(
                f"launching {args.bundle_id} failed with exit code {result.returncode}; "
                "ensure the device is unlocked and the installed Xcode supports it"
            )
        if args.expect not in detail:
            if detail:
                print(detail, file=sys.stderr,
                      end="" if detail.endswith("\n") else "\n")
            fail(f"device console output did not contain {args.expect!r}")
        print(f"PASS: iOS device {args.device} launched {args.bundle_id} "
              f"and showed {args.expect!r}")


if __name__ == "__main__":
    main()

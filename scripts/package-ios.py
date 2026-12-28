#!/usr/bin/env python3
"""Package a C-- iOS .app bundle into an .ipa.

Prefer `c-- --platform=ios --type=app`; this script remains for wrapping an already built .app into an IPA.

The input bundle is copied into Payload/, metadata can be rewritten, and the
bundle is re-signed. Without --identity the bundle is ad-hoc signed (suitable
for simulator/inspection only). Release signing requires an Apple signing
identity and a matching provisioning profile supplied by the caller.
"""

from __future__ import annotations

import argparse
import os
import pathlib
import plistlib
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import zipfile


def fail(message: str) -> "NoReturn":
    print(f"package-ios: {message}", file=sys.stderr)
    raise SystemExit(1)


def run(command: list[str], what: str) -> subprocess.CompletedProcess[str]:
    try:
        result = subprocess.run(command, text=True, capture_output=True)
    except OSError as error:
        fail(f"{what}: {error}")
    if result.returncode != 0:
        detail = (result.stdout or "") + (result.stderr or "")
        print(detail, file=sys.stderr, end="" if detail.endswith("\n") else "\n")
        fail(f"{what} failed with exit code {result.returncode}")
    return result


def find_tool(name: str) -> pathlib.Path:
    found = shutil.which(name)
    if found:
        return pathlib.Path(found)
    fallback = pathlib.Path("/usr/bin") / name
    if fallback.is_file():
        return fallback
    fail(f"missing macOS tool: {name}")


def load_info(app: pathlib.Path) -> dict:
    plist = app / "Info.plist"
    if not plist.is_file():
        fail(f"missing Info.plist in {app}")
    try:
        info = plistlib.loads(plist.read_bytes())
    except Exception as error:
        fail(f"cannot read {plist}: {error}")
    executable = info.get("CFBundleExecutable")
    if not isinstance(executable, str) or not executable:
        fail("Info.plist has no CFBundleExecutable")
    binary = app / executable
    if not binary.is_file():
        fail(f"missing app executable: {binary}")
    return info


def validate_bundle_id(bundle_id: str) -> None:
    if not re.fullmatch(r"[A-Za-z][A-Za-z0-9-]*(\.[A-Za-z][A-Za-z0-9-]*)+", bundle_id):
        fail(f"invalid CFBundleIdentifier: {bundle_id}")


def update_info(app: pathlib.Path, info: dict, args: argparse.Namespace) -> bool:
    changed = False
    if args.bundle_id:
        validate_bundle_id(args.bundle_id)
        info["CFBundleIdentifier"] = args.bundle_id
        changed = True
    if args.version:
        info["CFBundleShortVersionString"] = args.version
        changed = True
    if args.build:
        info["CFBundleVersion"] = args.build
        changed = True
    if args.display_name:
        info["CFBundleDisplayName"] = args.display_name
        info["CFBundleName"] = args.display_name
        changed = True
    if changed:
        (app / "Info.plist").write_bytes(plistlib.dumps(info, fmt=plistlib.FMT_XML))
    return changed


def extract_entitlements(profile: pathlib.Path, bundle_id: str,
                         temp: pathlib.Path) -> pathlib.Path:
    security = find_tool("security")
    result = run([str(security), "cms", "-D", "-i", str(profile)],
                 "decode provisioning profile")
    try:
        data = plistlib.loads(result.stdout.encode("utf-8"))
    except Exception as error:
        fail(f"invalid provisioning profile: {error}")
    entitlements = data.get("Entitlements")
    if not isinstance(entitlements, dict):
        fail("provisioning profile has no Entitlements dictionary")
    application_id = entitlements.get("application-identifier")
    if isinstance(application_id, str):
        suffix = application_id.split(".", 1)[1] if "." in application_id else application_id
        if suffix.endswith("*"):
            if not bundle_id.startswith(suffix[:-1]):
                fail(f"provisioning profile {application_id} does not match {bundle_id}")
        elif suffix != bundle_id:
            fail(f"provisioning profile {application_id} does not match {bundle_id}")
    path = temp / "entitlements.plist"
    path.write_bytes(plistlib.dumps(entitlements, fmt=plistlib.FMT_XML))
    return path


def sign_app(app: pathlib.Path, args: argparse.Namespace, temp: pathlib.Path) -> None:
    codesign = find_tool("codesign")
    if not args.identity:
        run([str(codesign), "--force", "--sign", "-", str(app)], "ad-hoc sign app")
        run([str(codesign), "--verify", "--deep", "--strict", "--verbose=2", str(app)],
            "verify ad-hoc app signature")
        return

    if args.provisioning_profile:
        profile = pathlib.Path(args.provisioning_profile)
        if not profile.is_file():
            fail(f"provisioning profile not found: {profile}")
        info = load_info(app)
        bundle_id = info.get("CFBundleIdentifier")
        if not isinstance(bundle_id, str):
            fail("Info.plist has no CFBundleIdentifier")
        shutil.copy2(profile, app / "embedded.mobileprovision")
        entitlements = (pathlib.Path(args.entitlements) if args.entitlements
                        else extract_entitlements(profile, bundle_id, temp))
    elif args.entitlements:
        entitlements = pathlib.Path(args.entitlements)
    else:
        entitlements = None

    command = [str(codesign), "--force", "--sign", args.identity]
    if entitlements is not None:
        if not entitlements.is_file():
            fail(f"entitlements file not found: {entitlements}")
        command += ["--entitlements", str(entitlements)]
    if args.timestamp:
        command.append("--timestamp")
    command.append(str(app))
    run(command, "sign app")
    run([str(codesign), "--verify", "--deep", "--strict", "--verbose=2", str(app)],
        "verify app signature")


def add_tree(archive: zipfile.ZipFile, root: pathlib.Path, relative_root: pathlib.Path) -> None:
    entries = sorted(root.rglob("*"), key=lambda path: path.relative_to(root).as_posix())
    for entry in entries:
        relative = relative_root / entry.relative_to(root)
        name = relative.as_posix()
        if entry.is_dir():
            info = zipfile.ZipInfo(name + "/", date_time=(1980, 1, 1, 0, 0, 0))
            info.external_attr = ((stat.S_IMODE(entry.stat().st_mode) | 0o040000) & 0xFFFF) << 16
            archive.writestr(info, b"")
        elif entry.is_symlink():
            target = os.readlink(entry)
            info = zipfile.ZipInfo(name, date_time=(1980, 1, 1, 0, 0, 0))
            info.external_attr = ((0o120777 & 0xFFFF) << 16)
            info.compress_type = zipfile.ZIP_STORED
            archive.writestr(info, target)
        else:
            info = zipfile.ZipInfo(name, date_time=(1980, 1, 1, 0, 0, 0))
            mode = stat.S_IMODE(entry.stat().st_mode)
            info.external_attr = ((mode | 0o100000) & 0xFFFF) << 16
            info.compress_type = zipfile.ZIP_DEFLATED
            archive.writestr(info, entry.read_bytes())


def build(args: argparse.Namespace) -> None:
    if os.name != "posix" or not shutil.which("codesign"):
        fail("IPA packaging requires macOS (codesign)")
    app = args.app.resolve()
    if not app.is_dir() or app.suffix != ".app":
        fail(f"input must be a .app bundle: {app}")
    info = load_info(app)
    if args.provisioning_profile and not args.identity:
        fail("--provisioning-profile requires --identity")
    if args.entitlements and not args.identity:
        fail("--entitlements requires --identity")
    if args.provisioning_profile and not pathlib.Path(args.provisioning_profile).is_file():
        fail(f"provisioning profile not found: {args.provisioning_profile}")
    if args.entitlements and not pathlib.Path(args.entitlements).is_file():
        fail(f"entitlements file not found: {args.entitlements}")

    output = args.output.resolve()
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="cminus-ios-") as temporary:
        temp = pathlib.Path(temporary)
        payload = temp / "Payload"
        payload.mkdir()
        staged = payload / app.name
        shutil.copytree(app, staged, symlinks=True)
        info = load_info(staged)
        changed = update_info(staged, info, args)
        if changed:
            info = load_info(staged)
        sign_app(staged, args, temp)

        with zipfile.ZipFile(output, "w") as archive:
            add_tree(archive, payload, pathlib.Path("Payload"))

    with zipfile.ZipFile(output) as archive:
        names = set(archive.namelist())
        expected = f"Payload/{app.name}/Info.plist"
        if expected not in names:
            fail(f"IPA is missing {expected}")
        if f"Payload/{app.name}/{info.get('CFBundleExecutable')}" not in names:
            fail("IPA is missing the app executable")
    print(f"IPA: {output}")
    print(f"  app:     {app.name}")
    print(f"  bundle:  {info.get('CFBundleIdentifier', '(unknown)')}")
    print(f"  signing: {'identity ' + args.identity if args.identity else 'ad-hoc'}")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--app", required=True, type=pathlib.Path, help="input .app bundle")
    parser.add_argument("--output", required=True, type=pathlib.Path, help="output .ipa")
    parser.add_argument("--bundle-id", help="rewrite CFBundleIdentifier before signing")
    parser.add_argument("--version", help="rewrite CFBundleShortVersionString")
    parser.add_argument("--build", help="rewrite CFBundleVersion")
    parser.add_argument("--display-name", help="rewrite CFBundleDisplayName/CFBundleName")
    parser.add_argument("--identity", help="Apple signing identity (omit for ad-hoc)")
    parser.add_argument("--provisioning-profile", help="embedded .mobileprovision for distribution")
    parser.add_argument("--entitlements", help="explicit entitlements plist (overrides profile)")
    parser.add_argument("--timestamp", action="store_true",
                        help="request a trusted timestamp for release signing")
    args = parser.parse_args()
    build(args)


if __name__ == "__main__":
    main()

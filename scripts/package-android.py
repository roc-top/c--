#!/usr/bin/env python3
"""Package a C-- program as an installable Android APK.

Prefer `c-- --platform=android --type=app`; this script remains as a compatibility wrapper path
around the same Android SDK/JDK tools.

The generated Android executable is packaged as lib/<abi>/libcminus_program.so.
Android 10+ permits executing binaries installed in that read-only native
library directory, even when the application targets API 29 or newer. A small
Java Activity provides a console UI, captures stdout/stderr, and forwards stdin.
"""

from __future__ import annotations

import argparse
import os
import pathlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import zipfile
from xml.sax.saxutils import quoteattr


ARCHES = {
    "arm64": ("arm64", "arm64-v8a"),
    "x86_64": ("x86_64", "x86_64"),
}

ACTIVITY = "org.cminus.runner.RunnerActivity"
JAVA_SOURCE = pathlib.Path(__file__).resolve().parent / "android" / "RunnerActivity.java"


def fail(message: str) -> "NoReturn":
    print(f"package-android: {message}", file=sys.stderr)
    raise SystemExit(1)


def run(command: list[str], what: str, *, env: dict[str, str] | None = None,
        capture: bool = True) -> subprocess.CompletedProcess[str]:
    try:
        result = subprocess.run(command, text=True, env=env, capture_output=capture)
    except OSError as error:
        fail(f"{what}: {error}")
    if result.returncode != 0:
        detail = (result.stdout or "") + (result.stderr or "")
        print(detail, file=sys.stderr, end="" if detail.endswith("\n") else "\n")
        fail(f"{what} failed with exit code {result.returncode}")
    return result


def tool(base: pathlib.Path, name: str) -> pathlib.Path:
    for candidate in (base / name, base / f"{name}.exe", base / f"{name}.bat", base / f"{name}.cmd"):
        if candidate.is_file():
            return candidate
    fail(f"missing Android build tool: {base / name}")


def run_tool(command: list[pathlib.Path | str], what: str, *,
             env: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
    argv = [str(item) for item in command]
    if os.name == "nt" and argv and argv[0].lower().endswith((".bat", ".cmd")):
        argv = ["cmd.exe", "/d", "/s", "/c", subprocess.list2cmdline(argv)]
    return run(argv, what, env=env)


def version_key(name: str) -> tuple[int, ...]:
    parts = re.findall(r"\d+", name)
    return tuple(int(part) for part in parts) if parts else (0,)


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
        if (candidate / "build-tools").is_dir():
            return candidate
    fail("Android SDK not found; set ANDROID_HOME or pass --android-home")


def find_build_tools(sdk: pathlib.Path, explicit: str | None) -> pathlib.Path:
    root = sdk / "build-tools"
    if explicit:
        candidate = root / explicit
        if not candidate.is_dir():
            fail(f"Android build-tools version not found: {candidate}")
        return candidate
    versions = sorted((p for p in root.iterdir() if p.is_dir()), key=lambda p: version_key(p.name))
    if not versions:
        fail(f"no Android build-tools under {root}")
    for version in reversed(versions):
        if all((version / name).exists() or (version / f"{name}.exe").exists()
               or (version / f"{name}.bat").exists()
               for name in ("aapt2", "d8", "zipalign", "apksigner")):
            return version
    fail("Android build-tools has no complete aapt2/d8/zipalign/apksigner set")


def find_platform(sdk: pathlib.Path, target_sdk: int, explicit: str | None) -> pathlib.Path:
    if explicit:
        candidate = sdk / "platforms" / explicit / "android.jar"
        if not candidate.is_file():
            fail(f"Android platform not found: {candidate}")
        return candidate
    platforms: list[tuple[int, pathlib.Path]] = []
    for directory in (sdk / "platforms").glob("android-*"):
        jar = directory / "android.jar"
        if not jar.is_file():
            continue
        match = re.fullmatch(r"android-(\d+)", directory.name)
        if match:
            platforms.append((int(match.group(1)), jar))
    if not platforms:
        fail(f"no Android platforms with android.jar under {sdk / 'platforms'}")
    platforms.sort()
    for level, jar in reversed(platforms):
        if level >= target_sdk:
            return jar
    fail(f"no Android platform >= {target_sdk}; pass --platform explicitly")


def find_java_tool(name: str) -> pathlib.Path:
    java_home = os.environ.get("JAVA_HOME")
    if java_home:
        candidate = pathlib.Path(java_home) / "bin" / (name + (".exe" if os.name == "nt" else ""))
        if candidate.is_file():
            return candidate
    found = shutil.which(name)
    if not found:
        fail(f"missing Java tool: {name} (set JAVA_HOME or PATH)")
    return pathlib.Path(found)


def compiler_runtime(compiler: pathlib.Path, arch: str) -> pathlib.Path:
    runtime = compiler.resolve().parent / "rt" / f"android-{arch}" / "libcminus_rt.a"
    if not runtime.is_file():
        fail(
            f"missing Android runtime {runtime}; build the compiler with "
            "-DCMINUS_MOBILE_RT=ON and an Android NDK"
        )
    return runtime


def write_manifest(path: pathlib.Path, package: str, label: str, min_sdk: int,
                   target_sdk: int) -> None:
    text = f"""<?xml version="1.0" encoding="utf-8"?>
<manifest xmlns:android="http://schemas.android.com/apk/res/android"
    package={quoteattr(package)}>
    <uses-sdk android:minSdkVersion="{min_sdk}" android:targetSdkVersion="{target_sdk}" />
    <application
        android:label={quoteattr(label)}
        android:theme="@android:style/Theme.Material.Light.NoActionBar"
        android:extractNativeLibs="true">
        <activity
            android:name="{ACTIVITY}"
            android:exported="true"
            android:configChanges="orientation|screenSize|keyboardHidden"
            android:windowSoftInputMode="adjustResize">
            <intent-filter>
                <action android:name="android.intent.action.MAIN" />
                <category android:name="android.intent.category.LAUNCHER" />
            </intent-filter>
        </activity>
    </application>
</manifest>
"""
    path.write_text(text, encoding="utf-8")


def append_apk_entries(apk: pathlib.Path, entries: list[tuple[str, pathlib.Path]]) -> None:
    with zipfile.ZipFile(apk, "a", compression=zipfile.ZIP_DEFLATED) as archive:
        for name, source in entries:
            info = zipfile.ZipInfo(name, date_time=(1980, 1, 1, 0, 0, 0))
            info.compress_type = zipfile.ZIP_DEFLATED
            info.external_attr = 0o100644 << 16
            archive.writestr(info, source.read_bytes())


def require_16k_page_alignment(executable: pathlib.Path, arch: str) -> None:
    data = executable.read_bytes()
    if len(data) < 64 or data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
        fail(f"Android {arch} output is not a little-endian ELF64 executable")
    phoff = struct.unpack_from("<Q", data, 32)[0]
    phentsize = struct.unpack_from("<H", data, 54)[0]
    phnum = struct.unpack_from("<H", data, 56)[0]
    if phentsize < 56:
        fail(f"Android {arch} output has an invalid ELF program-header size")
    for index in range(phnum):
        offset = phoff + index * phentsize
        if offset + 56 > len(data):
            fail(f"Android {arch} output has a truncated ELF program header")
        p_type = struct.unpack_from("<I", data, offset)[0]
        if p_type != 1:  # PT_LOAD
            continue
        p_align = struct.unpack_from("<Q", data, offset + 48)[0]
        if p_align < 0x4000:
            fail(
                f"Android {arch} output is {p_align:#x}-aligned, not 16 KiB page aligned; "
                "rebuild c-- with Android 16 KiB link alignment"
            )


def find_debug_keystore() -> pathlib.Path:
    path = pathlib.Path.home() / ".android" / "debug.keystore"
    path.parent.mkdir(parents=True, exist_ok=True)
    if not path.is_file():
        keytool = find_java_tool("keytool")
        run_tool([
            keytool, "-genkeypair", "-keystore", path,
            "-storepass", "android", "-keypass", "android",
            "-alias", "androiddebugkey", "-keyalg", "RSA", "-keysize", "2048",
            "-validity", "10000", "-dname", "CN=Android Debug,O=Android,C=US",
        ], "generate Android debug keystore")
    return path


def sign_apk(apksigner: pathlib.Path, unsigned: pathlib.Path, output: pathlib.Path,
             keystore: pathlib.Path, alias: str, store_pass: str, key_pass: str) -> None:
    env = os.environ.copy()
    env["CMINUS_APK_STORE_PASS"] = store_pass
    env["CMINUS_APK_KEY_PASS"] = key_pass
    run_tool([
        apksigner, "sign",
        "--ks", keystore,
        "--ks-key-alias", alias,
        "--ks-pass", "env:CMINUS_APK_STORE_PASS",
        "--key-pass", "env:CMINUS_APK_KEY_PASS",
        "--out", output,
        unsigned,
    ], "sign APK", env=env)


def build(args: argparse.Namespace) -> None:
    if not args.source.is_file():
        fail(f"C-- source not found: {args.source}")
    if not JAVA_SOURCE.is_file():
        fail(f"Android runner Java source not found: {JAVA_SOURCE}")
    compiler = pathlib.Path(args.compiler)
    if not compiler.is_file():
        found = shutil.which(args.compiler)
        if not found:
            fail(f"compiler not found: {args.compiler}")
        compiler = pathlib.Path(found)

    arches = list(ARCHES) if args.arch == "all" else [args.arch]
    for arch in arches:
        compiler_runtime(compiler, arch)

    if not re.fullmatch(r"[A-Za-z][A-Za-z0-9_]*(\.[A-Za-z][A-Za-z0-9_]*)+", args.package):
        fail(f"invalid Android package name: {args.package}")

    sdk = find_sdk(args.android_home)
    build_tools = find_build_tools(sdk, args.build_tools)
    android_jar = find_platform(sdk, args.target_sdk, args.platform)
    aapt2 = tool(build_tools, "aapt2")
    d8 = tool(build_tools, "d8")
    zipalign = tool(build_tools, "zipalign")
    apksigner = tool(build_tools, "apksigner")
    javac = find_java_tool("javac")

    if args.keystore:
        keystore = pathlib.Path(args.keystore)
        if not keystore.is_file():
            fail(f"keystore not found: {keystore}")
        if not args.key_alias:
            fail("--key-alias is required with --keystore")
        store_pass = args.ks_pass or os.environ.get("CMINUS_ANDROID_KS_PASS")
        if not store_pass:
            fail("--ks-pass or CMINUS_ANDROID_KS_PASS is required with --keystore")
        alias = args.key_alias
        key_pass = args.key_pass or os.environ.get("CMINUS_ANDROID_KEY_PASS") or store_pass
        signing = "release keystore"
    else:
        keystore = find_debug_keystore()
        alias = "androiddebugkey"
        store_pass = "android"
        key_pass = "android"
        signing = "Android debug keystore"

    label = args.label or args.source.stem
    package = args.package
    output = args.output.resolve()
    output.parent.mkdir(parents=True, exist_ok=True)

    with tempfile.TemporaryDirectory(prefix="cminus-android-") as temporary:
        temp = pathlib.Path(temporary)
        manifest = temp / "AndroidManifest.xml"
        write_manifest(manifest, package, label, args.min_sdk, args.target_sdk)

        libs: list[tuple[str, pathlib.Path]] = []
        for arch in arches:
            _, abi = ARCHES[arch]
            executable = temp / f"program-{arch}"
            run_tool([
                compiler, "--type=cli", "--platform=android", f"--arch={arch}",
                "--no-debug-info", args.source, "-o", executable,
            ], f"compile C-- for Android {arch}")
            # On Windows the compiler is allowed to append .exe to executable
            # outputs even when the target is Android.
            actual = executable
            if not actual.is_file():
                with_suffix = executable.with_name(executable.name + ".exe")
                if with_suffix.is_file():
                    actual = with_suffix
                else:
                    fail(f"C-- compiler did not produce an executable for Android {arch}: {executable}")
            require_16k_page_alignment(actual, arch)
            libs.append((f"lib/{abi}/libcminus_program.so", actual))

        classes = temp / "classes"
        classes.mkdir()
        run_tool([
            javac, "-source", "8", "-target", "8", "-classpath", android_jar,
            "-d", classes, JAVA_SOURCE,
        ], "compile Android runner Java")
        class_files = sorted(classes.rglob("*.class"))
        if not class_files:
            fail("javac produced no class files")
        dex_dir = temp / "dex"
        dex_dir.mkdir()
        run_tool([
            d8, "--release", "--lib", android_jar, "--min-api", str(args.min_sdk),
            "--output", dex_dir, *class_files,
        ], "dex Android runner")
        dex = dex_dir / "classes.dex"
        if not dex.is_file():
            fail("d8 did not produce classes.dex")

        base_apk = temp / "base.apk"
        run_tool([
            aapt2, "link", "-I", android_jar, "--manifest", manifest, "-o", base_apk,
            "--min-sdk-version", str(args.min_sdk),
            "--target-sdk-version", str(args.target_sdk),
            "--version-code", str(args.version_code),
            "--version-name", args.version_name,
        ], "link Android manifest/resources")
        entries = [("classes.dex", dex), *libs]
        append_apk_entries(base_apk, entries)

        aligned = temp / "aligned.apk"
        run_tool([zipalign, "-f", "4", base_apk, aligned], "zipalign APK")
        sign_apk(apksigner, aligned, output, keystore, alias, store_pass, key_pass)
        run_tool([apksigner, "verify", "--verbose", output], "verify signed APK")

    print(f"APK: {output}")
    print(f"  package: {package}")
    print(f"  label:   {label}")
    print(f"  ABIs:    {', '.join(ARCHES[arch][1] for arch in arches)}")
    print(f"  signing: {signing}")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", default="c--", help="c-- compiler executable")
    parser.add_argument("--source", required=True, type=pathlib.Path, help="C-- source file")
    parser.add_argument("--output", required=True, type=pathlib.Path, help="output APK")
    parser.add_argument("--arch", choices=("all", "arm64", "x86_64"), default="all")
    parser.add_argument("--package", default="org.cminus.app", help="Android application id")
    parser.add_argument("--label", help="application label (default: source file stem)")
    parser.add_argument("--min-sdk", type=int, default=24)
    parser.add_argument("--target-sdk", type=int, default=35)
    parser.add_argument("--version-code", type=int, default=1)
    parser.add_argument("--version-name", default="1.0")
    parser.add_argument("--android-home", help="Android SDK path")
    parser.add_argument("--build-tools", help="Android build-tools version")
    parser.add_argument("--platform", help="Android platform directory name, e.g. android-35")
    parser.add_argument("--keystore", help="release keystore; omit for the Android debug key")
    parser.add_argument("--key-alias", help="release keystore key alias")
    parser.add_argument("--ks-pass", help="release keystore password (prefer CMINUS_ANDROID_KS_PASS)")
    parser.add_argument("--key-pass", help="release key password (prefer CMINUS_ANDROID_KEY_PASS)")
    args = parser.parse_args()
    build(args)


if __name__ == "__main__":
    main()

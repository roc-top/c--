#!/usr/bin/env python3
"""Build a release-signed Android APK with a temporary keystore and verify it.

The generated keystore exists only for this run and is deleted afterwards. It
proves that c-- --type=app can sign with a caller-supplied release
keystore and that the APK verifies with the expected signer certificate; it
does not exercise production credentials. The script works on Linux, macOS,
and Windows CI runners and finds the Android SDK/JDK the same way as the
compiler packager.
"""

from __future__ import annotations

import argparse
import base64
import hashlib
import json
import os
import pathlib
import re
import secrets
import shutil
import subprocess
import sys
import tempfile
import zipfile


KEY_ALIAS = "cminus-release-smoke"
KEY_DNAME = "CN=C-- Release Signing Smoke, O=C--, C=US"
ABI_BY_ARCH = {"arm64": "arm64-v8a", "x86_64": "x86_64"}


def fail(message: str) -> "NoReturn":
    print(f"android-signing-smoke: {message}", file=sys.stderr)
    raise SystemExit(1)


def run(command: list[str], what: str, *, env: dict[str, str] | None = None,
        timeout: int = 300) -> subprocess.CompletedProcess[str]:
    try:
        result = subprocess.run(command, text=True, capture_output=True,
                                env=env, timeout=timeout)
    except subprocess.TimeoutExpired:
        fail(f"{what} timed out after {timeout}s")
    except OSError as error:
        fail(f"{what}: {error}")
    if result.returncode != 0:
        detail = (result.stdout or "") + (result.stderr or "")
        print(detail, file=sys.stderr, end="" if detail.endswith("\n") else "\n")
        fail(f"{what} failed with exit code {result.returncode}")
    return result


def run_tool(command: list[pathlib.Path | str], what: str, *,
             env: dict[str, str] | None = None,
             timeout: int = 300) -> subprocess.CompletedProcess[str]:
    argv = [str(item) for item in command]
    if os.name == "nt" and argv and argv[0].lower().endswith((".bat", ".cmd")):
        argv = ["cmd.exe", "/d", "/s", "/c", subprocess.list2cmdline(argv)]
    return run(argv, what, env=env, timeout=timeout)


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


def find_build_tools(sdk: pathlib.Path) -> pathlib.Path:
    root = sdk / "build-tools"
    versions = sorted((p for p in root.iterdir() if p.is_dir()),
                      key=lambda p: version_key(p.name))
    if not versions:
        fail(f"no Android build-tools under {root}")
    for version in reversed(versions):
        if all((version / name).exists() or (version / f"{name}.exe").exists()
               or (version / f"{name}.bat").exists()
               for name in ("aapt2", "d8", "zipalign", "apksigner")):
            return version
    fail("Android build-tools has no complete aapt2/d8/zipalign/apksigner set")


def tool(base: pathlib.Path, name: str) -> pathlib.Path:
    for candidate in (base / name, base / f"{name}.exe", base / f"{name}.bat",
                      base / f"{name}.cmd"):
        if candidate.is_file():
            return candidate
    fail(f"missing Android build tool: {base / name}")


def find_java_tool(name: str) -> pathlib.Path:
    java_home = os.environ.get("JAVA_HOME")
    if java_home:
        candidate = pathlib.Path(java_home) / "bin" / (
            name + (".exe" if os.name == "nt" else ""))
        if candidate.is_file():
            return candidate
    found = shutil.which(name)
    if not found:
        fail(f"missing Java tool: {name} (set JAVA_HOME or PATH)")
    return pathlib.Path(found)


def generate_keystore(keytool: pathlib.Path, keystore: pathlib.Path,
                      env: dict[str, str]) -> None:
    run_tool([
        keytool, "-genkeypair",
        "-keystore", keystore,
        "-storetype", "PKCS12",
        "-storepass:env", "CMINUS_ANDROID_KS_PASS",
        "-keypass:env", "CMINUS_ANDROID_KEY_PASS",
        "-alias", KEY_ALIAS,
        "-keyalg", "RSA",
        "-keysize", "2048",
        "-validity", "10000",
        "-dname", KEY_DNAME,
    ], "generate temporary release keystore", env=env, timeout=120)


def expected_certificate(keytool: pathlib.Path, keystore: pathlib.Path,
                         env: dict[str, str]) -> tuple[str, str]:
    exported = run_tool([
        keytool, "-exportcert", "-rfc",
        "-alias", KEY_ALIAS,
        "-keystore", keystore,
        "-storepass:env", "CMINUS_ANDROID_KS_PASS",
    ], "export temporary release certificate", env=env, timeout=120)
    match = re.search(r"-----BEGIN CERTIFICATE-----(.*?)-----END CERTIFICATE-----",
                      exported.stdout or "", re.S)
    if not match:
        fail("keytool did not export the temporary release certificate")
    try:
        der = base64.b64decode("".join(match.group(1).split()))
    except Exception as error:
        fail(f"cannot decode temporary release certificate: {error}")
    fingerprint = hashlib.sha256(der).hexdigest()

    listing = run_tool([
        keytool, "-J-Duser.language=en", "-J-Duser.country=US",
        "-list", "-v",
        "-alias", KEY_ALIAS,
        "-keystore", keystore,
        "-storepass:env", "CMINUS_ANDROID_KS_PASS",
    ], "read temporary release certificate", env=env, timeout=120)
    owner = None
    for line in (listing.stdout or "").splitlines():
        match = re.match(r"^Owner:\s*(.+?)\s*$", line)
        if match:
            owner = match.group(1)
            break
    if not owner:
        fail("keytool did not report the temporary release certificate owner")
    return owner, fingerprint


def verify_apk(apksigner: pathlib.Path, apk: pathlib.Path,
               expected_dn: str, expected_fingerprint: str) -> str:
    result = run_tool([
        apksigner, "verify", "--verbose", "--print-certs", apk,
    ], "verify release-signed APK")
    output = (result.stdout or "") + (result.stderr or "")

    for scheme in ("v2", "v3"):
        match = re.search(
            rf"^Verified using {scheme} scheme \(APK Signature Scheme {scheme}\): (true|false)$",
            output, re.M)
        if not match or match.group(1) != "true":
            fail(f"release-signed APK is not verified with the {scheme} signature scheme")

    if re.search(r"^Number of signers:\s*1\s*$", output, re.M) is None:
        fail("release-signed APK does not report exactly one signer")
    # Older build-tools print "Signer #1 certificate DN:"; 37.0.0 prints
    # "V3.0 Signer: certificate DN:" (and "V3.1 Signer #1:" when needed).
    signer = r"(?:V[\d.]+ )?Signer(?: #\d+)?"
    dn = re.search(rf"^{signer}:? certificate DN:\s*(.+?)\s*$", output, re.M)
    digest = re.search(
        rf"^{signer}:? certificate SHA-256 digest:\s*([0-9a-fA-F:]+)\s*$",
        output, re.M)
    if not dn or not digest:
        print(output, file=sys.stderr, end="" if output.endswith("\n") else "\n")
        fail("apksigner did not report the signer certificate DN and SHA-256 digest")
    if re.sub(r"\s+", " ", dn.group(1)).strip() != re.sub(
            r"\s+", " ", expected_dn).strip():
        fail(
            "APK signer DN does not match the temporary release key: "
            f"{dn.group(1)!r} != {expected_dn!r}"
        )
    actual_fingerprint = digest.group(1).replace(":", "").lower()
    if actual_fingerprint != expected_fingerprint.lower():
        fail(
            "APK signer SHA-256 does not match the temporary release key: "
            f"{actual_fingerprint} != {expected_fingerprint.lower()}"
        )
    return output


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", default="c--", help="c-- compiler executable")
    parser.add_argument("--source", default="test/ci/mobile_smoke.c--",
                        type=pathlib.Path, help="C-- source file")
    parser.add_argument("--arch", choices=("arm64", "x86_64"), default="arm64",
                        help="ABI to sign and verify (default: arm64)")
    parser.add_argument("--output", type=pathlib.Path,
                        help="keep the signed APK at this path (default: temporary directory)")
    parser.add_argument("--android-home", help="Android SDK path")
    parser.add_argument("--package", default="org.cminus.signingsmoke",
                        help="Android application id")
    parser.add_argument("--label", default="C-- Signing Smoke",
                        help="application label")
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
    build_tools = find_build_tools(sdk)
    apksigner = tool(build_tools, "apksigner")
    keytool = find_java_tool("keytool")

    with tempfile.TemporaryDirectory(prefix="cminus-android-signing-") as temporary:
        temp = pathlib.Path(temporary)
        keystore = temp / "release.keystore"
        env = os.environ.copy()
        env["CMINUS_ANDROID_KS_PASS"] = secrets.token_hex(24)
        env["CMINUS_ANDROID_KEY_PASS"] = env["CMINUS_ANDROID_KS_PASS"]
        generate_keystore(keytool, keystore, env)
        expected_dn, expected_fingerprint = expected_certificate(
            keytool, keystore, env)

        apk = args.output.resolve() if args.output else temp / "android-signed-smoke.apk"
        project = temp / "project"
        project.mkdir()
        app_source = project / "app.c--"
        shutil.copy(source, app_source)
        (project / "config.json").write_text(json.dumps({
            "package": {
                "id": args.package,
                "label": args.label,
                "android": {
                    "keystore": str(keystore),
                    "keyAlias": KEY_ALIAS,
                },
            }
        }, indent=2) + "\n", encoding="utf-8")
        env["ANDROID_HOME"] = str(sdk)
        result = run([
            compiler,
            "--type=app", "--platform=android", f"--arch={args.arch}",
            "--no-debug-info",
            str(app_source), "-o", str(apk),
        ], "build release-signed APK", env=env, timeout=900)
        if "signing: release keystore" not in (result.stdout or ""):
            fail("c-- did not report release-keystore signing")
        if result.stdout:
            print(result.stdout, end="")

        abi = ABI_BY_ARCH[args.arch]
        with zipfile.ZipFile(apk) as archive:
            names = set(archive.namelist())
        if f"lib/{abi}/libcminus_program.so" not in names:
            fail(f"signed APK has no lib/{abi}/libcminus_program.so")
        other_abi = "x86_64" if abi == "arm64-v8a" else "arm64-v8a"
        if f"lib/{other_abi}/libcminus_program.so" in names:
            fail(f"signed APK unexpectedly contains lib/{other_abi}/libcminus_program.so")

        verify_apk(apksigner, apk, expected_dn, expected_fingerprint)
        print(f"  signer DN: {expected_dn}")
        print(f"  certificate SHA-256: {expected_fingerprint}")
        print("  signature schemes: v2=true, v3=true")
        print("PASS: release-signed Android APK verified with apksigner and temporary key")


if __name__ == "__main__":
    main()

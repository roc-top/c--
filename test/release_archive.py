#!/usr/bin/env python3
"""Deterministic release archive and checksum manifest regression."""
from __future__ import annotations

import argparse
import hashlib
import os
import pathlib
import stat
import subprocess
import sys
import tarfile
import tempfile
import zipfile


def run(command, cwd):
    result = subprocess.run(command, cwd=cwd, stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE, text=True, timeout=60)
    if result.returncode != 0:
        raise AssertionError(
            f"command failed ({result.returncode}): {' '.join(map(str, command))}\n"
            f"{result.stdout}{result.stderr}"
        )
    return result


def file_hashes(directory: pathlib.Path):
    return {path.name: hashlib.sha256(path.read_bytes()).hexdigest()
            for path in sorted(directory.iterdir()) if path.is_file()}


def parse_manifest(path: pathlib.Path):
    entries = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        digest, name = line.split("  ", 1)
        entries[name] = digest
    return entries


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--script", type=pathlib.Path, required=True)
    args = parser.parse_args()
    script = args.script.resolve()
    if not script.is_file():
        parser.error(f"release script not found: {script}")

    with tempfile.TemporaryDirectory(prefix="cminus-release-") as scratch:
        root = pathlib.Path(scratch)
        stage = root / "stage"
        (stage / "bin").mkdir(parents=True)
        (stage / "std" / "sub").mkdir(parents=True)
        (stage / "bin" / "c--.exe").write_text("#!/bin/sh\n", encoding="utf-8")
        os.chmod(stage / "bin" / "c--.exe", 0o755)
        (stage / "bin" / "tool.exe").write_bytes(b"MZ" + b"x" * 64)
        (stage / "std" / "a.c--").write_text("int main() { return 0; }\n", encoding="utf-8")
        (stage / "std" / "sub" / "b.c--").write_text("int b;\n", encoding="utf-8")

        command = [
            sys.executable, str(script),
            "--input", str(stage),
            "--name", "cminus-test",
            "--version", "1.2.3",
            "--platform", "test",
            "--epoch", "1700000000",
        ]
        first, second = root / "first", root / "second"
        run(command + ["--output", str(first)], root)
        run(command + ["--output", str(second)], root)
        hashes_first = file_hashes(first)
        hashes_second = file_hashes(second)
        if hashes_first != hashes_second:
            raise AssertionError(
                f"release archives are not reproducible:\n{hashes_first}\n{hashes_second}"
            )
        for name in ("cminus-test.tar.gz", "cminus-test.zip"):
            if name not in hashes_first:
                raise AssertionError(f"missing archive: {name}")

        manifest = parse_manifest(first / "SHA256SUMS")
        if set(manifest) != {"cminus-test.tar.gz", "cminus-test.zip"}:
            raise AssertionError(f"unexpected manifest entries: {manifest}")
        for name, digest in manifest.items():
            if hashes_first[name] != digest:
                raise AssertionError(f"manifest digest mismatch for {name}")

        with tarfile.open(first / "cminus-test.tar.gz") as archive:
            entries = {member.name: member for member in archive.getmembers()}
            for name in ("cminus-test/bin/c--.exe", "cminus-test/bin/tool.exe"):
                if name not in entries:
                    raise AssertionError(f"missing tar entry: {name}")
                info = entries[name]
                if info.mtime != 1700000000 or info.uid != 0 or info.gid != 0:
                    raise AssertionError(f"tar metadata was not normalized: {info}")
            if not entries["cminus-test/bin/c--.exe"].mode & stat.S_IXUSR:
                raise AssertionError("tar lost the executable bit")
            if entries["cminus-test/bin/tool.exe"].mode & stat.S_IXUSR == 0:
                raise AssertionError("tar lost the .exe executable bit")

        with zipfile.ZipFile(first / "cminus-test.zip") as archive:
            names = set(archive.namelist())
            if "cminus-test/std/sub/b.c--" not in names:
                raise AssertionError(f"missing zip entry: {names}")
            info = archive.getinfo("cminus-test/bin/c--.exe")
            if not (info.external_attr >> 16) & stat.S_IXUSR:
                raise AssertionError("zip lost the executable bit")

        hook = root / "sign.py"
        hook.write_text(
            "import pathlib, sys\n"
            "for name in sys.argv[1:]:\n"
            "    path = pathlib.Path(name)\n"
            "    (path.parent / (path.name + '.sig')).write_bytes(b'sig:' + path.name.encode())\n",
            encoding="utf-8",
        )
        signed = root / "signed"
        run(command + ["--output", str(signed), "--formats", "zip",
                       "--sign-hook", str(hook)], root)
        if not (signed / "cminus-test.zip.sig").is_file():
            raise AssertionError("signing hook did not create the sidecar")
        signed_manifest = parse_manifest(signed / "SHA256SUMS")
        if "cminus-test.zip.sig" not in signed_manifest:
            raise AssertionError(f"manifest did not include the sidecar: {signed_manifest}")
        if hashlib.sha256((signed / "cminus-test.zip.sig").read_bytes()).hexdigest() != \
                signed_manifest["cminus-test.zip.sig"]:
            raise AssertionError("manifest digest mismatch for the sidecar")

    print("release archive checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())

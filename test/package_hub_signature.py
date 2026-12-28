#!/usr/bin/env python3
"""Remote Hub transport and manifest-signature regression.

Uses file:// (and a local HTTP server for the explicit insecure opt-in) so the
test needs no external registry.  The same RSA key signs each manifest; the
compiler must verify the detached signature before parsing it or trusting the
archive digest.
"""
from __future__ import annotations

import argparse
import functools
import hashlib
import http.server
import json
import os
import pathlib
import shutil
import subprocess
import sys
import tarfile
import tempfile
import threading


class QuietHandler(http.server.SimpleHTTPRequestHandler):
    def log_message(self, fmt, *args):
        pass


def run(args, cwd, env, timeout=30):
    return subprocess.run(args, cwd=cwd, env=env, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True, encoding="utf-8",
                          errors="replace", timeout=timeout)


def make_keypair(openssl: str, root: pathlib.Path):
    private = root / "hub-private.pem"
    public = root / "hub-public.pem"
    subprocess.run([openssl, "genpkey", "-algorithm", "RSA",
                    "-pkeyopt", "rsa_keygen_bits:2048", "-out", str(private)],
                   check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    subprocess.run([openssl, "pkey", "-in", str(private), "-pubout", "-out", str(public)],
                   check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return private, public


def write_manifest(openssl: str, private: pathlib.Path, manifest: pathlib.Path):
    manifest.parent.mkdir(parents=True, exist_ok=True)
    manifest.write_text(json.dumps({
        "name": "dep",
        "version": "1.2.3",
        "archive": "archives/dep-1.2.3.tar.gz",
        "sha256": hashlib.sha256((manifest.parents[2] / "archives/dep-1.2.3.tar.gz").read_bytes()).hexdigest(),
    }, ensure_ascii=False, separators=(",", ":")))
    subprocess.run([openssl, "dgst", "-sha256", "-sign", str(private),
                    "-out", str(manifest) + ".sig", str(manifest)],
                   check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def make_remote(openssl: str, private: pathlib.Path, root: pathlib.Path):
    remote = root / "remote"
    (remote / "archives").mkdir(parents=True)
    (remote / "packages" / "dep").mkdir(parents=True)
    pkg = root / "package"
    pkg.mkdir()
    (pkg / "ops.c--").write_text("public int answer() { return 42; }\n")
    (pkg / "config.json").write_text("{}\n")
    archive = remote / "archives" / "dep-1.2.3.tar.gz"
    with tarfile.open(archive, "w:gz") as tar:
        tar.add(pkg / "ops.c--", arcname="ops.c--")
        tar.add(pkg / "config.json", arcname="config.json")
    manifest = remote / "packages" / "dep" / "1.2.3.json"
    write_manifest(openssl, private, manifest)
    return remote, manifest


def make_project(root: pathlib.Path, name: str):
    project = root / name
    (project).mkdir(parents=True)
    (project / "main.c--").write_text(
        "import @dep.ops {answer};\nint main() { return answer() - 42; }\n")
    (project / "config.json").write_text(json.dumps({
        "defaultTarget": "app",
        "targets": {
            "app": {
                "entry": "main.c--",
                "args": "--check",
                "dependencies": {"dep": {"version": "1.2.3"}},
            }
        },
    }))
    return project


def base_env(hub_root: pathlib.Path, hub_url: str, public: pathlib.Path | None):
    env = os.environ.copy()
    for key in ("CMINUS_HUB_ROOT", "CMINUS_HUB_URL", "CMINUS_HUB_PUBKEY_FILE",
                "CMINUS_HUB_INSECURE_HTTP", "CMINUS_CACHE_DIR"):
        env.pop(key, None)
    env["CMINUS_HUB_ROOT"] = str(hub_root)
    env["CMINUS_HUB_URL"] = hub_url
    env["CMINUS_CACHE_DIR"] = str(hub_root / "cache")
    if public is not None:
        env["CMINUS_HUB_PUBKEY_FILE"] = str(public)
    return env


def expect_ok(compiler: pathlib.Path, project: pathlib.Path, env: dict):
    result = run([str(compiler), "build", "--config=config.json"], project, env)
    if result.returncode != 0:
        raise AssertionError(f"build failed: {result.stderr}\n{result.stdout}")
    return result


def expect_failure(compiler: pathlib.Path, project: pathlib.Path, env: dict, needle: str):
    result = run([str(compiler), "build", "--config=config.json"], project, env)
    text = result.stdout + result.stderr
    if result.returncode == 0 or needle not in text:
        raise AssertionError(
            f"expected failure containing {needle!r}, rc={result.returncode}\n{text}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", type=pathlib.Path, required=True)
    parser.add_argument("--openssl", default="openssl")
    args = parser.parse_args()
    compiler = args.compiler.resolve()
    if not compiler.is_file():
        parser.error(f"compiler not found: {compiler}")

    with tempfile.TemporaryDirectory(prefix="cminus-hub-sign-") as scratch:
        root = pathlib.Path(scratch)
        private, public = make_keypair(args.openssl, root)
        remote, manifest = make_remote(args.openssl, private, root)

        # Valid signed remote download through file://.
        project = make_project(root, "valid")
        hub = root / "hub-valid"
        result = expect_ok(compiler, project,
                           base_env(hub, remote.as_uri(), public))
        installed = hub / "dep" / "1.2.3" / "ops.c--"
        if not installed.is_file():
            raise AssertionError(f"package was not installed: {installed}\n{result.stderr}")

        # A modified manifest no longer verifies.
        tampered = make_project(root, "bad-manifest")
        manifest.write_text(manifest.read_text() + " ")
        expect_failure(compiler, tampered,
                       base_env(root / "hub-bad-manifest", remote.as_uri(), public),
                       "签名校验失败")

        # Recreate the valid manifest/archive, then tamper the archive: manifest
        # signature remains valid, but its archive SHA-256 must reject the file.
        remote2, _ = make_remote(args.openssl, private, root / "tamper-frame")
        archive = remote2 / "archives" / "dep-1.2.3.tar.gz"
        archive.write_bytes(archive.read_bytes() + b"\0")
        bad_archive = make_project(root, "bad-archive")
        expect_failure(compiler, bad_archive,
                       base_env(root / "hub-bad-archive", remote2.as_uri(), public),
                       "SHA-256")

        # HTTPS is required unless the explicit test-only override is set.
        http_project = make_project(root, "http-rejected")
        expect_failure(compiler, http_project,
                       base_env(root / "hub-http", "http://127.0.0.1:1", public),
                       "HTTPS")

        # Missing trust anchor must fail closed, not skip verification.
        no_key = make_project(root, "no-key")
        expect_failure(compiler, no_key,
                       base_env(root / "hub-no-key", remote.as_uri(), None),
                       "受信任公钥")

        # The explicit insecure override still verifies the manifest signature.
        remote3, _ = make_remote(args.openssl, private, root / "http-frame")
        server = http.server.ThreadingHTTPServer(
            ("127.0.0.1", 0),
            functools.partial(QuietHandler, directory=str(remote3)))
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            insecure = make_project(root, "http-signed")
            env = base_env(root / "hub-http-signed",
                           f"http://127.0.0.1:{server.server_address[1]}", public)
            env["CMINUS_HUB_INSECURE_HTTP"] = "1"
            expect_ok(compiler, insecure, env)
        finally:
            server.shutdown()
            server.server_close()

        print("package hub signature checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())

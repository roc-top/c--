#!/usr/bin/env python3
"""Create deterministic release archives and a SHA-256 checksum manifest.

The staged installation directory is packed below a single top-level directory
named after ``--name``.  Entry order, timestamps, ownership and permissions are
normalized so repeated runs over identical input produce identical archives.
The optional signing hook is an executable or a .py script; it receives the
archive paths as arguments and may write sidecar signature files next to them.
No key material or signing identity is stored in this script or the repository.
"""
from __future__ import annotations

import argparse
import gzip
import hashlib
import os
import pathlib
import subprocess
import sys
import tarfile
import time
import zipfile

# ZIP cannot represent timestamps before 1980; use the same floor for archives
# created without SOURCE_DATE_EPOCH so the output stays stable.
ZIP_MIN_EPOCH = 315532800  # 1980-01-01T00:00:00Z

SUPPORTED_FORMATS = {
    "zip": "zip",
    "tar.gz": "tar.gz",
    "tgz": "tgz",
}


def parse_formats(value: str) -> list[str]:
    formats = []
    for item in value.split(","):
        item = item.strip().lower()
        if not item:
            continue
        if item not in SUPPORTED_FORMATS:
            raise argparse.ArgumentTypeError(
                f"unsupported archive format {item!r}; expected zip, tar.gz or tgz"
            )
        if item not in formats:
            formats.append(item)
    if not formats:
        raise argparse.ArgumentTypeError("at least one archive format is required")
    return formats


def remove_if_exists(path: pathlib.Path) -> None:
    try:
        path.unlink()
    except FileNotFoundError:
        pass


def entry_mode(path: pathlib.Path, relative: str) -> int:
    # Keep only the executable bit distinctions users need for installed tools.
    executable = bool(path.stat().st_mode & 0o111)
    if not executable and relative.lower().endswith((".exe", ".bat", ".cmd")):
        executable = True
    return 0o755 if executable else 0o644


def collect_entries(input_dir: pathlib.Path):
    """Return (relative path, directory?, file path, mode) entries in stable order."""
    entries = []
    if not input_dir.is_dir():
        raise SystemExit(f"release input is not a directory: {input_dir}")
    for root, dirs, files in os.walk(input_dir, followlinks=False):
        dirs.sort()
        files.sort()
        root_path = pathlib.Path(root)
        rel_root = root_path.relative_to(input_dir)
        for name in dirs:
            path = root_path / name
            rel = (rel_root / name).as_posix()
            if path.is_symlink():
                raise SystemExit(f"release input contains a symlink: {path}")
            entries.append((rel, True, path, 0o755))
        for name in files:
            path = root_path / name
            rel = (rel_root / name).as_posix()
            if path.is_symlink():
                raise SystemExit(f"release input contains a symlink: {path}")
            entries.append((rel, False, path, entry_mode(path, name)))
    entries.sort(key=lambda item: item[0])
    if not entries:
        raise SystemExit(f"release input is empty: {input_dir}")
    return entries


def write_tar_gz(target: pathlib.Path, top_name: str, entries, epoch: int, level: int) -> None:
    with open(target, "wb") as raw:
        with gzip.GzipFile(filename="", mode="wb", fileobj=raw, mtime=max(epoch, 0),
                           compresslevel=level) as compressed:
            with tarfile.open(fileobj=compressed, mode="w", format=tarfile.PAX_FORMAT) as archive:
                def add_directory(name: str) -> None:
                    info = tarfile.TarInfo(name=name)
                    info.type = tarfile.DIRTYPE
                    info.mode = 0o755
                    info.mtime = epoch
                    info.uid = 0
                    info.gid = 0
                    info.uname = ""
                    info.gname = ""
                    archive.addfile(info)

                add_directory(top_name)
                for relative, is_dir, path, mode in entries:
                    archive_name = f"{top_name}/{relative}"
                    if is_dir:
                        add_directory(archive_name)
                        continue
                    info = tarfile.TarInfo(name=archive_name)
                    info.type = tarfile.REGTYPE
                    info.mode = mode
                    info.mtime = epoch
                    info.uid = 0
                    info.gid = 0
                    info.uname = ""
                    info.gname = ""
                    with open(path, "rb") as source:
                        info.size = os.fstat(source.fileno()).st_size
                        archive.addfile(info, source)


def write_zip(target: pathlib.Path, top_name: str, entries, epoch: int, level: int) -> None:
    stamp = time.gmtime(max(epoch, ZIP_MIN_EPOCH))
    date_time = (max(stamp.tm_year, 1980), stamp.tm_mon, stamp.tm_mday,
                 stamp.tm_hour, stamp.tm_min, stamp.tm_sec)

    def make_info(name: str, mode: int, directory: bool) -> zipfile.ZipInfo:
        info = zipfile.ZipInfo(name + ("/" if directory else ""), date_time=date_time)
        # Use Unix attributes on every host so archives are equal across hosts.
        info.create_system = 3
        info.external_attr = ((0o040000 | mode) if directory else (0o100000 | mode)) << 16
        if directory:
            info.external_attr |= 0x10
            info.compress_type = zipfile.ZIP_STORED
        else:
            info.compress_type = zipfile.ZIP_DEFLATED
        return info

    with zipfile.ZipFile(target, "w", compression=zipfile.ZIP_DEFLATED,
                         compresslevel=level, allowZip64=True) as archive:
        archive.writestr(make_info(top_name, 0o755, True), b"")
        for relative, is_dir, path, mode in entries:
            archive_name = f"{top_name}/{relative}"
            if is_dir:
                archive.writestr(make_info(archive_name, 0o755, True), b"")
                continue
            info = make_info(archive_name, mode, False)
            with open(path, "rb") as source:
                data = source.read()
            archive.writestr(info, data, compress_type=zipfile.ZIP_DEFLATED,
                             compresslevel=level)


def invoke_hook(hook: str, artifacts, env: dict[str, str]) -> None:
    args = [str(path) for path in artifacts]
    if hook.lower().endswith(".py"):
        command = [sys.executable, hook, *args]
    elif os.name == "nt" and hook.lower().endswith((".bat", ".cmd")):
        command = ["cmd.exe", "/c", hook, *args]
    else:
        command = [hook, *args]
    try:
        subprocess.run(command, check=True, env=env)
    except OSError as error:
        raise SystemExit(f"could not run signing hook {hook!r}: {error}") from error
    except subprocess.CalledProcessError as error:
        raise SystemExit(f"signing hook {hook!r} failed with exit code {error.returncode}") from error


def checksum_sidecars(output_dir: pathlib.Path, archives) -> list[pathlib.Path]:
    """Return archives plus sidecars such as <archive>.sig or <archive>.asc."""
    sidecars = list(archives)
    prefix = tuple(archive.name + "." for archive in archives)
    for path in output_dir.iterdir():
        if path.is_file() and path.name.startswith(prefix) and path not in sidecars:
            sidecars.append(path)
    return sorted(sidecars, key=lambda item: item.name)


def write_manifest(manifest: pathlib.Path, files) -> None:
    lines = []
    for path in sorted(files, key=lambda item: item.name):
        digest = hashlib.sha256()
        with open(path, "rb") as source:
            for chunk in iter(lambda: source.read(1024 * 1024), b""):
                digest.update(chunk)
        lines.append(f"{digest.hexdigest()}  {path.name}\n")
    manifest.write_text("".join(lines), encoding="utf-8", newline="\n")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input", required=True, type=pathlib.Path,
                        help="staged installation directory to package")
    parser.add_argument("--name", required=True,
                        help="top-level directory name and archive base name")
    parser.add_argument("--version", default=os.environ.get("CMINUS_VERSION", "0.0.0"))
    parser.add_argument("--platform", default=sys.platform)
    parser.add_argument("--output", required=True, type=pathlib.Path,
                        help="directory that receives the archives and manifest")
    parser.add_argument("--formats", type=parse_formats, default=parse_formats("tar.gz,zip"),
                        help="comma-separated archive formats (default: tar.gz,zip)")
    parser.add_argument("--compression-level", type=int, default=9,
                        help="deflate level from 1 to 9 (default: 9)")
    parser.add_argument("--epoch", type=int, default=None,
                        help="timestamp applied to every entry; defaults to SOURCE_DATE_EPOCH or 0")
    parser.add_argument("--manifest-name", default="SHA256SUMS")
    parser.add_argument("--sign-hook", default=os.environ.get("CMINUS_RELEASE_SIGN_HOOK", ""),
                        help="executable or .py script invoked with the archive paths")
    parser.add_argument("--sign-manifest", action="store_true",
                        help="invoke the signing hook again with the checksum manifest")
    args = parser.parse_args()

    if not 1 <= args.compression_level <= 9:
        parser.error("--compression-level must be between 1 and 9")
    if not args.name or os.sep in args.name or "/" in args.name:
        parser.error("--name must be a single path component")
    if args.epoch is None:
        raw_epoch = os.environ.get("SOURCE_DATE_EPOCH", "")
        try:
            args.epoch = int(raw_epoch) if raw_epoch else 0
        except ValueError:
            parser.error(f"SOURCE_DATE_EPOCH is not an integer: {raw_epoch!r}")

    input_dir = args.input.resolve()
    output_dir = args.output.resolve()
    output_dir.mkdir(parents=True, exist_ok=True)

    entries = collect_entries(input_dir)
    archive_paths = [output_dir / f"{args.name}.{SUPPORTED_FORMATS[fmt]}"
                     for fmt in args.formats]
    for archive in archive_paths:
        remove_if_exists(archive)

    for fmt, archive in zip(args.formats, archive_paths):
        if fmt == "zip":
            write_zip(archive, args.name, entries, args.epoch, args.compression_level)
        else:
            write_tar_gz(archive, args.name, entries, args.epoch, args.compression_level)

    env = os.environ.copy()
    env["CMINUS_RELEASE_NAME"] = args.name
    env["CMINUS_RELEASE_VERSION"] = str(args.version)
    env["CMINUS_RELEASE_PLATFORM"] = str(args.platform)
    if args.sign_hook:
        invoke_hook(args.sign_hook, archive_paths, env)

    manifest = output_dir / args.manifest_name
    remove_if_exists(manifest)
    write_manifest(manifest, checksum_sidecars(output_dir, archive_paths))
    if args.sign_hook and args.sign_manifest:
        invoke_hook(args.sign_hook, [manifest], env)

    for archive in archive_paths:
        print(f"created {archive}")
    print(f"created {manifest}")
    return 0


if __name__ == "__main__":
    sys.exit(main())

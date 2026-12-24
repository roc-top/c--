#!/usr/bin/env python3
"""Config/cminus.lock JSON parsing must reject deep nesting cleanly."""
from __future__ import annotations
import argparse
import json
import pathlib
import subprocess
import sys
import tempfile


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", type=pathlib.Path, required=True)
    args = parser.parse_args()
    compiler = args.compiler.resolve()
    if not compiler.is_file():
        parser.error(f"compiler not found: {compiler}")
    with tempfile.TemporaryDirectory(prefix="cminus-json-depth-") as scratch:
        root = pathlib.Path(scratch)
        (root / "main.c--").write_text("int main() { return 0; }\n")
        # 100k nested arrays used to recurse until the compiler's stack overflowed.
        nested = "[" * 100000 + "]" * 100000
        (root / "config.json").write_text(
            '{"defaultTarget":"app","targets":{"app":{"entry":"main.c--",'
            '"args":"--check","blob":' + nested + "}}}")
        result = subprocess.run([str(compiler), "build", "--config=config.json"],
                                cwd=root, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                text=True, encoding="utf-8", errors="replace", timeout=60)
        text = result.stdout + result.stderr
        if result.returncode == 0 or "嵌套层数超过上限" not in text:
            print(f"unexpected result rc={result.returncode}\n{text}", file=sys.stderr)
            return 1
        print("json depth limit checked")
    return 0


if __name__ == "__main__":
    sys.exit(main())

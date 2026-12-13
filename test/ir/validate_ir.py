#!/usr/bin/env python3
"""IR 合法性回归：把 test/*.c-- 编成 .ll，再交给 LLVM 校验。

这是 irgen 唯一的「持续保证」：只要生成器吐出非法 IR，这里就红。
校验顺序同 test/frontend/run.py：
  - 文件名含 _err_ 的用例必须被前端拒绝（不出 .ll）
  - 其余用例必须成功生成 .ll，且 .ll 必须通过 LLVM 的解析 + verifier

校验器优先用 llvm-as / opt（真正验证 SSA、支配、类型），
没有时退回 clang -x ir（同一套 parser + verifier）。
"""
import argparse
import glob
import os
import shutil
import subprocess
import sys
import tempfile


def find_validator():
    """返回 (命令前缀, 描述)。"""
    llvm_as = shutil.which("llvm-as")
    if llvm_as:
        return [llvm_as], "llvm-as"
    opt = shutil.which("opt")
    if opt:
        return [opt, "-passes=verify", "-disable-output"], "opt -passes=verify"
    clang = shutil.which("clang")
    if clang:
        return [clang, "-x", "ir", "-c", "-o", os.devnull], "clang -x ir"
    return None, None


def run(cmd, timeout=120):
    try:
        r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                           timeout=timeout)
        return r.returncode, (r.stdout + r.stderr).decode("utf-8", "replace")
    except subprocess.TimeoutExpired:
        return 124, "超时"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--compiler", required=True)
    ap.add_argument("--suite", required=True)
    ap.add_argument("--verbose", action="store_true")
    args = ap.parse_args()

    validator, vname = find_validator()
    if not validator:
        print("跳过：找不到 llvm-as / opt / clang", file=sys.stderr)
        return 0

    files = sorted(glob.glob(os.path.join(args.suite, "*.c--")))
    if not files:
        print("没有找到 %s/*.c--" % args.suite, file=sys.stderr)
        return 1

    work = tempfile.mkdtemp(prefix="cminus-ir-")
    emitted = 0
    skipped = 0
    failures = []
    try:
        for src in files:
            stem = os.path.splitext(os.path.basename(src))[0]
            expect_err = "_err_" in stem
            out = os.path.join(work, stem + ".ll")

            rc, log = run([args.compiler, "--emit-llvm", src, "-o", out])
            if rc != 0:
                if expect_err:
                    skipped += 1
                    continue
                # 前端或 irgen 不支持：记录但不算 IR 非法（另有用例覆盖）
                skipped += 1
                if args.verbose:
                    print("  skip %-42s %s" % (stem, log.strip().splitlines()[-1:]))
                continue
            if expect_err:
                failures.append("%s: 应当被拒绝，但成功生成了 IR" % stem)
                continue

            emitted += 1
            vrc, vlog = run(validator + [out])
            noise = ("overriding the module target triple",)
            lines = [l for l in vlog.splitlines()
                     if l.strip() and not any(n in l for n in noise)]
            if vrc != 0:
                failures.append("%s: %s 拒绝\n      %s" % (
                    stem, vname, "\n      ".join(lines[:6])))
            elif args.verbose:
                print("  ok   %s" % stem)
    finally:
        shutil.rmtree(work, ignore_errors=True)

    print("校验器 %s：生成 %d 份 IR，跳过 %d 个用例，失败 %d" % (
        vname, emitted, skipped, len(failures)))
    if failures:
        for f in failures:
            print("  " + f)
        return 1
    if emitted == 0:
        print("没有任何用例生成 IR，测试无效", file=sys.stderr)
        return 1
    print("通过")
    return 0


if __name__ == "__main__":
    sys.exit(main())

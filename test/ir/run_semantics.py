#!/usr/bin/env python3
"""IR 语义回归：把 .c-- 编成 .ll，用最小运行时桩链接并真正运行。

这一步比 validate_ir.py 更强：
  - validate_ir.py 只证明「IR 合法」（LLVM 的 parser + verifier 接受）
  - 本脚本证明「IR 语义正确」（真的跑出预期结果）

运行时桩（runtime_stubs.c）只实现 cm_alloc / cm_panic / cm_str_* 等
被生成代码调用的那部分 ABI，不依赖真实运行时，也不经过任何后端。
所以它能独立地验证 irgen 的正确性。

用例格式：文件首行 `// EXPECT: <一行标准输出>`。
"""
import argparse
import glob
import os
import re
import shutil
import subprocess
import sys
import tempfile


def read_expect(path):
    """读期望输出。多行用续行写：第一行 `// EXPECT: x`，后续 `//   y`。"""
    out = None
    with open(path, encoding="utf-8") as f:
        for line in f:
            line = line.rstrip("\n")
            m = re.match(r"//\s*EXPECT:\s?(.*)$", line)
            if m:
                out = [m.group(1)]
                continue
            if out is not None and re.match(r"//\s{2,}\S", line):
                out.append(re.sub(r"^//\s{3}", "", line))
                continue
            if out is not None:
                break
    return None if out is None else "\n".join(out)


def run(cmd, timeout=120, cwd=None):
    try:
        r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                           timeout=timeout, cwd=cwd)
        return r.returncode, r.stdout.decode("utf-8", "replace"), \
            r.stderr.decode("utf-8", "replace")
    except subprocess.TimeoutExpired:
        return 124, "", "超时"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--compiler", required=True)
    ap.add_argument("--suite", required=True)
    ap.add_argument("--stubs", required=True)
    ap.add_argument("--clang", default="")
    args = ap.parse_args()

    clang = args.clang or shutil.which("clang")
    if not clang:
        print("跳过：找不到 clang", file=sys.stderr)
        return 0

    files = sorted(glob.glob(os.path.join(args.suite, "*.c--")))
    if not files:
        print("没有找到 %s/*.c--" % args.suite, file=sys.stderr)
        return 1

    work = tempfile.mkdtemp(prefix="cminus-irsem-")
    passed = 0
    failures = []
    try:
        for src in files:
            stem = os.path.splitext(os.path.basename(src))[0]
            want = read_expect(src)
            if want is None:
                failures.append("%s: 缺少 // EXPECT: 行" % stem)
                continue
            ll = os.path.join(work, stem + ".ll")
            obj = os.path.join(work, stem + ".o")
            exe = os.path.join(work, stem)

            rc, out, err = run([args.compiler, "--emit-llvm", src, "-o", ll])
            if rc != 0:
                failures.append("%s: 生成 IR 失败: %s" % (stem, (err or out).strip().splitlines()[-1:]))
                continue

            # 同一份 IR 在 -O0 与 -O2 下都必须给出正确结果：
            # 后者顺带验证「LLVM 的优化不会改变我们 IR 的语义」。
            bad = None
            for opt in ("-O0", "-O2"):
                rc, out, err = run([clang, "-x", "ir", "-c", opt, "-o", obj, ll])
                if rc != 0:
                    bad = "%s: IR(%s) 非法: %s" % (stem, opt, err.strip().splitlines()[:3])
                    break
                rc, out, err = run([clang, obj, args.stubs, "-o", exe])
                if rc != 0:
                    bad = "%s: 链接失败: %s" % (stem, err.strip().splitlines()[:5])
                    break
                rc, out, err = run([exe])
                got = out.rstrip("\n")
                if rc != 0:
                    bad = "%s: 运行退出码 %d，stderr=%s" % (stem, rc, err.strip()[:200])
                    break
                if got != want:
                    bad = "%s(%s): 输出不符\n      期望: %r\n      实际: %r" % (stem, opt, want, got)
                    break
            if bad:
                failures.append(bad)
            else:
                passed += 1
    finally:
        shutil.rmtree(work, ignore_errors=True)

    print("IR 语义回归：%d 个用例通过，%d 个失败" % (passed, len(failures)))
    if failures:
        for f in failures:
            print("  " + f)
        return 1
    if passed == 0:
        print("没有任何用例通过，测试无效", file=sys.stderr)
        return 1
    print("通过")
    return 0


if __name__ == "__main__":
    sys.exit(main())

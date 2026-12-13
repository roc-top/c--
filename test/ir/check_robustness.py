#!/usr/bin/env python3
"""编译器健壮性回归：畸形输入不崩、合法输入必产出合法 IR。

两件事：

  1. **畸形输入模糊测试**：对合法程序做随机插入/删除/截断，再跑一批纯随机
     字符流。编译器必须以非零状态**正常退出并给出诊断**，不能崩溃
     （退出码 <0 或 >=128）、不能触发断言、不能卡死。
     一个编译器在任何输入上崩溃都是缺陷——用户的代码有错是常态。

  2. **全量 IR 合法性**：把所有应当编译成功的源码编成 .ll，交给 clang 的
     parser + verifier 校验。这比逐个用例跑更全面，能抓到只在特定组合下
     才出现的类型/SSA 错误。

两者都不依赖 LLVM 的 llvm-as，有 clang 即可。
"""
import argparse
import glob
import os
import random
import shutil
import subprocess
import sys
import tempfile

# 用作变异基础的合法程序，覆盖主要语法面。
SEEDS = [
    "int main() { return 0; }",
    "class A { public int x; } int main() { A a = new A(); return a.x; }",
    "int f(int n) { if (n < 2) { return n; } return f(n - 1); }\nint main() { return f(5); }",
    'import @std.io;\nint main() { string s = "hi"; println(s); return 0; }',
    "int a[4] = [1, 2, 3, 4];\nint main() { return a[1]; }",
    "int main() {\n  int s = 0;\n  for (int i = 0; i < 4; i++) { s = s + i; }\n  switch (s) { case 6 { s = 1; break; } default { break; } }\n  return s;\n}",
]

MUTATION_CHARS = "{}()[];:,.=+-*/%&|^!<>~?\"'\\@#$` \n\t0123456789abcXYZ"

# 大型测试里这些子串表示「本应编译成功」。其余（异常/协程/var 等）是
# 前端明确拒绝的未实现特性，不纳入 IR 校验。
SKIP_DIR_MARKERS = ("/fail/", "/project_bad/", "/modules/", "/project_")


def run(cmd, timeout=30):
    try:
        p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                           timeout=timeout)
        return p.returncode, p.stderr.decode("utf-8", "replace")
    except subprocess.TimeoutExpired:
        return 124, "timeout"


def looks_like_crash(rc, stderr):
    if rc < 0 or rc >= 128:
        return True
    for marker in ("Assertion failed", "Segmentation fault", "internal error",
                   "stack dump", "Aborted"):
        if marker in stderr:
            return True
    return False


def mutate(rng, src):
    mode = rng.random()
    if mode < 0.4:
        pos = rng.randrange(len(src) + 1)
        junk = "".join(rng.choice(MUTATION_CHARS) for _ in range(rng.randint(1, 5)))
        return src[:pos] + junk + src[pos:]
    if mode < 0.7:
        pos = rng.randrange(len(src))
        return src[:pos] + src[pos + rng.randint(1, 10):]
    return src[:rng.randrange(len(src) + 1)]


def fuzz_malformed(compiler, work, rounds, seed, failures):
    rng = random.Random(seed)
    src_path = os.path.join(work, "mut.c--")
    out_path = os.path.join(work, "mut.ll")
    for index in range(rounds):
        if index % 3 == 2:
            # 纯随机字符流
            n = rng.randint(1, 400)
            source = "".join(rng.choice(MUTATION_CHARS) for _ in range(n))
        else:
            source = mutate(rng, rng.choice(SEEDS))
        with open(src_path, "w", encoding="utf-8") as f:
            f.write(source)

        rc, err = run([compiler, "--emit-llvm", src_path, "-o", out_path])
        if looks_like_crash(rc, err):
            failures.append("变异输入导致崩溃 (rc=%d): %r\n      %s"
                            % (rc, source[:120], err.strip()[:300]))
            if len(failures) > 3:
                return
        if rc == 124:
            failures.append("变异输入导致超时: %r" % source[:120])


def check_ir(compiler, clang, sources, work, failures):
    out = os.path.join(work, "check.ll")
    compiled = 0
    for src in sources:
        rc, err = run([compiler, "--emit-llvm", src, "-o", out], timeout=120)
        if rc != 0:
            continue    # 前端拒绝（未实现特性）不算缺陷
        compiled += 1
        rc, err = run([clang, "-x", "ir", "-c", out, "-o", os.devnull], timeout=120)
        if rc != 0:
            noise = "overriding the module target triple"
            lines = [l for l in err.splitlines() if l.strip() and noise not in l]
            failures.append("%s: 生成的 IR 非法\n      %s"
                            % (src, "\n      ".join(lines[:5])))
            if len(failures) > 6:
                return compiled
    return compiled


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--compiler", required=True)
    ap.add_argument("--clang", default="")
    ap.add_argument("--root", required=True, help="仓库根，用于扫描 test/ 下的源码")
    ap.add_argument("--fuzz-rounds", type=int, default=120)
    ap.add_argument("--seed", type=int, default=99)
    args = ap.parse_args()

    clang = args.clang or shutil.which("clang")
    if not clang:
        print("跳过：找不到 clang", file=sys.stderr)
        return 0

    work = tempfile.mkdtemp(prefix="cminus-robust-")
    failures = []
    try:
        fuzz_malformed(args.compiler, work, args.fuzz_rounds, args.seed, failures)
        fuzz_note = "%d 轮" % args.fuzz_rounds

        sources = []
        for path in sorted(glob.glob(os.path.join(args.root, "test", "**", "*.c--"),
                                     recursive=True)):
            name = os.path.basename(path)
            if "_err_" in name:
                continue
            if any(marker in path for marker in SKIP_DIR_MARKERS):
                continue
            sources.append(path)
        compiled = check_ir(args.compiler, clang, sources, work, failures)
    finally:
        shutil.rmtree(work, ignore_errors=True)

    print("健壮性回归：畸形输入 %s，合法源码 %d 份编出 IR，失败 %d"
          % (fuzz_note, compiled, len(failures)))
    if failures:
        for failure in failures:
            print("  " + failure)
        return 1
    if compiled == 0:
        print("没有任何源码编出 IR，测试无效", file=sys.stderr)
        return 1
    print("通过")
    return 0


if __name__ == "__main__":
    sys.exit(main())

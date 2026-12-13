#!/usr/bin/env python3
"""字符串随机测试：以 Python 为参照实现，逐行比较标准输出。

字符串无法机械翻译成一份等值的 C 程序（C-- 的 string 是带长度的值类型，
拼接/切片/比较都走运行时），所以这里换一个参照物：Python 的 str。

生成的 C-- 程序只做这些可确定的行为：

  - 字面量拼接 `a ~ b`，与 Python 的 `a + b` 一致；
  - `.length` 与 Python 的 `len()` 一致（按字节，输入全是 ASCII）；
  - `s[lo:hi]` 与 Python 切片一致（越界截断、反向给空串）；
  - `==` / `!=` 与 Python 的字符串相等一致。

每行结果都打印出来，与 Python 逐行比对。这样失败时能看到具体是哪种行为不一致，
而不是只有一个退出码。
"""
import argparse
import os
import random
import shutil
import subprocess
import sys
import tempfile

ALPHABET = "abcdefghijklmnopqrstuvwxyz"


class Ref:
    """生成 C-- 源码，同时算出期望输出。"""

    def __init__(self, rng):
        self.rng = rng
        self.vars = []      # (变量名, Python 值)
        self.lines = []
        self.expected = []
        self.tmp = 0

    def fresh(self, p):
        self.tmp += 1
        return "%s%d" % (p, self.tmp)

    def literal(self):
        n = self.rng.randint(0, 6)
        return "".join(self.rng.choice(ALPHABET) for _ in range(n))

    def program(self):
        self.lines.append("import @std.io;")
        self.lines.append("int main() {")

        for _ in range(self.rng.randint(1, 3)):
            name = self.fresh("s")
            value = self.literal()
            self.vars.append((name, value))
            self.lines.append('    string %s = "%s";' % (name, value))

        for _ in range(self.rng.randint(4, 9)):
            kind = self.rng.random()
            if kind < 0.3 and self.vars:
                # 拼接：变量 ~ 字面量
                name, value = self.rng.choice(self.vars)
                lit = self.literal()
                tmp = self.fresh("t")
                self.lines.append('    string %s = %s ~ "%s";' % (tmp, name, lit))
                self.expected.append(value + lit)
                self.lines.append('    println(%s);' % tmp)
            elif kind < 0.5 and self.vars:
                # 长度
                name, value = self.rng.choice(self.vars)
                self.lines.append('    println(%s ~ "|" ~ %s.length);' % (name, name))
                self.expected.append("%s|%d" % (value, len(value)))
            elif kind < 0.75 and self.vars:
                # 切片
                name, value = self.rng.choice(self.vars)
                n = len(value)
                lo = self.rng.randint(0, n + 2)
                hi = self.rng.randint(0, n + 2)
                if self.rng.random() < 0.2:
                    lo = -1
                tmp = self.fresh("u")
                self.lines.append('    string %s = %s[%d:%d];' % (tmp, name, lo, hi))
                # 与语言一致：负数按 0，终点大于长度则截断，反向给空串。
                a = max(lo, 0)
                b = min(hi, n)
                self.expected.append((value[a:b] if b > a else "") + "|end")
                self.lines.append('    println(%s ~ "|end");' % tmp)
            else:
                # 相等比较
                if len(self.vars) >= 2 and self.rng.random() < 0.5:
                    a_name, a_val = self.rng.choice(self.vars)
                    b_name, b_val = self.rng.choice(self.vars)
                    expr = "%s == %s" % (a_name, b_name)
                    result = a_val == b_val
                else:
                    name, value = self.rng.choice(self.vars)
                    lit = self.literal()
                    expr = '%s == "%s"' % (name, lit)
                    result = value == lit
                self.lines.append('    println(%s ? "T" : "F");' % expr)
                self.expected.append("T" if result else "F")

        self.lines.append("    return 0;")
        self.lines.append("}")
        return "\n".join(self.lines) + "\n"


def run(cmd, timeout=60):
    try:
        p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                           timeout=timeout)
        return p.returncode, p.stdout.decode("utf-8", "replace"), \
            p.stderr.decode("utf-8", "replace")
    except subprocess.TimeoutExpired:
        return 124, "", "timeout"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--compiler", required=True)
    ap.add_argument("--stubs", required=True)
    ap.add_argument("--clang", default="")
    ap.add_argument("--count", type=int, default=40)
    ap.add_argument("--seed", type=int, default=2718)
    args = ap.parse_args()

    clang = args.clang or shutil.which("clang")
    if not clang:
        print("跳过：找不到 clang", file=sys.stderr)
        return 0

    work = tempfile.mkdtemp(prefix="cminus-fstr-")
    failures = []
    passed = rejected = 0
    try:
        for index in range(args.count):
            ref = Ref(random.Random(args.seed + index))
            source = ref.program()

            cm = os.path.join(work, "s%d.c--" % index)
            ll = os.path.join(work, "s%d.ll" % index)
            obj = os.path.join(work, "s%d.o" % index)
            exe = os.path.join(work, "s%d" % index)

            with open(cm, "w", encoding="utf-8") as f:
                f.write(source)

            rc, _, log = run([args.compiler, "--emit-llvm", cm, "-o", ll])
            if rc != 0:
                rejected += 1
                if os.environ.get("CMINUS_FUZZ_VERBOSE"):
                    print("[rejected] s%d\n%s\n%s" % (index, source, log[:400]))
                continue

            rc, _, log = run([clang, "-x", "ir", "-O0", "-c", ll, "-o", obj])
            if rc != 0:
                failures.append("s%d: IR 被 clang 拒绝: %s" % (index, log[:300]))
                continue
            rc, _, log = run([clang, obj, args.stubs, "-o", exe])
            if rc != 0:
                failures.append("s%d: 链接失败: %s" % (index, log[:300]))
                continue

            rc, out, err = run([exe])
            # 空字符串会打印成空行。不能用 rstrip 去掉尾部换行，
            # 否则程序输出末尾的空行会整体消失。只去掉最后那个终止换行。
            got = out.split("\n")
            if got and got[-1] == "":
                got.pop()
            want = ref.expected
            if rc != 0:
                failures.append("s%d: 运行退出码 %d, stderr=%s" % (index, rc, err[:300]))
            elif got != want:
                detail = []
                for i in range(max(len(got), len(want))):
                    g = got[i] if i < len(got) else "<缺失>"
                    w = want[i] if i < len(want) else "<多余>"
                    if g != w:
                        detail.append("    第 %d 行: 期望 %r，实际 %r" % (i + 1, w, g))
                failures.append("s%d: 输出不符\n%s\n%s" % (index, "\n".join(detail), source))
            else:
                passed += 1
    finally:
        shutil.rmtree(work, ignore_errors=True)

    print("字符串随机测试：通过 %d，失败 %d，被拒 %d（共 %d）"
          % (passed, len(failures), rejected, args.count))
    if failures:
        for failure in failures[:2]:
            print("  " + failure)
        return 1
    if passed == 0:
        print("没有任何程序跑通，测试无效", file=sys.stderr)
        return 1
    print("通过")
    return 0


if __name__ == "__main__":
    sys.exit(main())

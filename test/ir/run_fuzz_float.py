#!/usr/bin/env python3
"""浮点随机差分测试：与 clang 比较退出码。

浮点差分最容易变成「假阳性」——二进制浮点的结合顺序、扩展精度不同，
两边可能给出末位不同的结果。这里用两条规则把差异限制在可判定范围：

  1. 只使用**精确可表示**的十进制值：分母为 2 的幂（0.5、1.25、2.75 …）
     以及小整数。它们在 float / double 里都是精确的，四则运算在这些值上
     也是精确的（只要量级不大）。
  2. 最后把结果乘一个整数倍并截断成 int，避免用 == 比较浮点。

这样两边的结果必须逐位一致；一旦不一致，就是真的语义错误。
"""
import argparse
import os
import random
import shutil
import subprocess
import sys
import tempfile

# 分母为 2 的幂、分子是小整数的十进制写法：在二进制浮点里精确。
EXACT_VALUES = [
    "0.0", "0.5", "-0.5", "1.0", "1.5", "2.0", "-2.0", "2.5", "3.25",
    "4.0", "0.25", "0.125", "6.0", "8.0", "10.0", "-7.5", "12.5", "0.75",
]


class Gen:
    def __init__(self, rng):
        self.rng = rng
        self.doubles = []
        self.floats = []
        self.lines = []
        self.tmp = 0

    def fresh(self, p):
        self.tmp += 1
        return "%s%d" % (p, self.tmp)

    def double_expr(self, depth):
        if depth <= 0 or not self.doubles or self.rng.random() < 0.3:
            if self.doubles and self.rng.random() < 0.5:
                return self.rng.choice(self.doubles)
            return self.rng.choice(EXACT_VALUES)
        op = self.rng.choice(["+", "-", "*"])
        return "((%s) %s (%s))" % (self.double_expr(depth - 1), op,
                                   self.double_expr(depth - 1))

    def program(self):
        for _ in range(self.rng.randint(1, 3)):
            v = self.fresh("d")
            self.lines.append("    double %s = %s;" % (v, self.rng.choice(EXACT_VALUES)))
            self.doubles.append(v)
        for _ in range(self.rng.randint(0, 2)):
            v = self.fresh("f")
            self.lines.append("    float %s = %s;" % (v, self.rng.choice(EXACT_VALUES)))
            self.floats.append(v)

        for _ in range(self.rng.randint(1, 4)):
            if self.doubles and self.rng.random() < 0.7:
                v = self.rng.choice(self.doubles)
                self.lines.append("    %s = %s;" % (v, self.double_expr(2)))
            elif self.floats:
                v = self.rng.choice(self.floats)
                # float 侧只用字面量乘法，避免 float/double 混算的精度路径差异。
                self.lines.append("    %s = %s * %s;"
                                  % (v, v, self.rng.choice(EXACT_VALUES)))

        # 比较：float 与 double 之间的条件比较也必须一致。
        for _ in range(self.rng.randint(1, 3)):
            a = self.double_expr(1)
            b = self.double_expr(1)
            op = self.rng.choice(["<", "<=", ">", ">=", "==", "!="])
            yes = self.fresh("n")
            self.lines.append("    int %s = 0;" % yes)
            self.lines.append("    if ((%s) %s (%s)) { %s = 1; }" % (a, op, b, yes))
            self.doubles.append("(double)%s" % yes)

        # 汇总：把所有 double 乘 8 后转整数累加，取模成退出码。
        acc = self.fresh("acc")
        self.lines.append("    int %s = 0;" % acc)
        for v in self.doubles:
            self.lines.append("    %s = %s + (int)((%s) * 8.0);" % (acc, acc, v))
        for v in self.floats:
            self.lines.append("    %s = %s + (int)((double)(%s) * 8.0);" % (acc, acc, v))
        self.lines.append("    return (%s %% 256 + 256) %% 256;" % acc)

        return "int main() {\n%s\n}\n" % "\n".join(self.lines)


def run(cmd, timeout=60):
    try:
        p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                           timeout=timeout)
        return p.returncode, (p.stderr or p.stdout).decode("utf-8", "replace")
    except subprocess.TimeoutExpired:
        return 124, "timeout"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--compiler", required=True)
    ap.add_argument("--stubs", required=True)
    ap.add_argument("--clang", default="")
    ap.add_argument("--count", type=int, default=40)
    ap.add_argument("--seed", type=int, default=31415)
    args = ap.parse_args()

    clang = args.clang or shutil.which("clang")
    if not clang:
        print("跳过：找不到 clang", file=sys.stderr)
        return 0

    work = tempfile.mkdtemp(prefix="cminus-ffloat-")
    failures = []
    passed = rejected = 0
    try:
        for index in range(args.count):
            source = Gen(random.Random(args.seed + index)).program()
            c_source = source.replace("int main()", "int main(void)")

            cm = os.path.join(work, "f%d.c--" % index)
            c = os.path.join(work, "f%d.c" % index)
            ll = os.path.join(work, "f%d.ll" % index)
            obj = os.path.join(work, "f%d.o" % index)
            cm_exe = os.path.join(work, "f%d-cm" % index)
            c_exe = os.path.join(work, "f%d-c" % index)

            with open(cm, "w", encoding="utf-8") as f:
                f.write(source)
            with open(c, "w", encoding="utf-8") as f:
                f.write(c_source)

            rc, log = run([args.compiler, "--emit-llvm", cm, "-o", ll])
            if rc != 0:
                rejected += 1
                if os.environ.get("CMINUS_FUZZ_VERBOSE"):
                    print("[rejected] f%d\n%s\n%s" % (index, source, log[:400]))
                continue

            rc, log = run([clang, "-x", "ir", "-O0", "-c", ll, "-o", obj])
            if rc != 0:
                failures.append("f%d: IR 被 clang 拒绝: %s" % (index, log[:300]))
                continue
            rc, log = run([clang, obj, args.stubs, "-o", cm_exe])
            if rc != 0:
                failures.append("f%d: 链接失败: %s" % (index, log[:300]))
                continue
            rc, log = run([clang, "-O0", c, "-o", c_exe])
            if rc != 0:
                failures.append("f%d: clang 编译失败: %s\n%s" % (index, log[:300], c_source))
                continue

            cm_rc, _ = run([cm_exe])
            c_rc, _ = run([c_exe])
            if cm_rc != c_rc:
                failures.append("f%d: 退出码不一致 C--=%d clang=%d\n%s"
                                % (index, cm_rc, c_rc, source))
            else:
                passed += 1
    finally:
        shutil.rmtree(work, ignore_errors=True)

    print("浮点随机差分：通过 %d，失败 %d，被拒 %d（共 %d）"
          % (passed, len(failures), rejected, args.count))
    if failures:
        for failure in failures[:3]:
            print("  " + failure)
        return 1
    if passed == 0:
        print("没有任何程序跑通，测试无效", file=sys.stderr)
        return 1
    print("通过")
    return 0


if __name__ == "__main__":
    sys.exit(main())

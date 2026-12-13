#!/usr/bin/env python3
"""C-- 与 clang 的小型边界差分测试。"""
import argparse
import os
import random
import shutil
import subprocess
import sys
import tempfile

CASES = {
    "int32_extrema": (
        "int main() { int lo = -2147483647 - 1; int hi = 2147483647; return lo == -2147483648 && hi == 2147483647 ? 0 : 1; }",
        "int main(void) { int lo = -2147483647 - 1; int hi = 2147483647; return !(lo == (-2147483647-1) && hi == 2147483647); }",
    ),
    "unsigned32_modular": (
        "uint main() { uint a = 4294967295; a = a + 1; uint b = 4294967295; b = b - 4294967295; return a == 0 && b == 0 ? 0 : 1; }",
        "unsigned int main(void) { unsigned a = 4294967295U; a = a + 1U; unsigned b = 4294967295U; b = b - 4294967295U; return !(a == 0U && b == 0U); }",
    ),
    "bit_operations": (
        "int main() { int a = 0x55555555; int b = 0x80000000; int c = (a ^ -1) & b; int d = a << 1; return c == -2147483648 && d == 1431655766 ? 0 : 1; }",
        "int main(void) { unsigned a = 0x55555555U; unsigned b = 0x80000000U; unsigned c = (a ^ ~0U) & b; unsigned d = a << 1; return !((signed)c == (int)0x80000000U && d == 1431655766U); }",
    ),
    "deep_loop": (
        "int main() {\n int s = 0;\n for (int i = 0; i < 10000; i++) {\n  if ((i & 1) == 0) { s += i; }\n  else { s -= i; }\n }\n return s == -5000 ? 0 : 1;\n}",
        "int main(void) { int s = 0; for (int i = 0; i < 10000; i++) { if ((i & 1) == 0) s += i; else s -= i; } return !(s == -5000); }",
    ),
    "nested_control": (
        "int main() {\n int s = 0;\n for (int i = 0; i < 100; i++) {\n  for (int j = 0; j < 100; j++) {\n   if (i == j) { s += 1; }\n   else if (j > i) { s += 2; }\n   else { s -= 1; }\n  }\n }\n return s == 4850 ? 0 : 1;\n}",
        "int main(void) { int s = 0; for (int i = 0; i < 100; i++) { for (int j = 0; j < 100; j++) { if (i == j) s += 1; else if (j > i) s += 2; else s -= 1; } } return !(s == 4850); }",
    ),
    "array_boundary": (
        "int main() {\n int a[16];\n int s = 0;\n for (int i = 0; i < 16; i++) { a[i] = i; s += a[i]; }\n return s == 120 ? 0 : 1;\n}",
        "int main(void) { int a[16] = {0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15}; int s = 0; for (int i = 0; i < 16; i++) s += a[i]; return !(s == 120); }",
    ),
    "float_values": (
        "int main() { float f = 1.25; float g = f * 4.0; double d = g + 0.5; return d == 5.5 ? 0 : 1; }",
        "int main(void) { float f = 1.25f; float g = f * 4.0f; double d = (double)g + 0.5; return !(d == 5.5); }",
    ),
    "signed_div_rem": (
        "int main() { int a = -2147483648; int b = -7; int q = a / b; int r = a % b; return q == 306783378 && r == -2 ? 0 : 1; }",
        "int main(void) { int a = -2147483647 - 1; int b = -7; int q = a / b; int r = a % b; return !(q == 306783378 && r == -2); }",
    ),
    "int64_boundaries": (
        "int main() { int64 lo = -9223372036854775807 - 1; int64 hi = 9223372036854775807; uint64 um = 18446744073709551615; return lo == -9223372036854775808 && hi == 9223372036854775807 && um == 18446744073709551615 ? 0 : 1; }",
        "int main(void) { long long lo = (-9223372036854775807LL - 1LL); long long hi = 9223372036854775807LL; unsigned long long um = 18446744073709551615ULL; return !(lo == (-9223372036854775807LL - 1LL) && hi == 9223372036854775807LL && um == 18446744073709551615ULL); }",
    ),
    "shift_boundaries": (
        "int main() { uint a = 1; uint b = a << 31; uint c = b >> 31; uint d = 4294967295; uint e = d >> 31; return b == 2147483648 && c == 1 && e == 1 ? 0 : 1; }",
        "int main(void) { unsigned a = 1U; unsigned b = a << 31; unsigned c = b >> 31; unsigned d = 4294967295U; unsigned e = d >> 31; return !(b == 2147483648U && c == 1U && e == 1U); }",
    ),
    "ternary_short_circuit": (
        "int main() { int x = 7; int y = 0; int a = x != 0 ? 11 : 22; int b = y == 0 ? 33 : 44; bool hit = false; if (x != 0 && y == 0) { hit = true; } if (x == 0 || y == 0) { hit = hit && true; } return a == 11 && b == 33 && hit ? 0 : 1; }",
        "int main(void) { int x = 7; int y = 0; int a = x != 0 ? 11 : 22; int b = y == 0 ? 33 : 44; int hit = 0; if (x != 0 && y == 0) hit = 1; if (x == 0 || y == 0) hit = hit && 1; return !(a == 11 && b == 33 && hit); }",
    ),
    "switch_dense_sparse": (
        "int main() { int n = 7; int r = 0; switch (n) { case 0 { r = 1; break; } case 7 { r = 70; break; } default { r = 99; break; } } return r == 70 ? 0 : 1; }",
        "int main(void) { int n = 7; int r = 0; switch (n) { case 0: r = 1; break; case 7: r = 70; break; default: r = 99; break; } return !(r == 70); }",
    ),
}

random.seed(20261210)
for fuzz_index in range(24):
    a = random.randrange(0, 1 << 32)
    b = random.randrange(0, 1 << 32)
    op = random.choice(("+", "-", "&", "|", "^", "<<", ">>"))
    if op in ("<<", ">>"):
        b &= 31
        got = (a << b) & 0xffffffff if op == "<<" else a >> b
    elif op == "+":
        got = (a + b) & 0xffffffff
    elif op == "-":
        got = (a - b) & 0xffffffff
    elif op == "&":
        got = a & b
    elif op == "|":
        got = a | b
    else:
        got = a ^ b
    name = "fuzz_unsigned_%02d" % fuzz_index
    cm_expr = "((uint)%d %s (uint)%d)" % (a, op, b)
    c_expr = "((unsigned)%dU %s (unsigned)%dU)" % (a, op, b)
    CASES[name] = (
        "uint main() { uint r = %s; return r == %d ? 0 : 1; }" % (cm_expr, got),
        "int main(void) { unsigned r = %s; return !(r == %dU); }" % (c_expr, got),
    )


def run(cmd, timeout=120):
    try:
        p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=timeout)
        return p.returncode, p.stdout.decode("utf-8", "replace"), p.stderr.decode("utf-8", "replace")
    except subprocess.TimeoutExpired:
        return 124, "", "timeout"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--compiler", required=True)
    ap.add_argument("--clang", default="")
    ap.add_argument("--stubs", required=True)
    args = ap.parse_args()
    clang = args.clang or shutil.which("clang")
    if not clang:
        print("跳过：找不到 clang", file=sys.stderr)
        return 0

    work = tempfile.mkdtemp(prefix="cminus-diff-")
    failures = []
    try:
        for name, (cm, csrc) in CASES.items():
            cm_src = os.path.join(work, name + ".c--")
            c_file = os.path.join(work, name + ".c")
            ll = os.path.join(work, name + ".ll")
            obj = os.path.join(work, name + ".o")
            cm_exe = os.path.join(work, name + "-cminus")
            c_exe = os.path.join(work, name + "-clang")
            open(cm_src, "w", encoding="utf-8").write(cm)
            open(c_file, "w", encoding="utf-8").write(csrc)

            rc, out, err = run([args.compiler, "--emit-llvm", cm_src, "-o", ll])
            if rc != 0:
                failures.append("%s: C--生成失败: %s" % (name, (err or out).strip()[-300:])); continue

            rc, out, err = run([clang, "-x", "ir", "-O0", "-c", "-o", obj, ll])
            if rc != 0:
                failures.append("%s: C-- IR被clang拒绝: %s" % (name, err.strip()[-300:])); continue
            rc, out, err = run([clang, obj, args.stubs, "-o", cm_exe])
            if rc != 0:
                failures.append("%s: C-- IR链接失败: %s" % (name, err.strip()[-300:])); continue
            cm_rc, _, cm_err = run([cm_exe])

            rc, out, err = run([clang, "-O0", c_file, "-o", c_exe])
            if rc != 0:
                failures.append("%s: clang C 编译失败: %s" % (name, err.strip()[-300:])); continue
            c_rc, _, c_err = run([c_exe])

            if cm_rc != c_rc:
                failures.append("%s: 退出码不一致 C--=%d clang=%d stderr(C--)=%r stderr(C)=%r" %
                                (name, cm_rc, c_rc, cm_err[:200], c_err[:200]))
    finally:
        shutil.rmtree(work, ignore_errors=True)

    print("C--/clang 边界差分：%d 个用例通过，%d 个失败" % (len(CASES) - len(failures), len(failures)))
    if failures:
        for failure in failures:
            print("  " + failure)
        return 1
    print("通过")
    return 0


if __name__ == "__main__":
    sys.exit(main())

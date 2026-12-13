#!/usr/bin/env python3
"""后端功能矩阵：把后端已实现/未实现的能力按类别逐项跑一遍。

和 run_native_e2e.py 的区别：
  - native_e2e 只跑「已经确定支持」的少数用例，任何回归都要立刻变红；
  - 本脚本是全量能力清单，分 REQUIRED（必须通过）和 GAP（已知未支持）两组，
    用来回答「后端现在到底覆盖到哪一步」。

每个用例都是纯计算程序，用退出码比较结果（退出码是 0..255，断言时要取模）。
GAP 组里的用例如果突然通过了，说明能力提升，脚本会明确提示把它们移进
REQUIRED，避免矩阵和实现脱节。

用法：
  run_backend_matrix.py --compiler build/c--            # 全部跑
  run_backend_matrix.py --compiler build/c-- --only GAP # 只跑未支持项
  run_backend_matrix.py --compiler build/c-- --verbose  # 打印每项状态
"""
import argparse
import os
import shutil
import subprocess
import sys
import tempfile

REQUIRED = "required"
GAP = "gap"

# (名字, 分组, 源码, 期望退出码)
CASES = [
    # ---------------- 标量算术 ----------------
    ("const", REQUIRED, "int main() { return 42; }", 42),
    ("add", REQUIRED, "int main() { int a = 10; int b = 3; return a + b; }", 13),
    ("sub", REQUIRED, "int main() { int a = 10; int b = 3; return a - b; }", 7),
    ("mul", REQUIRED, "int main() { int a = 3; int b = 4; return a * b; }", 12),
    ("precedence", REQUIRED, "int main() { return 2 + 3 * 4 - 6; }", 8),
    ("div", REQUIRED, "int main() { int a = 7; int b = 3; return a / b; }", 2),
    ("mod", REQUIRED, "int main() { int a = 7; int b = 3; return a % b; }", 1),
    ("neg", REQUIRED, "int main() { int a = 5; return 10 - a * 2 + 5; }", 5),
    ("shl", REQUIRED, "int main() { int a = 1; return a << 4; }", 16),
    ("shr", REQUIRED, "int main() { int a = 32; return a >> 2; }", 8),
    ("and", REQUIRED, "int main() { int a = 6; int b = 3; return a & b; }", 2),
    ("or", REQUIRED, "int main() { int a = 6; int b = 3; return a | b; }", 7),
    ("xor", REQUIRED, "int main() { int a = 6; int b = 3; return a ^ b; }", 5),
    ("int64_div", REQUIRED, "int main() { int64 x = 300; int64 y = 2; return (int)(x / y); }", 150),
    ("int64_add", REQUIRED, "int main() { int64 x = 200; int64 y = 100; return (int)(x + y) - 44; }", 0),

    # ---------------- 控制流 ----------------
    ("if_true", REQUIRED, "int main() { int x = 7; if (x > 3) { return 1; } return 2; }", 1),
    ("if_false", REQUIRED, "int main() { int x = 1; if (x > 3) { return 1; } return 2; }", 2),
    ("if_else", REQUIRED, "int main() { int x = 1; if (x > 3) { return 1; } else { return 2; } }", 2),
    ("while", REQUIRED, "int main() { int a = 5; while (a > 0) { a = a - 1; } return a; }", 0),
    ("for_sum", REQUIRED, "int main() { int s = 0; for (int i = 0; i < 5; i++) { s = s + i; } return s; }", 10),
    ("nested_loop", REQUIRED, "int main() { int s = 0; for (int i = 0; i < 3; i++) { for (int j = 0; j < 2; j++) { s = s + 1; } } return s; }", 6),
    ("break", REQUIRED, "int main() { int s = 0; for (int i = 0; i < 10; i++) { if (i == 3) { break; } s = s + i; } return s; }", 3),
    ("continue", REQUIRED, "int main() { int s = 0; for (int i = 0; i < 5; i++) { if (i == 2) { continue; } s = s + i; } return s; }", 8),
    ("do_while", REQUIRED, "int main() { int n = 0; do { n = n + 1; } while (n < 4); return n; }", 4),
    ("early_return", REQUIRED, "int main() { int x = 1; if (x == 1) { return 7; } return 9; }", 7),

    # ---------------- 比较与逻辑 ----------------
    ("cmp_lt", REQUIRED, "int main() { int a = 1; if (a < 2) { return 1; } return 0; }", 1),
    ("cmp_le", REQUIRED, "int main() { int a = 2; if (a <= 2) { return 1; } return 0; }", 1),
    ("cmp_gt", REQUIRED, "int main() { int a = 3; if (a > 2) { return 1; } return 0; }", 1),
    ("cmp_ge", REQUIRED, "int main() { int a = 2; if (a >= 2) { return 1; } return 0; }", 1),
    ("cmp_eq", REQUIRED, "int main() { int a = 2; if (a == 2) { return 1; } return 0; }", 1),
    ("cmp_ne", REQUIRED, "int main() { int a = 2; if (a != 3) { return 1; } return 0; }", 1),
    ("logic_and", REQUIRED, "int main() { int a = 1; int b = 0; if (a && b) { return 1; } return 2; }", 2),
    ("logic_or", REQUIRED, "int main() { int a = 0; int b = 5; if (a || b) { return 1; } return 2; }", 1),
    ("logic_not", REQUIRED, "int main() { int a = 0; if (!a) { return 1; } return 2; }", 1),
    ("signed_cmp", REQUIRED, "int main() { int a = -1; if (a < 0) { return 1; } return 0; }", 1),

    # ---------------- 调用约定 ----------------
    ("call_noarg", REQUIRED, "int f() { return 7; } int main() { return f(); }", 7),
    ("call_1", REQUIRED, "int f(int a) { return a; } int main() { return f(3); }", 3),
    ("call_2", REQUIRED, "int f(int a, int b) { return a + b; } int main() { return f(2, 3); }", 5),
    ("call_3", REQUIRED, "int f(int a, int b, int c) { return a + b + c; } int main() { return f(1, 2, 3); }", 6),
    ("call_4", REQUIRED, "int f(int a, int b, int c, int d) { return a + b + c + d; } int main() { return f(1, 2, 3, 4); }", 10),
    ("call_5", REQUIRED, "int f(int a, int b, int c, int d, int e) { return a+b+c+d+e; } int main() { return f(1,2,3,4,5); }", 15),
    ("call_6", REQUIRED, "int f(int a,int b,int c,int d,int e,int g){return a+b+c+d+e+g;} int main(){return f(1,2,3,4,5,6);}", 21),
    ("call_7_stack", REQUIRED, "int f(int a,int b,int c,int d,int e,int g,int h){return a+b+c+d+e+g+h;} int main(){return f(1,2,3,4,5,6,7);}", 28),
    ("nested_call", REQUIRED, "int add(int a, int b) { return a + b; } int main() { return add(add(1, 2), add(3, 4)); }", 10),
    ("recursion_fib", REQUIRED, "int f(int n) { if (n < 2) { return n; } return f(n - 1) + f(n - 2); } int main() { return f(6); }", 8),
    ("live_across_call", REQUIRED, "int g(int x) { return x + 1; } int main() { int a = 5; int b = g(a); int c = g(b); return a + b + c; }", 18),

    # ---------------- 全局变量 / 数据段 ----------------
    ("global_read", REQUIRED, "int g = 5; int main() { return g; }", 5),
    ("global_write", REQUIRED, "int g = 0; int main() { g = 7; return g; }", 7),
    ("global_multi", REQUIRED, "int a = 3; int b = 4; int main() { return a * b; }", 12),
    ("global_mutate_fn", REQUIRED, "int counter = 0; int bump() { counter = counter + 1; return counter; } int main() { bump(); bump(); return counter; }", 2),
    ("global_bool", REQUIRED, "bool flag = false; int main() { if (flag) { return 1; } return 0; }", 0),
    ("global_int64", REQUIRED, "int64 big = 200; int main() { return (int)big - 190; }", 10),

    # ---------------- 数组 ----------------
    ("array_local", REQUIRED, "int main() { int a[3] = [1, 2, 3]; return a[0] + a[1] + a[2]; }", 6),
    ("array_loop", REQUIRED, "int main() { int a[4] = [1, 2, 3, 4]; int s = 0; for (int i = 0; i < 4; i++) { s = s + a[i]; } return s; }", 10),
    ("array_write", REQUIRED, "int main() { int a[2] = [0, 0]; a[1] = 5; return a[1]; }", 5),

    # ---------------- 类型转换 ----------------
    ("conv_int64", REQUIRED, "int main() { int i = 65; int64 w = i; return (int)(w - 60); }", 5),
    ("conv_trunc", REQUIRED, "int main() { int64 w = 300; return (int)w - 300; }", 0),
    ("conv_char", REQUIRED, "int main() { int i = 65; char c = (char)i; return (int)c - 65; }", 0),
    ("conv_bool", REQUIRED, "int main() { int i = 1; bool b = (bool)i; if (b) { return 1; } return 0; }", 1),

    # ---------------- 浮点 ----------------
    ("float_add", REQUIRED, "int main() { double a = 1.5; double b = 2.0; double c = a + b; return (int)c; }", 3),
    ("float_div", REQUIRED, "int main() { double a = 9.0; double b = 3.0; return (int)(a / b); }", 3),
    ("float_cmp", REQUIRED, "int main() { double a = 2.5; if (a > 2.0) { return 1; } return 0; }", 1),
    ("uint8_float_roundtrip", REQUIRED, "int main() { uint8 x = 200; float f = (float)x; uint8 y = (uint8)f; if (y == x) { return 1; } return 0; }", 1),
    ("uint16_float_roundtrip", REQUIRED, "int main() { uint16 x = 60000; double d = (double)x; uint16 y = (uint16)d; if (y == x) { return 1; } return 0; }", 1),
    ("uint32_float_roundtrip", REQUIRED, "int main() { uint x = 4294967295; double d = (double)x; uint y = (uint)d; if (y == x) { return 1; } return 0; }", 1),
    ("uint64_float_roundtrip", REQUIRED, "int main() { uint64 x = 9223372036854775808; double d = (double)x; uint64 y = (uint64)d; if (y == x) { return 1; } return 0; }", 1),
    ("uint64_float_rounding", REQUIRED, "int main() { uint64 x = 18446744073709549568; double d = (double)x; uint64 y = (uint64)d; if (y != x) { return 1; } uint64 z = 18446744073709551615; float f = (float)z; if (f != 18446744073709551616.0) { return 2; } return 3; }", 3),
    ("float_uint_truncation", REQUIRED, "int main() { double a = 65535.9; uint16 n = (uint16)a; double b = 255.99; uint8 m = (uint8)b; if (n != 65535) { return 1; } if (m != 255) { return 2; } return 3; }", 3),
    ("float_abi_call", REQUIRED, "double half(double x) { return x / 2; } float fhalf(float x) { return x / 2; } int main() { if (half(10.0) != 5.0) { return 1; } if (fhalf(5.0) != 2.5) { return 2; } return 3; }", 3),
    ("float_spill_pressure", REQUIRED, "int main() { double a=1.5, b=2.5, c=3.5, d=4.5, e=5.5, f=6.5, g=7.5, h=8.5, i=9.5, j=10.5, k=11.5, l=12.5; double s=a+b+c+d+e+f+g+h+i+j+k+l; if (s != 84.0) { return 1; } float x=(float)a; float y=(float)b; if (x+y != 4.0) { return 2; } return 3; }", 3),
    ("float_promote", REQUIRED, "int main() { float f = 2.0; if (f != 2.0) { return 1; } double d = 1e300; float g = (float)d; if (g <= 1e30) { return 2; } return 3; }", 3),

    # ---------------- 字符串 ----------------
    ("string_eq", REQUIRED, 'int main() { string s = "hi"; if (s == "hi") { return 1; } return 0; }', 1),
    ("string_ne", REQUIRED, 'int main() { string s = "hi"; if (s != "yo") { return 1; } return 0; }', 1),

    # ---------------- 类与对象 ----------------
    ("class_field", REQUIRED, "class P { public int x; } int main() { P p = new P(); p.x = 4; return p.x; }", 4),
    ("class_method", REQUIRED, "class P { public int x; public P(int v) { x = v; } public int get() { return x; } } int main() { P p = new P(9); return p.get(); }", 9),
    ("class_inherit", REQUIRED, "class A { public int n; public A() { n = 2; } public int v() { return n; } } class B : A { public B() : A() { this.n = 3; } } int main() { B b = new B(); return b.v(); }", 3),

    # ---------------- switch ----------------
    ("switch_case", REQUIRED, "int main() { int n = 3; switch (n) { case 1 { return 10; } case 3 { return 20; } default { return 30; } } }", 20),
    ("switch_default", REQUIRED, "int main() { int n = 9; switch (n) { case 1 { return 10; } default { return 30; } } }", 30),

    # ---------------- 其他 ----------------
    ("ternary", REQUIRED, "int f(int n) { return n < 0 ? 1 : 2; } int main() { return f(-1) + f(1); }", 3),
    ("bool_value", REQUIRED, "int main() { bool b = 1 < 2; if (b) { return 1; } return 0; }", 1),
]

RESULT_OK = "ok"
RESULT_WRONG = "wrong"
RESULT_CRASH = "crash"
RESULT_COMPILE = "compile"


def run(cmd, timeout, env):
    try:
        p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                           timeout=timeout, env=env)
        return p.returncode, p.stdout.decode("utf-8", "replace"), \
            p.stderr.decode("utf-8", "replace")
    except subprocess.TimeoutExpired:
        return None, "", "timeout"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--compiler", required=True)
    ap.add_argument("--only", choices=[REQUIRED, GAP])
    ap.add_argument("--verbose", action="store_true")
    ap.add_argument("--timeout", type=int, default=60)
    args = ap.parse_args()

    env = dict(os.environ)
    env.pop("CM_CODEGEN_CHECK", None)
    env.pop("CM_CODEGEN_OBJ", None)
    env.pop("CM_CODEGEN_STOP_AT_FRAME", None)

    work = tempfile.mkdtemp(prefix="cminus-matrix-")
    results = []
    try:
        for name, group, source, want in CASES:
            if args.only and group != args.only:
                continue
            src = os.path.join(work, name + ".c--")
            exe = os.path.join(work, name)
            with open(src, "w") as f:
                f.write(source + "\n")

            rc, out, err = run([args.compiler, "--type=cli", src, "-o", exe], args.timeout, env)
            status, detail = None, ""
            if rc != 0 or not os.path.exists(exe):
                status, detail = RESULT_COMPILE, (err or out).strip().splitlines()
                detail = detail[-1] if detail else "编译失败"
            else:
                rc, out, err = run([exe], args.timeout, env)
                if rc is None:
                    status, detail = RESULT_CRASH, "运行超时"
                elif rc < 0:
                    status, detail = RESULT_CRASH, "信号 %d" % (-rc)
                elif rc != want:
                    status, detail = RESULT_WRONG, "退出码 %d，期望 %d" % (rc, want)
                else:
                    status, detail = RESULT_OK, ""
            results.append((name, group, status, detail))

            if args.verbose:
                print("  [%-8s] %-18s %-8s %s" % (group, name, status, detail))
    finally:
        shutil.rmtree(work, ignore_errors=True)

    total = len(results)
    ok = sum(1 for r in results if r[2] == RESULT_OK)
    print("后端功能矩阵：%d/%d 通过" % (ok, total))
    for group in (REQUIRED, GAP):
        group_results = [r for r in results if r[1] == group]
        if not group_results:
            continue
        group_ok = sum(1 for r in group_results if r[2] == RESULT_OK)
        label = "必须通过" if group == REQUIRED else "已知未支持"
        print("  %s：%d/%d" % (label, group_ok, len(group_results)))

    broken = [r for r in results if r[1] == REQUIRED and r[2] != RESULT_OK]
    if broken:
        print("\n回归（必须通过的用例失败）：")
        for name, _, status, detail in broken:
            print("  %-18s %-8s %s" % (name, status, detail))

    wrong = [r for r in results if r[1] == GAP and r[2] == RESULT_WRONG]
    if wrong:
        print("\n结果错误（能编译能跑，但算错了 —— 最危险的一类）：")
        for name, _, _, detail in wrong:
            print("  %-18s %s" % (name, detail))

    crashes = [r for r in results if r[1] == GAP and r[2] == RESULT_CRASH]
    if crashes:
        print("\n运行时崩溃：")
        for name, _, _, detail in crashes:
            print("  %-18s %s" % (name, detail))

    fixed = [r for r in results if r[1] == GAP and r[2] == RESULT_OK]
    if fixed:
        print("\n能力已提升（请把下面这些移进 REQUIRED）：")
        for name, _, _, _ in fixed:
            print("  " + name)

    return 1 if broken else 0


if __name__ == "__main__":
    sys.exit(main())

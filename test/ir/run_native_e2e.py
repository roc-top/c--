#!/usr/bin/env python3
"""原生后端端到端测试：C-- 源码 -> 我们的后端 -> Mach-O -> 系统 ld -> 运行。

**整条链路不经过 clang**：
  - c-- 自己产出 Mach-O 目标文件；
  - c-- 自己调用系统 ld 完成链接（`-lSystem -lc++`）。

这里只验证行为：编译成功、产物是可执行文件、退出码符合预期。目标文件结构
由 object_write_test 用 otool 逐个字段核对。

覆盖顺序按「后端能力增长」排：标量 → 算术 → 局部变量 → 分支 → 循环。
"""
import argparse
import os
import shutil
import subprocess
import sys
import tempfile

CASES = [
    ("const_return", "int main() { return 42; }", 42),
    ("local_return", "int main() { int x = 1; return x; }", 1),
    ("add", "int main() { int a = 10; int b = 3; return a + b; }", 13),
    ("sub", "int main() { int a = 10; int b = 3; return a - b; }", 7),
    ("mul", "int main() { int a = 3; int b = 4; return a * b; }", 12),
    ("mul_i64_high_bits", "int64 a = 4294967296; int64 b = 2; int64 expected = 8589934592; int main() { if (a * b == expected) { return 0; } return 7; }", 0),
    ("truncate_and_sign_extend", "int16 n = 0; int main() { n = 65535; if (n < 0) { return 0; } return 7; }", 0),
    ("signed_div_and_rem", "int a = -17; int b = 3; int main() { if (a / b == -5 && a % b == -2) { return 0; } return 7; }", 0),
    ("unsigned_div_i64", "uint64 a = 9223372036854775808; uint64 b = 2; uint64 expected = 4611686018427387904; int main() { if (a / b == expected) { return 0; } return 7; }", 0),
    ("variable_shifts", "int a = -16; int b = 2; int main() { if (a >> b == -4 && b << b == 8) { return 0; } return 7; }", 0),
    ("global_array_constant_index", "int a[4]=[10,20,30,40]; int main(){return a[2];}", 30),
    ("global_array_variable_index", "int a[4]=[10,20,30,40]; int i=2; int main(){return a[i];}", 30),
    ("switch_negative_case", "int n=-2; int main(){switch(n){case -2 {return 2;} default {return 9;}}}", 2),
    ("switch_wide_case", "int64 n=4294967296; int main(){switch(n){case 4294967296 {return 2;} default {return 9;}}}", 2),
    ("switch_tree", "int pick(int n){switch(n){" +
        "".join("case %d {return %d;}" % (i * 100, i) for i in range(-5, 7)) +
        "default {return 90;}}} int main(){return pick(-500)+pick(600)+pick(21);}", 91),
    ("switch_default", "int n=7; int main(){switch(n){case 2 {return 2;} default {return 9;}}}", 9),
    ("signed_min_division", "int64 a=-9223372036854775808; int64 b=-1; int main(){if(a/b==a){return 0;}return 7;}", 0),
    ("aggregate_string_copy", 'int main(){string s="hi"; string t=s; if(t=="hi" && t!="longer"){return 0;} return 7;}', 0),
    ("void_call", "void f(int x) {} int main(){int x=3; f(x); return 0;}", 0),
    ("if_true", "int main() { int x = 7; if (x > 3) { return 1; } return 2; }", 1),
    ("compare_i64_high_bits", "int64 a = 4294967296; int64 b = 0; int main() { if (a == b) { return 11; } return 22; }", 22),
    ("if_false", "int main() { int x = 1; if (x > 3) { return 1; } return 2; }", 2),
    ("while", "int main() { int a = 5; while (a > 0) { a = a - 1; } return a; }", 0),
    ("for_sum", "int main() { int s = 0; for (int i = 0; i < 5; i++) { s = s + i; } return s; }", 10),
    # 调用约定：实参 rdi/rsi/rdx、返回值 rax、跨调用存活的值的保护
    ("call_noarg", "int f() { return 7; } int main() { return f(); }", 7),
    ("call_onearg", "int f(int a) { return a; } int main() { return f(3); }", 3),
    ("call_twoargs", "int f(int a, int b) { return a + b; } int main() { return f(2, 3); }", 5),
    ("call_threeargs", "int f(int a, int b, int c) { return a + b + c; } int main() { return f(1, 2, 3); }", 6),
    ("recursion_fib", "int f(int n) { if (n < 2) { return n; } return f(n - 1) + f(n - 2); } int main() { return f(6); }", 8),
    ("nested_calls", "int add(int a, int b) { return a + b; } int main() { return add(add(1, 2), add(3, 4)); }", 10),
    # if/else 的两个分支都 return 时，前端会补一个 unreachable 块；
    # 后端必须能为它发射指令（ud2），否则整个 else 形态都编译不了。
    ("if_else", "int main() { int x = 1; if (x > 3) { return 1; } else { return 2; } }", 2),
    ("if_else_both", "int f(int n) { if (n > 0) { return 1; } else { return 2; } } int main() { return f(5) + f(-5); }", 3),
    # 比较结果当值用（赋给变量再读）：CMP 只设标志位，必须 setcc 才会真的写 0/1。
    ("cmp_as_value", "int main() { bool b = 1 < 2; if (b) { return 1; } return 2; }", 1),
    ("logic_and", "int main() { int a = 1; int b = 0; if (a && b) { return 1; } return 2; }", 2),
    ("logic_or", "int main() { int a = 0; int b = 5; if (a || b) { return 1; } return 2; }", 1),
    # 实参搬移是并行复制：源寄存器可能正是另一个实参的目标寄存器（rdx 冲突）。
    ("call_5args", "int f(int a,int b,int c,int d,int e){return a+b+c+d+e;} int main(){return f(1,2,3,4,5);}", 15),
    ("call_6args", "int f(int a,int b,int c,int d,int e,int g){return a+b+c+d+e+g;} int main(){return f(1,2,3,4,5,6);}", 21),
    ("call_5args_reorder", "int k(int a,int b,int c,int d,int e){return e-d+c-b+a;} int main(){return k(1,2,3,4,5);}", 3),
    # 跨调用存活的值必须落在被调用者保存寄存器（并且 r12/r13 作基址的
    # 寻址编码是错的，这条会把栈槽访问的错误暴露出来）。
    ("live_across_call", "int g(int x) { return x + 1; } int main() { int a = 5; int b = g(a); int c = g(b); return a + b + c; }", 18),
    # 形参在调用之后才被读取：活跃区间必须从函数入口开始，否则会被分到
    # 调用破坏的寄存器，调用返回后读到垃圾。
    ("formal_arg_after_call", "int h(int a) { return a + 10; } int caller(int x) { int y = h(1); return x + y; } int main() { return caller(5); }", 16),
    # 一整组实参常量在中间那次调用之后才使用：它们必须活着穿过前一个调用。
    ("call_args_across_call", "int f(int a,int b,int c,int d,int e,int g){return a+b+c+d+e+g;} int h(int x){return x+1;} int main(){int p=1; int k=h(p); int n=f(1,2,3,4,5,6); return k+n;}", 23),
    # 全局变量：__data 段 + RIP 相对寻址 + 数据重定位。
    ("global_read", "int g = 5; int main() { return g; }", 5),
    ("global_write", "int g = 0; int main() { g = 7; return g; }", 7),
    ("global_multi", "int a = 3; int b = 4; int main() { return a * b; }", 12),
    ("global_bool", "bool flag = false; int main() { if (flag) { return 1; } return 0; }", 0),
    ("global_mutate_fn", "int counter = 0; int bump() { counter = counter + 1; return counter; } int main() { bump(); bump(); return counter; }", 2),
    # 第 7 个及以后的实参走栈：调用者压栈、被调用者从 rbp+16 起读取。
    ("call_7_stack", "int f(int a,int b,int c,int d,int e,int g,int h){return a+b+c+d+e+g+h;} int main(){return f(1,2,3,4,5,6,7);}", 28),
    ("call_i64_register_to_i32", "int64 a=4294967296; int64 z=0; int f(int64 x,int64 y){if(x==y){return 11;}return 22;} int main(){return f(a,z);}", 22),
    ("call_i64_stack_to_i32", "int64 a=4294967296; int64 z=0; int f(int p,int q,int r,int s,int t,int v,int64 x){if(x==z){return 11;}return 22;} int main(){return f(1,2,3,4,5,6,a);}", 22),
    ("call_9_stack", "int f(int a,int b,int c,int d,int e,int g,int h,int i,int j){return a+b+c+d+e+g+h+i+j;} int main(){return f(1,2,3,4,5,6,7,8,9);}", 45),
    # 运行时函数调用必须产生未定义符号并由 libcminus_rt.a 解析。
    ("float_add_e2e", "int main() { double a = 1.5; double b = 2.0; double c = a + b; return (int)c; }", 3),
    ("float_div_e2e", "int main() { double a = 9.0; double b = 3.0; return (int)(a / b); }", 3),
    ("float_cmp_e2e", "int main() { double a = 2.5; if (a > 2.0) { return 1; } return 0; }", 1),
    ("uint8_float_roundtrip", "int main() { uint8 x = 200; float f = (float)x; uint8 y = (uint8)f; if (y == x) { return 1; } return 0; }", 1),
    ("uint16_float_roundtrip", "int main() { uint16 x = 60000; double d = (double)x; uint16 y = (uint16)d; if (y == x) { return 1; } return 0; }", 1),
    ("uint32_float_roundtrip", "int main() { uint x = 4294967295; double d = (double)x; uint y = (uint)d; if (y == x) { return 1; } return 0; }", 1),
    ("uint64_float_roundtrip", "int main() { uint64 x = 9223372036854775808; double d = (double)x; uint64 y = (uint64)d; if (y == x) { return 1; } return 0; }", 1),
    ("float_abi_call", "double half(double x) { return x / 2; } float fhalf(float x) { return x / 2; } int main() { if (half(10.0) != 5.0) { return 1; } if (fhalf(5.0) != 2.5) { return 2; } return 3; }", 3),
    ("float_spill_pressure", "int main() { double a=1.5, b=2.5, c=3.5, d=4.5, e=5.5, f=6.5, g=7.5, h=8.5, i=9.5, j=10.5, k=11.5, l=12.5; double s=a+b+c+d+e+f+g+h+i+j+k+l; if (s != 84.0) { return 1; } float x=(float)a; float y=(float)b; if (x+y != 4.0) { return 2; } return 3; }", 3),
    ("float_promote", "int main() { float f = 2.0; if (f != 2.0) { return 1; } double d = 1e300; float g = (float)d; if (g <= 1e30) { return 2; } return 3; }", 3),
    ("runtime_println", 'int main() { println("hi"); return 0; }', 0),
]


def run(cmd, timeout=120, env=None):
    try:
        p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                           timeout=timeout, env=env)
        return p.returncode, p.stdout.decode("utf-8", "replace"), \
            p.stderr.decode("utf-8", "replace")
    except subprocess.TimeoutExpired:
        return 124, "", "timeout"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--compiler", required=True)
    args = ap.parse_args()

    work = tempfile.mkdtemp(prefix="cminus-native-")
    failures = []
    passed = 0
    try:
        env = dict(os.environ)
        env["CM_CODEGEN_CHECK"] = "1"

        probe = os.path.join(work, "output_probe.c--")
        with open(probe, "w") as f:
            f.write("int main() { return 42; }\n")
        bad_path = os.path.join(work, "missing", "out.o")
        bad_env = dict(env, CM_CODEGEN_OBJ=bad_path)
        rc, _, err = run([args.compiler, probe], env=bad_env)
        if rc != 1 or os.path.exists(bad_path) or not err:
            failures.append("missing_object_directory: 应诊断失败且不写出目标文件")
        else:
            passed += 1

        wrong_target = os.path.join(work, "linux.o")
        wrong_env = dict(env, CM_CODEGEN_OBJ=wrong_target)
        rc, _, err = run([args.compiler, "--platform=linux", "--arch=x86_64", probe], env=wrong_env)
        if rc != 1 or os.path.exists(wrong_target) or not err:
            failures.append("unsupported_object_target: 应拒绝 Linux 原生目标")
        else:
            passed += 1

        shared_object = os.path.join(work, "shared.o")
        shared_env = dict(env, CM_CODEGEN_OBJ=shared_object)
        # Both writers must finish independently even when publication races.
        with subprocess.Popen([args.compiler, probe], env=shared_env) as first:
            second_rc, _, _ = run([args.compiler, probe], env=shared_env)
            first_rc = first.wait(timeout=30)
        if first_rc or second_rc or not os.path.isfile(shared_object):
            failures.append("parallel_object_publish: 并发写入同一对象路径失败")
        else:
            with open(shared_object, "rb") as f:
                magic = f.read(4)
            if magic != b"\xcf\xfa\xed\xfe" or any(
                name.startswith(".cminus-stage-") for name in os.listdir(work)
            ):
                failures.append("parallel_object_publish: 产物不完整或遗留暂存目录")
            else:
                passed += 1

        explicit_object = os.path.join(work, "explicit.o")
        rc, _, _ = run([args.compiler, "--type=obj", probe, "-o", explicit_object])
        if rc or not os.path.isfile(explicit_object):
            failures.append("explicit_object: 未生成目标文件")
        else:
            with open(explicit_object, "rb") as f:
                if f.read(4) == b"\xcf\xfa\xed\xfe":
                    passed += 1
                else:
                    failures.append("explicit_object: 产物不是 Mach-O")

        missing = os.path.join(work, "missing-input.o")
        missing_output = os.path.join(work, "missing-link")
        rc, _, err = run([args.compiler, "--type=cli", "--link=" + missing, probe, "-o", missing_output])
        if rc == 0 or os.path.exists(missing_output) or "missing-input.o" not in err:
            failures.append("missing_link_input: 链接器未报告缺失输入")
        else:
            passed += 1

        text_ir = os.path.join(work, "explicit.ll")
        rc, _, _ = run([args.compiler, "--emit-llvm", probe, "-o", text_ir], env=env)
        if rc or not os.path.isfile(text_ir):
            failures.append("explicit_ir: 未生成 LLVM IR")
        else:
            with open(text_ir) as f:
                if "target triple" in f.read():
                    passed += 1
                else:
                    failures.append("explicit_ir: 产物不是 LLVM IR 文本")

        fp_source = os.path.join(work, "float_abi.c--")
        fp_output = os.path.join(work, "float_abi.o")
        with open(fp_source, "w") as f:
            f.write("double identity(double x) { return x; } int main() { double x = identity(1.5); if (x > 1.0) { return 0; } return 7; }\n")
        rc, _, err = run([args.compiler, "--type=obj", fp_source, "-o", fp_output])
        if rc != 0 or not os.path.isfile(fp_output) or "原生 ABI" in err:
            failures.append("float_abi: 浮点参数/返回值的 XMM ABI 应可生成目标文件")
        else:
            passed += 1

        for name, source, want in CASES:
            src = os.path.join(work, name + ".c--")
            exe = os.path.join(work, name)
            with open(src, "w") as f:
                f.write(source + "\n")

            # 一步到位：c-- 自己出目标文件、自己调 ld。
            rc, out, err = run([args.compiler, "--type=cli", src, "-o", exe])
            if rc != 0:
                failures.append("%s: 编译/链接失败: %s" % (name, (err or out).strip()[-300:]))
                continue
            if not os.path.exists(exe):
                failures.append("%s: 没有产出可执行文件" % name)
                continue

            rc, out, err = run([exe])
            if rc != want:
                failures.append("%s: 退出码 %d，期望 %d\n  %s" % (name, rc, want, source))
            else:
                passed += 1
    finally:
        shutil.rmtree(work, ignore_errors=True)

    print("原生后端端到端：通过 %d，失败 %d（共 %d）" % (passed, len(failures), len(CASES) + 7))
    if failures:
        for failure in failures:
            print("  " + failure)
        return 1
    print("通过")
    return 0


if __name__ == "__main__":
    sys.exit(main())

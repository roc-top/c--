#!/usr/bin/env python3
"""随机程序差分测试：自动生成大量小程序，比较 C-- 与 clang 的退出码。

固定用例只能覆盖我们想到的写法；随机生成能撞出没想到的组合。

生成器的约束（都是为了「差分结果必须是确定的」）：

  - 算术只用无符号 `uint`：回绕行为有定义，C 与 C-- 一致；
  - 除法/取模的除数是非零常量，避免除零这种两边定义不同甚至 UB 的情况；
  - 移位量是 0..31 的常量，避开超宽移位的未定义行为；
  - 循环次数是常量且很小，保证两边都在超时内结束；
  - 输出用 `return (表达式) % 256`，退出码 0..255 可直接比较。

种子固定，失败可复现；`--seed` 可换一批。
"""
import argparse
import os
import random
import re
import shutil
import subprocess
import sys
import tempfile


# 类层次刻意覆盖「字段初始化器 + 构造函数 + 继承 + 隐式基类构造」：
# 这几种组合曾经是 irgen 的静默错误来源（值算错但不报错），必须进随机覆盖。
#
#   Base      —— 字段初始化器 + 无参构造
#   Mid       —— 继承 Base，额外字段初始化器，显式调用基类构造
#   Leaf      —— 继承 Mid，显式调用基类构造
#   Implicit  —— 继承 Base，不声明构造函数（走隐式基类构造路径）
CLASS_DECL = """class Base {
    public int a = 3;
    public int b = 5;
    public Base() { this.a = this.a + 1; }
}

class Mid : Base {
    public int c = 7;
    public int d;
    public Mid(int seed) : Base() { this.d = seed; this.c = this.c + this.d; }
}

class Leaf : Mid {
    public int e = 11;
    public Leaf(int seed) : Mid(seed) { this.d = this.d + this.e; }
}

class Implicit : Base {
    public int f = 13;
}"""

CLASS_DECL_C = """typedef struct { int a; int b; int c; int d; int e; int f; } Base;
/* 所有类共用同一个结构体布局（父类字段在前）。

   这里刻意把「字段初始化」和「构造函数体」拆成两个函数，因为 C-- 的语义是：
   整个对象构造过程中，每一层的字段初始化器只执行一次，
   而构造函数按继承链各执行一次。

     new Mid(seed)  ==  字段初始化：Base -> Mid
                        构造函数：  Base -> Mid
                        顺序是 基类字段初始化 -> 基类构造 -> 本类字段初始化 -> 本类构造
*/
void Base_fields(Base* self) { self->a = 3; self->b = 5; }
void Base_body(Base* self) { self->a += 1; }
void Mid_fields(Base* self) { self->c = 7; }
void Mid_body(Base* self, int seed) { self->d = seed; self->c += self->d; }
void Leaf_fields(Base* self) { self->e = 11; }
void Leaf_body(Base* self) { self->d += self->e; }
void Implicit_fields(Base* self) { self->f = 13; }

void Base_ctor(Base* self) { Base_fields(self); Base_body(self); }
void Mid_ctor(Base* self, int seed) {
    Base_fields(self); Base_body(self);   /* 基类：字段 + 构造 */
    Mid_fields(self);                      /* 本类字段 */
    Mid_body(self, seed);                  /* 本类构造 */
}
void Leaf_ctor(Base* self, int seed) {
    Base_fields(self); Base_body(self);
    Mid_fields(self); Mid_body(self, seed);
    Leaf_fields(self); Leaf_body(self);
}
void Implicit_ctor(Base* self) {
    Base_fields(self); Base_body(self);
    Implicit_fields(self);
}"""

ARRAY_LEN = 8


class Gen:
    def __init__(self, rng, features=()):
        self.rng = rng
        self.features = set(features)
        self.classes = []   # 生成的类实例变量
        self.arrays = []    # 生成的数组变量
        self.vars = []       # 可读写的 uint 变量名
        self.ints = []       # 可读写的 int 变量名
        # 只读变量（循环计数器）。可写的话随机语句会把计数器改回去，
        # 生成出真正不会结束的循环。
        self.readonly = set()
        self.lines = []
        self.tmp = 0

    def fresh(self, prefix):
        self.tmp += 1
        return "%s%d" % (prefix, self.tmp)

    def uint_expr(self, depth):
        """生成一个 uint 表达式（回绕行为两边一致）。"""
        if depth <= 0 or not self.vars or self.rng.random() < 0.25:
            choice = self.rng.random()
            if choice < 0.5 and self.vars:
                return self.rng.choice(self.vars)
            # 字面量压到 64 以内：C-- 按 C 规则在有符号 int32 里折叠常量表达式，
            # 两个大常量的乘积/左移会命中「有符号溢出」的正确报错。高 32 位
            # 的多样性由变量初值提供，不依赖字面量。
            return str(self.rng.randrange(0, 64))
        op = self.rng.choice(["+", "-", "*", "&", "|", "^", "<<", ">>"])
        if op in ("<<", ">>"):
            # C-- 会把常量左操作数按有符号 int32 折叠，负数左移是语言错误；
            # 减法结果也可能为负。所以移位只作用在字面量或变量上。
            if self.vars and self.rng.random() < 0.5:
                a = self.rng.choice(self.vars)
            else:
                a = str(self.rng.randrange(0, 64))
            b = str(self.rng.randrange(0, 13))
            return "((%s) %s (%s))" % (a, op, b)
        a = self.uint_expr(depth - 1)
        b = self.uint_expr(depth - 1)
        return "((%s) %s (%s))" % (a, op, b)

    def int_expr(self, depth):
        """生成一个 int 表达式，取值压在小范围内，避免有符号溢出（两边都是 UB）。"""
        if depth <= 0 or (self.ints and self.rng.random() < 0.4):
            if self.ints and self.rng.random() < 0.6:
                return self.rng.choice(self.ints)
            return str(self.rng.randrange(-50, 50))
        op = self.rng.choice(["+", "-", "*", "/", "%"])
        a = self.int_expr(depth - 1)
        if op in ("/", "%"):
            b = str(self.rng.choice([1, 2, 3, 5, 7, -2, -3]))
        else:
            b = self.int_expr(depth - 1)
        return "((%s) %s (%s))" % (a, op, b)

    def cond(self, depth):
        a = self.int_expr(min(depth, 2))
        b = self.int_expr(min(depth, 2))
        op = self.rng.choice(["<", "<=", ">", ">=", "==", "!="])
        return "(%s) %s (%s)" % (a, op, b)

    def emit(self, text):
        self.lines.append("    " + text)

    def block(self, indent_depth, depth):
        """生成若干语句。depth 控制嵌套。"""
        count = self.rng.randint(1, 3)
        for _ in range(count):
            self.stmt(indent_depth, depth)

    def stmt(self, d, depth):
        kind = self.rng.random()
        pad = "    " * d
        if kind < 0.34 or depth <= 0:
            # 赋值：只写可写变量，循环计数器保持只读。
            writable_vars = [v for v in self.vars if v not in self.readonly]
            writable_ints = [v for v in self.ints if v not in self.readonly]
            if writable_vars and self.rng.random() < 0.55:
                v = self.rng.choice(writable_vars)
                self.lines.append("%s%s = %s;" % (pad, v, self.uint_expr(2)))
            elif writable_ints:
                v = self.rng.choice(writable_ints)
                self.lines.append("%s%s = %s;" % (pad, v, self.int_expr(2)))
        elif kind < 0.55:
            # if / else
            self.lines.append("%sif (%s) {" % (pad, self.cond(1)))
            self.block(d + 1, depth - 1)
            if self.rng.random() < 0.5:
                self.lines.append("%s} else {" % pad)
                self.block(d + 1, depth - 1)
            self.lines.append("%s}" % pad)
        elif kind < 0.72:
            # for 循环：计数器用新变量，次数常量
            n = self.rng.randint(1, 6)
            loop = self.fresh("i")
            self.lines.append("%sfor (int %s = 0; %s < %d; %s++) {"
                              % (pad, loop, loop, n, loop))
            saved_ints = list(self.ints)
            self.ints.append(loop)
            self.readonly.add(loop)
            self.block(d + 1, depth - 1)
            self.readonly.discard(loop)
            self.ints = saved_ints
            self.lines.append("%s}" % pad)
        elif kind < 0.78 and self.classes:
            # 直接改对象字段（这些字段都参与了最终累加）
            obj, fields = self.rng.choice(self.classes)
            field = self.rng.choice(fields)
            self.lines.append("%s%s.%s = %s;" % (pad, obj, field, self.int_expr(1)))
        elif kind < 0.82 and self.arrays:
            # 数组读写，下标固定落在 [0, ARRAY_LEN)
            arr = self.rng.choice(self.arrays)
            idx = self.rng.randrange(ARRAY_LEN)
            if self.rng.random() < 0.5:
                self.lines.append("%s%s[%d] = %s;" % (pad, arr, idx, self.int_expr(1)))
            else:
                v = self.fresh("t")
                self.lines.append("%sint %s = %s[%d];" % (pad, v, arr, idx))
                # 只在当前块内可见：登记为可写但不加入累加列表，
                # 否则块结束时它已离开作用域，累加会引用未声明变量。
                if d <= 1:
                    self.ints.append(v)
        elif kind < 0.86:
            # 对小范围值做 switch
            v = self.fresh("k")
            self.lines.append("%sint %s = %s;" % (pad, v, self.int_expr(1)))
            self.lines.append("%sswitch (%s) {" % (pad, v))
            used = set()
            for _ in range(self.rng.randint(1, 3)):
                c = self.rng.randrange(-3, 4)
                if c in used:
                    continue
                used.add(c)
                self.lines.append("%s    case %d { " % (pad, c))
                self.block(d + 2, depth - 1)
                self.lines.append("%s        break; }" % pad)
            self.lines.append("%s    default { break; }" % pad)
            self.lines.append("%s}" % pad)
        else:
            # 自增减：同样只作用于可写变量。
            writable = [v for v in self.vars if v not in self.readonly] + \
                       [v for v in self.ints if v not in self.readonly]
            if writable:
                v = self.rng.choice(writable)
                self.lines.append("%s%s %s;" % (pad, v, self.rng.choice(["++", "--"])))

    def program(self):
        uint_vars = [self.fresh("u") for _ in range(self.rng.randint(1, 3))]
        int_vars = [self.fresh("x") for _ in range(self.rng.randint(1, 3))]
        for v in uint_vars:
            self.lines.append("    uint %s = %d;" % (v, self.rng.randrange(0, 1 << 31)))
            self.vars.append(v)
        for v in int_vars:
            self.lines.append("    int %s = %d;" % (v, self.rng.randrange(-20, 21)))
            self.ints.append(v)

        if "objects" in self.features:
            # 每个类都建一个实例。种子值不同，保证各实例状态不同。
            for cls, arg in (("Base", ""), ("Mid", str(self.rng.randrange(-20, 21))),
                             ("Leaf", str(self.rng.randrange(-20, 21))), ("Implicit", "")):
                name = self.fresh("o")
                call = ("new %s()" % cls) if not arg else ("new %s(%s)" % (cls, arg))
                self.lines.append("    %s %s = %s;" % (cls, name, call))
                # 可见字段 = 本类声明的 + 继承来的。按类限定可写字段，
                # 否则会生成 `o.f` 这种「基类实例访问派生类字段」的写法。
                fields = {
                    "Base": ("a", "b"),
                    "Mid": ("a", "b", "c", "d"),
                    "Leaf": ("a", "b", "c", "d", "e"),
                    "Implicit": ("a", "b", "f"),
                }[cls]
                self.classes.append((name, fields))
                for field in fields:
                    self.ints.append(name + "." + field)

        if "arrays" in self.features:
            for _ in range(self.rng.randint(1, 2)):
                name = self.fresh("a")
                self.lines.append("    int %s[%d];" % (name, ARRAY_LEN))
                for i in range(ARRAY_LEN):
                    self.lines.append("    %s[%d] = %d;"
                                      % (name, i, self.rng.randrange(-20, 21)))
                self.arrays.append(name)
                for i in range(ARRAY_LEN):
                    self.ints.append("%s[%d]" % (name, i))

        self.block(1, self.rng.randint(1, 3))

        # 汇总成一个 0..255 的退出码：无符号累加后取模，两边定义一致。
        acc = self.fresh("acc")
        self.lines.append("    uint %s = 0;" % acc)
        for v in self.vars:
            self.lines.append("    %s = %s + %s;" % (acc, acc, v))
        for v in self.ints:
            self.lines.append("    %s = %s + (uint)(%s);" % (acc, acc, v))
        self.lines.append("    return (int)(%s %% 256);" % acc)
        body = "\n".join(self.lines)
        prefix = CLASS_DECL + "\n\n" if "objects" in self.features else ""
        return "%sint main() {\n%s\n}\n" % (prefix, body)

    def c_version(self, cm_source):
        """C 版本：只换类型关键字与 switch 的 case 写法，其余保持逐字一致。

        C-- 的 `case 1 { ... }` 等价于 C 的 `case 1: { ... }`（带花括号的语句）。
        """
        out = cm_source
        out = out.replace("uint ", "unsigned int ")
        out = out.replace("(uint)", "(unsigned int)")
        out = re.sub(r"(case\s+-?\d+)\s*\{", r"\1: {", out)
        out = re.sub(r"\bdefault\s*\{", "default: {", out)

        if "objects" in self.features:
            # `Mid m = new Mid(3);` -> `Base m; Mid_ctor(&m, 3);`
            def ctor(m):
                ind, cls, name, arg = m.group(1), m.group(2), m.group(3), m.group(4)
                arg = arg if arg else ""
                sep = ", " if arg else ""
                return "%sBase %s;\n%s%s_ctor(&%s%s%s);" % (ind, name, ind, cls, name, sep, arg)
            out = re.sub(r"(\n\s*)(Base|Mid|Leaf|Implicit) (\w+) = new \2\((-?\d*)\);", ctor, out)
            out = out.replace(CLASS_DECL, CLASS_DECL_C)
        return out.replace("int main()", "int main(void)")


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
    ap.add_argument("--count", type=int, default=60)
    ap.add_argument("--seed", type=int, default=20261210)
    ap.add_argument("--max-depth", type=int, default=3)
    ap.add_argument("--features", default="",
                    help="逗号分隔：objects,arrays。默认只有标量与控制流")
    args = ap.parse_args()

    clang = args.clang or shutil.which("clang")
    if not clang:
        print("跳过：找不到 clang", file=sys.stderr)
        return 0

    features = tuple(f.strip() for f in args.features.split(",") if f.strip())
    work = tempfile.mkdtemp(prefix="cminus-fuzz-")
    failures = []
    passed = 0
    rejected = 0
    try:
        for index in range(args.count):
            rng = random.Random(args.seed + index)
            generator = Gen(rng, features)
            source = generator.program()
            c_source = generator.c_version(source)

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
                # 生成器可能产出语言不接受的组合（例如重复声明）。
                # 这不算缺陷，但要计入「被拒绝」的数，避免悄悄变成空跑。
                rejected += 1
                if os.environ.get("CMINUS_FUZZ_VERBOSE"):
                    print("[rejected] f%d\n%s\n%s" % (index, source, log[:400]))
                continue

            rc, log = run([clang, "-x", "ir", "-O0", "-c", ll, "-o", obj])
            if rc != 0:
                failures.append("f%d: IR 被 clang 拒绝: %s\n%s" % (index, log[:300], source))
                continue
            rc, log = run([clang, obj, args.stubs, "-o", cm_exe])
            if rc != 0:
                failures.append("f%d: 链接失败: %s" % (index, log[:300]))
                continue

            rc, log = run([clang, "-O0", c, "-o", c_exe])
            if rc != 0:
                failures.append("f%d: clang 编译 C 版本失败: %s\n%s" % (index, log[:300], c_source))
                continue

            cm_rc, cm_err = run([cm_exe])
            c_rc, c_err = run([c_exe])
            if cm_rc != c_rc:
                failures.append("f%d: 退出码不一致 C--=%d clang=%d\n--- 源码 ---\n%s"
                                % (index, cm_rc, c_rc, source))
            else:
                passed += 1
    finally:
        shutil.rmtree(work, ignore_errors=True)

    print("随机程序差分：通过 %d，失败 %d，生成器被拒 %d（共 %d）"
          % (passed, len(failures), rejected, args.count))
    if failures:
        for failure in failures[:5]:
            print("  " + failure)
        if len(failures) > 5:
            print("  ... 另有 %d 项" % (len(failures) - 5))
        return 1
    if passed == 0:
        print("没有任何程序跑通，测试无效", file=sys.stderr)
        return 1
    print("通过")
    return 0


if __name__ == "__main__":
    sys.exit(main())

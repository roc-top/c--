#!/usr/bin/env python3
"""C-- 与 clang 的 IR / 机器码质量对照。

对 test/ir/compare/<name>.c-- 与同名 .c 执行：

  1. 两边都生成 LLVM IR（C-- 由本编译器生成，C 由 clang -O0 -emit-llvm 生成）；
  2. 两边 IR 都交给 clang 的 parser + verifier 校验；
  3. 统计 IR 指令数、内存操作数（alloca/load/store）和运行时辅助调用（cm_*）；
  4. 两边 IR 分别用 clang -O0 / -O2 汇编，逐函数统计机器指令条数：
       -O0 反映「IR 直接下沉成机器码」的质量；
       -O2 反映「LLVM 能从这份 IR 恢复出多少信息」的质量。
  5. 用运行时桩链接并运行，比较退出码（语义等价）。

机器指令数越低越好。比值只报告，默认不判失败；--strict-ratio N 时
C-- 的 -O2 汇编指令数超过 clang 的 N 倍即判失败。
"""
import argparse
import glob
import os
import re
import shutil
import subprocess
import sys
import tempfile

INSN_RE = re.compile(r"^\s+[a-z][a-z0-9.]*\s")
DIRECTIVE_RE = re.compile(r"^\s*\.")
LABEL_RE = re.compile(r"^[._A-Za-z][\w.$]*:\s*$")
MEM_OPS = ("alloca", "load", "store")
LABEL_WITH_COMMENT_RE = re.compile(
    r'^_?([A-Za-z$_.][\w$_.]*):\s*(?:##\s*@(?:"(.+)"|(.+)))?\s*$')


def run(cmd, timeout=180, cwd=None):
    try:
        p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                           timeout=timeout, cwd=cwd)
        return p.returncode, p.stdout.decode("utf-8", "replace"), p.stderr.decode("utf-8", "replace")
    except subprocess.TimeoutExpired:
        return 124, "", "timeout"


def ir_stats(text):
    """IR 规模与内存操作。跳过元数据、注释、空行与函数边界。"""
    stats = {"instructions": 0, "functions": 0, "declares": 0, "runtime_calls": 0}
    for op in MEM_OPS:
        stats[op] = 0
    for line in text.splitlines():
        stripped = line.strip()
        if not stripped or stripped[0] in ";!#}":
            continue
        if stripped.startswith("define "):
            stats["functions"] += 1
            continue
        if stripped.startswith("declare "):
            stats["declares"] += 1
            continue
        body = stripped.split("=", 1)[1].strip() if "=" in stripped[:80] else stripped
        opcode = body.split(" ", 1)[0].rstrip(",")
        if not opcode or not opcode[0].isalpha():
            continue
        stats["instructions"] += 1
        if opcode in stats:
            stats[opcode] += 1
        if opcode == "call" and "cm_" in body:
            stats["runtime_calls"] += 1
    return stats


def asm_per_function(path):
    """按函数统计汇编指令条数。

    macOS 的函数标签带 `## @"name"` 注释；Linux 的函数标签前有
    `.globl`/`.type ...,@function`、后跟 `.cfi_startproc`。两种都识别。
    """
    with open(path, encoding="utf-8", errors="replace") as f:
        lines = f.readlines()

    starts = {}
    for i, line in enumerate(lines):
        m = LABEL_WITH_COMMENT_RE.match(line)
        if not m:
            continue
        label = m.group(1)
        quoted = m.group(2) or (m.group(3).strip() if m.group(3) else None)
        name = quoted if quoted else label
        if name.startswith("L"):
            continue
        following = "".join(lines[i + 1:i + 3])
        preceding = "".join(lines[max(0, i - 1):i])
        if quoted or ".cfi_startproc" in following or ".type" in preceding:
            starts.setdefault(name, i)

    ordered = sorted(starts.items(), key=lambda item: item[1])
    counts = {}
    for idx, (name, start) in enumerate(ordered):
        end = ordered[idx + 1][1] if idx + 1 < len(ordered) else len(lines)
        count = 0
        for line in lines[start + 1:end]:
            if not INSN_RE.match(line):
                continue
            if DIRECTIVE_RE.match(line) or LABEL_RE.match(line):
                continue
            count += 1
        counts[name] = count
    return counts


def canonical_name(name):
    """把 C-- 的导出符号映射到 C 侧的名字。

    C-- 用 `$` 分层：`cm$Vec$dot` -> `Vec_dot`，`cm$sum` -> `sum`，
    `cm$Vec$Vec`（构造）-> `Vec_Vec`（C 侧写 `Vec_init`，自然配不上）。
    """
    if name.startswith("cm$"):
        name = name[3:]
    return name.replace("$", "_")


def compare_asm(cm_s, clang_s):
    """逐函数配对后再求和；cm_main 入口桩在 clang 侧不存在，自然被跳过。"""
    cm_fns = asm_per_function(cm_s)
    clang_fns = asm_per_function(clang_s)
    matched = []
    for cm_name, cm_count in cm_fns.items():
        canon = canonical_name(cm_name)
        if canon in clang_fns:
            matched.append((canon, cm_count, clang_fns[canon]))
    if matched:
        return sum(m[1] for m in matched), sum(m[2] for m in matched), matched
    return sum(cm_fns.values()), sum(clang_fns.values()), []


def body_only(matched):
    """去掉 main：main 里包含对象分配/GC 等运行时差异，不是指令选择质量。"""
    body = [m for m in matched if m[0] != "main"]
    return (sum(m[1] for m in body), sum(m[2] for m in body))


def ratio_of(cm, clang):
    return (float(cm) / clang) if clang else 1.0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--compiler", required=True)
    ap.add_argument("--suite", required=True)
    ap.add_argument("--stubs", required=True)
    ap.add_argument("--clang", default="")
    ap.add_argument("--strict-ratio", type=float, default=0.0)
    ap.add_argument("--verbose", action="store_true")
    args = ap.parse_args()

    clang = args.clang or shutil.which("clang")
    if not clang:
        print("跳过：找不到 clang", file=sys.stderr)
        return 0

    pairs = []
    for cm in sorted(glob.glob(os.path.join(args.suite, "*.c--"))):
        base = cm[:-4]
        if os.path.exists(base + ".c"):
            pairs.append((os.path.basename(base), cm, base + ".c"))
        else:
            print("警告：%s 缺少同名 .c 对照" % cm, file=sys.stderr)
    if not pairs:
        print("没有找到成对用例", file=sys.stderr)
        return 1

    work = tempfile.mkdtemp(prefix="cminus-cmp-")
    failures = []
    rows = []
    try:
        for name, cm_src, c_src in pairs:
            cm_ll = os.path.join(work, name + ".cminus.ll")
            c_ll = os.path.join(work, name + ".clang.ll")

            rc, out, err = run([args.compiler, "--emit-llvm", cm_src, "-o", cm_ll])
            if rc != 0:
                failures.append("%s: C-- 生成 IR 失败: %s" % (name, (err or out).strip()[-300:]))
                continue

            # -disable-O0-optnone：C 侧 IR 也要能被 -O2 优化，才和我们的 IR 可比。
            rc, out, err = run([clang, "-O0", "-Xclang", "-disable-O0-optnone",
                                "-S", "-emit-llvm", c_src, "-o", c_ll])
            if rc != 0:
                failures.append("%s: clang 生成 IR 失败: %s" % (name, err.strip()[-300:]))
                continue

            # clang -O0 的 IR 带 noinline，会阻止 -O2 内联，和我们的 IR 不可比。
            # 去掉它，让两边都按同样的可内联程度参与优化。
            with open(c_ll, encoding="utf-8", errors="replace") as f:
                c_text = f.read()
            c_text = re.sub(r"\bnoinline\b", "", c_text)
            with open(c_ll, "w", encoding="utf-8") as f:
                f.write(c_text)

            valid = True
            for label, ll in (("C--", cm_ll), ("clang", c_ll)):
                rc, out, err = run([clang, "-x", "ir", "-c", ll, "-o", os.devnull])
                if rc != 0:
                    noise = ("overriding the module target triple",)
                    lines = [l for l in err.splitlines()
                             if l.strip() and not any(n in l for n in noise)]
                    failures.append("%s: %s IR 被拒绝\n      %s" %
                                    (name, label, "\n      ".join(lines[:5])))
                    valid = False
            if not valid:
                continue

            cm_stats = ir_stats(open(cm_ll, encoding="utf-8", errors="replace").read())
            c_stats = ir_stats(open(c_ll, encoding="utf-8", errors="replace").read())

            asm = {}
            ok = True
            for opt in ("-O0", "-O2"):
                for label, ll in (("cm", cm_ll), ("clang", c_ll)):
                    out_s = os.path.join(work, "%s.%s%s.s" % (name, label, opt))
                    rc, out, err = run([clang, opt, "-S", ll, "-o", out_s])
                    if rc != 0:
                        failures.append("%s: %s IR 走 %s 汇编失败: %s" %
                                        (name, label, opt, err.strip()[-300:]))
                        ok = False
                    asm[(label, opt)] = out_s
            if not ok:
                continue

            cm_o0, c_o0, matched_o0 = compare_asm(asm[("cm", "-O0")], asm[("clang", "-O0")])
            cm_o2, c_o2, matched = compare_asm(asm[("cm", "-O2")], asm[("clang", "-O2")])
            b_o0 = body_only(matched_o0)
            b_o2 = body_only(matched)

            # 运行语义：C-- 侧需要 cm_main 桩，C 侧是普通 main，不能共用一个链接命令。
            cm_o = os.path.join(work, name + ".cminus.o")
            c_o = os.path.join(work, name + ".clang.o")
            cm_exe = os.path.join(work, name + "-cminus")
            c_exe = os.path.join(work, name + "-clang")

            rc, out, err = run([clang, "-O2", "-c", cm_ll, "-o", cm_o])
            rc2, out2, err2 = run([clang, cm_o, args.stubs, "-o", cm_exe])
            if rc != 0 or rc2 != 0:
                failures.append("%s: C-- 链接失败: %s" % (name, (err or err2).strip()[-300:]))
                continue

            rc, out, err = run([clang, "-O2", "-c", c_ll, "-o", c_o])
            rc2, out2, err2 = run([clang, c_o, "-o", c_exe]) if rc == 0 else (rc, "", err)
            if rc != 0 or rc2 != 0:
                failures.append("%s: clang 链接失败: %s" % (name, (err or err2).strip()[-300:]))
                continue

            cm_rc, _, cm_err = run([cm_exe])
            c_rc, _, c_err = run([c_exe])
            if cm_rc != c_rc:
                failures.append("%s: 退出码不一致 C--=%d clang=%d stderr=%r" %
                                (name, cm_rc, c_rc, (cm_err or c_err)[:200]))

            ratio_o2 = ratio_of(cm_o2, c_o2)
            if args.strict_ratio and ratio_o2 > args.strict_ratio:
                failures.append("%s: -O2 机器指令数为 clang 的 %.2fx（上限 %.2fx）: C--=%d clang=%d" %
                                (name, ratio_o2, args.strict_ratio, cm_o2, c_o2))

            rows.append(dict(name=name, cm_stats=cm_stats, c_stats=c_stats,
                             cm_o0=cm_o0, c_o0=c_o0, cm_o2=cm_o2, c_o2=c_o2,
                             ratio_o0=ratio_of(cm_o0, c_o0), ratio_o2=ratio_o2,
                             b_o0=b_o0[0], b_o0c=b_o0[1],
                             b_o2=b_o2[0], b_o2c=b_o2[1],
                             cm_rc=cm_rc, c_rc=c_rc, matched=matched))
    finally:
        shutil.rmtree(work, ignore_errors=True)

    header = ("%-16s %6s %6s %7s %7s %6s %7s %7s %6s %8s %8s %6s" %
              ("case", "IR", "IR(cl)", "O0", "O0(cl)", "x",
               "O2", "O2(cl)", "x", "bodyO0", "bodyO0cl", "x"))
    print(header)
    print("-" * len(header))
    folded = []
    for r in rows:
        note = ""
        # clang 把整个程序折叠成常数时，比的是「常量 vs 真实代码」，没有可比性。
        if r["c_o2"] <= 6:
            note = "  [clang 已常量折叠]"
            folded.append(r["name"])
        print("%-16s %6d %6d %7d %7d %5.2fx %7d %7d %5.2fx %8d %8d %5.2fx%s" % (
            r["name"], r["cm_stats"]["instructions"], r["c_stats"]["instructions"],
            r["cm_o0"], r["c_o0"], r["ratio_o0"],
            r["cm_o2"], r["c_o2"], r["ratio_o2"],
            r["b_o0"], r["b_o0c"], ratio_of(r["b_o0"], r["b_o0c"]), note))
        if args.verbose:
            print("    alloca/load/store/call(cm_*): %d/%d/%d/%d vs %d/%d/%d/%d" % (
                r["cm_stats"]["alloca"], r["cm_stats"]["load"],
                r["cm_stats"]["store"], r["cm_stats"]["runtime_calls"],
                r["c_stats"]["alloca"], r["c_stats"]["load"],
                r["c_stats"]["store"], r["c_stats"]["runtime_calls"]))
            print("    exit: C--=%d clang=%d" % (r["cm_rc"], r["c_rc"]))
            for fn, cm_count, c_count in r["matched"]:
                if cm_count != c_count:
                    print("    fn %-16s asm@O2 %d vs %d" % (fn, cm_count, c_count))

    print("\n对照 %d 个用例，失败 %d" % (len(pairs), len(failures)))
    if folded:
        print("注意：%s 的 clang -O2 产物被常量折叠成常数，其指令数比值不具可比性。"
              % "、".join(folded))
    if failures:
        for failure in failures:
            print("  " + failure)
        return 1
    print("通过")
    return 0


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
"""生成质量回归：死块、switch 展开与调试元数据开关。

这三项都是「产物形状」问题，语义测试和 LLVM 校验都发现不了：

  1. 守卫子句（if (cond) { return; }）密集时，终结后的分支不应再生成
     空的 unreachable 块。以前每个守卫子句留下一个死块和一条死 br。
  2. 单个 switch 的 case 数量在阈值以内时必须折叠成一条 switch 指令，
     而不是退化成比较链（几百个 case 会让 CFG 膨胀数倍）。
  3. --no-debug-info 不输出 !dbg，-g 覆盖 CM_NO_DEBUG_INFO 强制输出。

用法：check_ir_hygiene.py --compiler <c--> [--work <目录>]
"""
import argparse
import os
import re
import subprocess
import sys
import tempfile


def run(cmd, env=None):
    p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
    return p.returncode, p.stdout.decode("utf-8", "replace"), p.stderr.decode("utf-8", "replace")


def compile_ir(compiler, src, out, extra=(), env=None):
    rc, _, err = run([compiler, src, "--emit-llvm", "-o", out, *extra], env=env)
    if rc != 0:
        raise RuntimeError("编译失败 %s: %s" % (src, err.strip()[:400]))
    with open(out, encoding="utf-8") as f:
        return f.read()


def block_labels(ir):
    """函数体里形如 `name:` 的块标签（不含 define 行与指令）。"""
    return re.findall(r"^((?:[A-Za-z0-9_.$]|\\.)+):$", ir, re.MULTILINE)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--compiler", required=True)
    ap.add_argument("--work", default="")
    args = ap.parse_args()

    work = args.work or tempfile.mkdtemp(prefix="cminus-hygiene-")
    os.makedirs(work, exist_ok=True)
    failures = []

    def path(name, text):
        full = os.path.join(work, name)
        with open(full, "w", encoding="utf-8") as f:
            f.write(text)
        return full

    # 1. 守卫子句不产生死块：1000 个 `if (s > i) { return 1; }`
    guards = path("guards.c--",
                  "int main() {\n  int s = 0;\n" +
                  "".join("  if (s > %d) { return 1; }\n" % i for i in range(1000)) +
                  "  return s;\n}\n")
    ir = compile_ir(args.compiler, guards, os.path.join(work, "guards.ll"))
    dead = [b for b in block_labels(ir) if b.startswith("unreach")]
    if dead:
        failures.append("守卫子句产生了 %d 个 unreachable 死块（首个 %s）" % (len(dead), dead[0]))

    # 2. switch 折叠：400 个 case 必须仍是一条 switch 指令。
    cases = "".join("    case %d { s = %d; break; }\n" % (i, i) for i in range(400))
    sw = path("switch.c--",
              "int main() {\n  int s = 0;\n  switch (s) {\n" +
              cases + "    default { break; }\n  }\n  return s;\n}\n")
    ir = compile_ir(args.compiler, sw, os.path.join(work, "switch.ll"))
    if "switch i32" not in ir:
        failures.append("400 个 case 没有折叠成 switch 指令，退化成比较链")

    # 3. 调试元数据开关
    tiny = path("tiny.c--", "int main() {\n  int x = 1;\n  return x;\n}\n")
    default_ir = compile_ir(args.compiler, tiny, os.path.join(work, "default.ll"))
    if "!dbg" not in default_ir:
        failures.append("默认产物缺少 !dbg（默认应输出调试元数据）")

    off_ir = compile_ir(args.compiler, tiny, os.path.join(work, "off.ll"),
                        extra=("--no-debug-info",))
    if "!dbg" in off_ir:
        failures.append("--no-debug-info 仍然输出了 !dbg")
    if len(off_ir) >= len(default_ir):
        failures.append("--no-debug-info 的产物没有变小")

    env = dict(os.environ)
    env["CM_NO_DEBUG_INFO"] = "1"
    forced_ir = compile_ir(args.compiler, tiny, os.path.join(work, "forced.ll"),
                           extra=("-g",), env=env)
    if "!dbg" not in forced_ir:
        failures.append("-g 未能覆盖 CM_NO_DEBUG_INFO")

    if failures:
        print("生成质量回归失败 %d 项：" % len(failures))
        for f in failures:
            print("  " + f)
        return 1
    print("生成质量回归通过：死块 0、switch 折叠、调试元数据开关正常")
    return 0


if __name__ == "__main__":
    sys.exit(main())

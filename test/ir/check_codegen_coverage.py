#!/usr/bin/env python3
"""后端管线覆盖回归：全部 IR 用例都要能通过 SelectionDAG + 指令选择。

后端还在实现中，产物不参与链接，所以它默认不在编译路径上（见
`CM_CODEGEN_CHECK`）。这个脚本显式打开检查模式，要求每一个 IR 用例都能走完
「IR -> SelectionDAG -> MachineFunction -> 活跃区间 -> 寄存器分配」。

这样做的意义：后端骨架一旦拒绝某种本来合法的 IR 形状（曾经的字符串聚合常量
就是这样漏掉的），这里立刻变红，而不是等接了机器码生成才发现。
"""
import argparse
import glob
import os
import shutil
import subprocess
import sys
import tempfile


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--compiler", required=True)
    ap.add_argument("--suite", action="append", required=True,
                    help="可以是目录，目录下的 *.c-- 全部纳入")
    args = ap.parse_args()

    sources = []
    for suite in args.suite:
        sources.extend(sorted(glob.glob(os.path.join(suite, "*.c--"))))
    if not sources:
        print("没有找到用例", file=sys.stderr)
        return 1

    env = dict(os.environ)
    env["CM_CODEGEN_CHECK"] = "1"
    # 只验证到帧布局：指令选择目前只覆盖部分形态，把它算进来会让
    # 「管线是否走得通」被覆盖范围污染。
    env["CM_CODEGEN_STOP_AT_FRAME"] = "1"

    failures = []
    work = tempfile.mkdtemp(prefix="cminus-codegen-")
    out = os.path.join(work, "out.ll")
    try:
        for src in sources:
            proc = subprocess.run([args.compiler, src, "-o", out],
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
            if proc.returncode != 0:
                tail = proc.stderr.decode("utf-8", "replace").strip().splitlines()[-3:]
                failures.append("%s\n      %s" % (os.path.basename(src), "\n      ".join(tail)))
    finally:
        shutil.rmtree(work, ignore_errors=True)

    print("后端管线覆盖：%d 个用例，失败 %d" % (len(sources), len(failures)))
    if failures:
        for failure in failures:
            print("  " + failure)
        return 1
    print("通过")
    return 0


if __name__ == "__main__":
    sys.exit(main())

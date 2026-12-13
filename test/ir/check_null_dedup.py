#!/usr/bin/env python3
"""判空去重的回归守卫。

irgen 会在同一路径上对同一个变量只查一次空引用，写入该变量或进入新的
用户基本块后重新检查。这里用两份源码把三条规则固定下来：

  1. 同一变量连续多次解引用 -> 只查一次；
  2. 变量被重新赋值（可能是 null） -> 必须重新查；
  3. 循环体里的解引用 -> 检查落在循环体内（静态一条，每轮执行）。

少查就是漏掉语言要求的运行时错误，多查是纯粹的开销，两者都要挡住。
"""
import argparse
import os
import shutil
import subprocess
import sys
import tempfile

CASES = [
    # (名字, 源码, 期望的 icmp-ne-null 条数)
    ("single-use-per-path", """
class B { public int v; public B(int x) { v = x; } }
int main() {
    B a = new B(7);
    return a.v + a.v + a.v;
}
""", 1),
    ("recheck-after-reassign", """
class B { public int v; public B(int x) { v = x; } }
int main() {
    B a = new B(7);
    int s = a.v;
    a = null;
    s = s + a.v;
    return s;
}
""", 2),
    ("recheck-across-blocks", """
class B { public int v; public B(int x) { v = x; } }
int main() {
    B a = new B(7);
    int s = 0;
    for (int i = 0; i < 3; i++) {
        s = s + a.v;
    }
    return s;
}
""", 1),
    ("distinct-vars", """
class B { public int v; public B(int x) { v = x; } }
int main() {
    B a = new B(1);
    B b = new B(2);
    return a.v + b.v + a.v + b.v;
}
""", 2),
]


def run(cmd, timeout=120):
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          timeout=timeout)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--compiler", required=True)
    args = ap.parse_args()

    work = tempfile.mkdtemp(prefix="cminus-nullchk-")
    failures = []
    try:
        for name, source, want in CASES:
            src = os.path.join(work, name + ".c--")
            ll = os.path.join(work, name + ".ll")
            with open(src, "w", encoding="utf-8") as f:
                f.write(source)

            proc = run([args.compiler, "--emit-llvm", src, "-o", ll])
            if proc.returncode != 0:
                failures.append("%s: 生成 IR 失败: %s" %
                                (name, proc.stderr.decode("utf-8", "replace").strip()[-300:]))
                continue

            with open(ll, encoding="utf-8", errors="replace") as f:
                text = f.read()
            got = text.count("icmp ne ptr")
            if got != want:
                failures.append("%s: 判空检查 %d 条，期望 %d 条" % (name, got, want))
                failures.append("      " + "\n      ".join(
                    line.strip() for line in text.splitlines()
                    if "icmp ne ptr" in line)[:400])
    finally:
        shutil.rmtree(work, ignore_errors=True)

    print("判空去重回归：%d 个用例，失败 %d" % (len(CASES), len(failures)))
    if failures:
        for failure in failures:
            print("  " + failure)
        return 1
    print("通过")
    return 0


if __name__ == "__main__":
    sys.exit(main())

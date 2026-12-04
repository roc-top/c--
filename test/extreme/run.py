#!/usr/bin/env python3
"""语法、语义、GC 泄漏和调度压力的边界测试。失败不中断后续项目。"""
import argparse, contextlib, json, os, pathlib, subprocess, sys, tempfile

root = pathlib.Path(__file__).resolve().parents[2]
here = pathlib.Path(__file__).resolve().parent
run_index = 0

def run(cmd, timeout, cwd=None):
    global run_index
    run_index += 1
    log_dir = os.environ.get("CMINUS_EXTREME_LOG_DIR")
    def record(status, out, err):
        if log_dir:
            folder = pathlib.Path(log_dir)
            folder.mkdir(parents=True, exist_ok=True)
            stem = folder / ("%04d" % run_index)
            stem.with_suffix(".stdout").write_text(out, encoding="utf-8")
            stem.with_suffix(".stderr").write_text(err, encoding="utf-8")
            stem.with_suffix(".json").write_text(json.dumps(dict(command=[str(x) for x in cmd],
                cwd=str(cwd or pathlib.Path.cwd()), timeout=timeout, status=status), indent=2), encoding="utf-8")
        return status, out, err
    try:
        result = subprocess.run(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=timeout)
    except subprocess.TimeoutExpired as error:
        text = (error.stdout or b"").decode("utf-8", "replace")
        err = (error.stderr or b"").decode("utf-8", "replace")
        return record("timeout", text, err)
    out = result.stdout.decode("utf-8", "replace")
    err = result.stderr.decode("utf-8", "replace")
    return record(result.returncode, out, err)

def linux_max_map_count():
    """Linux 的 vm.max_map_count；非 Linux 或读取失败返回 None（表示没有该限制）。"""
    try:
        return int(pathlib.Path("/proc/sys/vm/max_map_count").read_text())
    except (OSError, ValueError):
        return None

def unmet_requirement(needs_file):
    """<name>.needs 形如 `maps=300000`：Linux 上要求的最小 vm.max_map_count。
    每个挂起任务的栈各占内核映射项（见 document/guides/known-issues.md 第 6 项），
    百万级任务的用例在默认上限下无法运行。条件不满足时返回说明文本，否则返回 None。"""
    if not needs_file.is_file():
        return None
    have = linux_max_map_count()
    if have is None:
        return None
    for line in needs_file.read_text().splitlines():
        line = line.strip()
        if line.startswith("maps="):
            need = int(line[len("maps="):])
            if have < need:
                return "需要 vm.max_map_count >= %d，当前 %d；可用 sysctl -w vm.max_map_count=%d 调整" % (need, have, need)
    return None

def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--compiler", default=str(root / "build" / "c--"))
    parser.add_argument("--mode", choices=("lang", "all"), default="all")
    parser.add_argument("--tasks", type=int, default=200000)
    args = parser.parse_args()
    compiler = pathlib.Path(args.compiler)
    if not compiler.is_file():
        print("找不到编译器:", compiler)
        return 1
    failed = []
    skipped = []

    def check(name, ok, detail):
        print(("PASS" if ok else "FAIL"), name)
        if detail:
            print(detail.rstrip())
        if not ok:
            failed.append(name)

    retained = os.environ.get("CMINUS_EXTREME_WORK_DIR")
    if retained:
        pathlib.Path(retained).mkdir(parents=True, exist_ok=True)
    context = contextlib.nullcontext(retained) if retained else tempfile.TemporaryDirectory(prefix="cminus-extreme-")
    with context as tmp:
        work = pathlib.Path(tmp)
        for source in sorted((here / "ok").glob("*.c--")):
            exe = work / source.stem
            reason = unmet_requirement(here / "ok" / (source.stem + ".needs"))
            if reason:
                print("SKIP", source.stem)
                print(reason)
                skipped.append(source.stem)
                continue
            code, out, err = run([str(compiler), str(source), "-o", str(exe)], 60)
            if code != 0 or not exe.is_file():
                check(source.stem, False, "编译失败\n" + out + err)
                continue
            code, out, err = run([str(exe)], 120)
            expect = (here / "ok" / (source.stem + ".expect")).read_text(encoding="utf-8")
            lines = expect.splitlines()
            want_code = int(lines[0])
            want_out = "\n".join(lines[1:]) + ("\n" if len(lines) > 1 else "")
            got = out if out.endswith("\n") or out == "" else out + "\n"
            ok = code == want_code and got == want_out and err == ""
            check(source.stem, ok, "" if ok else "exit=%s\n%s%s" % (code, got, err))

        for source in sorted((here / "reject").glob("*.c--")):
            exe = work / source.stem
            code, out, err = run([str(compiler), str(source), "-o", str(exe)], 30)
            rejected = code not in (0, "timeout") and not exe.exists()
            check("reject " + source.stem, rejected, "" if rejected else out + err)

        # 编译通过、运行时应以非零退出码报错（而不是崩溃或静默）。
        # .expect 第一行为退出码，第二行为 stderr 中必须出现的文本。
        for source in sorted((here / "fail").glob("*.c--")):
            exe = work / source.stem
            code, out, err = run([str(compiler), str(source), "-o", str(exe)], 60)
            if code != 0 or not exe.is_file():
                check("fail " + source.stem, False, "编译失败\n" + out + err)
                continue
            code, out, err = run([str(exe)], 60)
            lines = (here / "fail" / (source.stem + ".expect")).read_text(encoding="utf-8").splitlines()
            want_code = int(lines[0])
            ok = code == want_code and lines[1] in err
            check("fail " + source.stem, ok, "" if ok else "exit=%s\n%s%s" % (code, out, err))

        if args.mode == "all":
            leak = work / "leak"
            cxx = os.environ.get("CXX", "c++")
            code, out, err = run([cxx, "-O2", "-std=c++14", "-pthread", str(root / "test/stress/leak.cpp"), "-o", str(leak)], 60)
            if code != 0:
                check("heap-leak", False, out + err)
            else:
                code, out, err = run([str(leak)], 60)
                check("heap-leak", code == 0 and "leak ok" in out, out + err)

            scale = work / "scaling"
            code, out, err = run([cxx, "-O2", "-std=c++14", "-pthread", str(root / "test/stress/scaling.cpp"), "-o", str(scale)], 60)
            if code != 0:
                check("scheduler-perf", False, out + err)
            else:
                ok = True
                detail = []
                for workers in (1, 4):
                    code, out, err = run([str(scale), str(workers), str(args.tasks)], 120)
                    detail.append((out + err).strip())
                    ok = ok and code == 0 and "throughput=" in out
                check("scheduler-perf", ok, "\n".join(detail))

            gc = work / "gc"
            code, out, err = run([cxx, "-O2", "-std=c++14", "-pthread", str(root / "test/stress/gc.cpp"), "-o", str(gc)], 60)
            if code != 0:
                check("gc-perf", False, out + err)
            else:
                code, out, err = run([str(gc)], 120)
                check("gc-perf", code == 0 and "remaining=0" in out, out + err)

    if failed:
        print("Failed:", ", ".join(failed))
        return 1
    if skipped:
        print("extreme ok（跳过 %d 项：%s）" % (len(skipped), ", ".join(skipped)))
    else:
        print("extreme ok")
    return 0

if __name__ == "__main__":
    sys.exit(main())

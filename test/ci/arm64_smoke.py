#!/usr/bin/env python3
"""Bounded native smoke suite (ARM64/x64); keep every command, output and failure for replay."""
import argparse
import json
import os
import pathlib
import platform
import shlex
import signal
import shutil
import subprocess
import sys
import time

ROOT = pathlib.Path(__file__).resolve().parents[2]
BUILD = ROOT / 'build-arm64-smoke'
OUT = ROOT / 'ci-results'


def main():
    # Hosted Windows consoles may use a legacy code page; CI logs are UTF-8.
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, 'reconfigure'):
            stream.reconfigure(encoding='utf-8', errors='replace')
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--repeat', type=int, default=int(os.getenv('SMOKE_REPEAT', '100')))
    parser.add_argument('--tasks', type=int, default=int(os.getenv('SMOKE_TASKS', '1000000')))
    parser.add_argument('--arch', choices=('arm64', 'x64', 'any'), default=os.getenv('SMOKE_ARCH', 'arm64'))
    args = parser.parse_args()
    expected_machines = {'arm64': ('arm64', 'aarch64'), 'x64': ('x86_64', 'amd64', 'x64')}
    if not 1 <= args.repeat <= 1000 or not 1 <= args.tasks <= 1000000:
        parser.error('repeat must be 1..1000; tasks must be 1..1000000')
    OUT.mkdir(exist_ok=True)
    os.environ['CMINUS_EXTREME_WORK_DIR'] = str(OUT / 'extreme-work')
    os.environ['CMINUS_EXTREME_LOG_DIR'] = str(OUT / 'extreme-logs')
    results = []
    metadata = dict(platform=platform.platform(), machine=platform.machine(),
                    python=sys.version, cpu_count=os.cpu_count(),
                    commit=os.getenv('GITHUB_SHA'), run_url=(
                        f"https://github.com/{os.getenv('GITHUB_REPOSITORY')}/actions/runs/{os.getenv('GITHUB_RUN_ID')}"),
                    repeat=args.repeat, tasks=args.tasks,
                    environment={k: os.getenv(k) for k in ('CXX', 'CC', 'MSYSTEM', 'RUNNER_ARCH', 'RUNNER_OS', 'SMOKE_ARCH')})
    (OUT / 'environment.json').write_text(json.dumps(metadata, indent=2), encoding='utf-8')
    expected = expected_machines.get(args.arch)
    if expected and platform.machine().lower() not in expected:
        raise SystemExit(f'Native {args.arch} Python/host required: ' + platform.machine())

    def run(name, command, timeout=120, extra=None, cwd=ROOT):
        command = [str(x) for x in command]
        print(name + ': ' + shlex.join(command), flush=True)
        start = time.monotonic()
        env = os.environ.copy()
        env.update(extra or {})
        status = None
        with (OUT / (name + '.log')).open('wb') as log:
            try:
                proc = subprocess.Popen(command, cwd=cwd, env=env, stdout=log,
                                        stderr=subprocess.STDOUT, start_new_session=os.name != 'nt')
                try:
                    status = proc.wait(timeout=timeout)
                except subprocess.TimeoutExpired:
                    if os.name == 'nt':
                        subprocess.run(['taskkill', '/PID', str(proc.pid), '/T', '/F'], stdout=log, stderr=log)
                    else:
                        os.killpg(proc.pid, signal.SIGKILL)
                    proc.wait()
                    status = 'timeout'
            except OSError as error:
                log.write(str(error).encode())
                status = 'launch-error'
        results.append(dict(name=name, command=command, environment=extra or {},
                            cwd=str(cwd), status=status, timeout=timeout, seconds=round(time.monotonic()-start, 3)))
        (OUT / 'summary.json').write_text(json.dumps(results, indent=2), encoding='utf-8')
        print(f'{name}: {status}', flush=True)
        if status != 0:
            print((OUT / (name + '.log')).read_text(encoding='utf-8', errors='replace')[-16000:], flush=True)
        return status == 0

    def debug(name, command, cwd=ROOT, extra=None):
        debugger = shutil.which('gdb') or shutil.which('lldb')
        if not debugger:
            (OUT / 'debugger-unavailable.txt').write_text('Install gdb or lldb; see replay-failures.sh')
            return
        if pathlib.Path(debugger).stem == 'gdb':
            prefix = [debugger, '--batch', '-ex', 'set pagination off', '-ex', 'run',
                '-ex', 'thread apply all bt full', '-ex', 'info registers', '--args']
        else:
            if name == 'runtime_stackful_capacity_queue':
                run('debug-' + name, [debugger, '--batch', '-o',
                    'command script import ' + shlex.quote(str(ROOT / 'test/ci/capture_hang.py')),
                    '-o', 'capture-hang', '--'] + command, 45, extra=extra, cwd=cwd)
                return
            prefix = [debugger, '--batch', '-o', 'run', '-k', 'thread backtrace all',
                '-k', 'register read', '--']
        run('debug-' + name, prefix + command, 180, extra=extra, cwd=cwd)

    run('compiler-version', [os.getenv('CXX', 'c++'), '--version'])
    run('cmake-version', ['cmake', '--version'])
    run('git-revision', ['git', 'rev-parse', 'HEAD'])
    if platform.system() == 'Linux':
        run('cpu', ['lscpu'])
        run('limits', ['sh', '-c', 'ulimit -a; cat /proc/meminfo; cat /proc/sys/vm/max_map_count'])
    elif platform.system() == 'Darwin':
        run('host', ['sysctl', 'hw.model', 'hw.memsize', 'hw.ncpu'])
    run('source-snapshot', ['git', 'archive', '--format=tar.gz', '-o', OUT / 'source.tar.gz', 'HEAD'])
    configured = run('configure', ['cmake', '-S', 'test', '-B', BUILD, '-G', 'Ninja',
        '-DCMAKE_BUILD_TYPE=RelWithDebInfo', '-DCMAKE_EXPORT_COMPILE_COMMANDS=ON'], 300)
    built = configured and run('build', ['cmake', '--build', BUILD, '--parallel', '2', '--verbose'], 1800)
    if built:
        test_filter = os.getenv('SMOKE_TEST_FILTER', '')
        selection = ['-R', test_filter] if test_filter else []
        run('test-inventory', ['ctest', '--test-dir', BUILD, '--show-only=json-v1'])
        run('full-regression', ['ctest', '--test-dir', BUILD] + selection + ['--verbose', '--no-tests=error',
            '--timeout', '180', '--parallel', '1', '--output-junit', OUT / 'regression.xml'], 1800)
        # Capture failures now: later CTest runs overwrite LastTestsFailed.log.
        failed = BUILD / 'Testing/Temporary/LastTestsFailed.log'
        if failed.exists():
            (OUT / 'failed-tests.txt').write_bytes(failed.read_bytes())
        run('runtime-repeat', ['ctest', '--test-dir', BUILD, '-R', test_filter or '^runtime($|_)',
            '--repeat', f'until-fail:{args.repeat}', '--verbose', '--no-tests=error',
            '--timeout', '120', '--parallel', '1', '--output-junit', OUT / 'repeat.xml'], 3000)
        if failed.exists():
            (OUT / 'repeat-failed-tests.txt').write_bytes(failed.read_bytes())
        if os.name == 'nt':
            system32 = pathlib.Path(os.environ['SystemRoot']) / 'System32'
            run('network-after-repeat', [system32 / 'netstat.exe', '-ano'], 45)
            run('tcp-port-range', [system32 / 'netsh.exe', 'int', 'ipv4', 'show', 'dynamicport', 'tcp'], 30)
        # Re-run up to five failed CTest commands under a native debugger.
        # Original failures stay failures even if a timing-sensitive rerun passes.
        try:
            inventory = json.loads((OUT / 'test-inventory.log').read_text())
            names = set()
            for path in OUT.glob('*failed-tests.txt'):
                names.update(line.split(':', 1)[1] for line in path.read_text().splitlines() if ':' in line)
            primary_file = OUT / 'failed-tests.txt'
            primary = set(line.split(':', 1)[1] for line in primary_file.read_text().splitlines() if ':' in line) if primary_file.exists() else set()
            selected = sorted([t for t in inventory['tests'] if t['name'] in names], key=lambda t: t['name'] not in primary)
            for test in selected[:5]:
                properties = {p['name']: p['value'] for p in test.get('properties', [])}
                extra = dict(v.split('=', 1) for v in properties.get('ENVIRONMENT', []) if '=' in v)
                debug(test['name'], test['command'], extra=extra,
                      cwd=properties.get('WORKING_DIRECTORY', str(BUILD)))
        except (ValueError, KeyError, OSError) as error:
            (OUT / 'debugger-error.txt').write_text(str(error))
        cxx = os.getenv('CXX', 'c++')
        suffix = '.exe' if os.name == 'nt' else ''
        for source in ('scaling', 'gc', 'stack_extreme', 'stack_large_repro', 'stack_recursive'):
            exe = OUT / (source + suffix)
            command = [cxx, '-O2', '-g', '-std=c++14', '-pthread', '-fno-omit-frame-pointer',
                       '-fno-stack-check', ROOT / f'test/stress/{source}.cpp', '-o', exe]
            if os.name == 'nt':
                command += ['-lws2_32', '-lwinmm', '-lntdll', ROOT / 'src/runtime/chkstk_win.cpp']
            if run('compile-' + source, command, 180):
                if source == 'scaling':
                    for workers in (1, 2, 4, 8):
                        run(f'scaling-{workers}', [exe, workers, args.tasks], 120)
                else:
                    if not run(source, [exe], 180):
                        debug(source, [str(exe)])
        for growth, budget in [('0', '65536'), ('100', '1024'), ('100000', '0')]:
            run(f'gc-config-{growth}-{budget}', [BUILD / ('runtime_cases' + suffix), 'gc_graph'],
                extra={'CMINUS_GC_GROWTH': growth, 'CMINUS_GC_BUDGET': budget})
    # Commands use repo-relative paths so the replay survives moving the checkout.
    lines = ['#!/usr/bin/env bash', 'set -uo pipefail', 'cd "$(dirname "$0")/.."',
             '# Restore this artifact as ci-results/ in the matching source checkout.',
             '# Run in bash (Windows: MSYS2 CLANGARM64); see environment.json.']
    for item in results:
        if item['status'] != 0:
            command = [x.replace(str(ROOT) + os.sep, '').replace(str(ROOT) + '/', '') for x in item['command']]
            prefix = ' '.join(shlex.quote(k + '=' + v) for k, v in item['environment'].items())
            workdir = item['cwd'].replace(str(ROOT), '.', 1)
            lines += ['# ' + item['name'], '(cd ' + shlex.quote(workdir) + ' && ' +
                      (prefix + ' ' if prefix else '') + shlex.join(command) + ')']
    (OUT / 'replay-failures.sh').write_text('\n'.join(lines) + '\n', encoding='utf-8', newline='\n')
    failed_names = [r['name'] for r in results if r['status'] != 0]
    print('Failures:', failed_names, flush=True)
    return int(bool(failed_names))


if __name__ == '__main__':
    sys.exit(main())

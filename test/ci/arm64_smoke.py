"""Build on a native runner, check object architectures, and exercise the linked runtime."""
import argparse
import os
from pathlib import Path
import platform
import subprocess
import sys

# 日志里含中文；Windows 控制台默认 cp1252，直接 print 会 UnicodeEncodeError
# 并以退出码 1 结束，把真正的构建/测试失败盖掉。
if hasattr(sys.stdout, 'reconfigure'):
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')

root = Path(__file__).resolve().parents[2]
build = root / 'build-arm64-smoke'
logs = root / 'ci-results'
exe = '.exe' if os.name == 'nt' else ''
compiler = build / ('c--' + exe)


def disable_core_dumps():
    if os.name == 'posix':
        import resource
        resource.setrlimit(resource.RLIMIT_CORE, (0, 0))


def run(name, *cmd, timeout=600, expected=0, env_updates=None, limit_core=False):
    print('::group::' + name, flush=True)
    log = logs / (name + '.log')
    env = os.environ.copy()
    if env_updates:
        env.update(env_updates)
    try:
        with log.open('wb') as out:
            result = subprocess.run(list(map(str, cmd)), cwd=root, stdout=out,
                                    stderr=subprocess.STDOUT, timeout=timeout, env=env,
                                    preexec_fn=disable_core_dumps if (limit_core and os.name == 'posix') else None)
    except subprocess.TimeoutExpired:
        text = log.read_text(encoding='utf-8', errors='replace')
        if text:
            print(text[-24000:])
        print('::endgroup::', flush=True)
        raise
    text = log.read_text(encoding='utf-8', errors='replace')
    print(text[-24000:] if result.returncode != expected else text[-600:])
    print('::endgroup::', flush=True)
    if result.returncode != expected:
        raise RuntimeError(f'{name} exited {result.returncode}, expected {expected}')
    return text


def objects():
    # Cross-emission must not depend on the host OS or CPU.
    for osname, offset, arm, intel in [
        ('macos', 4, b'\x0c\0\0\x01', b'\x07\0\0\x01'),
        ('linux', 18, b'\xb7\0', b'\x3e\0'),
        ('windows', 0, b'\x64\xaa', b'\x64\x86'),
    ]:
        for arch, signature in [('arm64', arm), ('x86_64', intel)]:
            name = f'{osname}-{arch}'
            path = logs / (name + '.o')
            run(name, compiler, '--type=obj', '--platform=' + osname, '--arch=' + arch,
                'test/e2e/stack_relocation.c--', '-o', path)
            data = path.read_bytes()
            if not data[offset:].startswith(signature):
                raise RuntimeError(f'wrong machine type in {name}')
            if osname == 'windows' and arch == 'x86_64':
                sections = int.from_bytes(data[2:4], 'little')
                names = []
                for i in range(sections):
                    start = 20 + 40 * i
                    names.append(data[start:start + 8].rstrip(b'\0').decode('ascii', 'replace'))
                if '.pdata' not in names or '.xdata' not in names:
                    raise RuntimeError(f'missing COFF unwind sections in {name}: {names}')


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--arch', choices=['arm64', 'x64'], default='arm64')
    args = parser.parse_args()
    machine = platform.machine().lower()
    supported = {'arm64': ('arm64', 'aarch64'), 'x64': ('x86_64', 'amd64', 'x64')}
    if machine not in supported[args.arch]:
        sys.exit(f'Expected native {args.arch}, got {machine}')
    repeat = int(os.getenv('SMOKE_REPEAT') or 1)
    tasks = int(os.getenv('SMOKE_TASKS') or 1000)
    if not 1 <= repeat <= 1000 or not 1 <= tasks <= 1000000:
        parser.error('invalid repeat or tasks')
    logs.mkdir(exist_ok=True)
    run('configure', 'cmake', '-S', 'test', '-B', build, '-G', 'Ninja',
        '-DCMAKE_BUILD_TYPE=Release', '-DCMAKE_EXPORT_COMPILE_COMMANDS=ON')
    run('build', 'cmake', '--build', build, '--parallel', '3', timeout=1200)
    objects()
    ctest = ['ctest', '--test-dir', build, '--no-tests=error', '--output-on-failure', '-j', '3']
    pattern = os.getenv('SMOKE_TEST_FILTER')
    if pattern:
        ctest.extend(['-R', pattern])
    run('regression', *ctest, timeout=2400)
    run('runtime-build', os.getenv('CXX') or 'c++', '-O2', '-std=c++17', '-pthread',
        '-fno-omit-frame-pointer', '-fno-stack-check', 'test/runtime_test.cpp',
        'test/runtime_async_stubs.cpp', 'src/runtime/cabi/runtime_async_entry.cpp',
        'src/runtime/cabi/stack_switch_arm64_linux.cpp',
        'src/runtime/HeapTls.cpp', '-o', build / ('runtime-test' + exe),
        *(['-lws2_32', '-lwinmm', '-lntdll'] if exe else []))
    for i in range(repeat):
        # Exit instead of dumping a multi-GB core from a C++ test process; the
        # edge trace in the captured log identifies where it stopped.
        run(f'runtime-{i}', build / ('runtime-test' + exe), timeout=120,
            env_updates={'CMINUS_WATCHDOG_MS': '90000',
                         'CMINUS_WATCHDOG_MODE': 'exit',
                         'CMINUS_WATCHDOG_EXIT_CODE': '124',
                         'CMINUS_EDGE_TRACE': '1'},
            limit_core=True)
    sample = build / 'tasks.c--'
    sample.write_text('int identity(int n) { return n; }\n'
                      'int main() { for (int i=0; i<' + str(tasks) + '; i++) {'
                      'int r=await identity(i); if (r!=i) { return 1; } } return 0; }\n')
    run('stress-build', compiler, sample, '-o', build / ('stress' + exe))
    run('stress', build / ('stress' + exe), timeout=600,
        env_updates={'CMINUS_WATCHDOG_MS': '300000'})
    run('server-build', compiler, 'document/examples/http_server.c--',
        '-o', build / ('server' + exe))
    run('http', sys.executable, 'test/http/run.py', '--server', build / ('server' + exe),
        '--port', '8080', '--out', logs / 'http', timeout=240,
        env_updates={'CMINUS_WATCHDOG_MS': '200000'})


if __name__ == '__main__':
    main()

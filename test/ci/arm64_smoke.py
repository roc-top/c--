"""Build on a native runner, check object architectures, and exercise the linked runtime."""
import argparse
import os
from pathlib import Path
import platform
import subprocess
import sys
import time

# 日志里含中文；Windows 控制台默认 cp1252，直接 print 会 UnicodeEncodeError
# 并以退出码 1 结束，把真正的构建/测试失败盖掉。
if hasattr(sys.stdout, 'reconfigure'):
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')

root = Path(__file__).resolve().parents[2]
build = root / 'build-arm64-smoke'
logs = root / 'ci-results'
exe = '.exe' if os.name == 'nt' else ''
compiler = build / ('c--' + exe)


def run(name, *cmd, timeout=600, expected=0):
    print('::group::' + name, flush=True)
    log = logs / (name + '.log')
    with log.open('wb') as out:
        result = subprocess.run(list(map(str, cmd)), cwd=root, stdout=out,
                                stderr=subprocess.STDOUT, timeout=timeout)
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
            if not path.read_bytes()[offset:].startswith(signature):
                raise RuntimeError(f'wrong machine type in {name}')



def io_stream_stress(build, logs, compiler, exe):
    """Debug-only: repeat the io_stream_1proc case under load and sample hangs."""
    binary = build / ('io-stream-stress' + exe)
    run('io-stream-build', compiler, '--type=cli', 'test/e2e/io_stream.c--', '-o', binary)
    dirs = [logs / f'io-stress-{i}' for i in range(4)]
    for directory in dirs:
        directory.mkdir(parents=True, exist_ok=True)
    env = os.environ.copy()
    env['CMINUS_WORKERS'] = '1'
    env['CMINUS_GC_GROWTH'] = '0'
    rounds = 1000
    for rnd in range(rounds):
        procs = [subprocess.Popen([str(binary)], cwd=str(directory),
                                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                  env=env) for directory in dirs]
        deadline = time.time() + 30
        while time.time() < deadline and any(p.poll() is None for p in procs):
            time.sleep(0.05)
        hung = [p for p in procs if p.poll() is None]
        if hung:
            for p, directory in zip(procs, dirs):
                if p.poll() is not None:
                    continue
                big = directory / 'big.txt'
                size = big.stat().st_size if big.exists() else -1
                print(f'io_stream hang round={rnd} pid={p.pid} big.txt={size}', flush=True)
                if sys.platform == 'darwin':
                    target = logs / f'io-hang-{rnd}-{p.pid}.txt'
                    result = subprocess.run(['/usr/bin/sample', str(p.pid), '1', '-file', str(target)],
                                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=30)
                    print('sample', target, 'rc', result.returncode, result.stdout.decode(errors='replace')[-500:], flush=True)
            for p in procs:
                p.kill()
            raise RuntimeError(f'io_stream stress hung at round {rnd}')
        failed = [(p.pid, p.returncode) for p in procs if p.returncode != 0]
        if failed:
            raise RuntimeError(f'io_stream stress failed at round {rnd}: {failed}')
        if rnd % 100 == 0:
            print('io_stream stress ok', rnd, flush=True)
    print('io_stream stress passed', rounds, 'rounds', flush=True)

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
    if sys.platform == 'darwin' and machine in ('arm64', 'aarch64'):
        io_stream_stress(build, logs, compiler, exe)
        return
    ctest = ['ctest', '--test-dir', build, '--no-tests=error', '--output-on-failure', '-j', '3']
    pattern = os.getenv('SMOKE_TEST_FILTER')
    if pattern:
        ctest.extend(['-R', pattern])
    run('regression', *ctest, timeout=2400)
    run('runtime-build', os.getenv('CXX') or 'c++', '-O2', '-std=c++17', '-pthread',
        '-fno-omit-frame-pointer', '-fno-stack-check', 'test/runtime_test.cpp',
        'test/runtime_async_stubs.cpp', 'src/runtime/cabi/runtime_async_entry.cpp',
        'src/runtime/HeapTls.cpp', '-o', build / ('runtime-test' + exe),
        *(['-lws2_32', '-lwinmm', '-lntdll'] if exe else []))
    for i in range(repeat):
        run(f'runtime-{i}', build / ('runtime-test' + exe), timeout=120)
    sample = build / 'tasks.c--'
    sample.write_text('int identity(int n) { return n; }\n'
                      'int main() { for (int i=0; i<' + str(tasks) + '; i++) {'
                      'int r=await identity(i); if (r!=i) { return 1; } } return 0; }\n')
    run('stress-build', compiler, sample, '-o', build / ('stress' + exe))
    run('stress', build / ('stress' + exe))
    run('server-build', compiler, 'document/examples/http_server.c--',
        '-o', build / ('server' + exe))
    run('http', sys.executable, 'test/http/run.py', '--server', build / ('server' + exe),
        '--port', '8080', '--out', logs / 'http', timeout=240)


if __name__ == '__main__':
    main()

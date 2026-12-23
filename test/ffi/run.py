#!/usr/bin/env python3
"""Real native C ABI test, plus rejected declarations and cross-module checks."""
import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile

parser=argparse.ArgumentParser()
parser.add_argument('--compiler',required=True)
parser.add_argument('--cc',default='cc')
args=parser.parse_args()
compiler=str(Path(args.compiler).resolve())
root=Path(__file__).resolve().parent

def run(command,**kwargs):
    return subprocess.run(command,text=True,encoding='utf-8',errors='replace',capture_output=True,timeout=90,**kwargs)

def checked(command,**kwargs):
    result=run(command,**kwargs)
    if result.returncode:
        raise AssertionError(f'{command}: exit={result.returncode}\n{result.stdout}{result.stderr}')
    return result

with tempfile.TemporaryDirectory(prefix='cminus-ffi-') as directory:
    tmp=Path(directory)
    obj=tmp/'helper.o'
    checked([args.cc,'-std=c11','-D_POSIX_C_SOURCE=200809L','-c',str(root/'helper.c'),'-o',str(obj)])
    binary=tmp/('test.exe' if sys.platform=='win32' else 'test')
    checked([compiler,str(root/'main.c--'),'--link='+str(obj),'-o',str(binary)])
    for workers in ['1','4']:
        result=checked([str(binary)],env={**os.environ,'CMINUS_WORKERS':workers,'CMINUS_GC_BUDGET':'4096'})
        assert result.stdout.strip()=='ffi PASS',result.stdout
    invalid=[
        'extern string bad();', 'extern int bad(string text);', 'extern char[] bad();',
        'extern int bad(int values[]);', 'extern int bad(char values[][]);',
        'extern int bad(){return 0;}', 'extern int value;',
        'extern int bad(...);', 'extern int bad(int x); extern int bad(double x);',
        'extern int main();', 'extern int cm_alloc();',
        'class T { public extern int bad(); }',
        'int f(){cptr p;return (int)p;}',
        'int f(){cptr p;return p+1;}',
        'int f(){cptr p;return p[0];}',
        'int f(){cptr p;if(p){return 1;}return 0;}',
        'int f(){cptr p;var x=p;return 0;}',
        'int f(){cptr p=1;return 0;}',
    ]
    for index,source in enumerate(invalid):
        path=tmp/f'invalid{index}.c--';path.write_text(source+'\nint main(){return 0;}\n')
        result=run([compiler,'--check',str(path)])
        assert result.returncode!=0,(index,source,result.stdout,result.stderr)
    (tmp/'left.c--').write_text('public extern int ffi_abs(int x);')
    (tmp/'right.c--').write_text('public extern int ffi_abs(int x);')
    entry=tmp/'modules.c--'
    entry.write_text('import left as a; import right as b; int main(){return a.ffi_abs(-2)+b.ffi_abs(-3)==5?0:1;}')
    checked([compiler,str(entry),'--link='+str(obj),'-o',str(binary)])
    checked([str(binary)])
    (tmp/'right.c--').write_text('public extern double ffi_abs(double x);')
    assert run([compiler,'--check',str(entry)]).returncode != 0
    unused=tmp/'unused.c--'
    unused.write_text('extern int never_link_this_symbol(); int main(){return 0;}')
    checked([compiler,str(unused),'-o',str(binary)])
    checked([str(binary)])
    # Object generation checks codegen, not execution on a different platform.
    for platform in ['macos','linux']:
        for arch in ['x86_64','arm64']:
            checked([compiler,'--type=obj','--platform='+platform,'--arch='+arch,
                     str(root/'main.c--'),'-o',str(tmp/(platform+'-'+arch+'.o'))])
    for arch in ['x86_64','arm64']:
        checked([compiler,'--type=obj','--platform=windows','--arch='+arch,
                 str(root/'main.c--'),'-o',str(tmp/('windows-'+arch+'.o'))])
    print('PASS: native C ABI, 18 rejected programs, modules, unused symbols, six object targets')

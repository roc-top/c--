#!/usr/bin/env python3
"""Bounded runtime suite; continue after failures and retain all subprocess logs."""
import argparse, json, os, pathlib, subprocess, time
p=argparse.ArgumentParser()
p.add_argument('--build', default='/tmp/cminus-runtime-suite')
p.add_argument('--repeat',type=int,default=30)
p.add_argument('--tasks',type=int,default=1000000)
a=p.parse_args()
root=pathlib.Path(__file__).resolve().parent.parent
build=pathlib.Path(a.build).resolve(); logs=build/'suite-logs'; logs.mkdir(parents=True,exist_ok=True)
env=os.environ.copy()
for key in ('CMINUS_GC_GROWTH','CMINUS_GC_BUDGET'): env.pop(key,None)
results=[]
def run(name,cmd,timeout=60,extra=None):
 start=time.monotonic(); e=env.copy();e.update(extra or {})
 try:
  r=subprocess.run([str(x) for x in cmd],cwd=root,env=e,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=timeout)
  status=r.returncode; output=r.stdout
 except OSError as error:
  status='launch-error'; output=str(error).encode()
 except subprocess.TimeoutExpired as error:
  status='timeout';output=error.stdout or b''
 (logs/(name+'.log')).write_bytes(output)
 results.append(dict(name=name,status=status,seconds=round(time.monotonic()-start,3),command=[str(x) for x in cmd]))
 print(name,status,flush=True)
 return status==0
if not run('configure',['cmake','-S',root/'test','-B',build,'-DCMAKE_BUILD_TYPE=Release']): raise SystemExit(1)
if not run('build',['cmake','--build',build,'-j','4'],180): raise SystemExit(1)
run('ctest',['ctest','--test-dir',build,'--no-tests=error','--output-on-failure','-j','3'],600)
run('repeat',['ctest','--test-dir',build,'--no-tests=error','-L','runtime','--repeat',f'until-fail:{a.repeat}','--output-on-failure'],600)
run('microbench',[build/'runtime_bench'])
if (root/'test/stress').is_dir():
 cxx=env.get('CXX','c++')
 # Windows 头里的 socket API 需显式链 ws2_32；与 test/CMakeLists.txt 中 runtime 目标一致。
 link_net=['-lws2_32'] if os.name=='nt' else []
 for source in ('scaling','gc'):
  if run('compile-'+source,[cxx,'-O2','-std=c++14','-pthread',root/f'test/stress/{source}.cpp','-o',build/source]+link_net):
   if source=='scaling':
    for workers in (1,2,4,8): run(f'scaling-{workers}',[build/source,workers,a.tasks])
   else: run('gc-million',[build/source])
 for source in ('stack_extreme','stack_large_repro','stack_recursive'):
  if run('compile-'+source,[cxx,'-O2','-std=c++14','-pthread','-fno-omit-frame-pointer','-fno-stack-check',root/f'test/stress/{source}.cpp','-o',build/source]+link_net,60):
   run(source,[build/source],120)
else:
 # This source tree ships runtime_cases rather than the optional stress pack.
 print('test/stress absent; running the in-tree scheduler, GC and stack cases instead.',flush=True)
 for case in ('sched_inbox_backlog','gc_wide_chain','stack_map_edges','stack_parked_root','entry_relocation'):
  run(case,[build/'runtime_cases',case],120)
for growth,budget in [('0','65536'),('100','1024'),('100000','0')]:
 run('gc-config-'+growth+'-'+budget,[build/'runtime_cases','gc_graph'],extra={'CMINUS_GC_GROWTH':growth,'CMINUS_GC_BUDGET':budget})
(logs/'summary.json').write_text(json.dumps(results,indent=2))
failures=[r['name'] for r in results if r['status']!=0]
print('Failed:',failures,'Logs:',logs)
raise SystemExit(bool(failures))

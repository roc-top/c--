#!/usr/bin/env python3
"""Fixed pre/post-change benchmark matrix. JSONL retains commands and raw output."""
import argparse,json,os,pathlib,platform,subprocess,time,hashlib
p=argparse.ArgumentParser();p.add_argument('--out',required=True);p.add_argument('--repeat',type=int,default=3);a=p.parse_args()
root=pathlib.Path(__file__).resolve().parents[2];out=pathlib.Path(a.out).resolve();out.mkdir(parents=True,exist_ok=True)
env=os.environ.copy()
for k in ('CMINUS_GC_GROWTH','CMINUS_GC_BUDGET','CMINUS_WORKERS'):env.pop(k,None)
meta={'platform':platform.platform(),'machine':platform.machine(),'cpu_count':os.cpu_count(),'repeat':a.repeat,'flags':['-O2','-std=c++14','-pthread','-fno-omit-frame-pointer','-fno-stack-check'],'source_sha256':{str(f.relative_to(root)):hashlib.sha256(f.read_bytes()).hexdigest() for f in [root/'src/runtime/Runtime.h',root/'src/runtime/Platform.h',pathlib.Path(__file__),root/'test/stress/coroutine_baseline.cpp']}}
try:meta['git']=subprocess.check_output(['git','rev-parse','HEAD'],cwd=root,text=True).strip()
except Exception:pass
meta['compiler']=subprocess.check_output([env.get('CXX','c++'),'--version'],env=env,text=True).splitlines()[0]
(out/'metadata.json').write_text(json.dumps(meta,indent=2));records=[]
def run(name,cmd):
 start=time.monotonic()
 try:
  r=subprocess.run([str(x) for x in cmd],cwd=root,env=env,capture_output=True,text=True,errors='replace',timeout=180);code=r.returncode;stdout=r.stdout;stderr=r.stderr
 except subprocess.TimeoutExpired:code='timeout';stdout='';stderr='180s timeout'
 rec=dict(name=name,command=[str(x) for x in cmd],status=code,seconds=time.monotonic()-start,stdout=stdout,stderr=stderr);records.append(rec)
 with (out/'results.jsonl').open('a') as f:f.write(json.dumps(rec)+'\n')
 print(name,code,flush=True);return code==0
cxx=env.get('CXX','c++');link=['-lws2_32','-lpsapi','-lwinmm','-lntdll'] if os.name=='nt' else [];ext='.exe' if os.name=='nt' else ''
for name,source in [('memory','test/stress/coroutine_baseline.cpp'),('micro','test/runtime_bench.cpp'),('scaling','test/stress/scaling.cpp'),('gc','test/stress/gc.cpp'),('stack','test/stress/stack_cost.cpp')]:
 exe=out/(name+ext)
 if not run('compile-'+name,[cxx,*meta['flags'],root/source,'-o',exe,*link]):continue
 for i in range(a.repeat):
  if name=='memory':
   for n in (1000,10000):
    for workers in (1,4):
     for cancel in (0,1):run(f'memory-n{n}-p{workers}-cancel{cancel}-r{i}',[exe,n,workers,cancel])
  elif name=='scaling':
   for workers in (1,4):run(f'scaling-p{workers}-r{i}',[exe,workers,100000])
  else:run(f'{name}-r{i}',[exe])
(out/'summary.json').write_text(json.dumps({'failures':[r['name'] for r in records if r['status']!=0],'runs':len(records)},indent=2))

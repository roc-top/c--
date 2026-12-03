#!/usr/bin/env python3
"""Paired generated-language pressure probe; compile both revisions from identical source."""
import argparse,pathlib,subprocess,os,time,json,threading,queue,platform,hashlib
p=argparse.ArgumentParser();p.add_argument('--before',required=True);p.add_argument('--after',required=True);p.add_argument('--out',required=True);a=p.parse_args()
out=pathlib.Path(a.out).resolve();out.mkdir(parents=True,exist_ok=True)
source='''import @std.time;
import @std.io;
int ready = 0;
int finished = 0;
bool released = false;
void worker() {
    atomic (ready) { ready++; }
    while (!released) { sleep(1); }
    atomic (finished) { finished++; }
}
int main() {
    for (int i = 0; i < TASK_COUNT; i++) { go worker(); }
    while (ready != TASK_COUNT) { sleep(1); }
    println("READY");
    flush();
    readLine();
    released = true;
    while (finished != TASK_COUNT) { sleep(1); }
    println("DONE");
    flush();
    return 0;
}
'''
def rss(pid):
 if os.name=='nt':
  import ctypes as c
  from ctypes import wintypes as w
  class Counters(c.Structure):
   _fields_=[('cb',w.DWORD),('faults',w.DWORD)]+[(x,c.c_size_t) for x in ['peak','working','pagedPeak','paged','nonpagedPeak','nonpaged','pagefile','pagefilePeak']]
  k=c.WinDLL('kernel32',use_last_error=True);ps=c.WinDLL('psapi',use_last_error=True)
  k.OpenProcess.argtypes=[w.DWORD,w.BOOL,w.DWORD];k.OpenProcess.restype=w.HANDLE
  k.CloseHandle.argtypes=[w.HANDLE];ps.GetProcessMemoryInfo.argtypes=[w.HANDLE,c.POINTER(Counters),w.DWORD]
  h=k.OpenProcess(0x410,False,pid)
  if not h:raise OSError(c.get_last_error())
  try:
   info=Counters();info.cb=c.sizeof(info)
   if not ps.GetProcessMemoryInfo(h,c.byref(info),c.sizeof(info)):raise OSError(c.get_last_error())
   return info.working
  finally:k.CloseHandle(h)
 if platform.system()=='Darwin':return int(subprocess.check_output(['ps','-o','rss=','-p',str(pid)],text=True).strip())*1024
 return int(pathlib.Path(f'/proc/{pid}/statm').read_text().split()[1])*os.sysconf('SC_PAGE_SIZE')
records=[json.loads(line) for line in (out/'results.jsonl').read_text().splitlines()] if (out/'results.jsonl').exists() else []
failed_cases={(r['phase'],r['tasks'],r['workers']) for r in records if r['status']!=0}
completed={(r['phase'],r['tasks'],r['workers'],r['repeat']) for r in records}
(out/'metadata.json').write_text(json.dumps({'platform':platform.platform(),'cpu_count':os.cpu_count(),'before':a.before,'after':a.after,'repeat':3,'source_template_sha256':hashlib.sha256(source.encode()).hexdigest()},indent=2))
for n in [1000,10000]:
 src=out/f'language_{n}.c--';src.write_text(source.replace('TASK_COUNT',str(n)))
 binaries={}
 for phase,compiler in [('before',a.before),('after',a.after)]:
  exe=out/(f'{phase}_{n}'+('.exe' if os.name=='nt' else ''))
  r=subprocess.run([compiler,str(src),'-o',str(exe)],capture_output=True,text=True,timeout=180)
  (out/f'{phase}_{n}.compile.log').write_text(r.stdout+r.stderr)
  if r.returncode:raise RuntimeError(f'compile failed {phase} {n}: {r.stderr}')
  binaries[phase]=exe
 for workers in [1,4]:
  for rep in range(3):
   # Paired alternating revisions reduces time-order bias.
   for phase in (['before','after'] if rep%2==0 else ['after','before']):
    env=os.environ.copy();env['CMINUS_WORKERS']=str(workers)
    for key in ['CMINUS_GC_GROWTH','CMINUS_GC_BUDGET','CMINUS_TEST_FAULT']:env.pop(key,None)
    if any(ph==phase and wp==workers and nn<=n for ph,nn,wp in failed_cases) or (phase,n,workers,rep) in completed:continue
    start=time.monotonic();q=queue.Queue()
    stage='ready'
    print(f'START {phase} n={n} p={workers} r={rep}',flush=True)
    errfile=(out/f'{phase}-{n}-p{workers}-r{rep}.stderr').open('w')
    proc=subprocess.Popen([str(binaries[phase])],stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=errfile,text=True,env=env)
    def reader(pipe=proc.stdout,target=q):
     for line in pipe:target.put(line.strip())
     target.put('EOF')
    threading.Thread(target=reader,daemon=True).start()
    try:
     line=q.get(timeout=120)
     if line!='READY':raise RuntimeError(f'expected READY, got {line}')
     ready=time.monotonic();resident=rss(proc.pid)
     stage='release'
     print(f'READY {phase} n={n} p={workers} rss={resident}',flush=True)
     release=time.monotonic();proc.stdin.write('\n');proc.stdin.flush()
     line=q.get(timeout=120)
     if line!='DONE':raise RuntimeError(f'expected DONE, got {line}')
     done=time.monotonic();code=proc.wait(timeout=30)
     if code:raise RuntimeError(f'exit {code}')
     rec={'phase':phase,'tasks':n,'workers':workers,'repeat':rep,'startup_to_ready_seconds':ready-start,'release_to_done_seconds':done-release,'rss_ready':resident,'status':code}
    except Exception as error:
     rec={'phase':phase,'tasks':n,'workers':workers,'repeat':rep,'status':'failed','stage':stage,'error':repr(error),'elapsed':time.monotonic()-start}
     failed_cases.add((phase,n,workers))
    finally:
     if proc.poll() is None:proc.kill();proc.wait()
     errfile.close()
    records.append(rec)
    with (out/'results.jsonl').open('a') as f:f.write(json.dumps(rec)+'\n')
    print(rec,flush=True)
executed={(r['phase'],r['tasks'],r['workers'],r['repeat']) for r in records}
skipped=[{'phase':ph,'tasks':n,'workers':w,'repeat':i,'reason':'same revision/worker configuration timed out at this or smaller task count'} for ph in ['before','after'] for n in [1000,10000] for w in [1,4] for i in range(3) if (ph,n,w,i) not in executed]
(out/'summary.json').write_text(json.dumps({'runs':len(records),'failures':[r for r in records if r['status']!=0],'skipped':skipped},indent=2))

raise SystemExit(1 if failed_cases else 0)

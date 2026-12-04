#!/usr/bin/env python3
"""Portable HTTP example integration probe; local server and bounded requests."""
import argparse, concurrent.futures, hashlib, json, os, platform, socket, statistics, subprocess, time
from pathlib import Path
p=argparse.ArgumentParser();p.add_argument('--server',required=True);p.add_argument('--out',required=True);p.add_argument('--port',type=int,default=18080);a=p.parse_args()
out=Path(a.out);out.mkdir(parents=True,exist_ok=True)
results=[];env=os.environ.copy();env['CMINUS_PROCS']='4'
log=open(out/'server.log','wb');server=subprocess.Popen([str(Path(a.server).resolve())],stdout=log,stderr=subprocess.STDOUT,env=env)
def connect():return socket.create_connection(('127.0.0.1',a.port),timeout=5)
class Client:
 def __init__(self):self.s=connect();self.f=self.s.makefile('rb')
 def response(self):
  line=self.f.readline();assert line.startswith(b'HTTP/1.1 '),repr(line)
  headers={}
  while True:
   h=self.f.readline()
   if h==b'\r\n':break
   assert h, 'EOF in headers'
   k,v=h.split(b':',1);headers[k.lower()]=v.strip()
  body=self.f.read(int(headers[b'content-length']));assert len(body)==int(headers[b'content-length'])
  return int(line.split()[1]),body,headers
 def request(self,path='/health',body=None,extra=b''):
  method=b'POST' if body is not None else b'GET';body=body or b''
  self.s.sendall(method+b' '+path.encode()+b' HTTP/1.1\r\nHost: localhost\r\nContent-Length: '+str(len(body)).encode()+b'\r\n'+extra+b'\r\n'+body);return self.response()
 def close(self):self.f.close();self.s.close()
def check(name,fn):
 t=time.monotonic()
 try:detail=fn();results.append(dict(name=name,passed=True,seconds=time.monotonic()-t,detail=detail))
 except Exception as e:results.append(dict(name=name,passed=False,seconds=time.monotonic()-t,error=repr(e)))
def request(path,expected,body=None):
 c=Client()
 try:
  status,data,_=c.request(path,body);assert status==expected[0] and data==expected[1],(status,len(data));return dict(bytes=len(data))
 finally:c.close()
try:
 for _ in range(100):
  try:s=connect();s.close();break
  except OSError:
   if server.poll() is not None:raise RuntimeError('server exited during startup')
   time.sleep(.1)
 else:raise RuntimeError('startup timeout')
 check('health',lambda:request('/health',(200,b'{"status":"ok"}')))
 check('plain',lambda:request('/plain',(200,b'Hello, World!\n')))
 check('large',lambda:request('/large',(200,b'0123456789abcdef'*1024)))
 check('not_found',lambda:request('/missing',(404,b'not found\n')))
 for size in [0,65536,1048576]:
  body=bytes(range(256))*(size//256)
  check('echo_'+str(size),lambda b=body:request('/echo',(200,b),b))
 def keepalive():
  c=Client()
  try:
   for _ in range(100):assert c.request()[0:2]==(200,b'{"status":"ok"}')
  finally:c.close()
  return {'requests':100}
 check('keepalive',keepalive)
 def pipeline():
  c=Client()
  try:
   c.s.sendall(b'GET /health HTTP/1.1\r\nHost: localhost\r\n\r\n'*50)
   for _ in range(50):assert c.response()[0:2]==(200,b'{"status":"ok"}')
  finally:c.close()
  return {'requests':50}
 check('pipeline',pipeline)
 def raw(header,status):
  c=Client()
  try:
   c.s.sendall(b'POST /echo HTTP/1.1\r\nHost: localhost\r\n'+header+b'\r\n\r\n');assert c.response()[0]==status;assert c.f.read(1)==b''
  finally:c.close()
 check('invalid_length_400',lambda:raw(b'Content-Length: abc',400))
 check('oversize_413',lambda:raw(b'Content-Length: 1048577',413))
 def close_request():
  c=Client()
  try:
   status,body,h=c.request(extra=b'Connection: close\r\n');assert status==200 and h[b'connection']==b'close';assert c.f.read(1)==b''
  finally:c.close()
 check('connection_close',close_request)
 def fragmented():
  c=Client()
  try:
   for part in [b'GET /hea',b'lth HTTP/1.1\r\nHo',b'st: localhost\r\n\r\n']:c.s.sendall(part);time.sleep(.01)
   assert c.response()[0]==200
  finally:c.close()
 check('fragmented_request',fragmented)
 def disconnect():
  for _ in range(100):
   s=connect();s.sendall(b'POST /echo HTTP/1.1\r\nContent-Length: 999\r\n\r\nx');s.close()
  request('/health',(200,b'{"status":"ok"}'))
 check('abrupt_disconnect',disconnect)
 def load():
  def worker(_):
   c=Client();lat=[]
   try:
    for _ in range(50):
     t=time.perf_counter();assert c.request()[0:2]==(200,b'{"status":"ok"}');lat.append((time.perf_counter()-t)*1000)
   finally:c.close()
   return lat
  t=time.perf_counter()
  with concurrent.futures.ThreadPoolExecutor(max_workers=32) as ex:lat=sum(ex.map(worker,range(32)),[])
  elapsed=time.perf_counter()-t;lat.sort()
  return dict(connections=32,requests=len(lat),rps=len(lat)/elapsed,p50_ms=statistics.median(lat),p95_ms=lat[int(len(lat)*.95)],p99_ms=lat[int(len(lat)*.99)])
 check('concurrency',load)
 def idle():
  c=Client()
  try:c.request();c.s.settimeout(35);t=time.monotonic();assert c.f.read(1)==b'';return {'close_seconds':time.monotonic()-t}
  finally:c.close()
 check('idle_timeout',idle)
 check('health_after_tests',lambda:request('/health',(200,b'{"status":"ok"}')))
finally:
 alive=server.poll() is None
 server.terminate()
 try:server.wait(timeout=5)
 except subprocess.TimeoutExpired:server.kill();server.wait()
 log.close()
 report=dict(platform=platform.platform(),python=platform.python_version(),port=a.port,workers=os.getenv('CMINUS_WORKERS'),server_sha256=hashlib.sha256(Path(a.server).read_bytes()).hexdigest(),server_alive_after_tests=alive,termination='external process termination; graceful shutdown unsupported by sample',results=results)
 (out/'results.json').write_text(json.dumps(report,indent=2))
print(json.dumps(report,indent=2));raise SystemExit(any(not r['passed'] for r in results))

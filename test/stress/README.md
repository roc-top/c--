# Runtime stress probes

Build separately to avoid changing regular CTest execution time:

```sh
c++ -O2 -std=c++14 -pthread test/stress/scaling.cpp -o /tmp/runtime-scaling
c++ -O2 -std=c++14 -pthread test/stress/gc.cpp -o /tmp/runtime-gc
/tmp/runtime-scaling 1 1000000
/tmp/runtime-scaling 8 1000000
/tmp/runtime-gc
```

Scaling measures host-submitted empty tasks and heap stores to independent slots.
Task bodies increment one shared atomic counter; this contributes contention, so
scheduler-only cost cannot be isolated from this test alone. Store test uses one
read-only rooted referent. These probes report aggregate wall time, not sampled
lock contention, RSS, or latency percentiles. GC builds a million-node reachable
chain and then drops it. Managed heap access is serialized during collection.

Observed on 2026-11-30 in the Codex execution environment (x86_64; CPU quota and
physical topology unavailable):

| Probe | 1 P/thread | 8 P/threads |
|---|---:|---:|
| Million empty tasks | 879709 tasks/s | 502608 tasks/s |
| Independent reference stores | 101378412 stores/s | 13208709 stores/s |

Million live nodes: 18.100–18.772 ms per collect (3 rounds).
Million dead nodes: 76.070 ms to collect. These timings do not establish hardware
limits and do not constitute a latency SLA.

Release CTest: 22/24 passed. cross_scheduler segfaulted; shutdown failed its
cleanup==100 assertion. Correctness takes priority over throughput tuning.

Code findings: Heap's global SpinLock serializes allocation, load, barriers, and
collection; collect holds it across all tracing and sweeping. Scheduler's single
mutex serializes all P queues, stealing and completion, with a separate live-task
mutex. AtomicDomain release scans all held targets and waiting requests. Sweep
budgets count freed objects, not inspected slots, so mostly-live spans can defeat
the intended bounded assist work. Spans are retained until heap destruction;
reclamation of objects does not return their pages to the OS.

cross_scheduler: submit treats any worker TLS as its own and enqueues into the
foreign P while holding the destination scheduler's mutex. stop permits workers
to exit before all waiting tasks have been requeued for cleanup. These diagnoses
are based on code and failing cases, not a recorded debugger trace.

Run the bounded full suite with `test/run_runtime.sh /tmp/cminus-runtime-suite`.
Alternatively use `python3 test/runtime_suite.py --build /tmp/cminus-runtime-suite
--repeat 30 --tasks 1000000` (one command line). It runs Release CTest,
repeated runtime cases, microbenchmarks, a 1/2/4/8-P scaling matrix, million-node
GC and GC setting boundaries. Each subprocess has a timeout; failures do not
skip later probes. Logs and summary.json go to BUILD/suite-logs. The script exits
nonzero if any probe fails. The latest retained run is in latest-results/.

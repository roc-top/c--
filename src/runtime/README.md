# Runtime implementation status

Runtime.h provides an independently usable C++14 foundation. Build the regression
check with `c++ -std=c++14 -pthread test/runtime_test.cpp`.
Locate runtime bottlenecks with `test/bench_runtime.sh`.

Heap provides zeroed, nonmoving allocations, explicit exact root slots,
type-directed scanners, interior-pointer lookup, incremental marking, and an
old/new-reference barrier. Small objects come from size-class spans and a
freelist; the block that contains a pointer is found through a page table.
All managed slot reads and writes must use load/store;
root slots must outlive their guards. Scanners must not allocate or mutate heap
metadata. Mark and sweep run in separate phases and allocation assists marking.
Idle load is an atomic read. An idle store announces itself with one
seq_cst exchange on a per-thread flag, then publishes the pointer with a
plain atomic store. A collection sets a gate and waits until those flags
are clear before scanning. The collector drops the heap lock between mark and sweep batches. A wide gray
set is marked by several threads; a single chain stays on one thread. Allocation
waits for that parallel phase so the page map is not mutated underneath it.
Sweep assist counts slots visited, and a span with no live objects is unmapped
after the cycle.

Scheduler runs host continuations on the system stack. The coroutine's own
stack starts at 2KB with a 928-byte guard at the low end and a protected page
below it, the same shape as Go's _StackMin and stackGuard. Language frames
enter that stack through callOnLanguage with their frame size and a stack map.
A prologue that would cross the guard copies the used suffix onto a block
twice as large, up to 2MiB. Every published frame is rewritten: a stack map
lists which words are pointers, and only those words move, and only when the
value lies inside the copied suffix. An integer is left unchanged. Saved frame
pointers are adjusted from the frame chain. When the used portion is under a
quarter of the block, the next check copies onto a smaller block, and an idle
stack returns to 2KB. systemCall runs a runtime or library call on the system
stack while the language maps stay published. Collection reads those maps and
treats the marked words as roots. Each P has its own
mutex, local run queue, and lock-free inbox. A worker of another scheduler is
not treated as a local P. Host submissions follow a worker that is already polling, and fall back to
round-robin when every machine is parked. Task blocks come from a slab freelist.
Completing a task does not take the live-list mutex; the next submit unlinks it.
Idle Ps steal about half of another queue, and every 61 scheduling ticks a P
checks the global queue. A machine with an empty queue spins briefly before
parking, so a short task does not pay for a thread wakeup. Action::Ready is
queued behind existing local work. enterNative drops the P and keeps a spare M
parked; the spare is woken only when a queue already has work. leaveNative
acquires a P again before the continuation finishes. stop() requeues sleepers
before any worker is allowed to exit. Continuations must return promptly and
must not call join/stop on their scheduler.

Heap collection is phased: mark, then batched sweep. Allocation during marking
is born live and performs a bounded assist. CMINUS_GC_GROWTH (default 100) is
the heap growth percent; CMINUS_GC_BUDGET is a soft byte budget that triggers
collection without failing the allocation. stats() reports live bytes, target,
scan, barrier, assist and sweep backlog. P barrier buffers registered through
attach() are flushed before marking finishes.

Still required for design conformance: native callbacks that re-enter through a P.
Asynchronous machine-code preemption is not planned; see the preemption note below. No language syntax is wired to these APIs yet.

Event-driven I/O: pollerLoop waits on an EventPoller (kqueue on Apple, epoll on
Linux) that is synced to the live wait set, so an idle waiter costs no polling
wakeups. The Linux epoll branch has not been compiled or run on this host; the
kqueue branch passes sched_event_waiters.

P barrier buffers: each P's buffer is guarded by its own mutex and bound to the
worker thread before it runs a task. While marking, a store that holds a shared
lease records old and new referents there without taking the heap lock, and a
full buffer drains under the heap lock. Unbound threads keep the heap-lock path.
Verified by gc_barrier_buffer, gc_p_buffer and runtime_test.

Loop and entry preemption is cooperative: the compiler emits cm_safepoint at each
loop head and cm_stack_check at each function entry, and both honor the monitor's
preemption request. The preempt_loop e2e program (single P) spins a call-free loop
until another task runs.

Migration: a task that parks may resume on any M. Thread-local state is read
through noinline accessors with an asm fence, so no caller reuses a TLS address
across a call. Every host-side frame that spans a park re-reads its thread and
machine afterwards: parkHere, runThunk, stackCheckLanguage, hostTrampoline and the
callOnSystem assembly, which reloads its StackThread after the system call. The
M binding of parked tasks is removed. Verified by sched_migration (tasks sleep
repeatedly, checking task identity, stack, heap allocation, nested language calls
and exceptions across resumes, and requiring at least one thread change) and by
the full ctest suite. Before the trampoline fix, the same change crashed in
finishTask.

Stop-the-world: collection waits only for G's that run language code. A G blocked
in blockingCall drops its leases, and a parked G has dropped them at park time, so
neither delays collection. A running G parks its lease at its next safepoint.
gc_per_g_parking checks both the blocked and parked cases and a spinning G that
reaches safepoints.

Preemption decision: preemption stays cooperative. Asynchronous machine-code
preemption is not implemented. The design allows it only at compiler-certified
intervals, and the compiler does not emit those. Limits of the chosen scheme: a
G that spins inside native or FFI code never reaches a safepoint and cannot be
preempted, and straight-line code between safepoints runs to completion before
the request is honored.

The runtime is exported as the CMake interface target `cminus_runtime`.
The separate test project includes `runtime_test` in CTest and `check`.
`Action::Await` registers a completion waiter without blocking an M; dependencies
must belong to the same scheduler. Cyclic waits remain a caller error. Optional
submit cleanup executes before completion publication, including cancellation and
failure. Native cleanup callbacks cannot suspend. allocateInto publishes a new
allocation to an already registered root atomically with respect to collection;
prefer it over allocate followed by a separate store when collectors run on other
threads. Repeated registration of one root slot is reference counted.

TaskGroup.h adds explicit structured groups with cancellation on first failure,
cleanup-before-completion propagation, suspended group waits via poll(), host
wait(), and serialized result commit. Result conversion must happen before commit
and the commit callback must not throw. Groups are host-owned: their destructor
cancels and joins children, and must never run on a scheduler worker. Descendant
groups are not automatically attached; compiler integration remains outstanding.
CleanupStack supports scope-depth unwinding, reverse defer order and preservation
of secondary diagnostics. These are runtime APIs, not implemented language syntax.

Atomic.h implements coroutine-owned set admission with target deduplication,
all-or-nothing acquisition, and conflict-order fairness. Disjoint requests may
proceed independently. release wakes only waiters registered with watch() whose
targets overlap the released set. release finds those waiters from the
targets it frees, rather than scanning every held target and every waiter.
Compiler path revalidation and ordinary-access
instrumentation are not yet implemented. It does not constitute language atomic
support.
Concurrent host stop() calls are serialized to prevent racing thread joins.

Stack/GC safety: a per-Heap recursive execution gate now serializes language
stack calls, frame publication/removal, relocation, and heap scanning. Runtime
calls and same-thread collections may re-enter it. This deliberately sacrifices
parallel language-stack execution until per-G parking is verified;
a language call must not wait for another language call while holding this gate.
Host continuations remain on native stacks. Heap::Root requires stable native
storage for both the slot and guard; movable-stack locations are rejected before
registration. Use published StackMap frames for language references. Barrier
buffer registration is idempotent and detach flushes pending marks before removal;
scheduler destruction and switching heaps unregister old buffers. Attached heaps
must outlive their scheduler, and attachment must occur while tasks are quiescent.

submitStackful/suspend provide a native-stack fallback for nested host calls.
The body runs on a dedicated stable native thread and hands scheduling actions
back to the ordinary scheduler. Await and sleep retain locals and resume at the
suspension point. Cancellation wakes a suspended body and unwinds its RAII frames
before task completion. Bodies must not swallow the private cancellation signal
with catch(...), and must reach suspend/return for shutdown to complete.
This fallback uses one OS thread per body, not migratable M:N language contexts.
It is intended for bounded host integration, not millions of stackful tasks.
No implicit scheduler worker TLS/P is available in the body; do not call language
stack gateways or enterNative/leaveNative there. Explicit Heap::Root guards are
required for managed native locals and captured arguments. Attach, movable stack
metadata and compiler lowering remain separate from this native fallback.

The execution gate is now owned by Heap (or an unattached Scheduler), so unrelated
heaps do not serialize each other. A shared Heap still serializes language-stack
execution and collection; per-G parking is covered by the Stop-the-world note above.
Scheduler::blockingCall wraps an unmapped host operation with enterNative and
leaveNative, including exception paths. It drops P so queued tasks can proceed.
Mapped language frames are rejected at this gateway until they have a stable-root
native boundary. Raw sleep/read/mutex calls are not intercepted; callers must use
the gateway. Loop and entry safepoints are in place (see Loop and entry preemption).

Stackful bodies now expose checkpoint(): after a monotonic 2ms budget the body
suspends with Ready and resumes on its retained native stack. A single-P compute
loop with checkpoints therefore permits unrelated short tasks to run. sleep()
uses the scheduler timer, rejecting negative durations; zero performs a checkpoint.
These are cooperative entry points. The current frontend emits no executable
loops, so it cannot yet insert checkpoints automatically. Arbitrary C++ loops,
raw libc I/O, and mutex calls remain opaque. Per-G stop-the-world coordination
and parallel mapped-language execution are still not implemented.

Atomic watch now rechecks admission while registering and immediately notifies
outside the lock if the conflict disappeared. P handoff broadcasts to avoid
notifying only another native-capacity waiter. Stackful resume drops P while
waiting for its body thread; the gateway does not establish worker TLS in that
thread. Stackful instances have a per-scheduler cap of 64 and reject excess
submissions before creating a thread. This cap does not implement queued native
capacity or guarantee progress for arbitrary mutually dependent blocking bodies.
Same-Heap mapped language calls remain serialized pending per-G parking.

Mapped language calls now share an ExecutionGate read lease, permitting same-Heap
parallel execution. Heap runtime boundaries and GC request an exclusive lease;
a thread temporarily parks its own read leases on upgrade and restores them on
return. Frame publish/removal uses a read lease, excluding GC without excluding
other language tasks. Fresh unpublished stack allocation need not stop other
language tasks. Long language calls without runtime boundaries can still delay
collection; this is cooperative coordination, and preemption is cooperative as well.
Stackful submission now allocates a native thread lazily when execution capacity
is available. Capacity contenders suspend on an admitted task's completion and
retry after it finishes. Cancellation uses the ordinary Await cancellation path.
The 64-thread bound remains; mutually dependent tasks that require more than 64
simultaneously live native stacks can still deadlock. Admission is not FIFO.

Capacity requests now receive FIFO admission tickets; cancelled tickets expire
and are skipped. Language checkpoint() parks its shared execution leases when a
GC/exclusive boundary is pending. This only works at explicit checkpoints or
runtime boundaries; arbitrary uninstrumented native loops remain uninterruptible.
A direct Await from an admitted stackful body onto a capacity-pending task while
all 64 slots are held raises a capacity-dependency runtime error and unwinds the
body instead of silently sleeping forever. This is fail-fast detection, not a
solution for arbitrary indirect dependency cycles or raw host joins.

Worker discovery now follows a publish/park handshake. searchers_ counts only
machines looking for runnable work, not machines executing user code. Submission
publishes the task, performs a seq-cst fence, and checks discovery responsibility.
With no searcher and an idle P, publication notifies sleepers and may start a
bounded spare M. A machine removes its searching state before executing a task
or parking. Before parking it rechecks all work sources under the scheduler lock;
before executing it hands off discovery responsibility. awake_ is only a placement
hint and never suppresses wakeup by itself. Because native P waiters share the
condition variable, this implementation broadcasts discovery notifications;
it does not yet implement Go's per-M notes or exact spinning-wakeup reservation.
Validation: language_parallel, blocking_handoff and await_cancel_boundary each
passed 100 repeated runs; the complete 33-test Release suite passed.

Discovery wakeups now use a per-M condition variable and a mutex-protected
notification token. A token is assigned to one parked M and consumed by that M;
spurious wakeups do not consume another M's work notification. Pending discovery
notifications suppress redundant M creation. park publishes its parked state and
rechecks work while holding the same scheduler mutex used by publishers.
The shared CV remains for host joins, native P reacquisition and shutdown
coordination. Those notifications no longer serve as discovery notes. Shutdown
also sets every parked M's token, allowing all workers to exit.

Native host-context tasks used to be bound to the M that first executed them. That
binding was removed; see Migration above.
Queue stealing still redistributes tasks before first execution. Poll snapshots now retain Task
handles and immutable deadline/generation values. A readiness event is checked
against the live request generation and fd under the scheduler lock before wake;
cancellation invalidates that generation. Poll registration is performed while
holding the cancellation lock, eliminating the cancel-before-add window.
Capacity event queuing, arbitrary dependency analysis and no-throw result-commit
contracts remain separate work; these safety fixes do not resolve them.

The 2MiB cap applies to the movable language stack, excluding its protected page.
Host/system stacks and the native-thread Stackful fallback are separate.

Darwin/Clang custom-stack callbacks must be built with -fno-stack-check. Apple's
native stack checker probes beyond the active frame using pthread-stack
assumptions and faults on a valid large custom stack before growth occurs.
The cminus_runtime interface target propagates this flag; runtime test targets
also set it. Explicit frame checks and protected pages remain enabled. This flag
does not make arbitrary uninstrumented native code safe to execute on a movable
stack. Unpublished, inactive stacks now shrink without taking the heap gate;
other tasks' read leases no longer cause oversized empty stacks to be retained.

#include "../src/runtime/Runtime.h"
#include "../src/runtime/TaskGroup.h"
#include "../src/runtime/Atomic.h"
#include "runtime_edges.h"
#include <cassert>
#include <cstdio>
#include <atomic>
#include <csignal>
#if !defined(_WIN32)
#include <csetjmp>
static sigjmp_buf stackGuardJump;
static void stackGuardFault(int) { siglongjmp(stackGuardJump, 1); }
#endif
int main() {
 runtime::Heap h;
 void* root = h.allocate(32); runtime::Heap::Root guard(h, root);
 h.allocate(8); h.collect(); assert(h.objects() == 1);
 h.store(root, static_cast<unsigned char*>(root) + 3);
 h.collect(); assert(h.objects() == 1);
 h.store(root, nullptr); h.collect(); assert(h.objects() == 0);
 runtime::Scheduler scheduler(2); std::atomic<int> count{0};
 std::vector<runtime::Scheduler::Handle> tasks;
 for (int i=0;i<100;++i) tasks.push_back(scheduler.submit([&, n=0]() mutable {
   ++count; return runtime::Scheduler::Action{++n == 3 ? runtime::Scheduler::Action::Done : runtime::Scheduler::Action::Ready};
 }));
 for(auto& t:tasks) scheduler.join(t);
 assert(count == 300);
 auto sleeper = scheduler.submit([] { return runtime::Scheduler::Action{runtime::Scheduler::Action::Sleep, std::chrono::hours(1)}; });
 scheduler.cancel(sleeper); scheduler.join(sleeper);
 runtime::Scheduler single(1);
 std::atomic<int> stage{0};
 auto child = single.submit([&] { ++stage; return runtime::Scheduler::Action{runtime::Scheduler::Action::Done}; });
 auto parent = single.submit([&, n=0]() mutable {
   if (!n++) return runtime::Scheduler::Action{runtime::Scheduler::Action::Await, {}, child};
   ++stage; return runtime::Scheduler::Action{runtime::Scheduler::Action::Done};
 });
 single.join(parent); assert(stage == 2);
 std::atomic<int> cleaned{0};
 auto failing = single.submit([]() -> runtime::Scheduler::Action { throw std::runtime_error("failure"); }, [&] { ++cleaned; });
 bool caught = false;
 try { single.join(failing); } catch (const std::runtime_error&) { caught = true; }
 assert(caught && cleaned == 1);
 void* nested = nullptr;
 runtime::Heap::Root outer(h, nested);
 h.allocateInto(nested, 8);
 { runtime::Heap::Root inner(h, nested); }
 h.collect(); assert(h.objects() == 1);
 h.store(nested, nullptr); h.collect(); assert(h.objects() == 0);

 {
   runtime::TaskGroup group(single);
   std::atomic<int> finished{0};
   for (int i=0;i<20;++i) group.spawn([] { return runtime::Scheduler::Action{runtime::Scheduler::Action::Done}; }, [&] { ++finished; });
   group.wait(); int result = 0;
   group.commit([&] { result = 42; });
   assert(result == 42 && finished == 20);
 }
 {
   runtime::TaskGroup group(single);
   group.spawn([]() -> runtime::Scheduler::Action { throw std::runtime_error("group failure"); });
   bool failed = false;
   try { group.wait(); } catch (const std::runtime_error&) { failed = true; }
   assert(failed);
 }
 runtime::CleanupStack defers; std::vector<int> order;
 defers.push([&] { order.push_back(1); });
 defers.push([&] { order.push_back(2); throw std::runtime_error("cleanup"); });
 assert(defers.unwind(0)); assert((order == std::vector<int>{2,1}));
 runtime::AtomicDomain isolation;
 assert(isolation.acquire(1,{10,20,10}));
 assert(!isolation.acquire(2,{20,30}));
 assert(isolation.acquire(3,{40}));
 assert(!isolation.acquire(4,{30}));
 isolation.release(1);
 assert(isolation.acquire(2,{20,30}));
 isolation.cancel(4); isolation.release(2); isolation.release(3);
 runtime::AtomicDomain wakeups;
 assert(wakeups.acquire(1, {1}));
 assert(!wakeups.acquire(2, {1}));
 int woke = 0;
 wakeups.watch(2, [&] { ++woke; });
 wakeups.release(1);
 assert(woke == 1);
 assert(wakeups.acquire(2, {1}));
 wakeups.release(2);

 runtime::Heap growing;
 void* keep = nullptr;
 runtime::Heap::Root kept(growing, keep);
 growing.allocateInto(keep, 32);
 // 不依赖具体触发阈值：持续分配直到发生自动回收（存活数骤降）。
 bool autoCollected = false;
 for (int i = 0; i < 400000 && !autoCollected; ++i) {
     growing.allocate(128);
     autoCollected = growing.objects() < 4000;
 }
 assert(autoCollected && growing.objects() > 0);
 growing.collect();
 assert(growing.objects() == 1);
 growing.begin();
 growing.store(keep, keep);
 assert(growing.stats().barrierWrites >= 2);
 growing.collect();
 assert(growing.objects() == 1);

 runtime::Scheduler fair(1);
 std::atomic<int> turns{0}, second{0};
 auto first = fair.submit([&] {
   if (turns.fetch_add(1) < 4) return runtime::Scheduler::Action{runtime::Scheduler::Action::Ready};
   return runtime::Scheduler::Action{runtime::Scheduler::Action::Done};
 });
 auto other = fair.submit([&] { second = 1; return runtime::Scheduler::Action{runtime::Scheduler::Action::Done}; });
 fair.join(first); fair.join(other);
 assert(second == 1 && fair.stats().globalPulls > 0);

 runtime::Scheduler local(2);
 std::atomic<int> ran{0};
 std::vector<runtime::Scheduler::Handle> kids;
 auto feeder = local.submit([&] {
   for (int i = 0; i < 20; ++i) kids.push_back(local.submit([&] {
     ++ran; return runtime::Scheduler::Action{runtime::Scheduler::Action::Done};
   }));
   return runtime::Scheduler::Action{runtime::Scheduler::Action::Done};
 });
 local.join(feeder);
 for (auto& kid : kids) local.join(kid);
 assert(ran == 20 && local.stats().localSubmits >= 20);

 runtime::Scheduler native(1);
 std::atomic<int> progressed{0};
 auto blocked = native.submit([&] {
   native.enterNative();
   auto start = std::chrono::steady_clock::now();
   while (!progressed.load() && std::chrono::steady_clock::now() - start < std::chrono::seconds(2))
     std::this_thread::sleep_for(std::chrono::milliseconds(1));
   native.leaveNative();
   return runtime::Scheduler::Action{runtime::Scheduler::Action::Done};
 });
 auto mover = native.submit([&] { progressed = 1; return runtime::Scheduler::Action{runtime::Scheduler::Action::Done}; });
 native.join(mover); native.join(blocked);
 assert(progressed == 1 && native.stats().nativeHandoffs >= 1 && native.stats().machines >= 2);

 runtime::Scheduler stacked(1);
 auto grown = stacked.submit([] {
   auto first = runtime::Scheduler::currentStack();
   assert(first.initial == runtime::Scheduler::stackMin);
   assert(first.guard == first.lo + runtime::Scheduler::stackGuard);
   assert(first.hi == first.lo + first.bytes());
   assert(first.bytes() == runtime::Scheduler::stackMin);
#if defined(_WIN32)
   MEMORY_BASIC_INFORMATION guardInfo{};
   void* belowPage = reinterpret_cast<char*>(first.lo) - 1;
   assert(::VirtualQuery(belowPage, &guardInfo, sizeof(guardInfo)) == sizeof(guardInfo));
   assert(guardInfo.Protect == PAGE_NOACCESS);
#else
   struct sigaction previousSegv{}, previousBus{}, fault{};
   fault.sa_handler = stackGuardFault;
   sigemptyset(&fault.sa_mask);
   assert(sigaction(SIGSEGV, &fault, &previousSegv) == 0);
   assert(sigaction(SIGBUS, &fault, &previousBus) == 0);
   int faulted = 0;
   if (sigsetjmp(stackGuardJump, 1) == 0) {
     volatile char* below = reinterpret_cast<char*>(first.lo) - 1;
     *below = 1;
   } else faulted = 1;
   sigaction(SIGSEGV, &previousSegv, nullptr);
   sigaction(SIGBUS, &previousBus, nullptr);
   assert(faulted == 1);
#endif
   volatile char* guardByte = reinterpret_cast<char*>(first.lo);
   *guardByte = 0;
   struct Locals {
     int marker;
     int* slot;
     uint64_t token;
   };
   static_assert(offsetof(Locals, slot) == sizeof(uintptr_t), "pointer word");
   static_assert(offsetof(Locals, token) == 2 * sizeof(uintptr_t), "integer word");
   runtime::Scheduler::callOnLanguage(96 * 1024, {}, [&] {
     // volatile: prevent the compiler from spilling a pre-grow pointer value
     // back onto the relocated slot after rbp is adjusted.
     volatile Locals locals{};
     locals.marker = 0x51;
     uint8_t bits = 0x2;
     uintptr_t oldBase, oldMarker, oldSlot, oldToken;
     const uint8_t* bitp;
     asm volatile("" : "=r"(oldBase) : "0"(reinterpret_cast<uintptr_t>(const_cast<Locals*>(&locals))) : "memory");
     asm volatile("" : "=r"(oldMarker) : "0"(reinterpret_cast<uintptr_t>(const_cast<int*>(&locals.marker))) : "memory");
     asm volatile("" : "=r"(oldSlot) : "0"(reinterpret_cast<uintptr_t>(const_cast<int**>(&locals.slot))) : "memory");
     asm volatile("" : "=r"(oldToken) : "0"(reinterpret_cast<uintptr_t>(const_cast<uint64_t*>(&locals.token))) : "memory");
     asm volatile("" : "=r"(bitp) : "0"(&bits) : "memory");
     locals.token = oldMarker;
     locals.slot = reinterpret_cast<int*>(oldMarker);
     asm volatile("" :: "m"(locals), "m"(bits) : "memory");
     runtime::StackMap map{oldBase, 3, bitp};
     auto before = runtime::Scheduler::currentStack();
     size_t beforeBytes = before.bytes();
     uintptr_t beforeHi = before.hi;
     uintptr_t beforeLo = before.lo;
     asm volatile("" : "+r"(beforeBytes), "+r"(beforeHi), "+r"(beforeLo) :: "memory");
     runtime::Scheduler::growStack(beforeBytes, map);
     asm volatile("" ::: "memory");
     auto second = runtime::Scheduler::currentStack();
     assert(second.bytes() == beforeBytes * 2);
     assert(second.initial == runtime::Scheduler::stackMin);
     assert(second.lo != beforeLo);
     uintptr_t delta = second.hi - beforeHi;
     uintptr_t gotSlot = *reinterpret_cast<uintptr_t volatile*>(oldSlot + delta);
     uint64_t gotToken = *reinterpret_cast<uint64_t volatile*>(oldToken + delta);
     int gotMarker = *reinterpret_cast<int volatile*>(oldMarker + delta);
     assert(gotSlot == oldMarker + delta && gotMarker == 0x51);
     assert(gotToken == oldMarker);
   });
   assert(runtime::Scheduler::currentStack().bytes() == runtime::Scheduler::stackMin);
   runtime::Scheduler::callOnLanguage(96 * 1024, {}, [&] {
     volatile Locals locals{};
     locals.marker = 0x51;
     uint8_t bits = 0x2;
     uintptr_t oldMarker, oldSlot, oldToken;
     const uint8_t* bitp;
     asm volatile("" : "=r"(oldMarker) : "0"(reinterpret_cast<uintptr_t>(const_cast<int*>(&locals.marker))) : "memory");
     asm volatile("" : "=r"(oldSlot) : "0"(reinterpret_cast<uintptr_t>(const_cast<int**>(&locals.slot))) : "memory");
     asm volatile("" : "=r"(oldToken) : "0"(reinterpret_cast<uintptr_t>(const_cast<uint64_t*>(&locals.token))) : "memory");
     asm volatile("" : "=r"(bitp) : "0"(&bits) : "memory");
     locals.token = oldMarker;
     locals.slot = reinterpret_cast<int*>(oldMarker);
     asm volatile("" :: "m"(locals), "m"(bits) : "memory");
     runtime::StackMap map{oldMarker, 3, bitp};
     auto outer = runtime::Scheduler::currentStack();
     assert(oldSlot >= outer.lo && oldSlot < outer.hi);
     runtime::Scheduler::callOnLanguage(outer.bytes(), map, [] {});
     auto nested = runtime::Scheduler::currentStack();
     assert(nested.bytes() == outer.bytes() * 2);
     uintptr_t step = nested.hi - outer.hi;
     auto* nestedSlot = reinterpret_cast<uintptr_t volatile*>(oldSlot + step);
     auto* nestedToken = reinterpret_cast<uint64_t volatile*>(oldToken + step);
     auto* nestedMarker = reinterpret_cast<int volatile*>(oldMarker + step);
     assert(*nestedSlot == oldMarker + step && *nestedMarker == 0x51);
     assert(*nestedToken == oldMarker);
   });
   auto back = runtime::Scheduler::currentStack();
   assert(back.bytes() == runtime::Scheduler::stackMin);
   assert(back.initial == runtime::Scheduler::stackMin);
   return runtime::Scheduler::Action{runtime::Scheduler::Action::Done};
 });
 stacked.join(grown);
 runtime::Heap stackHeap;
 runtime::Scheduler rooted(1);
 rooted.attach(stackHeap);
 auto stackRoot = rooted.submit([&] {
   assert(runtime::Scheduler::currentStack().bytes() == runtime::Scheduler::stackMin);
   runtime::Scheduler::callOnLanguage(96 * 1024, {}, [&] {
     void* slot = stackHeap.allocate(32);
     uint8_t bits = 0x1;
     runtime::StackMap map{reinterpret_cast<uintptr_t>(&slot), 1, &bits};
     auto span = runtime::Scheduler::currentStack();
     runtime::Scheduler::callOnLanguage(span.bytes() / 2, map, [&] {
       runtime::Scheduler::systemCall([&] { stackHeap.collect(); });
       assert(stackHeap.objects() == 1);
       slot = nullptr;
       runtime::Scheduler::systemCall([&] { stackHeap.collect(); });
       assert(stackHeap.objects() == 0);
     });
   });
   assert(runtime::Scheduler::currentStack().bytes() == runtime::Scheduler::stackMin);
   return runtime::Scheduler::Action{runtime::Scheduler::Action::Done};
 });
 rooted.join(stackRoot);

 // 缓冲区登记不得比其调度器存活更久，包括重新附加之后。
 runtime::Heap survivor, replacement;
 {
   runtime::Scheduler temporary(1);
   temporary.attach(survivor); temporary.attach(survivor);
   temporary.attach(replacement);
   survivor.collect();
 }
 survivor.collect(); replacement.collect();
 // 可移动栈上的显式根在登记之前即被拒绝。
 runtime::Scheduler stableRoots(1);
 auto rejectedRoot = stableRoots.submit([&] {
   bool rejected = false;
   runtime::Scheduler::callOnLanguage(128 * 1024, {}, [&] {
     void* local = nullptr;
     try { runtime::Heap::Root invalid(survivor, local); }
     catch (const std::logic_error&) { rejected = true; }
   });
   assert(rejected);
   return runtime::Scheduler::Action{runtime::Scheduler::Action::Done};
 });
 stableRoots.join(rejectedRoot);

 {
   runtime::Scheduler scheduler(1);
   int result = 0;
   auto child = scheduler.submit([] { return runtime::Scheduler::Action{runtime::Scheduler::Action::Done}; });
   auto task = scheduler.submitStackful([&] {
     int local = 40;
     auto nested = [&] {
       runtime::Scheduler::suspend({runtime::Scheduler::Action::Await, {}, child});
       ++local;
       runtime::Scheduler::suspend({runtime::Scheduler::Action::Sleep, std::chrono::milliseconds(1)});
       ++local;
     };
     nested(); result = local;
   });
   scheduler.join(task); assert(result == 42);
   std::atomic<bool> entered{false}; std::atomic<int> unwound{0};
   auto cancelled = scheduler.submitStackful([&] {
     struct Guard { std::atomic<int>& count; ~Guard() { ++count; } } guard{unwound};
     entered = true;
     runtime::Scheduler::suspend({runtime::Scheduler::Action::Sleep, std::chrono::hours(1)});
   });
   while (!entered.load()) std::this_thread::yield();
   scheduler.cancel(cancelled); scheduler.join(cancelled); assert(unwound == 1);
 }

 {
   runtime::Scheduler language(1);
   int value = 0;
   auto slept = language.submit([&] {
     runtime::Scheduler::callOnLanguage(8 * 1024, {}, [&] {
       value = 1;
       runtime::Scheduler::sleep(std::chrono::milliseconds(1));
       value = 2;
     });
     return runtime::Scheduler::Action{runtime::Scheduler::Action::Done};
   });
   language.join(slept);
   assert(value == 2);
   std::atomic<int> unwound{0};
   std::atomic<bool> entered{false};
   auto cancelled = language.submit([&] {
     runtime::Scheduler::callOnLanguage(8 * 1024, {}, [&] {
       struct Guard { std::atomic<int>& count; ~Guard() { ++count; } } guard{unwound};
       entered = true;
       runtime::Scheduler::sleep(std::chrono::hours(1));
     });
     return runtime::Scheduler::Action{runtime::Scheduler::Action::Done};
   });
   while (!entered.load()) std::this_thread::yield();
   language.cancel(cancelled);
   language.join(cancelled);
   assert(unwound == 1);

   int fds[2];
   assert(runtime_edges::edgeMakePipe(fds) == 0);
   auto reader = language.submit([&] {
     runtime::Scheduler::callOnLanguage(8 * 1024, {}, [&] {
       runtime::Scheduler::waitFd(fds[0], POLLIN, std::chrono::seconds(2));
     });
     char buf = 0;
     assert(runtime_edges::edgeRead(fds[0], &buf, 1) == 1 && buf == 'x');
     return runtime::Scheduler::Action{runtime::Scheduler::Action::Done};
   });
   auto writer = language.submit([&] {
     char byte = 'x';
     assert(runtime_edges::edgeWrite(fds[1], &byte, 1) == 1);
     return runtime::Scheduler::Action{runtime::Scheduler::Action::Done};
   });
   language.join(reader);
   language.join(writer);
   runtime_edges::edgeClose(fds[0]);
   runtime_edges::edgeClose(fds[1]);

   std::atomic<int> phase{0};
   auto hog = language.submit([&] {
     runtime::Scheduler::callOnLanguage(8 * 1024, {}, [&] {
       phase = 1;
       while (phase.load() == 1) runtime::Scheduler::safepoint();
     });
     return runtime::Scheduler::Action{runtime::Scheduler::Action::Done};
   });
   while (phase.load() != 1) std::this_thread::yield();
   auto other = language.submit([&] {
     phase = 2;
     return runtime::Scheduler::Action{runtime::Scheduler::Action::Done};
   });
   language.join(other);
   language.join(hog);
   assert(phase == 2);

   std::atomic<int> progressed{0};
   auto blocked = language.submit([&] {
     runtime::Scheduler::callOnLanguage(8 * 1024, {}, [&] {
       language.blockingCall([&] {
         auto start = std::chrono::steady_clock::now();
         while (!progressed.load() && std::chrono::steady_clock::now() - start < std::chrono::seconds(2))
           std::this_thread::sleep_for(std::chrono::milliseconds(1));
       });
     });
     return runtime::Scheduler::Action{runtime::Scheduler::Action::Done};
   });
   auto mover = language.submit([&] {
     progressed = 1;
     return runtime::Scheduler::Action{runtime::Scheduler::Action::Done};
   });
   language.join(mover);
   language.join(blocked);
   assert(progressed == 1);
 }

 runtime::Heap many;
 std::atomic<int> stores{0};
 std::vector<std::thread> publishers;
 for (int i = 0; i < 200; ++i) publishers.emplace_back([&] {
   void* slot = nullptr;
   many.store(slot, many.allocate(8));
   many.store(slot, nullptr);
   stores.fetch_add(1);
 });
 for (auto& publisher : publishers) publisher.join();
 assert(stores == 200);
 many.collect();
 assert(many.objects() == 0);

 runtime::Heap concurrent;
 std::atomic<bool> started{false};
 std::thread collector([&] {
   started = true;
   for (int i = 0; i < 20; ++i) concurrent.collect();
 });
 while (!started.load()) std::this_thread::yield();
 for (int i = 0; i < 5000; ++i) concurrent.allocate(64);
 collector.join();
 concurrent.collect();

 try {
   runtime_edges::runAll();
 } catch (const std::exception& ex) {
   std::fprintf(stderr, "runtime edge failed: %s\n", ex.what());
   assert(false);
 }
}


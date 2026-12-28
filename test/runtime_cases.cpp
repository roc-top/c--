#include "../src/runtime/Runtime.h"
#include "../src/runtime/TaskGroup.h"
#include "../src/runtime/Atomic.h"
#include "runtime_edges.h"
#include "test_watchdog.h"
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <mutex>
#include <random>
#include <thread>
#include <vector>
#define CHECK(x) do { if (!(x)) throw std::runtime_error(#x); } while(false)
using namespace runtime;
static Scheduler::Action done() { return {Scheduler::Action::Done}; }
// 测试用对象：若干等宽引用槽。扫描用原子读，避免测试自身制造 C++ 数据竞争。
static void scanSlots(void* payload, void*, uint32_t, uint32_t count, uint32_t,
                      void* visitCtx, Heap::RawVisitor visit) {
    auto* slots = static_cast<void**>(payload);
    for (uint32_t i = 0; i < count; ++i) {
        void* p = __atomic_load_n(&slots[i], __ATOMIC_ACQUIRE);
        if (p) visit(visitCtx, p);
    }
}
static void countFinalizer(void*, void* ctx) {
    static_cast<std::atomic<int>*>(ctx)->fetch_add(1, std::memory_order_relaxed);
}
int main(int argc, char** argv) {
 installTestWatchdog();
 try {
 CHECK(argc == 2); std::string name = argv[1];
 if (name == "gc_burst_allocate") {
   Heap h; void* root=nullptr; Heap::Root guard(h,root);
   h.allocateInto(root,64);
   h.storeBurst(root,root);
   // 自动 GC 必须结束发起线程留下的 burst，而不是等它自己。
   for(int i=0;i<100000;++i) h.allocate(64);
   h.collect(); h.collect(); CHECK(h.objects()==1); CHECK(root!=nullptr);
 } else if (name == "sched_inbox_backlog") {
   Scheduler s(1); std::atomic<bool> release{false}, entered{false};
   std::atomic<int> completed{0}; std::vector<Scheduler::Handle> tasks;
   auto blocker=s.submit([&]{entered.store(true);while(!release.load())std::this_thread::yield();return done();});
   while(!entered.load())std::this_thread::yield();
   for(int i=0;i<20000;++i)tasks.push_back(s.submit([&]{++completed;return done();}));
   release.store(true);s.join(blocker);
   for(auto& task:tasks)CHECK(s.join(task).status==Scheduler::ResumeStatus::Completed);
   CHECK(completed==20000);
 } else if (name == "gc_graph") {
   Heap h; void* a=nullptr; Heap::Root root(h,a);
   auto scan=[](void* p,const std::function<void(void*)>& visit){visit(*static_cast<void**>(p));};
   h.allocateInto(a,sizeof(void*),scan);
   void* b=h.allocate(sizeof(void*),scan); Heap::Root rb(h,b);
   h.store(*static_cast<void**>(a),b); h.store(*static_cast<void**>(b),a);
   h.collect(); CHECK(h.objects()==2);
   h.store(a,nullptr); h.store(b,nullptr); h.collect(); CHECK(h.objects()==0);
 } else if(name == "gc_barrier") {
   Heap h; void* a=nullptr; Heap::Root ra(h,a);
   h.allocateInto(a,16); void* b=h.allocate(16);
   h.begin(); h.store(a,b); h.collect(); CHECK(h.objects()==2);
   h.collect(); CHECK(h.objects()==1);
 } else if(name == "gc_buffer") {
   Heap h; std::vector<void*> buffer; std::mutex bufferLock; h.addBarrierBuffer(&buffer,&bufferLock);
   void* a=nullptr; Heap::Root ra(h,a); h.allocateInto(a,16);
   void* b=h.allocate(16); h.begin(); h.writeRef(&buffer,a,b);
   CHECK(!buffer.empty()); h.collect(); CHECK(buffer.empty()); CHECK(h.objects()==2);
 } else if (name == "gc_minor_stress") {
   // 多线程写 old 对象的引用字段，并反复做 minor；字段目标由 remembered set
   // 保活。每次写入后清掉本地强根，只留 weak 句柄作为存活探针。
   constexpr int kThreads = 4, kIters = 120, kFields = 8;
   Heap h;
   void* container = nullptr;
   Heap::Root containerRoot(h, container);
   h.allocateIntoSpec(container, sizeof(void*) * kFields, &scanSlots, nullptr, kFields);
   CHECK(container != nullptr);
   h.collect(); // 将容器提升为 old。
   std::mutex gcMutex;
   std::atomic<int> failures{0};
   std::atomic<int> failReason{0}, failThread{-1}, failIter{-1};
   std::vector<std::thread> threads;
   for (int t = 0; t < kThreads; ++t) {
       threads.emplace_back([&, t] {
           void* node = nullptr;
           Heap::Root nodeRoot(h, node);
           for (int i = 0; i < kIters && failures.load() == 0; ++i) {
               h.allocateIntoSpec(node, sizeof(uint64_t), nullptr);
               if (!node) { failReason.store(1); failThread.store(t); failIter.store(i); failures.fetch_add(1); break; }
               void* target = node; // 清空根槽后保留非根局部指针用于 weak 探针比较。
               *static_cast<uint64_t*>(target) = (uint64_t(t) << 32) | uint32_t(i);
               h.store(static_cast<void**>(container)[t], target);
               uint64_t handle = h.addWeak(target);
               if (!handle) { failReason.store(2); failThread.store(t); failIter.store(i); failures.fetch_add(1); break; }
               h.store(node, nullptr);
               {
                   std::lock_guard<std::mutex> lock(gcMutex);
                   h.collectMinor();
               }
               if (h.getWeak(handle) != target) {
                   failReason.store(3); failThread.store(t); failIter.store(i);
                   failures.fetch_add(1);
                   h.removeWeak(handle);
                   break;
               }
               h.removeWeak(handle);
           }
       });
   }
   for (auto& t : threads) t.join();
   if (failures.load() != 0) {
       std::fprintf(stderr, "minor stress failure reason=%d thread=%d iter=%d\n",
                    failReason.load(), failThread.load(), failIter.load());
   }
   h.collect();
   CHECK(failures.load() == 0);
 } else if (name == "gc_finalizer_weak_stress") {
   // 一批 old 目标同时带 weak 和 finalizer：多次 minor 不得提前清理/终结；
   // 下一次 major 才入队，runFinalizers 只执行一次，再下一次 major 才释放。
   constexpr int kTargets = 128;
   Heap h;
   void* container = nullptr;
   Heap::Root containerRoot(h, container);
   h.allocateIntoSpec(container, sizeof(void*) * kTargets, &scanSlots, nullptr, kTargets);
   CHECK(container != nullptr);
   void* temp = nullptr;
   Heap::Root tempRoot(h, temp);
   std::vector<uint64_t> weak(kTargets);
   std::atomic<int> finalized{0};
   for (int i = 0; i < kTargets; ++i) {
       h.allocateIntoSpec(temp, 16, nullptr);
       CHECK(temp != nullptr);
       weak[i] = h.addWeak(temp);
       CHECK(weak[i] != 0);
       CHECK(h.addFinalizer(temp, &countFinalizer, &finalized));
       h.store(static_cast<void**>(container)[i], temp);
       h.store(temp, nullptr);
   }
   h.collect(); // 容器和所有目标提升为 old。
   h.store(container, nullptr); // 去掉唯一强根。
   std::mt19937 rng(0xC0FFEEu);
   const int minorRounds = 1 + static_cast<int>(rng() % 6);
   for (int r = 0; r < minorRounds; ++r) {
       h.collectMinor();
       h.runFinalizers();
       CHECK(finalized.load() == 0);
       for (int i = 0; i < kTargets; ++i) CHECK(h.getWeak(weak[i]) != nullptr);
   }
   h.collect(); // major 才允许 old weak/finalizer 生效。
   CHECK(h.pendingFinalizers() == static_cast<size_t>(kTargets));
   for (int i = 0; i < kTargets; ++i) CHECK(h.getWeak(weak[i]) != nullptr);
   h.runFinalizers();
   CHECK(finalized.load() == kTargets);
   CHECK(h.pendingFinalizers() == 0);
   h.collect(); // 终结器执行后的下一轮 major 才释放。
   for (int i = 0; i < kTargets; ++i) CHECK(h.getWeak(weak[i]) == nullptr);
   CHECK(h.objects() == 0);
 } else if (name == "gc_minor_generation") {
 } else if (name == "gc_minor_generation") {
   Heap h; void* a=nullptr; Heap::Root ra(h,a);
   std::vector<void*> buffer, remembered; std::mutex bufferLock;
   h.addBarrierBuffer(&buffer,&bufferLock);
   h.addRememberedBuffer(&remembered,&bufferLock);
   h.bindBarrier(&buffer,&bufferLock,nullptr,&remembered);
   auto scan=[](void* p,const std::function<void(void*)>& visit){visit(*static_cast<void**>(p));};
   h.allocateInto(a,sizeof(void*),scan);
   h.collect(); // 首轮 major：a 提升为 old。
   CHECK(h.objects()==1);
   void* b=h.allocate(sizeof(void*)); // young，只被 a 的字段引用。
   h.store(*static_cast<void**>(a),b); // old→young 写入，必须进入 remembered set。
   CHECK(!remembered.empty());
   h.collectMinor();
   CHECK(h.objects()==2); // b 必须靠 remembered 目标被补色。
   void* c=h.allocate(sizeof(void*)); // young，无根且无旧对象边。
   h.collectMinor();
   CHECK(h.objects()==2); // a、b 为 old 保留；c 被 young 回收。
   h.store(*static_cast<void**>(a),nullptr);
   h.collect(); // 下一轮 major 真正回收已不可达的 old b。
   CHECK(h.objects()==1);
   h.unbindBarrier();
   h.removeBarrierBuffer(&buffer);
   h.removeRememberedBuffer(&remembered,&bufferLock);

   // old 的弱引用与终结器在 minor 中必须延迟到 major 再判定死亡。
   Heap k; void* target=nullptr; uint64_t weak=0; std::atomic<int> finalized{0};
   {
     Heap::Root rt(k,target);
     k.allocateInto(target,16);
     weak=k.addWeak(target);
     CHECK(weak!=0);
     k.addFinalizer(target, [](void*,void* ctx){ ++*static_cast<std::atomic<int>*>(ctx); }, &finalized);
     k.collect(); // major：把 target 提升为 old。
   }
   k.collectMinor();
   CHECK(k.getWeak(weak)==target);
   CHECK(k.pendingFinalizers()==0);
   CHECK(k.objects()==1);
   k.collect(); // major 才允许 weak 清除、终结器入队。
   CHECK(k.pendingFinalizers()==1);
   CHECK(k.getWeak(weak)==target); // 终结器把 target 着色保留。
   k.runFinalizers();
   CHECK(finalized.load()==1);
   CHECK(k.pendingFinalizers()==0);
   k.collect(); // 终结器执行后下一轮 major 才真正回收。
   CHECK(k.getWeak(weak)==nullptr);
   CHECK(k.objects()==0);

   // remembered 溢出必须把本轮升级为 major，而不能静默丢弃 old→young 边。
   Heap m; void* a2=nullptr; Heap::Root ra2(m,a2);
   auto scan2=[](void* p,const std::function<void(void*)>& visit){visit(*static_cast<void**>(p));};
   m.allocateInto(a2,sizeof(void*),scan2);
   m.collect(); // a2 old。
   { void* e=nullptr; Heap::Root re(m,e); m.allocateInto(e,16); m.collect(); } // e 提升为 old 后去根。
   CHECK(m.objects()==2);
   void* d=nullptr; Heap::Root rd(m,d); m.allocateInto(d,16);
   for (int i=0; i<300000; ++i) m.store(*static_cast<void**>(a2), d); // 超过 remembered 上限。
   m.collectMinor(); // 溢出 -> 本轮 major，回收 old e。
   CHECK(m.objects()==2); // a2+d；e 已被 major 回收。
 } else if(name == "gc_zero") {
   Heap h; void* a=nullptr; Heap::Root r(h,a); h.allocateInto(a,128);
   for(int i=0;i<128;++i) CHECK(static_cast<unsigned char*>(a)[i]==0);
   h.begin(); while(!h.step(1)) {} CHECK(h.objects()==1);
 } else if(name == "timer") {
   Scheduler s(1); int count=0;
   auto task=s.submit([&]{ if(!count++) return Scheduler::Action{Scheduler::Action::Sleep,std::chrono::milliseconds(20)}; return done(); });
   s.join(task); CHECK(count==2);
 } else if(name == "await_race") {
   Scheduler s(4); std::atomic<int> count{0};
   for(int i=0;i<200;++i) {
     auto child=s.submit([]{return done();});
     auto parent=s.submit([&,child,n=0]() mutable {if(!n++) return Scheduler::Action{Scheduler::Action::Await,{},child}; ++count; return done();});
     s.join(parent);
   } CHECK(count==200);
 } else if(name == "multi_await") {
   Scheduler s(4); constexpr int kWaiters=16;
   std::atomic<int> registered{0}, resumed{0}, settle{0};
   auto child=s.submit([&]{
     if(registered.load(std::memory_order_acquire)<kWaiters)
       return Scheduler::Action{Scheduler::Action::Sleep,std::chrono::milliseconds(5)};
     // 给最后一个等待者从返回 Await 到真正登记 waiter 留出窗口。
     if(settle.fetch_add(1,std::memory_order_relaxed)==0)
       return Scheduler::Action{Scheduler::Action::Sleep,std::chrono::milliseconds(20)};
     return done();
   });
   std::vector<Scheduler::Handle> parents;
   parents.reserve(kWaiters);
   for(int i=0;i<kWaiters;++i)
     parents.push_back(s.submit([&,child,n=0]() mutable {
       if(!n++) {
         registered.fetch_add(1,std::memory_order_release);
         return Scheduler::Action{Scheduler::Action::Await,{},child};
       }
       resumed.fetch_add(1,std::memory_order_relaxed);
       return done();
     }));
   for(auto& parent:parents)
     CHECK(s.join(parent).status==Scheduler::ResumeStatus::Completed);
   s.join(child);
   CHECK(resumed.load()==kWaiters);
 } else if(name == "cancel_cleanup") {
   Scheduler s(1); std::atomic<int> cleanup{0};
   auto t=s.submit([]{return Scheduler::Action{Scheduler::Action::Sleep,std::chrono::hours(1)};},[&]{++cleanup;});
   s.cancel(t); s.cancel(t); s.join(t); CHECK(cleanup==1);
 } else if(name == "foreign_handle") {
   Scheduler a(1),b(1); auto t=a.submit([]{return done();}); bool rejected=false;
   rejected=b.join(t).status==Scheduler::ResumeStatus::InvalidContext;
   CHECK(rejected); a.join(t);
 } else if(name == "cross_scheduler") {
   Scheduler a(1),b(1); Scheduler::Handle child;
   auto parent=a.submit([&]{ child=b.submit([]{return done();}); return done(); });
   a.join(parent); b.join(child);
 } else if(name == "shutdown") {
   Scheduler s(2); std::atomic<int> cleanup{0};
   for(int i=0;i<100;++i) s.submit([]{return Scheduler::Action{Scheduler::Action::Sleep,std::chrono::hours(1)};},[&]{++cleanup;});
   std::thread a([&]{s.stop();}),b([&]{s.stop();}); a.join(); b.join(); CHECK(cleanup==100);
   bool rejected=!s.submit([]{return done();}); CHECK(rejected);
 } else if(name == "group_failure") {
   Scheduler s(2); TaskGroup g(s); std::atomic<int> cleanup{0};
   g.spawn([]() -> Scheduler::Action {throw std::runtime_error("primary");},[&]{++cleanup;});
   bool failed=g.wait().status==Scheduler::ResumeStatus::Failed;
   CHECK(failed && cleanup==1); int result=0;
   CHECK(!g.commit([&]{result=1;})); CHECK(result==0);
 } else if(name == "cleanup_errors") {
   CleanupStack c; std::vector<int> order; std::vector<std::exception_ptr> errors;
   c.push([&]{order.push_back(1);throw std::runtime_error("one");});
   c.push([&]{order.push_back(2);throw std::runtime_error("two");});
   auto original=std::make_exception_ptr(std::runtime_error("original"));
   CHECK(c.unwind(0,original,&errors)==original); CHECK(errors.size()==2); CHECK((order==std::vector<int>{2,1})); CHECK(c.depth()==0);
 } else if(name == "atomic_fairness") {
   AtomicDomain d; CHECK(d.acquire(1,{1,1})); CHECK(!d.acquire(2,{1,2})); CHECK(!d.acquire(3,{2})); CHECK(d.acquire(4,{3}));
   d.cancel(2); CHECK(d.acquire(3,{2})); d.release(1);d.release(3);d.release(4);
 } else if(name == "stackful_nested") {
   Scheduler s(1); int result=0;
   auto t=s.submitStackful([&]{int local=40; auto nested=[&]{Scheduler::suspend({Scheduler::Action::Sleep,std::chrono::milliseconds(1)}); ++local;}; nested(); nested(); result=local;});
   s.join(t); CHECK(result==42);
 } else if(name == "await_cancel_boundary") {
   Scheduler s(4);
   auto dependency=s.submit([]{return Scheduler::Action{Scheduler::Action::Sleep,std::chrono::hours(1)};});
   for(int i=0;i<2000;++i){
     auto t=s.submit([dependency]{return Scheduler::Action{Scheduler::Action::Await,{},dependency};});
     s.cancel(t); s.join(t);
   }
   s.cancel(dependency);s.join(dependency);
 } else if(name == "heap_detach") {
   Heap a,b;
   {Scheduler s(2);s.attach(a);s.attach(a);s.attach(b);a.collect();}
   a.collect();b.collect();
 } else if(name == "invalid_await") {
   Scheduler s(1); bool failed=false;
   auto t=s.submit([]{return Scheduler::Action{Scheduler::Action::Await};});
   failed=s.join(t).status==Scheduler::ResumeStatus::Failed;CHECK(failed);
 } else if(name == "blocking_handoff") {
   Scheduler s(1); std::mutex mu; std::condition_variable cv; bool completed=false;
   auto parent=s.submit([&]{
     auto child=s.submit([&]{std::lock_guard<std::mutex> lock(mu);completed=true;cv.notify_all();return done();});
     s.blockingCall([&]{std::unique_lock<std::mutex> lock(mu);CHECK(cv.wait_for(lock,std::chrono::seconds(2),[&]{return completed;}));});
     s.join(child);return done();
   });s.join(parent);
 } else if(name == "native_return_under_load") {
   Scheduler scheduler(1);
   std::atomic<bool> entered{false}, backgroundRan{false}, nativeReturned{false};
   auto native = scheduler.submit([&] {
     const auto error = scheduler.blockingCall([&] {
       entered.store(true);
       while (!backgroundRan.load()) std::this_thread::yield();
     });
     CHECK(!error);
     nativeReturned.store(true);
     return done();
   });
   while (!entered.load()) std::this_thread::yield();
   auto background = scheduler.submit([&] {
     backgroundRan.store(true);
     return nativeReturned.load() ? done() : Scheduler::Action{Scheduler::Action::Ready};
   });
   CHECK(scheduler.join(native).status == Scheduler::ResumeStatus::Completed);
   CHECK(scheduler.join(background).status == Scheduler::ResumeStatus::Completed);
 } else if(name == "compute_checkpoint") {
   Scheduler s(1); std::atomic<bool> started{false}, release{false};
   auto compute=s.submitStackful([&]{started=true;while(!release.load()) Scheduler::checkpoint();});
   while(!started.load()) std::this_thread::yield();
   auto shortTask=s.submit([&]{release=true;return done();});
   s.join(shortTask);s.join(compute);
 } else if(name == "language_slice_fairness") {
   Scheduler scheduler(1);
   std::atomic<bool> running{false}, shortRan{false};
   auto compute = scheduler.submit([&] {
     if (!Scheduler::languageReturned()) return Scheduler::callGeneratedOnce([&] {
       running.store(true);
       while (!shortRan.load()) {
         if (!Scheduler::safepoint()) return;
       }
     });
     return done();
   });
   while (!running.load()) std::this_thread::yield();
   auto shortTask = scheduler.submit([&] {
     shortRan.store(true);
     return done();
   });
   CHECK(scheduler.join(shortTask).status == Scheduler::ResumeStatus::Completed);
   CHECK(scheduler.join(compute).status == Scheduler::ResumeStatus::Completed);
 } else if(name == "atomic_watch_boundary") {
   AtomicDomain domain; bool woke=false;
   CHECK(domain.acquire(1,{1})); CHECK(!domain.acquire(2,{1}));
   domain.release(1); // 失败准入与 watch 之间的释放竞争
   domain.watch(2,[&]{woke=true;});
   CHECK(woke);
 } else if(name == "language_parallel") {
   Heap heap; Scheduler s(2); s.attach(heap); std::atomic<int> entered{0};
   auto body=[&]{Scheduler::callOnLanguage(128*1024,{},[&]{
     ++entered;auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(2);
     while(entered.load()<2 && std::chrono::steady_clock::now()<deadline) std::this_thread::yield();
     CHECK(entered.load()==2);
   });return done();};
   auto a=s.submit(body),b=s.submit(body);s.join(a);s.join(b);
 } else if(name == "stackful_capacity_queue") {
   Scheduler s(2);std::atomic<int> complete{0};std::vector<Scheduler::Handle> tasks;
   for(int i=0;i<96;++i) tasks.push_back(s.submitStackful([&]{Scheduler::sleep(std::chrono::milliseconds(20));++complete;}));
   for(auto& task:tasks)s.join(task);CHECK(complete==96);
  } else if(name == "sched_cpp_soak") {
   // C++ 任务不切换自定义语言栈，因此可作为 TSan 下 Scheduler 队列、定时器、
   // Await 恢复、取消清理和跨 worker 迁移的稳定压力源。
   constexpr int kTasks = 512, kCancelled = 32;
   int kRounds = 8;
   if (const char* setting = std::getenv("CMINUS_CPP_SOAK_ROUNDS")) {
     const int parsed = std::atoi(setting);
     if (parsed > 0 && parsed <= 1000) kRounds = parsed;
   }
   for (int round = 0; round < kRounds; ++round) {
     Scheduler s(4);
     std::atomic<int> completed{0}, childDone{0}, cancelledCleanup{0};
     std::vector<Scheduler::Handle> tasks;
     tasks.reserve(kTasks);
     for (int i = 0; i < kTasks; ++i) {
       auto body = [&, i, didSleep = false, didAwait = false,
                    child = Scheduler::Handle{}]() mutable -> Scheduler::Action {
         if (i % 7 == 0 && !didSleep) {
           didSleep = true;
           return {Scheduler::Action::Sleep, std::chrono::milliseconds(i % 2)};
         }
         if (i % 16 == 0 && !didAwait) {
           didAwait = true;
           child = s.submit([&]{ childDone.fetch_add(1); return done(); });
           return {Scheduler::Action::Await, {}, child};
         }
         completed.fetch_add(1);
         return done();
       };
       tasks.push_back(s.submit(body));
     }
     std::vector<Scheduler::Handle> cancellations;
     cancellations.reserve(kCancelled);
     for (int i = 0; i < kCancelled; ++i)
       cancellations.push_back(s.submit([]{
         return Scheduler::Action{Scheduler::Action::Sleep, std::chrono::hours(1)};
       }, [&]{ cancelledCleanup.fetch_add(1); }));
     for (auto& task : cancellations) s.cancel(task);
     for (auto& task : tasks) CHECK(s.join(task).status == Scheduler::ResumeStatus::Completed);
     for (auto& task : cancellations) CHECK(s.join(task).status == Scheduler::ResumeStatus::Cancelled);
     CHECK(completed.load() == kTasks);
     CHECK(childDone.load() == kTasks / 16);
      CHECK(cancelledCleanup.load() == kCancelled);
    }
  } else if(name == "sched_deterministic") {
    // 单 worker、无定时器/窃取：Ready 只回本地队尾，因此 Resumption 顺序必须
    // 完全可复现。这个用例锁住“就绪任务 FIFO、不让 C++ 任务饿死”的行为。
    Scheduler s(1);
    std::atomic<bool> entered{false}, release{false};
    auto gate = s.submit([&] {
      entered.store(true);
      while (!release.load()) std::this_thread::yield();
      return done();
    });
    while (!entered.load()) std::this_thread::yield();
    constexpr int kTasks = 4;
    constexpr int kRounds = 4;
    std::vector<int> order;
    order.reserve(kTasks * kRounds);
    std::vector<Scheduler::Handle> tasks;
    for (int i = 0; i < kTasks; ++i) {
      tasks.push_back(s.submit([&, i, round = 0]() mutable -> Scheduler::Action {
        order.push_back(i);
        if (++round < kRounds) return {Scheduler::Action::Ready};
        return done();
      }));
    }
    release.store(true);
    for (auto& task : tasks) CHECK(s.join(task).status == Scheduler::ResumeStatus::Completed);
    CHECK(s.join(gate).status == Scheduler::ResumeStatus::Completed);
    std::vector<int> expected;
    expected.reserve(kTasks * kRounds);
    for (int r = 0; r < kRounds; ++r)
      for (int i = 0; i < kTasks; ++i) expected.push_back(i);
    CHECK(order == expected);
  } else if(name == "gc_size_edges") runtime_edges::edgeGcSize();
 else if(name == "gc_interior_edge") runtime_edges::edgeGcInterior();
 else if(name == "gc_mark_store") runtime_edges::edgeGcMarkStore();
 else if(name == "gc_barrier_buffer") runtime_edges::edgeGcBarrierBuffer();
 else if(name == "gc_p_buffer") runtime_edges::edgeGcPBuffer();
 else if(name == "gc_wide_chain") runtime_edges::edgeGcWideChain();
 else if(name == "gc_mutator_chunks") runtime_edges::edgeGcMutators();
 else if(name == "gc_oversize") runtime_edges::edgeGcOversize();
 else if(name == "stack_overflow") runtime_edges::edgeStackOverflow();
 else if(name == "stack_map_edges") runtime_edges::edgeStackMap();
 else if(name == "stack_guard_syscall") runtime_edges::edgeStackGuardSyscall();
 else if(name == "stack_off_language") runtime_edges::edgeStackOffLanguage();
 else if(name == "stack_parked_root") runtime_edges::edgeStackParkedRoot();
 else if(name == "stack_safepoint_collect") runtime_edges::edgeStackSafepointCollect();
 else if(name == "completed_frame_scan") runtime_edges::edgeCompletedFrameScan();
 else if(name == "completed_frame_scan_lifetime") runtime_edges::edgeCompletedFrameScanLifetime();
 else if(name == "main_exclusive") runtime_edges::edgeMainExclusive();
 else if(name == "entry_relocation") runtime_edges::edgeEntryRelocation();
 else if(name == "status_flow") runtime_edges::edgeStatusFlow();
 else if(name == "sched_wait_edges") runtime_edges::edgeWait();
 else if(name == "sched_cancel_crowd") runtime_edges::edgeCancelCrowd();
 else if(name == "sched_event_waiters") runtime_edges::edgeEventWaiters();
 else if(name == "sched_migration") runtime_edges::edgeMigration();
 else if(name == "gc_per_g_parking") runtime_edges::edgeGcPerGParking();
 else if(name == "sched_language_exceptions") runtime_edges::edgeLanguageExceptions();
 else if(name == "sched_zero") runtime_edges::edgeSchedulerZero();
 else if(name == "sched_soak") runtime_edges::edgeSchedulerSoak();
 else if(name == "group_boundaries") runtime_edges::edgeGroup();
 else if(name == "atomic_boundaries") runtime_edges::edgeAtomic();
 else if(name == "cleanup_depth") runtime_edges::edgeCleanup();
 else throw std::runtime_error("unknown case");
 std::cout << name << " passed\n"; return 0;
 } catch(const std::exception& e) {std::cerr<<e.what()<<'\n';return 1;}
}

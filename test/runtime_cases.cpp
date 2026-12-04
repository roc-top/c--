#include "../src/runtime/Runtime.h"
#include "../src/runtime/TaskGroup.h"
#include "../src/runtime/Atomic.h"
#include "runtime_edges.h"
#include <atomic>
#include <cstring>
#include <iostream>
#define CHECK(x) do { if (!(x)) throw std::runtime_error(#x); } while(false)
using namespace runtime;
static Scheduler::Action done() { return {Scheduler::Action::Done}; }
int main(int argc, char** argv) {
 try {
 CHECK(argc == 2); std::string name = argv[1];
 if (name == "gc_graph") {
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
 } else if(name == "native_return_continuous_ready") {
   Scheduler scheduler(1);
   std::atomic<bool> entered{false}, releaseNative{false}, nativeReturned{false};
   auto native = scheduler.submit([&] {
     const auto error = scheduler.blockingCall([&] {
       entered.store(true);
       while (!releaseNative.load()) std::this_thread::sleep_for(std::chrono::microseconds(100));
     });
     CHECK(!error);
     nativeReturned.store(true);
     return done();
   });
   while (!entered.load()) std::this_thread::yield();
   auto keeper = scheduler.submit([&] {
     if (!nativeReturned.load()) return Scheduler::Action{Scheduler::Action::Ready};
     return done();
   });
   releaseNative.store(true);
   CHECK(scheduler.join(native).status == Scheduler::ResumeStatus::Completed);
   CHECK(scheduler.join(keeper).status == Scheduler::ResumeStatus::Completed);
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
   std::atomic<bool> finished{false};
   std::thread progress([&] {
     unsigned ticks=0;
     while(!finished.load()) {
       std::this_thread::sleep_for(std::chrono::milliseconds(100));
       if(++ticks%10==0)
         std::fprintf(stderr,"stackful_capacity_queue: elapsed=%us complete=%d/96\n",ticks/10,complete.load());
     }
   });
   for(int i=0;i<96;++i) tasks.push_back(s.submitStackful([&]{Scheduler::sleep(std::chrono::milliseconds(20));++complete;}));
   for(auto& task:tasks)s.join(task);
   finished=true;progress.join();CHECK(complete==96);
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
 else if(name == "entry_relocation") runtime_edges::edgeEntryRelocation();
 else if(name == "status_flow") runtime_edges::edgeStatusFlow();
 else if(name == "sched_wait_edges") runtime_edges::edgeWait();
 else if(name == "sched_cancel_crowd") runtime_edges::edgeCancelCrowd();
 else if(name == "sched_event_waiters") runtime_edges::edgeEventWaiters();
 else if(name == "sched_migration") runtime_edges::edgeMigration();
 else if(name == "gc_per_g_parking") runtime_edges::edgeGcPerGParking();
 else if(name == "sched_language_exceptions") runtime_edges::edgeLanguageExceptions();
 else if(name == "sched_zero") runtime_edges::edgeSchedulerZero();
 else if(name == "group_boundaries") runtime_edges::edgeGroup();
 else if(name == "atomic_boundaries") runtime_edges::edgeAtomic();
 else if(name == "cleanup_depth") runtime_edges::edgeCleanup();
 else throw std::runtime_error("unknown case");
 std::cout << name << " passed\n"; return 0;
 } catch(const std::exception& e) {std::cerr<<e.what()<<'\n';return 1;}
}

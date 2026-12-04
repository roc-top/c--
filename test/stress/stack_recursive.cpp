#include "../../src/runtime/Runtime.h"
#include <algorithm>
#include <cstdio>
#include <vector>
#include <stdexcept>
using Clock=std::chrono::steady_clock;
// Consume by value in a fresh native frame: do not carry push_back's temporary
// reference across probe(), which may relocate the caller's stack.
__attribute__((noinline)) void recordSample(std::vector<double>& samples, double value) {
 samples.push_back(value);
}
__attribute__((noinline)) double probe(int depth=192){
 volatile unsigned char bytes[4096];
 volatile unsigned char* volatile data = bytes;
 static const uint8_t pointerBits = 1;
 runtime::StackMap map{reinterpret_cast<uintptr_t>(&data), 1, &pointerBits};
 // Every ancestor frame survives the leaf's growth; publish all pointer slots.
 struct Frame {
   runtime::StackFrame* frame;
   ~Frame() { runtime::Scheduler::unpublishFrame(frame); }
 } frame{runtime::Scheduler::publishFrame(map)};
 data[0]=static_cast<unsigned char>(depth);data[4095]=static_cast<unsigned char>(depth+1);
 double elapsed;
 if(depth>1) elapsed=probe(depth-1);
 else {
   auto before=runtime::Scheduler::currentStack();
   if(before.bytes()<1024*1024)throw std::runtime_error("initial bytes="+std::to_string(before.bytes()));
   if(before.bytes()==runtime::Scheduler::stackMax){elapsed=0; }
   else {
   auto start=Clock::now();runtime::Scheduler::growStack(before.bytes());auto end=Clock::now();
   if(runtime::Scheduler::currentStack().bytes()!=runtime::Scheduler::stackMax)throw std::runtime_error("expected 2MiB grown block");
   elapsed=std::chrono::duration<double,std::micro>(end-start).count();
   }
 }
 if(data[0]!=static_cast<unsigned char>(depth)||data[4095]!=static_cast<unsigned char>(depth+1))throw std::runtime_error("stack data corrupted");
 asm volatile(""::"m"(bytes):"memory");return elapsed;
}

int main(){
 setvbuf(stdout,nullptr,_IONBF,0);
 fprintf(stderr,"begin boundaries\n");
 runtime::StackPool pool;auto* max=pool.alloc(runtime::kStackMax);pool.release(max);
 bool rejected=false;try{pool.alloc(runtime::kStackMax+1);}catch(const std::bad_alloc&){rejected=true;}
 if(!rejected)throw std::runtime_error("pool exceeded limit");
 fprintf(stderr,"pool boundaries passed\n");
 for(int parallel:{1,4}){
 runtime::Scheduler scheduler(parallel);std::vector<std::vector<double>> samples(parallel);std::vector<runtime::Scheduler::Handle> tasks;
 for(int t=0;t<parallel;++t)tasks.push_back(scheduler.submit([&,t]{
   if (!runtime::Scheduler::languageReturned()) return runtime::Scheduler::callGeneratedOnce([&,t]{
     for(int i=0;i<201;++i)recordSample(samples[t],probe());
     bool overflow=!runtime::Scheduler::growStack(runtime::kStackMax);
     if(!overflow)throw std::runtime_error("growth overflow not rejected");
   },960*1024);
   return runtime::Scheduler::Action{runtime::Scheduler::Action::Done};
 }));
 for(auto& task:tasks)scheduler.join(task);
 std::vector<double> warm;for(auto& sample:samples){printf("P=%d cold_us=%.3f\n",parallel,sample.front());warm.insert(warm.end(),sample.begin()+1,sample.end());}
 std::sort(warm.begin(),warm.end());printf("P=%d copied~768KiB samples=%zu p50_us=%.3f p99_us=%.3f max_us=%.3f limit=2MiB boundaries=passed\n",parallel,warm.size(),warm[warm.size()/2],warm[warm.size()*99/100],warm.back());
 }
}

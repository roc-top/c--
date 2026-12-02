#include "../../src/runtime/Runtime.h"
#include <algorithm>
#include <cstdio>
#include <vector>
#include <stdexcept>
using Clock=std::chrono::steady_clock;
__attribute__((noinline)) double probe(int depth=192){
 volatile unsigned char bytes[4096];
 bytes[0]=static_cast<unsigned char>(depth);bytes[4095]=static_cast<unsigned char>(depth+1);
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
 if(bytes[0]!=static_cast<unsigned char>(depth)||bytes[4095]!=static_cast<unsigned char>(depth+1))throw std::runtime_error("stack data corrupted");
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
   runtime::Scheduler::callGeneratedOnce([&,t]{
     for(int i=0;i<201;++i)samples[t].push_back(probe());
     bool overflow=false;try{runtime::Scheduler::growStack(runtime::kStackMax);}catch(const std::runtime_error&){overflow=true;}
     if(!overflow)throw std::runtime_error("growth overflow not rejected");
   },960*1024);
   return runtime::Scheduler::Action{runtime::Scheduler::Action::Done};
 }));
 for(auto& task:tasks)scheduler.join(task);
 std::vector<double> warm;for(auto& sample:samples){printf("P=%d cold_us=%.3f\n",parallel,sample.front());warm.insert(warm.end(),sample.begin()+1,sample.end());}
 std::sort(warm.begin(),warm.end());printf("P=%d copied~768KiB samples=%zu p50_us=%.3f p99_us=%.3f max_us=%.3f limit=2MiB boundaries=passed\n",parallel,warm.size(),warm[warm.size()/2],warm[warm.size()*99/100],warm.back());
 }
}

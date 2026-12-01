#include "../../src/runtime/Runtime.h"
#include <cstdio>
#include <cstdlib>
#include <atomic>
using Clock=std::chrono::steady_clock;
int main(int argc,char**argv){
 int p=argc>1?atoi(argv[1]):1; int n=argc>2?atoi(argv[2]):200000;
 runtime::Scheduler s(p); std::atomic<int> count{0}; std::vector<runtime::Scheduler::Handle> tasks; tasks.reserve(n);
 auto begin=Clock::now();
 for(int i=0;i<n;++i) tasks.push_back(s.submit([&]{++count;return runtime::Scheduler::Action{runtime::Scheduler::Action::Done};}));
 for(auto&t:tasks)s.join(t);
 double sec=std::chrono::duration<double>(Clock::now()-begin).count();
 printf("tasks P=%d N=%d sec=%.4f throughput=%.0f/s count=%d\n",p,n,sec,n/sec,count.load());
 runtime::Heap h; void* root=nullptr;runtime::Heap::Root guard(h,root);h.allocateInto(root,64);
 std::vector<std::thread> threads;begin=Clock::now();
 for(int j=0;j<p;++j)threads.emplace_back([&]{void* local=root;for(int i=0;i<n;++i)h.store(local,root);});
 for(auto&t:threads)t.join();
 sec=std::chrono::duration<double>(Clock::now()-begin).count();printf("stores threads=%d N=%d sec=%.4f throughput=%.0f/s\n",p,p*n,sec,p*n/sec);
}

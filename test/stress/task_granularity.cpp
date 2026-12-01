#include "../../src/runtime/Runtime.h"
#include <cstdio>
#include <cstdlib>
using Clock=std::chrono::steady_clock;
int main(int argc,char**argv){int p=atoi(argv[1]),work=atoi(argv[2]),n=work?20000:300000;runtime::Scheduler s(p);std::vector<runtime::Scheduler::Handle> tasks;tasks.reserve(n);auto begin=Clock::now();for(int i=0;i<n;++i)tasks.push_back(s.submit([work,i]{uint64_t x=i+1;for(int j=0;j<work;++j){x=x*6364136223846793005ULL+1;asm volatile("":"+r"(x));}return runtime::Scheduler::Action{runtime::Scheduler::Action::Done};}));double submitted=std::chrono::duration<double>(Clock::now()-begin).count();for(auto&t:tasks)s.join(t);double sec=std::chrono::duration<double>(Clock::now()-begin).count();auto stats=s.stats();printf("P=%d work=%d n=%d submit=%.4f total=%.4f rate=%.0f steals=%zu machines=%zu\n",p,work,n,submitted,sec,n/sec,stats.steals,stats.machines);}

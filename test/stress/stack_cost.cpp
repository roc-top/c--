#include "../../src/runtime/Runtime.h"
#include <cstdio>
#include <algorithm>
#include <vector>
using Clock=std::chrono::steady_clock;
template<size_t N> __attribute__((noinline)) double grow(){volatile unsigned char bytes[N];for(size_t i=0;i<N;i+=4096)bytes[i]=1;auto size=runtime::Scheduler::currentStack().bytes();if(size>runtime::Scheduler::stackMax/2)return 0;auto t=Clock::now();runtime::Scheduler::growStack(size);auto end=Clock::now();asm volatile(""::"m"(bytes):"memory");return std::chrono::duration<double,std::nano>(end-t).count();}
int main(){runtime::Scheduler s(1);for(int mode=0;mode<2;++mode){std::vector<double> times;times.reserve(1001);auto task=s.submit([&]{if (!runtime::Scheduler::languageReturned()) return runtime::Scheduler::callGeneratedOnce([&]{for(int i=0;i<1001;++i)times.push_back(mode?grow<32768>():grow<256>());},96*1024);return runtime::Scheduler::Action{runtime::Scheduler::Action::Done};});s.join(task);double first=times.front();times.erase(times.begin());std::sort(times.begin(),times.end());printf("live~%d bytes cold=%.0fns warm p50=%.0fns p99=%.0fns max=%.0fns\n",mode?32768:256,first,times[500],times[990],times.back());}}

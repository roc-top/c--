#include "../../src/runtime/Runtime.h"
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#if !defined(_WIN32)
#include <sys/resource.h>
#endif
#if defined(__APPLE__)
#include <mach/mach.h>
#elif defined(_WIN32)
#include <psapi.h>
#endif
static size_t rss() {
#if defined(__APPLE__)
    mach_task_basic_info_data_t info{}; mach_msg_type_number_t n=MACH_TASK_BASIC_INFO_COUNT;
    return task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&info, &n)==KERN_SUCCESS ? info.resident_size : 0;
#elif defined(_WIN32)
    PROCESS_MEMORY_COUNTERS info{};
    return GetProcessMemoryInfo(GetCurrentProcess(), &info, sizeof(info)) ? info.WorkingSetSize : 0;
#else
    FILE* f=fopen("/proc/self/statm","r"); size_t total=0,resident=0;
    if(!f) return 0; int n=fscanf(f,"%zu %zu",&total,&resident); fclose(f);
    return n==2 ? resident*size_t(sysconf(_SC_PAGESIZE)) : 0;
#endif
}
static size_t peakRss() {
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS info{};
    return GetProcessMemoryInfo(GetCurrentProcess(), &info, sizeof(info)) ? info.PeakWorkingSetSize : 0;
#else
    struct rusage usage{};
    if(getrusage(RUSAGE_SELF,&usage))return 0;
#if defined(__APPLE__)
    return size_t(usage.ru_maxrss);
#else
    return size_t(usage.ru_maxrss)*1024;
#endif
#endif
}
int main(int argc,char** argv) {
    const int n=argc>1?atoi(argv[1]):10000,p=argc>2?atoi(argv[2]):1;
    const bool cancel=argc>3 && atoi(argv[3]);
    if(n<1||p<1) return 2;
    using Clock=std::chrono::steady_clock;
    auto elapsed=[](Clock::time_point t){return std::chrono::duration<double>(Clock::now()-t).count();};
    size_t initial=rss(),idle=0,parked=0,finished=0,released=0; double startSec=0,endSec=0;
    std::atomic<size_t> stackBytes{0}; std::mutex mu;std::condition_variable cv;int ready=0;
    std::vector<std::function<void()>> wakes(n);
    {
        runtime::Scheduler scheduler(p);idle=rss();
        std::vector<runtime::Scheduler::Handle> tasks;tasks.reserve(n);
        auto start=Clock::now();
        for(int i=0;i<n;++i)tasks.push_back(scheduler.submit([&,i]{
            if (!runtime::Scheduler::languageReturned()) return runtime::Scheduler::callGeneratedOnce([&,i]{
                stackBytes.fetch_add(runtime::Scheduler::currentStack().bytes());
                runtime::Scheduler::Action a{runtime::Scheduler::Action::Park};
                a.registerWake=[&,i](std::function<void()> wake){
                    std::lock_guard<std::mutex> lock(mu);wakes[i]=std::move(wake);++ready;cv.notify_one();
                };
                runtime::Scheduler::suspendQuiet(std::move(a));
            });
            return runtime::Scheduler::Action{runtime::Scheduler::Action::Done};
        }));
        {std::unique_lock<std::mutex> lock(mu);if(!cv.wait_for(lock,std::chrono::seconds(120),[&]{return ready==n;})) {fprintf(stderr,"park timeout %d/%d\n",ready,n);std::_Exit(3);}}
        startSec=elapsed(start);parked=rss();start=Clock::now();
        if(cancel)for(auto& t:tasks)scheduler.cancel(t);
        else for(auto& wake:wakes)wake();
        for(auto& t:tasks)scheduler.join(t);
        endSec=elapsed(start);finished=rss();tasks.clear();wakes.clear();released=rss();
    }
    printf("{\"tasks\":%d,\"workers\":%d,\"cancel\":%s,\"park_seconds\":%.6f,\"finish_seconds\":%.6f,\"stack_capacity_bytes\":%zu,\"rss_initial\":%zu,\"rss_idle\":%zu,\"rss_parked\":%zu,\"rss_finished_handles_retained\":%zu,\"rss_handles_released\":%zu,\"rss_scheduler_destroyed\":%zu,\"rss_peak\":%zu}\n",n,p,cancel?"true":"false",startSec,endSec,stackBytes.load(),initial,idle,parked,finished,released,rss(),peakRss());
}

#include "../src/runtime/Runtime.h"
#include "runtime_edges.h"
#include "test_watchdog.h"
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>
#include <vector>

#define BENCH_CHECK(x) do { \
    if (!(x)) throw std::runtime_error(std::string(__FILE__) + ":" + \
        std::to_string(__LINE__) + " " #x); \
} while (false)

namespace {
constexpr int kWaiterCount = 256;

double measureIdle(bool withHeap, int windowMs) {
    runtime::Heap heap;
    runtime::Scheduler scheduler(2);
    if (withHeap) scheduler.attach(heap);
    std::array<std::array<int, 2>, kWaiterCount> fds;
    for (auto& pair : fds) BENCH_CHECK(runtime_edges::edgeMakePipe(pair.data()) == 0);
    std::atomic<int> woke{0};
    std::vector<runtime::Scheduler::Handle> tasks;
    tasks.reserve(kWaiterCount);
    for (int i = 0; i < kWaiterCount; ++i) {
        tasks.push_back(scheduler.submit([&, i] {
            if (!runtime::Scheduler::languageReturned()) {
                return runtime::Scheduler::callGeneratedOnce([&, i] {
                    runtime::Scheduler::waitFd(fds[i][0], POLLIN,
                                               std::chrono::seconds(10));
                });
            }
            char byte = 0;
            BENCH_CHECK(runtime_edges::edgeRead(fds[i][0], &byte, 1) == 1 && byte == 'e');
            ++woke;
            return runtime_edges::edgeDone();
        }));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const double before = runtime_edges::processCpuSeconds();
    std::this_thread::sleep_for(std::chrono::milliseconds(windowMs));
    const double after = runtime_edges::processCpuSeconds();
    for (int i = 0; i < kWaiterCount; ++i)
        BENCH_CHECK(runtime_edges::edgeWrite(fds[i][1], "e", 1) == 1);
    for (auto& task : tasks)
        BENCH_CHECK(scheduler.join(task).status == runtime::Scheduler::ResumeStatus::Completed);
    BENCH_CHECK(woke.load() == kWaiterCount);
    for (auto& pair : fds) {
#if defined(_WIN32)
        runtime::platform::closeSocketAbortively(static_cast<SOCKET>(pair[0]));
        runtime::platform::closeSocketAbortively(static_cast<SOCKET>(pair[1]));
#else
        runtime_edges::edgeClose(pair[0]);
        runtime_edges::edgeClose(pair[1]);
#endif
    }
    return (after - before) * 1e9;
}
}

int main() {
    installTestWatchdog();
    try {
        // 3s gives Windows process CPU accounting enough ticks to distinguish
        // idle background polling from zero while staying cheap in CI.
        const int windowMs = 3000;
        const double noHeap = measureIdle(false, windowMs);
        const double withHeap = measureIdle(true, windowMs);
        std::printf("bench idle_no_heap_ns=%.0f idle_with_heap_ns=%.0f idle_window_ms=%d waiters=%d\n",
                    noHeap, withHeap, windowMs, kWaiterCount);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "idle bench failed: %s\n", error.what());
        return 1;
    }
}

#include "../src/runtime/Runtime.h"
#include <cassert>
#include <thread>

static uint64_t epoch() { return cm_poll_epoch.load(std::memory_order_acquire); }
int main() {
    // A slow path acknowledges before servicing. Publishing during servicing
    // must leave a different epoch, including across independent producers.
    auto acknowledged = epoch();
    int payload = 0;
    std::thread publisher([&] { payload = 42; runtime::publishPollRequest(); });
    while (epoch() == acknowledged) std::this_thread::yield();
    assert(payload == 42);
    publisher.join();
    assert(epoch() != acknowledged);

    runtime::ExecutionGate gate;
    acknowledged = epoch();
    gate.lock();
    assert(epoch() != acknowledged);
    acknowledged = epoch();
    gate.unlock();
    assert(epoch() != acknowledged);

    runtime::Heap heap;
    runtime::Scheduler scheduler(1);
    scheduler.attach(heap);
    auto task = scheduler.submit([] { return runtime::Scheduler::Action{runtime::Scheduler::Action::Ready}; });
    acknowledged = task->pollEpoch.load(std::memory_order_acquire);
    scheduler.cancel(task);
    assert(task->pollEpoch.load(std::memory_order_acquire) != acknowledged);
    scheduler.stop();

    // Two independent heaps: cancellation is task-local; an exclusive event
    // broadcasts only to workers attached to the affected heap.
    runtime::Heap leftHeap, rightHeap;
    runtime::Scheduler left(1), right(1);
    left.attach(leftHeap); right.attach(rightHeap);
    std::atomic<bool> release{false}, leftStarted{false}, rightStarted{false};
    auto wait = [&](std::atomic<bool>& started) {
        started.store(true, std::memory_order_release);
        while (!release.load(std::memory_order_acquire)) std::this_thread::yield();
        return runtime::Scheduler::Action{runtime::Scheduler::Action::Done};
    };
    auto leftTask = left.submit([&] { return wait(leftStarted); });
    auto rightTask = right.submit([&] { return wait(rightStarted); });
    while (!leftStarted.load(std::memory_order_acquire) || !rightStarted.load(std::memory_order_acquire))
        std::this_thread::yield();
    const auto rightEpoch = rightTask->pollEpoch.load(std::memory_order_acquire);
    auto leftEpoch = leftTask->pollEpoch.load(std::memory_order_acquire);
    left.cancel(leftTask);
    assert(leftTask->pollEpoch.load(std::memory_order_acquire) != leftEpoch);
    assert(rightTask->pollEpoch.load(std::memory_order_acquire) == rightEpoch);
    leftEpoch = leftTask->pollEpoch.load(std::memory_order_acquire);
    leftHeap.executionGate().lock();
    leftHeap.executionGate().unlock();
    assert(leftTask->pollEpoch.load(std::memory_order_acquire) != leftEpoch);
    assert(rightTask->pollEpoch.load(std::memory_order_acquire) == rightEpoch);
    release.store(true, std::memory_order_release);
    left.join(leftTask); right.join(rightTask);
}

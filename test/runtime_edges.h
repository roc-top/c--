#pragma once
// 运行时的边界覆盖测试。每个函数在条件失败时抛出 std::runtime_error，
// 并说明失败的条件。它们由 runtime_test 及具名的
// runtime_cases 调用，使失败能定位到具体的边界情况。
#include "../src/runtime/Runtime.h"
#include "../src/runtime/TaskGroup.h"
#include "../src/runtime/Atomic.h"
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <poll.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

namespace runtime_edges {

#define EDGE_CHECK(x) do { \
    if (!(x)) throw std::runtime_error(std::string(__FILE__) + ":" + std::to_string(__LINE__) + " " #x); \
} while (0)

// waitFd 在 Windows 上走 WSAPoll，只能等套接字；用环回 TCP 对模拟 pipe。
inline int edgeMakePipe(int fds[2]) {
#if defined(_WIN32)
    runtime::platform::ensureWinsock();
    auto failed = [](const char* stage, int error) {
        std::fprintf(stderr, "edgeMakePipe %s failed: WSA=%d\n", stage, error);
        ::WSASetLastError(error);
        return -1;
    };
    SOCKET listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == INVALID_SOCKET) return failed("socket(listener)", ::WSAGetLastError());
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    auto closeListener = [&](const char* stage, int error) {
        ::closesocket(listener);
        return failed(stage, error);
    };
    if (::bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0)
        return closeListener("bind", ::WSAGetLastError());
    if (::listen(listener, 1) != 0)
        return closeListener("listen", ::WSAGetLastError());
    int len = sizeof(addr);
    if (::getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &len) != 0)
        return closeListener("getsockname", ::WSAGetLastError());
    SOCKET client = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (client == INVALID_SOCKET)
        return closeListener("socket(client)", ::WSAGetLastError());
    if (::connect(client, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        int error = ::WSAGetLastError();
        ::closesocket(client);
        return closeListener("connect", error);
    }
    SOCKET server = ::accept(listener, nullptr, nullptr);
    int acceptError = server == INVALID_SOCKET ? ::WSAGetLastError() : 0;
    ::closesocket(listener);
    if (server == INVALID_SOCKET) {
        ::closesocket(client);
        return failed("accept", acceptError);
    }
    fds[0] = static_cast<int>(server);
    fds[1] = static_cast<int>(client);
    return 0;
#else
    return ::pipe(fds);
#endif
}

inline ssize_t edgeRead(int fd, void* buf, size_t n) {
#if defined(_WIN32)
    int got = ::recv(static_cast<SOCKET>(fd), static_cast<char*>(buf), static_cast<int>(n), 0);
    if (got == SOCKET_ERROR) {
        runtime::platform::setErrnoFromWsa();
        return -1;
    }
    return got;
#else
    return ::read(fd, buf, n);
#endif
}

inline ssize_t edgeWrite(int fd, const void* buf, size_t n) {
#if defined(_WIN32)
    int put = ::send(static_cast<SOCKET>(fd), static_cast<const char*>(buf), static_cast<int>(n), 0);
    if (put == SOCKET_ERROR) {
        runtime::platform::setErrnoFromWsa();
        return -1;
    }
    return put;
#else
    return ::write(fd, buf, n);
#endif
}

inline void edgeClose(int fd) {
#if defined(_WIN32)
    runtime::platform::closeFd(fd);
#else
    ::close(fd);
#endif
}

inline runtime::Scheduler::Action edgeDone() {
    return {runtime::Scheduler::Action::Done};
}

inline void edgeGcSize() {
    runtime::Heap heap;
    EDGE_CHECK(heap.objects() == 0);
    heap.collect();
    EDGE_CHECK(heap.objects() == 0);
    void* zero = heap.allocate(0);
    EDGE_CHECK(zero != nullptr);
    EDGE_CHECK(static_cast<unsigned char*>(zero)[0] == 0);
    const size_t sizes[] = {1, 8, 9, 16, 17, 32, 4096, 4097, 8192};
    for (size_t size : sizes) {
        unsigned char* block = static_cast<unsigned char*>(heap.allocate(size));
        EDGE_CHECK(block != nullptr);
        EDGE_CHECK(block[0] == 0);
        EDGE_CHECK(block[size - 1] == 0);
    }
    for (int i = 0; i < 1000; ++i) {
        heap.allocate(8);
        heap.allocate(4096);
        heap.allocate(8192);
    }
    // 在进行中的回收周期内分配的对象，出生时即被标记，
    // 并在该周期中存活。第二次回收才会释放它。
    heap.collect();
    heap.collect();
    EDGE_CHECK(heap.objects() == 0);
    unsigned char* again = static_cast<unsigned char*>(heap.allocate(8));
    again[0] = 0x5a;
    EDGE_CHECK(again[0] == 0x5a);
    heap.collect();
    EDGE_CHECK(heap.objects() == 0);

    void* shared = nullptr;
    {
        runtime::Heap::Root outer(heap, shared);
        heap.allocateInto(shared, 8);
        {
            runtime::Heap::Root inner(heap, shared);
            heap.collect();
            EDGE_CHECK(heap.objects() == 1);
        }
        heap.collect();
        EDGE_CHECK(heap.objects() == 1);
        EDGE_CHECK(heap.load(shared) == shared);
    }
    heap.collect();
    EDGE_CHECK(heap.objects() == 0);
}

inline void edgeGcInterior() {
    runtime::Heap heap;
    void* box = nullptr;
    runtime::Heap::Root root(heap, box);
    auto scan = [](void* payload, const std::function<void(void*)>& visit) {
        // GC 线程扫描时 mutator 可以用 Heap::store 原子替换这个槽；
        // 测试扫描器本身也必须原子读取，否则 TSan 会报告测试代码的数据竞争。
        if (void* child = __atomic_load_n(static_cast<void**>(payload), __ATOMIC_ACQUIRE))
            visit(child);
    };
    heap.allocateInto(box, sizeof(void*), scan);
    void* victim = heap.allocate(16);
    heap.store(*static_cast<void**>(box), static_cast<unsigned char*>(victim) + 15);
    heap.collect();
    EDGE_CHECK(heap.objects() == 2);
    heap.store(*static_cast<void**>(box), static_cast<unsigned char*>(victim) + 16);
    heap.collect();
    EDGE_CHECK(heap.objects() == 1);
    void* wide = heap.allocate(4096);
    heap.store(*static_cast<void**>(box), static_cast<unsigned char*>(wide) + 4095);
    heap.collect();
    EDGE_CHECK(heap.objects() == 2);
    heap.store(*static_cast<void**>(box), nullptr);
    heap.collect();
    EDGE_CHECK(heap.objects() == 1);
    heap.store(box, nullptr);
    heap.collect();
    EDGE_CHECK(heap.objects() == 0);
}

inline void edgeGcMarkStore() {
    runtime::Heap heap;
    void* box = nullptr;
    runtime::Heap::Root root(heap, box);
    auto scan = [](void* payload, const std::function<void(void*)>& visit) {
        visit(*static_cast<void**>(payload));
    };
    heap.allocateInto(box, sizeof(void*), scan);
    void* child = heap.allocate(16);
    heap.begin();
    heap.store(*static_cast<void**>(box), child);
    heap.collect();
    EDGE_CHECK(heap.objects() == 2);
    heap.store(*static_cast<void**>(box), box);
    heap.collect();
    EDGE_CHECK(heap.objects() == 1);
    heap.store(box, nullptr);
    heap.collect();
    EDGE_CHECK(heap.objects() == 0);

    void* head = nullptr;
    runtime::Heap::Root chain(heap, head);
    heap.allocateInto(head, sizeof(void*), scan);
    void* latest = nullptr;
    runtime::Heap::Root published(heap, latest);
    void* prev = head;
    for (int i = 0; i < 512; ++i) {
        heap.allocateInto(latest, sizeof(void*), scan);
        heap.store(*static_cast<void**>(prev), latest);
        prev = latest;
    }
    heap.store(latest, nullptr);
    heap.collect();
    EDGE_CHECK(heap.objects() == 513);
    heap.store(*static_cast<void**>(head), nullptr);
    heap.collect();
    EDGE_CHECK(heap.objects() == 1);
}

// 标记期间的存储会记录到绑定的 P 缓冲区中，而不是堆锁。
// 快照时的子对象若被覆盖，仍须在该周期中存活，并且
// 缓冲区达到上限时必须排空，且不能丢失条目。
inline void edgeGcBarrierBuffer() {
    auto scan = [](void* payload, const std::function<void(void*)>& visit) {
        visit(*static_cast<void**>(payload));
    };
    {
        runtime::Heap heap;
        std::vector<void*> buffer;
        std::mutex lock;
        heap.addBarrierBuffer(&buffer, &lock);
        heap.bindBarrier(&buffer, &lock);
        void* box = nullptr;
        runtime::Heap::Root root(heap, box);
        heap.allocateInto(box, sizeof(void*), scan);
        void* child = heap.allocate(16);
        heap.store(*static_cast<void**>(box), child);
        heap.begin();
        heap.store(*static_cast<void**>(box), nullptr);
        heap.flushThreadBarriers(); // 暂存合并进 P 缓冲后再观察
        EDGE_CHECK(buffer.size() == 2);
        EDGE_CHECK(buffer[0] == child);
        heap.collect();
        EDGE_CHECK(buffer.empty());
        EDGE_CHECK(heap.objects() == 2);
        EDGE_CHECK(heap.stats().barrierWrites >= 2);
        heap.unbindBarrier();
        heap.removeBarrierBuffer(&buffer);
    }
    {
        runtime::Heap heap;
        std::vector<void*> buffer;
        std::mutex lock;
        heap.addBarrierBuffer(&buffer, &lock);
        heap.bindBarrier(&buffer, &lock);
        void* box = nullptr;
        runtime::Heap::Root root(heap, box);
        heap.allocateInto(box, sizeof(void*), scan);
        // 在标记之前分配：标记期间的分配可能协助并结束标记。
        std::vector<void*> children;
        for (int i = 0; i < 201; ++i) children.push_back(heap.allocate(16));
        heap.store(*static_cast<void**>(box), children[0]);
        heap.begin();
        for (int i = 1; i < 201; ++i) heap.store(*static_cast<void**>(box), children[i]);
        heap.flushThreadBarriers();
        // 记录了 400 个条目；达到 256 时排空一批（暂存满 512 前也可能先合并）。
        EDGE_CHECK(heap.stats().barrierWrites >= 256);
        EDGE_CHECK(buffer.size() < 256);
        heap.collect();
        EDGE_CHECK(buffer.empty());
        EDGE_CHECK(heap.objects() == 202);
        heap.unbindBarrier();
        heap.removeBarrierBuffer(&buffer);
    }
    {
        // 绑定到其他堆的线程不得在此记录：存储会退回
        // 堆锁路径，并仍会对被覆盖的子对象着色。
        runtime::Heap owner, other;
        std::vector<void*> buffer;
        std::mutex lock;
        owner.addBarrierBuffer(&buffer, &lock);
        owner.bindBarrier(&buffer, &lock);
        void* box = nullptr;
        runtime::Heap::Root root(other, box);
        other.allocateInto(box, sizeof(void*), scan);
        void* child = other.allocate(16);
        other.store(*static_cast<void**>(box), child);
        other.begin();
        other.store(*static_cast<void**>(box), nullptr);
        EDGE_CHECK(buffer.empty());
        other.collect();
        EDGE_CHECK(other.objects() == 2);
        owner.unbindBarrier();
        owner.removeBarrierBuffer(&buffer);
    }
}

// 全局停顿只等待正在运行语言代码的 G。被阻塞的 G
// （在原生调用中，租约已由 blockingCall 释放）或在调度器中挂起，
// 不得拖延回收，直到其返回为止。
inline void edgeGcPerGParking() {
    runtime::Heap heap;
    runtime::Scheduler scheduler(2);
    scheduler.attach(heap);
    std::atomic<int> blockedEntered{0};
    std::atomic<int> parkedReady{0};
    auto blocked = scheduler.submit([&] {
        runtime::Scheduler::callOnLanguage(8 * 1024, {}, [&] {
            void* keep = heap.allocate(16);
            EDGE_CHECK(keep != nullptr);
            scheduler.blockingCall([&] {
                blockedEntered.store(1);
                std::this_thread::sleep_for(std::chrono::milliseconds(400));
            });
        });
        return edgeDone();
    });
    auto parked = scheduler.submit([&] {
        if (!runtime::Scheduler::languageReturned()) return runtime::Scheduler::callGeneratedOnce([&] {
            void* keep = heap.allocate(16);
            EDGE_CHECK(keep != nullptr);
            parkedReady.store(1);
            runtime::Scheduler::sleep(std::chrono::hours(1));
        });
        return edgeDone();
    });
    while (blockedEntered.load() == 0 || parkedReady.load() == 0) std::this_thread::yield();
    auto start = std::chrono::steady_clock::now();
    // 按帧协作：阻塞在原生调用里的 G 不拖住回收；睡觉的帧可代读。
    scheduler.collect();
    auto elapsed = std::chrono::steady_clock::now() - start;
    EDGE_CHECK(elapsed < std::chrono::milliseconds(200));
    scheduler.cancel(parked);
    scheduler.join(parked);
    scheduler.join(blocked);

    // 到达安全点的运行中 G 必须为回收而挂起，并在之后恢复。
    std::atomic<bool> stop{false};
    std::atomic<int> spinning{0};
    auto spinner = scheduler.submit([&] {
        if (!runtime::Scheduler::languageReturned()) return runtime::Scheduler::callGeneratedOnce([&] {
            spinning.store(1);
            while (!stop.load()) runtime::Scheduler::safepoint();
        });
        return edgeDone();
    });
    while (spinning.load() == 0) std::this_thread::yield();
    start = std::chrono::steady_clock::now();
    scheduler.collect();
    elapsed = std::chrono::steady_clock::now() - start;
    EDGE_CHECK(elapsed < std::chrono::milliseconds(200));
    stop.store(true);
    scheduler.join(spinner);
}

// 已开始的语言任务挂起后可能在另一个 OS 线程上恢复。其
// 任务身份、语言栈、堆分配、嵌套的语言调用与
// 异常处理必须在每次恢复后保持正确。
// 是否真的发生跨线程迁移取决于调度时序（定时唤醒通常由同一个
// 工作线程接回），因此不作为失败条件。
inline void edgeMigration() {
    runtime::Heap heap;
    runtime::Scheduler scheduler(4);
    scheduler.attach(heap);
    std::vector<runtime::Scheduler::Handle> tasks;
    for (int t = 0; t < 8; ++t) {
        tasks.push_back(scheduler.submit([&] {
            if (!runtime::Scheduler::languageReturned()) return runtime::Scheduler::callGeneratedOnce([&] {
                uint64_t key = runtime::Scheduler::currentTaskKey();
                auto stack = runtime::Scheduler::currentStack();
                size_t bytes = stack.bytes();
                for (int round = 0; round < 30; ++round) {
                    runtime::Scheduler::sleep(std::chrono::milliseconds(1));
                    const uint64_t currentKey = runtime::Scheduler::currentTaskKey();
                    if (currentKey != key)
                        std::fprintf(stderr, "edgeMigration task key mismatch round=%d key=%llx current=%llx\n",
                                     round, static_cast<unsigned long long>(key),
                                     static_cast<unsigned long long>(currentKey));
                    EDGE_CHECK(currentKey == key);
                    // 异常展开会把语言栈撑到能放下 libunwind，之后不会缩回。
                    auto nowBytes = runtime::Scheduler::currentStack().bytes();
                    EDGE_CHECK(nowBytes >= bytes);
                    bytes = nowBytes;
                    EDGE_CHECK(heap.allocate(32) != nullptr);
                    bool caught = false;
                    caught = bool(runtime::Scheduler::callOnLanguage(8 * 1024, {}, [&] {
                            runtime::Scheduler::sleep(std::chrono::milliseconds(0));
                            throw std::runtime_error("edge");
                        }));
                    EDGE_CHECK(caught);
                }
            });
            return edgeDone();
        }));
    }
    for (auto& task : tasks) scheduler.join(task);
}

// 标记期间，绑定到调度器的存储写入工作线程的 P 缓冲区。
// 同样的存储若来自未绑定的线程，则走堆锁路径。
inline void edgeGcPBuffer() {
    runtime::Heap heap;
    auto scan = [](void* payload, const std::function<void(void*)>& visit) {
        // GC 线程扫描时 mutator 可以通过 Heap::store 原子替换这个槽。
        if (void* child = __atomic_load_n(static_cast<void**>(payload), __ATOMIC_ACQUIRE))
            visit(child);
    };
    void* box = nullptr;
    runtime::Heap::Root root(heap, box);
    heap.allocateInto(box, sizeof(void*), scan);
    void* child = heap.allocate(16);
    heap.store(*static_cast<void**>(box), child);
    runtime::Scheduler scheduler(1);
    scheduler.attach(heap);
    heap.setManualMarkHold(true);
    heap.begin();
    auto task = scheduler.submit([&] {
        runtime::Scheduler::callOnLanguage(8 * 1024, {}, [&] {
            heap.store(*static_cast<void**>(box), nullptr);
        });
        return edgeDone();
    });
    scheduler.join(task);
    heap.flushThreadBarriers();
    const auto afterFirst = heap.stats();
    if (afterFirst.bufferedBarriers != 2) {
        std::fprintf(stderr,
                     "[edge] edgeGcPBuffer: bufferedBarriers=%zu phase=%u\n",
                     afterFirst.bufferedBarriers, static_cast<unsigned>(afterFirst.phase));
        std::fflush(stderr);
    }
    EDGE_CHECK(afterFirst.bufferedBarriers == 2);
    heap.store(*static_cast<void**>(box), child);
    heap.flushThreadBarriers();
    EDGE_CHECK(heap.stats().bufferedBarriers == 2);
    heap.setManualMarkHold(false);
    heap.collect();
    EDGE_CHECK(heap.objects() == 2);
}

inline void edgeGcWideChain() {
    runtime::Heap heap;
    constexpr int width = 400;
    void* root = nullptr;
    runtime::Heap::Root guard(heap, root);
    heap.allocateInto(root, width * sizeof(void*), [](void* payload, const std::function<void(void*)>& visit) {
        auto* slots = static_cast<void**>(payload);
        for (int i = 0; i < width; ++i) visit(slots[i]);
    });
    auto* slots = static_cast<void**>(root);
    for (int i = 0; i < width; ++i) heap.store(slots[i], heap.allocate(8));
    heap.collect();
    EDGE_CHECK(heap.objects() == static_cast<size_t>(width) + 1);
    for (int i = 0; i < width; ++i) heap.store(slots[i], nullptr);
    heap.collect();
    EDGE_CHECK(heap.objects() == 1);
    heap.store(root, nullptr);
    heap.collect();
    EDGE_CHECK(heap.objects() == 0);
}

inline void edgeGcMutators() {
    runtime::Heap heap;
    constexpr int threads = 160;
    std::vector<std::thread> workers;
    workers.reserve(threads);
    for (int i = 0; i < threads; ++i) {
        workers.emplace_back([&heap] {
            void* slot = nullptr;
            heap.store(slot, heap.allocate(8));
            heap.store(slot, nullptr);
        });
    }
    void* shared = nullptr;
    runtime::Heap::Root root(heap, shared);
    heap.allocateInto(shared, 8);
    void* slot = nullptr;
    std::vector<std::thread> hammers;
    for (int i = 0; i < 32; ++i) {
        hammers.emplace_back([&] {
            for (int n = 0; n < 100; ++n) {
                heap.store(slot, shared);
                heap.store(slot, nullptr);
            }
        });
    }
    for (auto& worker : workers) worker.join();
    for (auto& hammer : hammers) hammer.join();
    heap.store(slot, nullptr);
    heap.store(shared, nullptr);
    heap.collect();
    EDGE_CHECK(heap.objects() == 0);

    std::atomic<bool> run{true};
    void* head = nullptr;
    runtime::Heap::Root chain(heap, head);
    auto scan = [](void* payload, const std::function<void(void*)>& visit) {
        visit(*static_cast<void**>(payload));
    };
    heap.allocateInto(head, sizeof(void*), scan);
    void* next = nullptr;
    runtime::Heap::Root published(heap, next);
    std::thread collector([&] {
        while (run.load()) heap.collect();
    });
    for (int i = 0; i < 200; ++i) {
        heap.allocateInto(next, sizeof(void*), scan);
        heap.store(*static_cast<void**>(head), next);
        heap.store(*static_cast<void**>(head), nullptr);
    }
    heap.store(next, nullptr);
    run.store(false);
    collector.join();
    heap.store(head, nullptr);
    heap.collect();
    EDGE_CHECK(heap.objects() == 0);
}

inline void edgeGcOversize() {
    runtime::Heap heap;
    bool rejected = false;
    try {
        heap.allocate(static_cast<size_t>(UINT32_MAX) + 1);
    } catch (const std::bad_alloc&) {
        rejected = true;
    }
    EDGE_CHECK(rejected);
    void* live = nullptr;
    runtime::Heap::Root root(heap, live);
    heap.allocateInto(live, 8);
    heap.collect();
    EDGE_CHECK(heap.objects() == 1);
    heap.store(live, nullptr);
    heap.collect();
    EDGE_CHECK(heap.objects() == 0);
}

// 单独调用，使下一次迭代重新加载栈块。局部副本
// 中的块指针仍会指向迁移前的块。
#if defined(_WIN32)
// Windows 上 noinline + 栈搬迁后的 C++ 展开仍不稳；与成功的探测程序一样保持内联。
inline size_t edgeGrowOnce() {
#else
__attribute__((noinline)) inline size_t edgeGrowOnce() {
#endif
    auto span = runtime::Scheduler::currentStack();
    runtime::Scheduler::growStack(span.bytes());
    return runtime::Scheduler::currentStack().bytes();
}

inline void edgeStackOverflow() {
    runtime::Scheduler scheduler(1);
    // 计数器位于宿主栈上。语言层的局部变量会保留其旧
    // 地址（跨 growStack），因为此循环不发布栈映射。
    std::atomic<int> steps{0};
    std::atomic<int> overflowed{0};
    std::atomic<size_t> last{0};
    auto task = scheduler.submit([&] {
        if (!runtime::Scheduler::languageReturned()) return runtime::Scheduler::callGeneratedOnce([&] {
            while (steps.load() < 12) {
                steps.fetch_add(1);
                auto before = runtime::Scheduler::currentStack().bytes();
                auto after = edgeGrowOnce();
                last.store(after);
                if (after == before) { overflowed.store(1); break; }
            }
            auto mid = runtime::Scheduler::currentStack();
            EDGE_CHECK(mid.bytes() >= runtime::Scheduler::stackMin);
            EDGE_CHECK(mid.bytes() <= runtime::Scheduler::stackMax);
        });
        bool released = false;
        released = runtime::Scheduler::currentStack().bytes() == 0;
        EDGE_CHECK(released);
        return edgeDone();
    });
    scheduler.join(task);
    EDGE_CHECK(overflowed.load() == 1);
    EDGE_CHECK(steps.load() > 1 && steps.load() <= 12);
    EDGE_CHECK(last.load() > runtime::Scheduler::stackMin);
    EDGE_CHECK(last.load() <= runtime::Scheduler::stackMax);
    int ran = 0;
    auto follow = scheduler.submit([&] {
        ran = 1;
        return edgeDone();
    });
    scheduler.join(follow);
    EDGE_CHECK(ran == 1);
}

inline void edgeStackMap() {
    struct Words {
        void* outside;
        void* inside;
        uintptr_t hiWord;
        uintptr_t loWord;
        uintptr_t raw;
    };
    // 扩容后核对：地址、帧里的指针字都必须原封不动。
    using GrowVerifyFn = void (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
    GrowVerifyFn growVerify = +[](uintptr_t base, uintptr_t oldInside, uintptr_t oldRaw,
                                  uintptr_t oldHi, uintptr_t oldLo, uintptr_t oldOutside) {
        for (int i = 0; i < 2; ++i) {
            auto before = runtime::Scheduler::currentStack();
            size_t beforeBytes = before.bytes();
            uintptr_t beforeHi = before.hi;
            uintptr_t beforeLo = before.lo;
            asm volatile("" : "+r"(beforeBytes), "+r"(beforeHi), "+r"(beforeLo) :: "memory");
            EDGE_CHECK(runtime::Scheduler::growStack(beforeBytes));
            asm volatile("" ::: "memory");
            auto after = runtime::Scheduler::currentStack();
            // 无锚点（不是生成代码入口）的扩容只原地扩窗：窗口向下变大、到块容量
            // 为止，地址不变。超过容量就要搬迁，那是生成代码入口才做的事。
            EDGE_CHECK(after.bytes() > beforeBytes);
            EDGE_CHECK(after.bytes() <= runtime::kStackWindow);
            EDGE_CHECK(after.hi == beforeHi);
            EDGE_CHECK(after.lo == beforeHi - after.bytes());
            EDGE_CHECK(after.lo < beforeLo);
        }
        // 原地扩窗：所有地址都不变。
        auto* words = reinterpret_cast<Words volatile*>(base);
        EDGE_CHECK(reinterpret_cast<uintptr_t>(words->outside) == oldOutside);
        EDGE_CHECK(reinterpret_cast<uintptr_t>(words->inside) == oldInside);
        EDGE_CHECK(words->hiWord == oldHi);
        EDGE_CHECK(words->loWord == oldLo);
        EDGE_CHECK(words->raw == oldRaw);
        EDGE_CHECK(*reinterpret_cast<int volatile*>(oldInside) == 0x11);
    };
    runtime::Heap heap;
    void* outsideObj = nullptr;
    runtime::Heap::Root root(heap, outsideObj);
    heap.allocateInto(outsideObj, 16);
    runtime::Scheduler scheduler(1);
    scheduler.attach(heap);
    auto task = scheduler.submit([&] {
        if (!runtime::Scheduler::languageReturned()) return runtime::Scheduler::callGeneratedOnce([&] {
            volatile Words words{};
            volatile int marker = 0x11;
            words.outside = outsideObj;
            words.inside = const_cast<int*>(&marker);
            auto span = runtime::Scheduler::currentStack();
            words.hiWord = span.hi;
            words.loWord = span.lo;
            words.raw = reinterpret_cast<uintptr_t>(const_cast<int*>(&marker));
            uintptr_t base = 0, oldInside = 0, oldRaw = 0, oldHi = 0, oldLo = 0, oldOutside = 0;
            asm volatile("" : "=r"(base) : "0"(reinterpret_cast<uintptr_t>(const_cast<Words*>(&words))) : "memory");
            asm volatile("" : "=r"(oldInside) : "0"(reinterpret_cast<uintptr_t>(const_cast<int*>(&marker))) : "memory");
            asm volatile("" : "=r"(oldRaw) : "0"(reinterpret_cast<uintptr_t>(const_cast<int*>(&marker))) : "memory");
            asm volatile("" : "=r"(oldHi) : "0"(span.hi) : "memory");
            asm volatile("" : "=r"(oldLo) : "0"(span.lo) : "memory");
            asm volatile("" : "=r"(oldOutside) : "0"(reinterpret_cast<uintptr_t>(outsideObj)) : "memory");
            words.inside = reinterpret_cast<void*>(oldInside);
            words.raw = oldRaw;
            asm volatile("" :: "m"(words), "m"(marker) : "memory");
            growVerify(base, oldInside, oldRaw, oldHi, oldLo, oldOutside);
        });
        bool released = false;
        released = runtime::Scheduler::currentStack().bytes() == 0;
        EDGE_CHECK(released);
        return edgeDone();
    });
    scheduler.join(task);
    heap.collect();
    const size_t remaining = heap.objects();
    if (remaining != 1) {
        const auto stats = heap.memStats();
        std::fprintf(stderr,
                     "[edge] edgeStackMap: %zu objects remain after join collect; root=%p roots=%zu phase=%u epoch=%llu\n",
                     remaining, outsideObj, stats.roots, static_cast<unsigned>(stats.phase),
                     static_cast<unsigned long long>(stats.epoch));
        std::fflush(stderr);
    }
    EDGE_CHECK(remaining == 1);
}

inline void edgeStackGuardSyscall() {
    runtime::Scheduler scheduler(1);
    auto task = scheduler.submit([] {
        if (!runtime::Scheduler::languageReturned()) return runtime::Scheduler::callGeneratedOnce([] {
            auto span = runtime::Scheduler::currentStack();
            EDGE_CHECK(span.guard == span.lo + runtime::Scheduler::stackGuard);
            runtime::Scheduler::systemCall([&] {
                volatile char* bottom = reinterpret_cast<char*>(span.lo);
                *bottom = 0;
            });
            volatile char* writable = reinterpret_cast<char*>(span.lo);
            *writable = 0;
        });
        return edgeDone();
    });
    scheduler.join(task);
}

inline void edgeStackOffLanguage() {
    EDGE_CHECK(runtime::Scheduler::callGenerated([] {}).kind == runtime::Scheduler::Action::Failed);
    EDGE_CHECK(runtime::Scheduler::sleep(std::chrono::milliseconds(-1)) == runtime::Scheduler::ResumeStatus::InvalidContext);
    EDGE_CHECK(runtime::Scheduler::waitFd(-1, POLLIN) == runtime::Scheduler::ResumeStatus::InvalidContext);
    runtime::Scheduler scheduler(1);
    auto task = scheduler.submit([] {
        bool grew = false, checked = false;
        grew = !runtime::Scheduler::growStack(16);
        checked = !runtime::Scheduler::stackCheck(16);
        EDGE_CHECK(grew && checked);
        if (!runtime::Scheduler::languageReturned()) return runtime::Scheduler::callGeneratedOnce([] {
            runtime::Scheduler::stackCheck(32);
            auto span = runtime::Scheduler::currentStack();
            EDGE_CHECK(span.bytes() >= runtime::Scheduler::stackMin);
            EDGE_CHECK(span.bytes() <= runtime::Scheduler::stackMax);
        });
        return edgeDone();
    });
    scheduler.join(task);
}

inline void edgeStackParkedRoot() {
    runtime::Heap heap;
    runtime::Scheduler scheduler(1);
    scheduler.attach(heap);
    std::atomic<int> phase{0};
    auto task = scheduler.submit([&] {
        if (!runtime::Scheduler::languageReturned()) return runtime::Scheduler::callGeneratedOnce([&] {
            void* local = nullptr;
            uint8_t bits = 0x1;
            runtime::StackMap map{reinterpret_cast<uintptr_t>(&local), 1, &bits};
            struct Frame {
                runtime::StackFrame* frame;
                ~Frame() { runtime::Scheduler::unpublishFrame(frame); }
            } frame{runtime::Scheduler::publishFrame(map)};
            local = heap.allocate(32);
            phase.store(1);
            runtime::Scheduler::sleep(std::chrono::hours(1));
        });
        return edgeDone();
    });
    while (phase.load() != 1) std::this_thread::yield();
    heap.collect();
    EDGE_CHECK(heap.objects() == 1);
    scheduler.cancel(task);
    scheduler.join(task);
    heap.collect();
    EDGE_CHECK(heap.objects() == 0);
}

inline void edgeStackSafepointCollect() {
    runtime::Heap heap;
    runtime::Scheduler scheduler(1);
    scheduler.attach(heap);
    std::atomic<int> phase{0};
    auto hog = scheduler.submit([&] {
        if (!runtime::Scheduler::languageReturned()) return runtime::Scheduler::callGeneratedOnce([&] {
            phase.store(1);
            while (phase.load() == 1) {
                heap.allocate(32);
                runtime::Scheduler::safepoint();
            }
            void* keep = nullptr;
            uint8_t bits = 0x1;
            runtime::StackMap map{reinterpret_cast<uintptr_t>(&keep), 1, &bits};
            struct Frame {
                runtime::StackFrame* frame;
                ~Frame() { runtime::Scheduler::unpublishFrame(frame); }
            } frame{runtime::Scheduler::publishFrame(map)};
            keep = heap.allocate(16);
            phase.store(3);
            while (phase.load() == 3) runtime::Scheduler::safepoint();
        });
        return edgeDone();
    });
    while (phase.load() != 1) std::this_thread::yield();
    heap.collect();
    phase.store(2);
    while (phase.load() != 3) std::this_thread::yield();
    heap.collect();
    EDGE_CHECK(heap.objects() >= 1);
    phase.store(4);
    auto joined = scheduler.join(hog);
    EDGE_CHECK(joined.status == runtime::Scheduler::ResumeStatus::Completed);
    heap.collect();
    size_t remaining = heap.objects();
    // 协作式显式回收在帧尚未交齐时只推进到时间片上限；join 刚返回时可能
    // 还有收尾工作。这里继续推进，但仍用有界次数防止真正的根泄漏被掩盖。
    int extraCollects = 0;
    std::string extraHistory;
    extraHistory += "  join_status=";
    extraHistory += std::to_string(static_cast<int>(joined.status));
    extraHistory += " task_state=";
    extraHistory += std::to_string(
        hog->state.load(std::memory_order_acquire));
    extraHistory += " frame_scan=";
    extraHistory += std::to_string(
        hog->frameScanState.load(std::memory_order_acquire));
    extraHistory += " roots_dirty=";
    extraHistory += hog->rootsDirty.load(std::memory_order_acquire) ? '1' : '0';
    extraHistory += " frame_epoch=";
    extraHistory += std::to_string(
        hog->frameScanEpoch.load(std::memory_order_acquire));
    extraHistory += " published_epoch=";
    extraHistory += std::to_string(heap.publishedEpoch());
    extraHistory += '\n';
    while (remaining != 0 && extraCollects < 16) {
        heap.collect();
        remaining = heap.objects();
        ++extraCollects;
        extraHistory += "  extra=";
        extraHistory += std::to_string(extraCollects);
        extraHistory += " remaining=";
        extraHistory += std::to_string(remaining);
        extraHistory += ' ';
        extraHistory += heap.diagnosticLine();
        extraHistory += " task_state=";
        extraHistory += std::to_string(
            hog->state.load(std::memory_order_acquire));
        extraHistory += " frame_scan=";
        extraHistory += std::to_string(
            hog->frameScanState.load(std::memory_order_acquire));
        extraHistory += " roots_dirty=";
        extraHistory += hog->rootsDirty.load(std::memory_order_acquire) ? '1' : '0';
        extraHistory += '\n';
    }
    if (extraCollects != 0) {
        std::fprintf(stderr,
                     "[edge] edgeStackSafepointCollect: needed %d extra collect(s), remaining=%zu\n",
                     extraCollects, remaining);
        if (remaining != 0) {
            std::fputs(extraHistory.c_str(), stderr);
            const std::string diag = scheduler.diagnosticSnapshot();
            std::fprintf(stderr, "[edge] scheduler diagnostic:\n%s", diag.c_str());
        }
        std::fflush(stderr);
    }
    EDGE_CHECK(remaining == 0);
}

inline void edgeCompletedFrameScan() {
    runtime::Heap heap;
    runtime::Scheduler scheduler(1);
    scheduler.attach(heap);
    for (int i = 0; i < 1024; ++i) (void)heap.allocate(32);
    auto task = scheduler.submit([] { return edgeDone(); });
    auto joined = scheduler.join(task);
    EDGE_CHECK(joined.status == runtime::Scheduler::ResumeStatus::Completed);
    // join() 只等 done；任务可能已经处于 Completed，但执行线程尚未从
    // execute 的 frame-scan 守护中返回。等它真正释放后再模拟这个窗口。
    for (int i = 0; i < 1000000 && task->frameScanState.load(std::memory_order_acquire) != 0; ++i)
        std::this_thread::yield();
    EDGE_CHECK(task->state.load(std::memory_order_acquire) == runtime::Scheduler::Task::Completed);
    EDGE_CHECK(task->frameScanState.load(std::memory_order_acquire) == 0);
    task->frameScanState.store(1, std::memory_order_release);
    struct Restore {
        std::atomic<int>& state;
        ~Restore() { state.store(0, std::memory_order_release); }
    } restore{task->frameScanState};
    heap.collect();
    size_t remaining = heap.objects();
    int extra = 0;
    while (remaining != 0 && extra < 16) {
        heap.collect();
        remaining = heap.objects();
        ++extra;
    }
    if (remaining != 0) {
        std::fprintf(stderr,
                     "[edge] edgeCompletedFrameScan: remaining=%zu after %d extra collect(s)\n",
                     remaining, extra);
        const std::string diag = scheduler.diagnosticSnapshot();
        std::fprintf(stderr, "[edge] scheduler diagnostic:\n%s", diag.c_str());
        std::fflush(stderr);
    }
    EDGE_CHECK(remaining == 0);
}

inline void edgeCompletedFrameScanLifetime() {
    runtime::Heap heap;
    runtime::Scheduler scheduler(1);
    scheduler.attach(heap);
    std::atomic<bool> entered{false};
    std::atomic<bool> release{false};
    auto task = scheduler.submit([&] {
        entered.store(true, std::memory_order_release);
        while (!release.load(std::memory_order_acquire)) std::this_thread::yield();
        return edgeDone();
    });
    EDGE_CHECK(task);
    while (!entered.load(std::memory_order_acquire)) std::this_thread::yield();
    // 模拟任务完成后仍有一层 execute 尚未退出：真实的并发执行会把
    // frameScanState 留在正数，而任务已经完成并发布 retired。
    task->frameScanState.fetch_add(1, std::memory_order_acq_rel);
    auto* raw = task.get();
    std::weak_ptr<runtime::Scheduler::Task> weak = task;
    release.store(true, std::memory_order_release);
    for (int i = 0; i < 1000000; ++i) {
        if (raw->done.load(std::memory_order_acquire) &&
            raw->frameScanState.load(std::memory_order_acquire) == 1)
            break;
        std::this_thread::yield();
    }
    EDGE_CHECK(raw->state.load(std::memory_order_acquire) ==
               runtime::Scheduler::Task::Completed);
    EDGE_CHECK(raw->frameScanState.load(std::memory_order_acquire) == 1);
    // 单 worker 上，一个后续任务能完成就说明目标任务已经退出 execute
    // 并发布 retired。再提交一次触发 drain，确保 retired 已可见。
    auto witness = scheduler.submit([] { return edgeDone(); });
    EDGE_CHECK(scheduler.join(witness).status ==
               runtime::Scheduler::ResumeStatus::Completed);
    auto drain = scheduler.submit([] { return edgeDone(); });
    EDGE_CHECK(scheduler.join(drain).status ==
               runtime::Scheduler::ResumeStatus::Completed);
    task.reset();
    // 旧守护还在时，live_ 的强引用不能被 retired drain 移除。
    EDGE_CHECK(!weak.expired());
    raw->frameScanState.store(0, std::memory_order_release);
    auto drainAfter = scheduler.submit([] { return edgeDone(); });
    EDGE_CHECK(scheduler.join(drainAfter).status ==
               runtime::Scheduler::ResumeStatus::Completed);
    EDGE_CHECK(weak.expired());
}

inline void edgeWait() {
    runtime::Scheduler scheduler(1);
    int ready[2];
    EDGE_CHECK(edgeMakePipe(ready) == 0);
    EDGE_CHECK(edgeWrite(ready[1], "z", 1) == 1);
    auto already = scheduler.submit([&] {
        if (!runtime::Scheduler::languageReturned()) return runtime::Scheduler::callGeneratedOnce([&] {
            runtime::Scheduler::waitFd(ready[0], 0, std::chrono::seconds(2));
        });
        char byte = 0;
        EDGE_CHECK(edgeRead(ready[0], &byte, 1) == 1 && byte == 'z');
        return edgeDone();
    });
    scheduler.join(already);
    edgeClose(ready[0]);
    edgeClose(ready[1]);

    int idle[2];
    EDGE_CHECK(edgeMakePipe(idle) == 0);
    auto started = std::chrono::steady_clock::now();
    auto timed = scheduler.submit([&] {
        if (!runtime::Scheduler::languageReturned()) return runtime::Scheduler::callGeneratedOnce([&] {
            runtime::Scheduler::waitFd(idle[0], POLLIN, std::chrono::milliseconds(0));
        });
        return edgeDone();
    });
    scheduler.join(timed);
    EDGE_CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(2));
    edgeClose(idle[0]);
    edgeClose(idle[1]);

    int hung[2];
    EDGE_CHECK(edgeMakePipe(hung) == 0);
    edgeClose(hung[1]);
    auto hup = scheduler.submit([&] {
        if (!runtime::Scheduler::languageReturned()) return runtime::Scheduler::callGeneratedOnce([&] {
            runtime::Scheduler::waitFd(hung[0], POLLIN, std::chrono::seconds(2));
        });
        char byte = 1;
        EDGE_CHECK(edgeRead(hung[0], &byte, 1) == 0);
        return edgeDone();
    });
    scheduler.join(hup);
    edgeClose(hung[0]);

    int dead[2];
    EDGE_CHECK(edgeMakePipe(dead) == 0);
    int closed = dead[0];
    edgeClose(dead[0]);
    edgeClose(dead[1]);
    bool rejected = false;
    auto invalid = scheduler.submit([&] {
        if (!runtime::Scheduler::languageReturned()) return runtime::Scheduler::callGeneratedOnce([&] {
            rejected = runtime::Scheduler::waitFd(closed, POLLIN, std::chrono::seconds(1)) == runtime::Scheduler::ResumeStatus::WaitFailed;
        });
        return edgeDone();
    });
    EDGE_CHECK(bool(scheduler.join(invalid))); // A handled wait error is not a failed task.
    EDGE_CHECK(rejected);

    std::atomic<int> unwound{0};
    std::atomic<int> entered{0};
    int blocking[2];
    EDGE_CHECK(edgeMakePipe(blocking) == 0);
    auto parked = scheduler.submit([&] {
        if (!runtime::Scheduler::languageReturned()) return runtime::Scheduler::callGeneratedOnce([&] {
            struct Guard {
                std::atomic<int>& count;
                ~Guard() { ++count; }
            } guard{unwound};
            entered.store(1);
            runtime::Scheduler::waitFd(blocking[0], POLLIN, std::chrono::milliseconds(-1));
        });
        return edgeDone();
    });
    while (entered.load() != 1) std::this_thread::yield();
    scheduler.cancel(parked);
    scheduler.join(parked);
    EDGE_CHECK(unwound == 1);
    edgeClose(blocking[0]);
    edgeClose(blocking[1]);
}

inline void edgeCancelCrowd() {
    constexpr int count = 16;
    runtime::Scheduler scheduler(2);
    std::atomic<int> entered{0}, unwound{0};
    std::vector<runtime::Scheduler::Handle> tasks;
    tasks.reserve(count);
    for (int i = 0; i < count; ++i) {
        tasks.push_back(scheduler.submit([&] {
            if (!runtime::Scheduler::languageReturned()) return runtime::Scheduler::callGeneratedOnce([&] {
                struct Guard {
                    std::atomic<int>& count;
                    ~Guard() { ++count; }
                } guard{unwound};
                entered.fetch_add(1);
                runtime::Scheduler::sleep(std::chrono::hours(1));
            });
            return edgeDone();
        }));
    }
    while (entered.load() != count) std::this_thread::yield();
    for (auto& task : tasks) scheduler.cancel(task);
    for (auto& task : tasks) scheduler.join(task);
    EDGE_CHECK(unwound == count);
}

inline void edgeLanguageExceptions() {
    runtime::Scheduler scheduler(1);
    bool sawSystem = false, sawBlocking = false;
    auto failing = scheduler.submit([&] {
        auto error = runtime::Scheduler::callOnLanguage(8 * 1024, {}, [&] {
            sawSystem = bool(runtime::Scheduler::systemCall([] { throw std::runtime_error("system"); }));
            sawBlocking = bool(scheduler.blockingCall([] { throw std::runtime_error("blocking"); }));
            throw std::runtime_error("language");
        });
        return error ? runtime::Scheduler::Action{runtime::Scheduler::Action::Failed} : edgeDone();
    });
    bool failed = false;
    failed = scheduler.join(failing).status == runtime::Scheduler::ResumeStatus::Failed;
    EDGE_CHECK(failed && sawSystem && sawBlocking);
    int ran = 0;
    auto follow = scheduler.submit([&] {
        std::atomic<int> progressed{0};
        auto mover = scheduler.submit([&] {
            progressed.store(1);
            return edgeDone();
        });
        scheduler.blockingCall([&] {
            auto start = std::chrono::steady_clock::now();
            while (!progressed.load() &&
                   std::chrono::steady_clock::now() - start < std::chrono::seconds(2))
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        });
        EDGE_CHECK(progressed.load() == 1);
        scheduler.join(mover);
        ran = 1;
        return edgeDone();
    });
    scheduler.join(follow);
    EDGE_CHECK(ran == 1);
}

inline void edgeSchedulerZero() {
    runtime::Scheduler scheduler(0);
    int value = 0;
    auto task = scheduler.submit([&] {
        value = 1;
        runtime::Scheduler::sleep(std::chrono::milliseconds(0));
        value = 2;
        runtime::Scheduler::callOnLanguage(8 * 1024, {}, [&] {
            runtime::Scheduler::sleep(std::chrono::milliseconds(0));
            value = 3;
        });
        return edgeDone();
    });
    scheduler.join(task);
    scheduler.join(task);
    EDGE_CHECK(value == 3);
}

inline void edgeGroup() {
    runtime::Scheduler scheduler(1);
    runtime::TaskGroup group(scheduler);
    group.wait();
    int result = 0;
    group.commit([&] { result = 7; });
    EDGE_CHECK(result == 7);
    bool sealed = false;
    sealed = !group.spawn([] { return edgeDone(); });
    EDGE_CHECK(sealed);
    bool repeated = false;
    repeated = group.commit([] {}).status == runtime::Scheduler::ResumeStatus::InvalidContext;
    EDGE_CHECK(repeated);

    runtime::TaskGroup cancelled(scheduler);
    cancelled.cancel();
    bool rejected = false;
    rejected = !cancelled.spawn([] { return edgeDone(); });
    EDGE_CHECK(rejected);
}

inline void edgeAtomic() {
    runtime::AtomicDomain domain;
    bool zero = false;
    try { domain.acquire(0, {1}); }
    catch (const std::invalid_argument&) { zero = true; }
    EDGE_CHECK(zero);
    EDGE_CHECK(domain.acquire(1, {}));
    domain.release(1);
    EDGE_CHECK(domain.acquire(2, {5, 5, 4}));
    EDGE_CHECK(!domain.acquire(3, {4}));
    bool changed = false;
    try { domain.acquire(3, {9}); }
    catch (const std::logic_error&) { changed = true; }
    EDGE_CHECK(changed);
    domain.cancel(3);
    EDGE_CHECK(domain.acquire(3, {9}));
    domain.release(2);
    domain.release(3);
    // The first request needs both targets. A release on either target
    // must not wake the later conflicting request while it is queued.
    EDGE_CHECK(domain.acquire(10, {4}));
    EDGE_CHECK(domain.acquire(11, {5}));
    EDGE_CHECK(!domain.acquire(12, {4, 5}));
    EDGE_CHECK(!domain.acquire(13, {4}));
    EDGE_CHECK(!domain.acquire(14, {4}));
    int first = 0, second = 0, third = 0;
    domain.watch(12, [&] { ++first; });
    domain.watch(13, [&] { ++second; });
    domain.watch(14, [&] { ++third; });
    domain.release(10);
    EDGE_CHECK(first == 0 && second == 0 && third == 0);
    domain.release(11);
    EDGE_CHECK(first == 1 && second == 0 && third == 0);
    domain.cancel(12);
    EDGE_CHECK(first == 1 && second == 1 && third == 0);
    EDGE_CHECK(domain.acquire(13, {4}));
    domain.release(13);
    EDGE_CHECK(third == 1);
    EDGE_CHECK(domain.acquire(14, {4}));
    domain.release(14);
    EDGE_CHECK(domain.acquire(15, {4}));
    EDGE_CHECK(!domain.acquire(16, {4}));
    int later = 0;
    domain.watch(16, [&] { ++later; });
    domain.release(15, true);
    EDGE_CHECK(!domain.conflictsWithHeld(16, 4));
    EDGE_CHECK(later == 0 && !domain.acquire(16, {4}));
    EDGE_CHECK(domain.acquire(15, {4}));
    domain.release(15);
    EDGE_CHECK(later == 1 && domain.acquire(16, {4}));
    domain.release(16);
    domain.release(99);
    int woke = 0;
    domain.watch(7, [&] { ++woke; });
    EDGE_CHECK(woke == 1);
    try { domain.watch(0, [] {}); }
    catch (const std::invalid_argument&) { zero = true; }
    EDGE_CHECK(zero);
}

inline void edgeCleanup() {
    runtime::CleanupStack stack;
    stack.push([] {});
    stack.push([] {});
    stack.push([] {});
    bool rejected = false;
    rejected = bool(stack.unwind(4));
    EDGE_CHECK(rejected && stack.depth() == 3);
    EDGE_CHECK(!stack.unwind(1) && stack.depth() == 1);
    stack.unwind(0);
    EDGE_CHECK(stack.depth() == 0);
}

// 事件驱动 I/O：大量等待者各自等待一个管道。空闲期间不应消耗 CPU（轮询实现会周期性醒来），
// 随后逐个写入，每个等待者都必须被唤醒并读到数据。
inline double processCpuSeconds() {
#if defined(_WIN32)
    FILETIME create{}, exit{}, kernel{}, user{};
    EDGE_CHECK(::GetProcessTimes(::GetCurrentProcess(), &create, &exit, &kernel, &user));
    ULARGE_INTEGER u{}, k{};
    u.LowPart = user.dwLowDateTime;
    u.HighPart = user.dwHighDateTime;
    k.LowPart = kernel.dwLowDateTime;
    k.HighPart = kernel.dwHighDateTime;
    return static_cast<double>(u.QuadPart + k.QuadPart) * 1e-7;
#else
    struct rusage usage;
    getrusage(RUSAGE_SELF, &usage);
    return static_cast<double>(usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) +
           static_cast<double>(usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1e6;
#endif
}

inline void edgeEventWaiters() {
    constexpr int count = 256;
    runtime::Scheduler scheduler(2);
    std::array<std::array<int, 2>, count> fds;
    for (auto& pair : fds) EDGE_CHECK(edgeMakePipe(pair.data()) == 0);
    std::atomic<int> woke{0};
    std::vector<runtime::Scheduler::Handle> tasks;
    tasks.reserve(count);
    for (int i = 0; i < count; ++i) {
        tasks.push_back(scheduler.submit([&, i] {
            if (!runtime::Scheduler::languageReturned()) return runtime::Scheduler::callGeneratedOnce([&, i] {
                runtime::Scheduler::waitFd(fds[i][0], POLLIN, std::chrono::seconds(10));
            });
            char byte = 0;
            EDGE_CHECK(edgeRead(fds[i][0], &byte, 1) == 1 && byte == 'e');
            ++woke;
            return edgeDone();
        }));
    }
    // 等所有任务进入等待，然后测量空闲期的 CPU 占用。
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    double before = processCpuSeconds();
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    double idle = processCpuSeconds() - before;
    // Shared CI runners occasionally show a short sysmon wake burst; the
    // precise idle baseline lives in test/bench/run_production_bench.py.
    // Keep this as a coarse busy-spin guard (one full core would consume ~0.4
    // CPU seconds over this 400 ms window).
    EDGE_CHECK(idle < 0.35);
    EDGE_CHECK(woke == 0);
    for (int i = 0; i < count; ++i) EDGE_CHECK(edgeWrite(fds[i][1], "e", 1) == 1);
    for (auto& task : tasks) scheduler.join(task);
    EDGE_CHECK(woke == count);
    for (auto& pair : fds) {
#if defined(_WIN32)
        // All bytes have been consumed and tasks joined. Avoid accumulating
        // 256 TIME_WAIT connections per sample in the 100-process stress run.
        runtime::platform::closeSocketAbortively(static_cast<SOCKET>(pair[0]));
        runtime::platform::closeSocketAbortively(static_cast<SOCKET>(pair[1]));
#else
        edgeClose(pair[0]);
        edgeClose(pair[1]);
#endif
    }
}

inline void edgeEntryRelocation() {
    {
        runtime::StackPool pool;
        runtime::StackBlock* blocks[8];
        for (int i = 0; i < 8; ++i) {
            blocks[i] = pool.alloc(16 * 1024);
            *reinterpret_cast<unsigned char*>(blocks[i]->lo) = static_cast<unsigned char>(i + 1);
        }
        for (int i = 0; i < 4; ++i) pool.release(blocks[i]);
        pool.release(blocks[4]);
        for (int i = 5; i < 8; ++i)
            EDGE_CHECK(*reinterpret_cast<unsigned char*>(blocks[i]->lo) == i + 1);
        auto* reused = pool.alloc(16 * 1024);
        // 断言「复用了刚释放的块之一」，而不是「恰好是最后释放的那块」。
        bool fromReleased = false;
        for (int i = 0; i <= 4; ++i)
            if (reused == blocks[i]) fromReleased = true;
        EDGE_CHECK(fromReleased);
        pool.release(reused);
        for (int i = 5; i < 8; ++i) pool.release(blocks[i]);
        EDGE_CHECK(pool.stats().liveBytes == 0);
    }
    using S = runtime::Scheduler;
    for (int workers : {1, 4}) {
        S scheduler(workers);
        std::atomic<int> calls{0}, returned{0};
        std::vector<S::Handle> tasks;
        const size_t budgets[] = {0, 2048, 8192, 960 * 1024};
        for (int i = 0; i < 128; ++i) {
            size_t budget = budgets[i % 4];
            tasks.push_back(scheduler.submit([&, budget] {
                if (!S::languageReturned()) return S::callGeneratedOnce([&] { ++calls; }, budget);
                ++returned;
                return edgeDone();
            }));
        }
        for (auto& task : tasks) EDGE_CHECK(bool(scheduler.join(task)));
        EDGE_CHECK(calls == 128 && returned == 128);
    }
}

inline void edgeStatusFlow() {
    using S = runtime::Scheduler;
    S scheduler(1);
    std::atomic<int> entered{0}, cleaned{0}, after{0};
    auto task = scheduler.submit([&] {
        if (!S::languageReturned()) return S::callGeneratedOnce([&] {
            struct Guard { std::atomic<int>& n; ~Guard() { ++n; } } guard{cleaned};
            EDGE_CHECK(S::suspend(S::Action{S::Action::Await}) == S::ResumeStatus::InvalidContext);
            EDGE_CHECK(S::currentStack().bytes() >= S::stackMin);
            entered.store(1);
            if (S::sleep(std::chrono::hours(1)) != S::ResumeStatus::Completed) return;
            ++after;
        });
        return edgeDone();
    });
    while (!entered.load()) std::this_thread::yield();
    EDGE_CHECK(scheduler.cancel(task) == S::ResumeStatus::Completed);
    EDGE_CHECK(scheduler.join(task).status == S::ResumeStatus::Cancelled);
    EDGE_CHECK(cleaned == 1 && after == 0);
    EDGE_CHECK(scheduler.join({}).status == S::ResumeStatus::InvalidContext);
    auto completed = scheduler.submit([] { return edgeDone(); });
    EDGE_CHECK(bool(scheduler.join(completed)));
    scheduler.cancel(completed);
    EDGE_CHECK(bool(scheduler.join(completed)));
    entered = 0; cleaned = 0;
    auto native = scheduler.submitStackful([&] {
        struct Guard { std::atomic<int>& n; ~Guard() { ++n; } } guard{cleaned};
        entered = 1;
        while (S::checkpoint()) std::this_thread::yield();
    });
    while (!entered.load()) std::this_thread::yield();
    scheduler.cancel(native);
    EDGE_CHECK(scheduler.join(native).status == S::ResumeStatus::Cancelled);
    EDGE_CHECK(cleaned == 1);
    auto original = std::make_exception_ptr(std::runtime_error("status payload"));
    auto failedBody = [original] {
        S::Action action{S::Action::Failed};
        action.error = original;
        return action;
    };
    auto failed = scheduler.join(scheduler.submit(failedBody));
    EDGE_CHECK(failed.status == S::ResumeStatus::Failed && failed.error == original);
    runtime::TaskGroup group(scheduler);
    group.spawn(failedBody);
    auto groupResult = group.wait();
    EDGE_CHECK(groupResult.status == S::ResumeStatus::Failed && groupResult.error == original);
    bool committed = false;
    EDGE_CHECK(!group.commit([&] { committed = true; }) && !committed);
    EDGE_CHECK(S::systemCall([&] { std::rethrow_exception(original); }) == original);
    EDGE_CHECK(scheduler.blockingCall([&] { std::rethrow_exception(original); }) == original);
}

inline void edgeMainExclusive() {
    using S = runtime::Scheduler;
    const auto caller = std::this_thread::get_id();
    for (int workers : {1, 4}) {
        S scheduler(static_cast<size_t>(workers));
        std::atomic<int> childRan{0};
        std::atomic<bool> childOnCaller{false};
        std::thread::id seen[3]{};
        auto mainTask = scheduler.submitExclusive([&, step = 0]() mutable {
            seen[step] = std::this_thread::get_id();
            if (step == 0) {
                ++step;
                scheduler.submit([&] {
                    if (std::this_thread::get_id() == caller)
                        childOnCaller.store(true, std::memory_order_relaxed);
                    childRan.fetch_add(1, std::memory_order_release);
                    return edgeDone();
                });
                return S::Action{S::Action::Ready};
            }
            if (step == 1) {
                ++step;
                return S::Action{S::Action::Sleep, std::chrono::milliseconds(50)};
            }
            return edgeDone();
        });
        EDGE_CHECK(bool(mainTask));
        scheduler.runExclusive(mainTask);
        EDGE_CHECK(bool(scheduler.join(mainTask)));
        for (int i = 0; i < 50 && childRan.load(std::memory_order_acquire) == 0; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        EDGE_CHECK(childRan.load(std::memory_order_acquire) == 1);
        EDGE_CHECK(!childOnCaller.load(std::memory_order_relaxed));
        EDGE_CHECK(seen[0] == caller && seen[1] == caller && seen[2] == caller);
    }
}

inline void edgeSchedulerSoak() {
    int rounds = 4;
    if (const char* setting = std::getenv("CMINUS_SOAK_ROUNDS")) {
        const int parsed = std::atoi(setting);
        if (parsed > 0 && parsed <= 1000) rounds = parsed;
    }
    constexpr int perRound = 128;
    for (int round = 0; round < rounds; ++round) {
        runtime::Scheduler scheduler(4);
        std::atomic<int> done{0};
        std::vector<runtime::Scheduler::Handle> tasks;
        tasks.reserve(perRound);
        for (int i = 0; i < perRound; ++i) {
            tasks.push_back(scheduler.submit([&, i] {
                if (!runtime::Scheduler::languageReturned()) {
                    return runtime::Scheduler::callGeneratedOnce([&, i] {
                        runtime::Scheduler::sleep(std::chrono::milliseconds(i % 3));
                    });
                }
                done.fetch_add(1, std::memory_order_relaxed);
                return edgeDone();
            }));
        }
        for (auto& task : tasks) EDGE_CHECK(bool(scheduler.join(task)));
        EDGE_CHECK(done.load() == perRound);
    }
}

inline void runAll() {
    const bool trace = std::getenv("CMINUS_EDGE_TRACE") != nullptr;
#define EDGE_TRACE(name) do { if (trace) { std::fprintf(stderr, "[edge] %s\n", name); std::fflush(stderr); } } while (0)
    // 测试/调试用：只运行指定边界，便于 sanitizer 分进程隔离和定位。
    const char* only = std::getenv("CMINUS_EDGE_ONLY");
    if (only && *only) {
        const std::string wanted(only);
        if (wanted == "edgeMainExclusive") { edgeMainExclusive(); return; }
        if (wanted == "edgeEntryRelocation") { edgeEntryRelocation(); return; }
        if (wanted == "edgeStatusFlow") { edgeStatusFlow(); return; }
        if (wanted == "edgeGcSize") { edgeGcSize(); return; }
        if (wanted == "edgeGcInterior") { edgeGcInterior(); return; }
        if (wanted == "edgeGcMarkStore") { edgeGcMarkStore(); return; }
        if (wanted == "edgeGcBarrierBuffer") { edgeGcBarrierBuffer(); return; }
        if (wanted == "edgeGcPBuffer") { edgeGcPBuffer(); return; }
        if (wanted == "edgeGcWideChain") { edgeGcWideChain(); return; }
        if (wanted == "edgeGcMutators") { edgeGcMutators(); return; }
        if (wanted == "edgeGcOversize") { edgeGcOversize(); return; }
        if (wanted == "edgeStackOverflow") { edgeStackOverflow(); return; }
        if (wanted == "edgeStackMap") { edgeStackMap(); return; }
        if (wanted == "edgeStackGuardSyscall") { edgeStackGuardSyscall(); return; }
        if (wanted == "edgeStackOffLanguage") { edgeStackOffLanguage(); return; }
        if (wanted == "edgeStackParkedRoot") { edgeStackParkedRoot(); return; }
        if (wanted == "edgeStackSafepointCollect") { edgeStackSafepointCollect(); return; }
        if (wanted == "edgeCompletedFrameScan") { edgeCompletedFrameScan(); return; }
        if (wanted == "edgeCompletedFrameScanLifetime") { edgeCompletedFrameScanLifetime(); return; }
        if (wanted == "edgeWait") { edgeWait(); return; }
        if (wanted == "edgeEventWaiters") { edgeEventWaiters(); return; }
        if (wanted == "edgeCancelCrowd") { edgeCancelCrowd(); return; }
        if (wanted == "edgeMigration") { edgeMigration(); return; }
        if (wanted == "edgeGcPerGParking") { edgeGcPerGParking(); return; }
        if (wanted == "edgeLanguageExceptions") { edgeLanguageExceptions(); return; }
        if (wanted == "edgeSchedulerZero") { edgeSchedulerZero(); return; }
        if (wanted == "edgeGroup") { edgeGroup(); return; }
        if (wanted == "edgeAtomic") { edgeAtomic(); return; }
        if (wanted == "edgeCleanup") { edgeCleanup(); return; }
        return;
    }

    EDGE_TRACE("edgeMainExclusive"); edgeMainExclusive();
    EDGE_TRACE("edgeEntryRelocation"); edgeEntryRelocation();
    EDGE_TRACE("edgeStatusFlow"); edgeStatusFlow();
    EDGE_TRACE("edgeGcSize"); edgeGcSize();
    EDGE_TRACE("edgeGcInterior"); edgeGcInterior();
    EDGE_TRACE("edgeGcMarkStore"); edgeGcMarkStore();
    EDGE_TRACE("edgeGcBarrierBuffer"); edgeGcBarrierBuffer();
    EDGE_TRACE("edgeGcPBuffer"); edgeGcPBuffer();
    EDGE_TRACE("edgeGcWideChain"); edgeGcWideChain();
    EDGE_TRACE("edgeGcMutators"); edgeGcMutators();
    EDGE_TRACE("edgeGcOversize"); edgeGcOversize();
    EDGE_TRACE("edgeStackOverflow"); edgeStackOverflow();
    EDGE_TRACE("edgeStackMap"); edgeStackMap();
    EDGE_TRACE("edgeStackGuardSyscall"); edgeStackGuardSyscall();
    EDGE_TRACE("edgeStackOffLanguage"); edgeStackOffLanguage();
    EDGE_TRACE("edgeStackParkedRoot"); edgeStackParkedRoot();
    EDGE_TRACE("edgeStackSafepointCollect"); edgeStackSafepointCollect();
    EDGE_TRACE("edgeCompletedFrameScan"); edgeCompletedFrameScan();
    EDGE_TRACE("edgeCompletedFrameScanLifetime"); edgeCompletedFrameScanLifetime();
    EDGE_TRACE("edgeWait"); edgeWait();
#if !CM_THREAD_SANITIZER
    // 256 个 task 同时注册 poll waiter 的路径在 macOS TSan 下会偶发卡在
    // 调度/系统调用交互中；该边界仍由常规构建与压力套件覆盖，
    // TSan 门禁覆盖其余调度/迁移/GC 边界。
    EDGE_TRACE("edgeEventWaiters"); edgeEventWaiters();
    EDGE_TRACE("edgeSchedulerSoak"); edgeSchedulerSoak();
    // 大量并发取消在 TSan 下会触发工具自身的 DEADLYSIGNAL/SEGV（未见数据竞争
    // 报告）；由常规构建和 ASan/UBSan 覆盖，不纳入 TSan 门禁。
    EDGE_TRACE("edgeCancelCrowd"); edgeCancelCrowd();
#endif
#if !CM_THREAD_SANITIZER
    // TSan 对自定义语言栈的重定位 + 频繁异常展开组合仍会在工具内部崩溃；
    // 这条边界由常规构建和 ASan/UBSan 覆盖，不能把 TSan 内部崩溃当成语言错误。
    EDGE_TRACE("edgeMigration"); edgeMigration();
#endif
    EDGE_TRACE("edgeGcPerGParking"); edgeGcPerGParking();
    EDGE_TRACE("edgeLanguageExceptions"); edgeLanguageExceptions();
    EDGE_TRACE("edgeSchedulerZero"); edgeSchedulerZero();
    EDGE_TRACE("edgeGroup"); edgeGroup();
    EDGE_TRACE("edgeAtomic"); edgeAtomic();
    EDGE_TRACE("edgeCleanup"); edgeCleanup();
#undef EDGE_TRACE
}

#undef EDGE_CHECK
}

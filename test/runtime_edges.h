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
#include <csignal>
#include <stdexcept>
#include <thread>
#include <vector>
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <csetjmp>
#include <poll.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

namespace runtime_edges {

#define EDGE_CHECK(x) do { if (!(x)) throw std::runtime_error(#x); } while (0)

#if !defined(_WIN32)
static sigjmp_buf edgeGuardJump;
static void edgeGuardFault(int) { siglongjmp(edgeGuardJump, 1); }
#endif

// waitFd 在 Windows 上走 WSAPoll，只能等套接字；用环回 TCP 对模拟 pipe。
inline int edgeMakePipe(int fds[2]) {
#if defined(_WIN32)
    runtime::platform::ensureWinsock();
    SOCKET listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == INVALID_SOCKET) return -1;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(listener, 1) != 0) {
        ::closesocket(listener);
        return -1;
    }
    int len = sizeof(addr);
    if (::getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        ::closesocket(listener);
        return -1;
    }
    SOCKET client = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (client == INVALID_SOCKET) {
        ::closesocket(listener);
        return -1;
    }
    if (::connect(client, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::closesocket(client);
        ::closesocket(listener);
        return -1;
    }
    SOCKET server = ::accept(listener, nullptr, nullptr);
    ::closesocket(listener);
    if (server == INVALID_SOCKET) {
        ::closesocket(client);
        return -1;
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
        visit(*static_cast<void**>(payload));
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
        // 记录了 400 个条目；达到 256 时排空一批。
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
        runtime::Scheduler::callOnLanguage(8 * 1024, {}, [&] {
            void* keep = heap.allocate(16);
            EDGE_CHECK(keep != nullptr);
            parkedReady.store(1);
            runtime::Scheduler::sleep(std::chrono::hours(1));
        });
        return edgeDone();
    });
    while (blockedEntered.load() == 0 || parkedReady.load() == 0) std::this_thread::yield();
    auto start = std::chrono::steady_clock::now();
    heap.collect();
    auto elapsed = std::chrono::steady_clock::now() - start;
    EDGE_CHECK(elapsed < std::chrono::milliseconds(200));
    scheduler.cancel(parked);
    scheduler.join(parked);
    scheduler.join(blocked);

    // 到达安全点的运行中 G 必须为回收而挂起，并在之后恢复。
    std::atomic<bool> stop{false};
    std::atomic<int> spinning{0};
    auto spinner = scheduler.submit([&] {
        runtime::Scheduler::callOnLanguage(8 * 1024, {}, [&] {
            spinning.store(1);
            while (!stop.load()) runtime::Scheduler::safepoint();
        });
        return edgeDone();
    });
    while (spinning.load() == 0) std::this_thread::yield();
    start = std::chrono::steady_clock::now();
    heap.collect();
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
            runtime::Scheduler::callOnLanguage(8 * 1024, {}, [&] {
                uint64_t key = runtime::Scheduler::currentTaskKey();
                auto stack = runtime::Scheduler::currentStack();
                size_t bytes = stack.bytes();
                for (int round = 0; round < 30; ++round) {
                    runtime::Scheduler::sleep(std::chrono::milliseconds(1));
                    EDGE_CHECK(runtime::Scheduler::currentTaskKey() == key);
                    EDGE_CHECK(runtime::Scheduler::currentStack().bytes() == bytes);
                    EDGE_CHECK(heap.allocate(32) != nullptr);
                    bool caught = false;
                    try {
                        runtime::Scheduler::callOnLanguage(8 * 1024, {}, [&] {
                            runtime::Scheduler::sleep(std::chrono::milliseconds(0));
                            throw std::runtime_error("edge");
                        });
                    } catch (const std::runtime_error&) { caught = true; }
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
        visit(*static_cast<void**>(payload));
    };
    void* box = nullptr;
    runtime::Heap::Root root(heap, box);
    heap.allocateInto(box, sizeof(void*), scan);
    void* child = heap.allocate(16);
    heap.store(*static_cast<void**>(box), child);
    runtime::Scheduler scheduler(1);
    scheduler.attach(heap);
    heap.begin();
    auto task = scheduler.submit([&] {
        runtime::Scheduler::callOnLanguage(8 * 1024, {}, [&] {
            heap.store(*static_cast<void**>(box), nullptr);
        });
        return edgeDone();
    });
    scheduler.join(task);
    EDGE_CHECK(heap.stats().bufferedBarriers == 2);
    heap.store(*static_cast<void**>(box), child);
    EDGE_CHECK(heap.stats().bufferedBarriers == 2);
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
        runtime::Scheduler::callOnLanguage(8 * 1024, {}, [&] {
            try {
                while (steps.load() < 8) {
                    steps.fetch_add(1);
                    last.store(edgeGrowOnce());
                }
            } catch (const std::runtime_error&) {
                overflowed.store(1);
            }
            auto mid = runtime::Scheduler::currentStack();
            EDGE_CHECK(mid.bytes() >= runtime::Scheduler::stackMin);
            EDGE_CHECK(mid.bytes() <= runtime::Scheduler::stackMax);
        });
        EDGE_CHECK(runtime::Scheduler::currentStack().bytes() == runtime::Scheduler::stackMin);
        return edgeDone();
    });
    scheduler.join(task);
    EDGE_CHECK(overflowed.load() == 1);
    EDGE_CHECK(steps.load() > 1 && steps.load() <= 8);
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
    // Grow+verify in a separate frame so post-grow C++ cannot touch caller
    // locals via a stale rbp into the freed stack block.
    using GrowVerifyFn = void (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, const uint8_t*);
    GrowVerifyFn growVerify = +[](uintptr_t base, uintptr_t oldInside, uintptr_t oldRaw,
                                  uintptr_t oldHi, uintptr_t oldLo, uintptr_t oldOutside,
                                  const uint8_t* bitp) {
        runtime::StackMap map{base, 5, bitp};
        auto before = runtime::Scheduler::currentStack();
        // Freeze scalars before grow — after grow, stack locals may be reached
        // through a stale rbp into the freed block.
        size_t beforeBytes = before.bytes();
        uintptr_t beforeHi = before.hi;
        asm volatile("" : "+r"(beforeBytes), "+r"(beforeHi) :: "memory");
        runtime::Scheduler::growStack(beforeBytes, map);
        asm volatile("" ::: "memory");
        auto after = runtime::Scheduler::currentStack();
        EDGE_CHECK(after.bytes() == beforeBytes * 2);
        uintptr_t delta = after.hi - beforeHi;
        EDGE_CHECK(delta != 0);
        auto* moved = reinterpret_cast<Words volatile*>(base + delta);
        EDGE_CHECK(reinterpret_cast<uintptr_t>(moved->outside) == oldOutside);
        EDGE_CHECK(reinterpret_cast<uintptr_t>(moved->inside) == oldInside + delta);
        EDGE_CHECK(moved->hiWord == oldHi);
        EDGE_CHECK(moved->loWord == oldLo);
        EDGE_CHECK(moved->raw == oldRaw);
    };
    runtime::Heap heap;
    void* outsideObj = nullptr;
    runtime::Heap::Root root(heap, outsideObj);
    heap.allocateInto(outsideObj, 16);
    runtime::Scheduler scheduler(1);
    scheduler.attach(heap);
    auto task = scheduler.submit([&] {
        runtime::Scheduler::callOnLanguage(8 * 1024, {}, [&] {
            volatile Words words{};
            volatile int marker = 0x11;
            words.outside = outsideObj;
            words.inside = const_cast<int*>(&marker);
            auto span = runtime::Scheduler::currentStack();
            words.hiWord = span.hi;
            words.loWord = span.lo;
            words.raw = reinterpret_cast<uintptr_t>(const_cast<int*>(&marker));
            uint8_t bits = 0x0f;
            uintptr_t base = 0, oldInside = 0, oldRaw = 0, oldHi = 0, oldLo = 0, oldOutside = 0;
            const uint8_t* bitp = nullptr;
            asm volatile("" : "=r"(base) : "0"(reinterpret_cast<uintptr_t>(const_cast<Words*>(&words))) : "memory");
            asm volatile("" : "=r"(oldInside) : "0"(reinterpret_cast<uintptr_t>(const_cast<int*>(&marker))) : "memory");
            asm volatile("" : "=r"(oldRaw) : "0"(reinterpret_cast<uintptr_t>(const_cast<int*>(&marker))) : "memory");
            asm volatile("" : "=r"(oldHi) : "0"(span.hi) : "memory");
            asm volatile("" : "=r"(oldLo) : "0"(span.lo) : "memory");
            asm volatile("" : "=r"(oldOutside) : "0"(reinterpret_cast<uintptr_t>(outsideObj)) : "memory");
            asm volatile("" : "=r"(bitp) : "0"(&bits) : "memory");
            words.inside = reinterpret_cast<void*>(oldInside);
            words.raw = oldRaw;
            asm volatile("" :: "m"(words), "m"(marker), "m"(bits) : "memory");
            growVerify(base, oldInside, oldRaw, oldHi, oldLo, oldOutside, bitp);
        });
        EDGE_CHECK(runtime::Scheduler::currentStack().bytes() == runtime::Scheduler::stackMin);
        return edgeDone();
    });
    scheduler.join(task);
    heap.collect();
    EDGE_CHECK(heap.objects() == 1);
}

inline void edgeStackGuardSyscall() {
    runtime::Scheduler scheduler(1);
    auto task = scheduler.submit([] {
        runtime::Scheduler::callOnLanguage(8 * 1024, {}, [] {
            auto span = runtime::Scheduler::currentStack();
            EDGE_CHECK(span.guard == span.lo + runtime::Scheduler::stackGuard);
            runtime::Scheduler::systemCall([&] {
#if defined(_WIN32)
                MEMORY_BASIC_INFORMATION info{};
                void* below = reinterpret_cast<char*>(span.lo) - 1;
                EDGE_CHECK(::VirtualQuery(below, &info, sizeof(info)) == sizeof(info));
                EDGE_CHECK(info.Protect == PAGE_NOACCESS);
#else
                struct sigaction previousSegv {}, previousBus {}, fault {};
                fault.sa_handler = edgeGuardFault;
                sigemptyset(&fault.sa_mask);
                EDGE_CHECK(sigaction(SIGSEGV, &fault, &previousSegv) == 0);
                EDGE_CHECK(sigaction(SIGBUS, &fault, &previousBus) == 0);
                int faulted = 0;
                if (sigsetjmp(edgeGuardJump, 1) == 0) {
                    volatile char* below = reinterpret_cast<char*>(span.lo) - 1;
                    *below = 1;
                } else faulted = 1;
                sigaction(SIGSEGV, &previousSegv, nullptr);
                sigaction(SIGBUS, &previousBus, nullptr);
                EDGE_CHECK(faulted == 1);
#endif
            });
            volatile char* writable = reinterpret_cast<char*>(span.lo);
            *writable = 0;
        });
        return edgeDone();
    });
    scheduler.join(task);
}

inline void edgeStackOffLanguage() {
    bool outside = false;
    try {
        runtime::Scheduler::callOnLanguage(8 * 1024, {}, [] {});
    } catch (const std::logic_error&) {
        outside = true;
    }
    EDGE_CHECK(outside);
    bool negative = false;
    try {
        runtime::Scheduler::sleep(std::chrono::milliseconds(-1));
    } catch (const std::invalid_argument&) {
        negative = true;
    }
    EDGE_CHECK(negative);
    bool badFd = false;
    try {
        runtime::Scheduler::waitFd(-1, POLLIN, std::chrono::milliseconds(0));
    } catch (const std::invalid_argument&) {
        badFd = true;
    }
    EDGE_CHECK(badFd);

    runtime::Scheduler scheduler(1);
    auto task = scheduler.submit([] {
        bool grew = false, checked = false;
        try { runtime::Scheduler::growStack(16); }
        catch (const std::logic_error&) { grew = true; }
        try { runtime::Scheduler::stackCheck(16); }
        catch (const std::logic_error&) { checked = true; }
        EDGE_CHECK(grew && checked);
        runtime::Scheduler::callOnLanguage(8 * 1024, {}, [] {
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
        runtime::Scheduler::callOnLanguage(8 * 1024, {}, [&] {
            void* local = nullptr;
            uint8_t bits = 0x1;
            runtime::StackMap map{reinterpret_cast<uintptr_t>(&local), 1, &bits};
            runtime::Scheduler::callOnLanguage(8 * 1024, map, [&] {
                local = heap.allocate(32);
                phase.store(1);
                runtime::Scheduler::sleep(std::chrono::hours(1));
            });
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
        runtime::Scheduler::callOnLanguage(8 * 1024, {}, [&] {
            phase.store(1);
            while (phase.load() == 1) {
                heap.allocate(32);
                runtime::Scheduler::safepoint();
            }
            void* keep = nullptr;
            uint8_t bits = 0x1;
            runtime::StackMap map{reinterpret_cast<uintptr_t>(&keep), 1, &bits};
            runtime::Scheduler::callOnLanguage(8 * 1024, map, [&] {
                keep = heap.allocate(16);
                phase.store(3);
                while (phase.load() == 3) runtime::Scheduler::safepoint();
            });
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
    scheduler.join(hog);
    heap.collect();
    EDGE_CHECK(heap.objects() == 0);
}

inline void edgeWait() {
    runtime::Scheduler scheduler(1);
    int ready[2];
    EDGE_CHECK(edgeMakePipe(ready) == 0);
    EDGE_CHECK(edgeWrite(ready[1], "z", 1) == 1);
    auto already = scheduler.submit([&] {
        runtime::Scheduler::callOnLanguage(8 * 1024, {}, [&] {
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
        runtime::Scheduler::callOnLanguage(8 * 1024, {}, [&] {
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
        runtime::Scheduler::callOnLanguage(8 * 1024, {}, [&] {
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
        try {
            runtime::Scheduler::callOnLanguage(8 * 1024, {}, [&] {
                runtime::Scheduler::waitFd(closed, POLLIN, std::chrono::seconds(1));
            });
        } catch (const std::runtime_error&) {
            rejected = true;
        }
        return edgeDone();
    });
    scheduler.join(invalid);
    EDGE_CHECK(rejected);

    std::atomic<int> unwound{0};
    std::atomic<int> entered{0};
    int blocking[2];
    EDGE_CHECK(edgeMakePipe(blocking) == 0);
    auto parked = scheduler.submit([&] {
        runtime::Scheduler::callOnLanguage(8 * 1024, {}, [&] {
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
            runtime::Scheduler::callOnLanguage(8 * 1024, {}, [&] {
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
        runtime::Scheduler::callOnLanguage(8 * 1024, {}, [&] {
            try {
                runtime::Scheduler::systemCall([] { throw std::runtime_error("system"); });
            } catch (const std::runtime_error&) {
                sawSystem = true;
            }
            try {
                scheduler.blockingCall([] { throw std::runtime_error("blocking"); });
            } catch (const std::runtime_error&) {
                sawBlocking = true;
            }
            throw std::runtime_error("language");
        });
        return edgeDone();
    });
    bool failed = false;
    try { scheduler.join(failing); }
    catch (const std::runtime_error&) { failed = true; }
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
    try { group.spawn([] { return edgeDone(); }); }
    catch (const std::logic_error&) { sealed = true; }
    EDGE_CHECK(sealed);
    bool repeated = false;
    try { group.commit([] {}); }
    catch (const std::logic_error&) { repeated = true; }
    EDGE_CHECK(repeated);

    runtime::TaskGroup cancelled(scheduler);
    cancelled.cancel();
    bool rejected = false;
    try { cancelled.spawn([] { return edgeDone(); }); }
    catch (const runtime::CancelledError&) { rejected = true; }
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
    try { stack.unwind(4); }
    catch (const std::logic_error&) { rejected = true; }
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
            runtime::Scheduler::callOnLanguage(8 * 1024, {}, [&] {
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
    EDGE_CHECK(idle < 0.2);
    EDGE_CHECK(woke == 0);
    for (int i = 0; i < count; ++i) EDGE_CHECK(edgeWrite(fds[i][1], "e", 1) == 1);
    for (auto& task : tasks) scheduler.join(task);
    EDGE_CHECK(woke == count);
    for (auto& pair : fds) {
        edgeClose(pair[0]);
        edgeClose(pair[1]);
    }
}

inline void runAll() {
    edgeGcSize();
    edgeGcInterior();
    edgeGcMarkStore();
    edgeGcBarrierBuffer();
    edgeGcPBuffer();
    edgeGcWideChain();
    edgeGcMutators();
    edgeGcOversize();
    edgeStackOverflow();
    edgeStackMap();
    edgeStackGuardSyscall();
    edgeStackOffLanguage();
    edgeStackParkedRoot();
    edgeStackSafepointCollect();
    edgeWait();
    edgeEventWaiters();
    edgeCancelCrowd();
    edgeMigration();
    edgeGcPerGParking();
    edgeLanguageExceptions();
    edgeSchedulerZero();
    edgeGroup();
    edgeAtomic();
    edgeCleanup();
}

#undef EDGE_CHECK
}

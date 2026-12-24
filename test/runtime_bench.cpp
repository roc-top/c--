#include "../src/runtime/Runtime.h"
#include "../src/runtime/Atomic.h"
#include "test_watchdog.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {
std::string jsonEscape(const char* text) {
    std::string out;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(text); *p; ++p) {
        switch (*p) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default: out.push_back(static_cast<char>(*p)); break;
        }
    }
    return out;
}
struct Sample {
    const char* name;
    double ns;
    const char* where;
    size_t objects = 0;
};

std::vector<Sample> samples;

template <class T>
void keep(T value) {
    asm volatile("" : "+r"(value) : : "memory");
}

template <class F>
void bench(const char* name, const char* where, int n, F body) {
    body(std::max(1, n / 8));
    auto start = std::chrono::steady_clock::now();
    body(n);
    auto elapsed = std::chrono::steady_clock::now() - start;
    double ns = std::chrono::duration<double, std::nano>(elapsed).count() / n;
    samples.push_back(Sample{name, ns, where});
}

runtime::Scheduler::Action done() {
    return runtime::Scheduler::Action{runtime::Scheduler::Action::Done};
}
runtime::Scheduler::Action ready() {
    return runtime::Scheduler::Action{runtime::Scheduler::Action::Ready};
}
void emptyLanguage(void*) {}

// 运行时自带对象的扫描器不再经过 std::function，直接以内联函数指针入队。
void scanOneRef(void* payload, void*, uint32_t, uint32_t, uint32_t,
                void* visitCtx, runtime::Heap::RawVisitor visit) {
    visit(visitCtx, *static_cast<void**>(payload));
}
}

int main(int argc, char** argv) {
    installTestWatchdog();
    bool gcOnly = false;
    bool json = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--gc-only") == 0) gcOnly = true;
        else if (std::strcmp(argv[i], "--json") == 0) json = true;
        else {
            std::fprintf(stderr, "unknown argument: %s\n", argv[i]);
            return 2;
        }
    }
    if (!json) {
        std::puts("运行时性能剖析（-O2，单次耗时含该路径上的锁和分配）");
        if (gcOnly) std::puts("仅运行 GC/分配与引用写入样本（--gc-only）");
    }

    bench("malloc 64B", "对照：裸分配", 200000, [](int n) {
        for (int i = 0; i < n; ++i) {
            void* p = std::malloc(64);
            keep(p);
            std::free(p);
        }
    });

    bench("堆分配 64B（未触发回收）", "大小类空闲链表", 700, [](int n) {
        runtime::Heap heap;
        for (int i = 0; i < n; ++i) heap.allocate(64);
    });

    bench("堆分配 64B（批量 30000 个）", "span 构建与页映射（低于 4 MiB 回收阈值）", 30000, [](int n) {
        runtime::Heap heap;
        for (int i = 0; i < n; ++i) heap.allocate(64);
    });

    bench("引用写入（空闲）", "Heap 锁，未进入标记", 100000, [](int n) {
        runtime::Heap heap;
        void* slot = heap.allocate(16);
        runtime::Heap::Root root(heap, slot);
        for (int i = 0; i < n; ++i) heap.store(slot, slot);
    });

    bench("引用写入（标记中）", "混合写屏障，页表定位对象", 20000, [](int n) {
        runtime::Heap heap;
        void* slot = heap.allocate(16);
        runtime::Heap::Root root(heap, slot);
        heap.begin();
        for (int i = 0; i < n; ++i) heap.store(slot, slot);
        heap.collect();
    });

    {
        runtime::Heap heap;
        void* head = nullptr;
        void* tail = nullptr;
        runtime::Heap::Root root(heap, head);
        const int objects = 4000;
        for (int i = 0; i < objects; ++i) {
            void* node = heap.allocateLean(sizeof(void*), &scanOneRef, nullptr);
            if (!head) heap.store(head, node);
            else heap.store(*static_cast<void**>(tail), node);
            tail = node;
        }
        heap.collect();
        if (heap.objects() != static_cast<size_t>(objects)) std::abort();
        const int rounds = 20;
        auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < rounds; ++i) heap.collect();
        keep(heap.objects());
        double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count() / rounds;
        samples.push_back(Sample{"回收一轮（4000 个存活）", ns, "全存活，只做标记",
                                 static_cast<size_t>(objects)});
        samples.push_back(Sample{"回收摊到每个对象", ns / objects,
                                 "标记的单对象成本（全存活时跳过清扫）"});
    }

    // 全垃圾清扫：60000×64B = 3.84 MiB，低于 4 MiB 自动开标阈值，
    // 所以这里显式回收。存活集为空，测的是清扫和空 span 归还。
    {
        const int objects = 60000;
        const int rounds = 5;
        auto runSweep = [objects]() {
            runtime::Heap heap;
            for (int i = 0; i < objects; ++i) heap.allocate(64);
            auto start = std::chrono::steady_clock::now();
            heap.collect();
            double ns = std::chrono::duration<double, std::nano>(
                            std::chrono::steady_clock::now() - start).count();
            if (heap.objects() != 0) std::abort();
            return ns;
        };
        runSweep(); // 预热
        double ns = 0;
        for (int i = 0; i < rounds; ++i) ns += runSweep();
        ns /= rounds;
        samples.push_back(Sample{"清扫一轮（60000 个垃圾对象）", ns, "全垃圾清扫",
                                 static_cast<size_t>(objects)});
        samples.push_back(Sample{"清扫摊到每个对象", ns / objects,
                                 "清扫与空 span 归还的单对象成本"});
    }

    if (!gcOnly) {
        bench("提交并等待 1 个空任务", "宿主队列交给正在自旋的 P", 800, [](int n) {
            runtime::Scheduler scheduler(1);
            for (int i = 0; i < n; ++i) scheduler.join(scheduler.submit([] { return done(); }));
        });

        bench("批量提交 1 个空任务", "队列入队，摊薄线程唤醒", 4000, [](int n) {
            runtime::Scheduler scheduler(2);
            std::vector<runtime::Scheduler::Handle> tasks;
            tasks.reserve(static_cast<size_t>(n));
            for (int i = 0; i < n; ++i) tasks.push_back(scheduler.submit([] { return done(); }));
            for (auto& task : tasks) scheduler.join(task);
        });

        bench("任务内本地提交", "当前 P 的本地队列", 4000, [](int n) {
            runtime::Scheduler scheduler(2);
            std::vector<runtime::Scheduler::Handle> kids;
            auto parent = scheduler.submit([&] {
                for (int i = 0; i < n; ++i) kids.push_back(scheduler.submit([] { return done(); }));
                return done();
            });
            scheduler.join(parent);
            for (auto& kid : kids) scheduler.join(kid);
        });

        bench("让出一次（Ready）", "调度锁，排到本地队列尾", 20000, [](int n) {
            runtime::Scheduler scheduler(1);
            int left = n;
            scheduler.join(scheduler.submit([&] {
                if (left-- > 0) return ready();
                return done();
            }));
        });

        // 语言栈入口：同一个任务反复切到语言栈再返回，隔离 Task 分配和提交开销。
        // 机器缓存若缩到 kStackMin，每次入口都会为保护区/增长储备做一次 madvise。
        {
            const int n = 10000;
            runtime::Scheduler scheduler(1);
            int warm = n / 4;
            scheduler.join(scheduler.submit([&] {
                if (warm-- > 0) return runtime::Scheduler::callGenerated(&emptyLanguage, nullptr);
                return done();
            }));
            int left = n;
            auto start = std::chrono::steady_clock::now();
            scheduler.join(scheduler.submit([&] {
                if (left-- > 0) return runtime::Scheduler::callGenerated(&emptyLanguage, nullptr);
                return done();
            }));
            auto elapsed = std::chrono::steady_clock::now() - start;
            samples.push_back(Sample{"语言栈入口（函数指针，稳态）",
                                     std::chrono::duration<double, std::nano>(elapsed).count() / n,
                                     "g0↔语言栈、缓存栈复用"});
        }

        {
            const int n = 10000;
            runtime::Scheduler scheduler(1);
            int warm = n / 4;
            scheduler.join(scheduler.submit([&] {
                if (warm-- > 0) return runtime::Scheduler::callGenerated([&] {}, 0);
                return done();
            }));
            int left = n;
            auto start = std::chrono::steady_clock::now();
            scheduler.join(scheduler.submit([&] {
                if (left-- > 0) return runtime::Scheduler::callGenerated([&] {}, 0);
                return done();
            }));
            auto elapsed = std::chrono::steady_clock::now() - start;
            samples.push_back(Sample{"语言栈入口（装箱闭包，稳态）",
                                     std::chrono::duration<double, std::nano>(elapsed).count() / n,
                                     "额外的闭包分配/释放"});
        }

        bench("原生调用交接 P", "放下 P、唤醒备用线程、再取回", 200, [](int n) {
            runtime::Scheduler scheduler(1);
            scheduler.join(scheduler.submit([&] {
                for (int i = 0; i < n; ++i) {
                    scheduler.enterNative();
                    scheduler.leaveNative();
                }
                return done();
            }));
        });

        bench("atomic 无冲突获取/释放", "无等待者时直接占用", 100000, [](int n) {
            runtime::AtomicDomain domain;
            for (int i = 0; i < n; ++i) {
                domain.acquire(1, {static_cast<runtime::AtomicDomain::Target>(i)});
                domain.release(1);
            }
        });

        bench("atomic 冲突后重试", "等待队列扫描 + 定向唤醒", 20000, [](int n) {
            runtime::AtomicDomain domain;
            domain.acquire(1, {1});
            int woke = 0;
            for (int i = 0; i < n; ++i) {
                if (domain.acquire(2, {1})) std::abort();
                domain.watch(2, [&] { ++woke; });
                domain.release(1);
                if (!domain.acquire(2, {1})) std::abort();
                domain.release(2);
                if (!domain.acquire(1, {1})) std::abort();
            }
            domain.release(1);
            if (woke != n) std::abort();
        });
    }

    std::sort(samples.begin(), samples.end(), [](const Sample& a, const Sample& b) {
        return a.ns > b.ns;
    });

    if (json) {
        std::puts("{\"samples\":[");
        for (size_t i = 0; i < samples.size(); ++i) {
            const Sample& sample = samples[i];
            std::printf(
                "  {\"name\":\"%s\",\"where\":\"%s\",\"ns\":%.3f,\"ops_per_sec\":%.3f,\"objects\":%zu}%s\n",
                jsonEscape(sample.name).c_str(), jsonEscape(sample.where).c_str(),
                sample.ns, sample.ns > 0 ? 1e9 / sample.ns : 0.0,
                sample.objects, i + 1 == samples.size() ? "" : ",");
        }
        std::puts("]}");
        return 0;
    }

    std::puts("");
    std::printf("%-4s %-28s %12s %12s  %s\n", "排名", "路径", "ns/次", "次/秒", "时间花在");
    int rank = 1;
    for (const auto& sample : samples) {
        double perSec = sample.ns > 0 ? 1e9 / sample.ns : 0;
        std::printf("%-4d %-28s %12.1f %12.0f  %s\n", rank++, sample.name, sample.ns, perSec, sample.where);
    }
    const Sample* pause = nullptr;
    const Sample* perCall = nullptr;
    const Sample* baseline = nullptr;
    const Sample* alloc = nullptr;
    for (const auto& sample : samples) {
        std::string name(sample.name);
        if (sample.objects && name.find("一轮") != std::string::npos) {
            if (!pause || sample.ns > pause->ns) pause = &sample;
        }
        bool gcOrAlloc = name.find("回收") != std::string::npos ||
                         name.find("清扫") != std::string::npos ||
                         name.find("堆分配") != std::string::npos ||
                         name.find("引用写入") != std::string::npos ||
                         name == "malloc 64B";
        if (!gcOrAlloc && !perCall) perCall = &sample;
        if (name == "malloc 64B") baseline = &sample;
        if (name.find("堆分配") == 0 && (!alloc || sample.ns > alloc->ns)) alloc = &sample;
    }
    std::puts("");
    if (pause) {
        std::printf("最长停顿是「%s」，%.0f µs。%s，摊到每个对象 %.0f ns。\n",
                    pause->name, pause->ns / 1000.0, pause->where, pause->ns / pause->objects);
    }
    if (perCall) {
        std::printf("单次调用最慢的是「%s」，%.0f ns。%s。\n",
                    perCall->name, perCall->ns, perCall->where);
    }
    if (alloc && baseline && baseline->ns > 1) {
        std::printf("较慢的一次堆分配 %.0f ns，约是 malloc 的 %.1f 倍。\n",
                    alloc->ns, alloc->ns / baseline->ns);
    }
    return 0;
}

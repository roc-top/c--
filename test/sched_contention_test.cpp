// 调度器 v2 目标验证：让出次数正比于竞争，而不是正比于时间流逝。
//
// 两个断言：
//   1. 无竞争（任务数 == 核数，纯计算）→ slicePreempts == 0
//   2. 有竞争（任务数 > 核数）        → slicePreempts > 0 且全部完成
//
// 纯计算是由 callGenerated 进入语言栈模拟的：真实生成代码在函数入口调用
// cm_function_enter -> yieldIfSliceExpired，这里直接调 safepoint() 等价。
#include "../src/runtime/Runtime.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>
#include <vector>

static int failures = 0;

static void expect(bool ok, const char *what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++failures;
}

namespace {

using runtime::Scheduler;

// 在语言栈上跑一段「纯计算」。每轮调一次 safepoint，模拟函数入口检查。
// 持续到 wall clock 超过 budgetMs，足够跨过多个 10ms 时间片。
void burnOnLanguage(int64_t budgetMs, std::atomic<int64_t> *iterations) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(budgetMs);
    int64_t sink = 0;
    while (std::chrono::steady_clock::now() < deadline) {
        for (int i = 0; i < 64; ++i) sink += i;
        // 生成代码在函数入口做的正是这一次检查。返回 false 表示被取消。
        if (!Scheduler::safepoint()) break;
    }
    iterations->fetch_add(sink);
}

// 任务体：第一次进入语言栈跑计算，返回后直接 done。
// 必须用 languageReturned() 收尾，否则 resume 会被再次调用而无限重入。
Scheduler::Action burnTask(int64_t budgetMs, std::atomic<int64_t> *sink) {
    if (!Scheduler::languageReturned())
        return Scheduler::callGenerated([=] { burnOnLanguage(budgetMs, sink); });
    return Scheduler::Action{Scheduler::Action::Done};
}

} // namespace

int main() {
    // 判据的两端用「单核」构造，结论与外部机器负载无关：
    //   - 只有一个可运行任务时，不存在等待者，必须零切换；
    //   - 两个长任务抢一个核时，存在等待者，必须发生切换。
    // 多核场景（任务数 == 核数）的结果受宿主调度影响，只打印、不断言。

    // ---- 用例 1：单核单任务 → 一次都不该切 ----
    {
        Scheduler scheduler(1);
        std::atomic<int64_t> sink{0};
        auto task = scheduler.submit([&] { return burnTask(60, &sink); });
        scheduler.join(task);
        auto stats = scheduler.stats();
        std::printf("  单核单任务：slicePreempts=%zu yields=%zu\n", stats.slicePreempts, stats.yields);
        expect(stats.slicePreempts == 0, "single runnable task: zero slice preemption");
    }

    // ---- 用例 2：单核两长任务 → 必须切换，且两者都完成 ----
    {
        Scheduler scheduler(1);
        std::atomic<int64_t> sink{0};
        std::atomic<int> completed{0};
        std::vector<Scheduler::Handle> tasks;
        for (int i = 0; i < 2; ++i)
            tasks.push_back(scheduler.submit([&] {
                if (!Scheduler::languageReturned())
                    return Scheduler::callGenerated([&] {
                        burnOnLanguage(40, &sink);
                    });
                completed.fetch_add(1);
                return Scheduler::Action{Scheduler::Action::Done};
            }));
        for (auto &t : tasks) scheduler.join(t);
        auto stats = scheduler.stats();
        std::printf("  单核双任务：slicePreempts=%zu yields=%zu completed=%d\n",
                    stats.slicePreempts, stats.yields, completed.load());
        expect(completed.load() == 2, "two long tasks: both complete");
        // 两个任务都在跑，必然存在等待者；不切换会让后一个永远等不到。
        expect(stats.slicePreempts > 0, "two long tasks: slice preemption occurs");
    }

    // ---- 用例 3：多核（信息性） ----
    {
        Scheduler scheduler(4);
        std::atomic<int64_t> sink{0};
        std::atomic<int> completed{0};
        std::vector<Scheduler::Handle> tasks;
        for (int i = 0; i < 4; ++i)
            tasks.push_back(scheduler.submit([&] {
                if (!Scheduler::languageReturned())
                    return Scheduler::callGenerated([&] { burnOnLanguage(20, &sink); });
                completed.fetch_add(1);
                return Scheduler::Action{Scheduler::Action::Done};
            }));
        for (auto &t : tasks) scheduler.join(t);
        auto stats = scheduler.stats();
        std::printf("  四核四任务（信息性，受宿主负载影响）：slicePreempts=%zu\n", stats.slicePreempts);
        expect(completed.load() == 4, "four tasks: all complete");
    }

    if (failures) {
        std::printf("失败 %d 项\n", failures);
        return 1;
    }
    std::puts("调度器竞争判据验证通过");
    return 0;
}

// 编译会话守卫：前端状态是进程级单例，同一进程只允许一个会话。
// 嵌套或并发进入必须立刻失败并给出诊断，而不是让两个线程写坏共享表。
#include "../src/parse/CompileSession.h"

#include <atomic>
#include <cstdio>
#include <stdexcept>
#include <thread>

static int failures = 0;

static void expect(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++failures;
}

int main() {
    {
        CompileSession outer;
        bool threw = false;
        try {
            CompileSession nested;
        } catch (const std::runtime_error&) {
            threw = true;
        }
        expect(threw, "nested session rejected");
    }
    {
        CompileSession again;
        expect(true, "session available after release");
    }
    {
        std::atomic<bool> acquired{false};
        std::atomic<bool> release{false};
        std::thread worker([&] {
            CompileSession session;
            acquired.store(true);
            while (!release.load()) std::this_thread::yield();
        });
        while (!acquired.load()) std::this_thread::yield();

        bool threw = false;
        try {
            CompileSession session;
        } catch (const std::runtime_error&) {
            threw = true;
        }
        expect(threw, "concurrent session rejected");

        release.store(true);
        worker.join();
    }
    {
        CompileSession after;
        expect(true, "session available after worker exits");
    }
    return failures ? 1 : 0;
}

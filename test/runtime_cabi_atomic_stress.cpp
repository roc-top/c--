// C ABI 并发回归：普通 append 快路径与 atomic(arr) 必须通过分片锁协议互斥。
// 这里故意由多个任务同时执行普通追加和 atomic 临界区追加；最终长度必须等于
// 两边成功追加之和。TSan 构建另外检查普通快路径没有绕过 atomic 的排空。
#include "runtime_cabi.h"
#include <cstdint>
#include <cstdio>

namespace {
const CmSrcLoc kLoc = {"runtime_cabi_atomic_stress.cpp", 1, 1, "cm_main"};
void* g_array = nullptr;

constexpr int kWriterIterations = 20000;
constexpr int kAtomicIterations = 2000;
constexpr int kAtomicBatch = 4;

void CM_LANG_ABI appendWriter(void*) {
    cm_stack_check(128);
    for (int i = 0; i < kWriterIterations; ++i) {
        int value = i;
        cm_array_append(g_array, &value, sizeof(value), 0, nullptr, &kLoc);
        if ((i & 63) == 0) cm_safepoint();
    }
}

void CM_LANG_ABI atomicAppender(void*) {
    cm_stack_check(256);
    for (int i = 0; i < kAtomicIterations; ++i) {
        cm_atomic_begin();
        cm_atomic_target_array(g_array, &kLoc);
        const int rc = cm_atomic_enter(&kLoc);
        if (rc == 1) {
            for (int j = 0; j < kAtomicBatch; ++j) {
                int value = 1000000 + i * kAtomicBatch + j;
                cm_array_append(g_array, &value, sizeof(value), 0, nullptr, &kLoc);
            }
            cm_atomic_leave();
        } else if (rc == 0) {
            cm_atomic_leave();
            --i; // 前置值变化，重试这一轮。
        } else {
            cm_atomic_leave();
            break;
        }
        if ((i & 31) == 0) cm_safepoint();
    }
}
} // namespace

extern "C" int CM_LANG_ABI cm_main(void) {
    cm_stack_check(1024);
    g_array = cm_alloc_array(sizeof(int), 0, nullptr);
    if (!g_array) return 2;
    cm_root_register(&g_array);

    void* writer = cm_go(appendWriter, nullptr);
    void* atom = cm_go(atomicAppender, nullptr);
    if (!writer || !atom) return 3;
    cm_await(writer);
    cm_await(atom);
    cm_task_release(writer);
    cm_task_release(atom);

    const int64_t length = cm_shared_array_len(g_array, 0, &kLoc);
    const int64_t expected = kWriterIterations + int64_t(kAtomicIterations) * kAtomicBatch;
    if (length != expected) {
        std::fprintf(stderr, "cabi atomic stress length %lld != %lld\n",
                     static_cast<long long>(length), static_cast<long long>(expected));
        return 4;
    }
    // 两个任务的值域不相交；检查每个槽都属于其一，且数量精确。
    int writerValues = 0;
    int atomicValues = 0;
    for (int64_t i = 0; i < length; ++i) {
        int value = -1;
        cm_shared_array_read(g_array, i, &value, sizeof(value), 0, &kLoc);
        if (value >= 0 && value < kWriterIterations) ++writerValues;
        else if (value >= 1000000 && value < 1000000 + kAtomicIterations * kAtomicBatch) ++atomicValues;
        else {
            std::fprintf(stderr, "cabi atomic stress unexpected value %d at %lld\n",
                         value, static_cast<long long>(i));
            return 5;
        }
    }
    if (writerValues != kWriterIterations || atomicValues != kAtomicIterations * kAtomicBatch) {
        std::fprintf(stderr, "cabi atomic stress value counts %d/%d\n", writerValues, atomicValues);
        return 6;
    }
    cm_print_str(reinterpret_cast<const uint8_t*>("cabi atomic stress ok"), 21);
    cm_print_nl();
    return 0;
}

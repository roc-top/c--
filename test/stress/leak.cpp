#include "../../src/runtime/Runtime.h"
#include <cstdio>

// 堆对象的第一个字是下一条引用。回收后活对象数必须回到基线。
static void scan(void* object, const std::function<void(void*)>& visit) {
    visit(*static_cast<void**>(object));
}

static int fail(const char* what, size_t live, size_t base) {
    std::fprintf(stderr, "FAIL %s live=%zu base=%zu\n", what, live, base);
    return 1;
}

int main() {
    runtime::Heap heap;
    void* keep = nullptr;
    runtime::Heap::Root keepRoot(heap, keep);
    heap.collect();
    const size_t base = heap.objects();

    heap.allocateInto(keep, 16, scan);
    heap.store(*static_cast<void**>(keep), nullptr);
    if (heap.objects() != base + 1) return fail("kept object missing before churn", heap.objects(), base);

    void* head = nullptr;
    runtime::Heap::Root headRoot(heap, head);
    for (int round = 0; round < 8; ++round) {
        for (int i = 0; i < 20000; ++i) {
            void* old = head;
            heap.allocateInto(head, 16, scan);
            heap.store(*static_cast<void**>(head), old);
        }
        void* left = nullptr;
        void* right = nullptr;
        runtime::Heap::Root leftRoot(heap, left);
        runtime::Heap::Root rightRoot(heap, right);
        heap.allocateInto(left, 16, scan);
        heap.allocateInto(right, 16, scan);
        heap.store(*static_cast<void**>(left), right);
        heap.store(*static_cast<void**>(right), left);
        heap.store(left, nullptr);
        heap.store(right, nullptr);
        heap.store(head, nullptr);
        heap.collect();
        if (heap.objects() != base + 1) return fail("live count climbed after drop", heap.objects(), base);
    }

    heap.store(keep, nullptr);
    heap.collect();
    if (heap.objects() != base) return fail("baseline not restored", heap.objects(), base);
    std::printf("leak ok base=%zu rounds=8 chain=20000\n", base);
    return 0;
}

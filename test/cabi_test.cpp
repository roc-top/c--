// cabi_test.cpp：C ABI 测试
// 模拟编译产物：只通过 runtime_cabi.h 的 C ABI 使用运行时。
// 手写的“生成代码”遵守 design/frame-layout.md 的约定：
//   序言先 cm_stack_check，含引用的帧用 cm_frame_push 发布，帧内引用槽按位图标记，
//   堆写入走 cm_store_ref。必须以 -O0 -fno-omit-frame-pointer 编译，
//   保证局部变量按 rbp 相对寻址，栈被复制后仍有效。
#include "runtime_cabi.h"
static_assert(sizeof(CmVar) == 24, "var must occupy three machine words");

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "CHECK failed %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            cm_exit(1);                                                          \
        }                                                                        \
    } while (0)

namespace {

struct Node {
    Node* next;
    int64_t value;
};
const uint8_t kNodeBits[] = {0x01};
const CmTypeDesc kNode = {2, 0, kNodeBits};

const uint8_t kOneRef[] = {0x01};
const uint8_t kTwoRefs[] = {0x03};
const uint8_t kFourRefs[] = {0x0f};

const CmSrcLoc kThrowLoc = {"cabi_test.cpp", 1, 1, "cm_main"};

// var admission must compare every lane, and keep the old reference alive until retry.
void testAtomicVarSnapshot() {
    cm_stack_check(512);
    struct {
        void* path;
        CmVar value;
        CmStr scratch;
    } f = {nullptr, {}, {nullptr, 0}};
    const uint8_t roots[] = {0x19}; // path, value.ref, scratch.data
    void* frame = cm_frame_push(reinterpret_cast<uintptr_t>(&f), 6, roots);
    f.path = cm_alloc(sizeof(Node), &kNode);
    for (int lane = 0; lane < 2; ++lane) {
        f.value = {CM_VAR_I32, 1, nullptr};
        cm_atomic_begin();
        CHECK(cm_atomic_load_path(&f.path, &kThrowLoc) == f.path);
        cm_atomic_target_scalar(&f.value, sizeof(CmVar));
        CmVar changed = lane == 0 ? CmVar{CM_VAR_I64, 1, nullptr} : CmVar{CM_VAR_I32, 2, nullptr};
        cm_shared_write(&f.value, &changed, sizeof(CmVar), 3, &kThrowLoc);
        CHECK(cm_atomic_enter(&kThrowLoc) == 0);
    }
    cm_str_from_i64(&f.scratch, 12345);
    f.value = {CM_VAR_STRING, 5, const_cast<uint8_t*>(f.scratch.data)};
    f.scratch = {nullptr, 0};
    const uint8_t* old = static_cast<const uint8_t*>(f.value.ref); // deliberately not a frame root
    cm_atomic_begin();
    CHECK(cm_atomic_load_path(&f.path, &kThrowLoc) == f.path);
    cm_atomic_target_scalar(&f.value, sizeof(CmVar));
    cm_str_from_i64(&f.scratch, 67890);
    CmVar changed = {CM_VAR_STRING, 5, const_cast<uint8_t*>(f.scratch.data)};
    cm_shared_write(&f.value, &changed, sizeof(CmVar), 3, &kThrowLoc);
    f.scratch = {nullptr, 0};
    cm_gc_collect(); // old is retained only by the admission snapshot
    CHECK(cm_str_eq(old, 5, reinterpret_cast<const uint8_t*>("12345"), 5));
    CHECK(cm_atomic_enter(&kThrowLoc) == 0); // same tag and length; only reference changed
    cm_atomic_begin();
    cm_atomic_target_scalar(&f.value, sizeof(CmVar));
    CmVar scalar = {CM_VAR_I32, 9, nullptr};
    cm_shared_write(&f.value, &scalar, sizeof(CmVar), 3, &kThrowLoc);
    CHECK(cm_atomic_enter(&kThrowLoc) == 1); // direct-slot retry keeps its queue position
    cm_atomic_leave();
    cm_frame_pop(frame);
}

// 单链表 + 频繁 GC：只有帧内被标记的槽能保住节点。
int64_t buildAndSum(int n) {
    cm_stack_check(256);
    struct {
        void* head;
        void* tmp;
    } f = {nullptr, nullptr};
    void* frame = cm_frame_push(reinterpret_cast<uintptr_t>(&f), 2, kTwoRefs);
    for (int i = 0; i < n; ++i) {
        f.tmp = cm_alloc(sizeof(Node), &kNode);
        Node* node = static_cast<Node*>(f.tmp);
        node->value = i;
        cm_store_ref(reinterpret_cast<void**>(&node->next), f.head);
        f.head = f.tmp;
        f.tmp = nullptr;
        if (i % 100 == 0) cm_gc_collect();
    }
    cm_gc_collect();
    int64_t sum = 0;
    int count = 0;
    for (Node* p = static_cast<Node*>(f.head); p; p = p->next) {
        sum += p->value;
        ++count;
    }
    CHECK(count == n);
    cm_frame_pop(frame);
    return sum;
}

// 深递归：栈从 2KB 起步，必须多次增长；帧内引用在增长和 GC 后保持有效。
int64_t deep(int64_t n) {
    cm_stack_check(256);
    struct {
        void* obj;
        int64_t pad[8];
    } f = {nullptr, {0}};
    void* frame = cm_frame_push(reinterpret_cast<uintptr_t>(&f), 1, kOneRef);
    f.obj = cm_alloc(sizeof(Node), &kNode);
    static_cast<Node*>(f.obj)->value = n;
    int64_t below = n == 0 ? 0 : deep(n - 1);
    CHECK(static_cast<Node*>(f.obj)->value == n);
    if (n % 500 == 0) cm_gc_collect();
    cm_frame_pop(frame);
    return below + n;
}

struct Job {
    int64_t result;
};

void jobBody(void* arg) {
    cm_stack_check(128);
    Job* job = static_cast<Job*>(arg);
    int64_t sum = 0;
    for (int i = 0; i < 1000; ++i) {
        sum += i;
        if (i % 100 == 0) cm_safepoint();
    }
    job->result = sum;
}

void testTasks() {
    cm_stack_check(256);
    struct {
        void* jobs[4];
    } f = {{nullptr, nullptr, nullptr, nullptr}};
    void* frame = cm_frame_push(reinterpret_cast<uintptr_t>(&f), 4, kFourRefs);
    void* tasks[4];
    for (int i = 0; i < 4; ++i) {
        f.jobs[i] = cm_alloc(sizeof(Job), nullptr);
        tasks[i] = cm_go(jobBody, f.jobs[i]);
    }
    for (int i = 0; i < 4; ++i) {
        CHECK(cm_await(tasks[i]) == 0);
        CHECK(static_cast<Job*>(f.jobs[i])->result == 499500);
        cm_task_release(tasks[i]);
    }
    cm_gc_collect();
    cm_frame_pop(frame);
}

void testExceptions() {
    cm_stack_check(128);
    struct {
        void* exc;
    } f = {nullptr};
    void* frame = cm_frame_push(reinterpret_cast<uintptr_t>(&f), 1, kOneRef);
    f.exc = cm_alloc(sizeof(Node), &kNode);
    CHECK(cm_exc_pending() == nullptr);
    cm_throw(f.exc, &kThrowLoc);
    CHECK(cm_exc_pending() == f.exc);
    cm_exc_trace(&kThrowLoc);
    // 展开期间运行 defer：先取出，放进被标记的槽，之后恢复。
    void* taken = cm_exc_take();
    CHECK(taken == f.exc);
    CHECK(cm_exc_pending() == nullptr);
    cm_gc_collect();
    cm_exc_restore(taken);
    CHECK(cm_exc_pending() == f.exc);
    // catch：取出后待处理槽清空。
    CHECK(cm_exc_take() == f.exc);
    CHECK(cm_exc_pending() == nullptr);
    cm_frame_pop(frame);
}

void testStrings() {
    cm_stack_check(256);
    CmStr a = {reinterpret_cast<const uint8_t*>("hello, "), 7};
    CmStr b = {reinterpret_cast<const uint8_t*>("world"), 5};
    CmStr c = {nullptr, 0};
    cm_str_concat(&c, a.data, a.length, b.data, b.length);
    CHECK(c.length == 12);
    CHECK(cm_str_eq(c.data, c.length, reinterpret_cast<const uint8_t*>("hello, world"), 12));
    CmStr n = {nullptr, 0};
    cm_str_from_i64(&n, -1234);
    CHECK(n.length == 5);
    CHECK(cm_str_eq(n.data, n.length, reinterpret_cast<const uint8_t*>("-1234"), 5));
}

const uint8_t* bytes(const char* text) { return reinterpret_cast<const uint8_t*>(text); }

// 取走最近一次读取的文本并和 expected 比较。
bool takeEquals(int64_t handle, const char* expected) {
    CmStr text = {nullptr, 0};
    cm_io_take(&text, handle);
    size_t n = std::strlen(expected);
    return text.length == static_cast<int64_t>(n) && (n == 0 || std::memcmp(text.data, expected, n) == 0);
}

void testIo() {
    cm_stack_check(512);
    // ctest -j 会并发运行 runtime_cabi/runtime_cabi_workers_*：文件名必须按进程隔离。
    char pathBuffer[64];
    std::snprintf(pathBuffer, sizeof pathBuffer, "cabi_io_test_%ld.txt", static_cast<long>(::getpid()));
    const char* path = pathBuffer;
    int64_t w = cm_io_open(bytes(path), std::strlen(path), bytes("w"), 1);
    CHECK(w >= 3);
    CHECK(cm_io_write(w, bytes("one\ntwo\r\n\nlast"), 14) == 14);
    CHECK(cm_io_close(w) == 0);
    CHECK(cm_io_close(w) == -EBADF);
    CHECK(cm_io_write(w, bytes("x"), 1) == -EBADF);

    int64_t r = cm_io_open(bytes(path), std::strlen(path), bytes("r"), 1);
    CHECK(r >= 3);
    CHECK(cm_io_eof(r) == 0);
    CHECK(cm_io_read_line(r) == 1 && takeEquals(r, "one"));
    CHECK(cm_io_read_line(r) == 1 && takeEquals(r, "two"));
    CHECK(cm_io_read_line(r) == 1 && takeEquals(r, ""));
    CHECK(cm_io_read_line(r) == 1 && takeEquals(r, "last"));
    CHECK(cm_io_eof(r) == 1);
    CHECK(cm_io_read_line(r) == 0);
    CHECK(cm_io_seek(r, 4, 0) == 4);
    CHECK(cm_io_eof(r) == 0);
    CHECK(cm_io_read(r, 3) == 3 && takeEquals(r, "two"));
    CHECK(cm_io_seek(r, 0, 1) == 7);
    CHECK(cm_io_seek(r, 0, 2) == 14);
    CHECK(cm_io_read_all(r) == 0);
    CHECK(cm_io_seek(r, 0, 0) == 0);
    CHECK(cm_io_read_all(r) == 14 && takeEquals(r, "one\ntwo\r\n\nlast"));
    CHECK(cm_io_seek(r, -1, 0) == -EINVAL);
    CHECK(cm_io_seek(r, 0, 9) == -EINVAL);
    CHECK(cm_io_close(r) == 0);

    CHECK(cm_io_exists(bytes(path), std::strlen(path)) == 1);
    CHECK(cm_io_remove(bytes(path), std::strlen(path)) == 0);
    CHECK(cm_io_exists(bytes(path), std::strlen(path)) == 0);
    CHECK(cm_io_remove(bytes(path), std::strlen(path)) == -ENOENT);
    CHECK(cm_io_open(bytes(path), std::strlen(path), bytes("r"), 1) == -ENOENT);
    CHECK(cm_io_open(bytes(path), std::strlen(path), bytes("q"), 1) == -EINVAL);
    CHECK(cm_io_open(bytes(""), 0, bytes("r"), 1) == -EINVAL);
    CHECK(cm_io_read(1234, 1) == -EBADF);

    CmStr message = {nullptr, 0};
    cm_io_strerror(&message, -ENOENT);
    CHECK(message.length > 0);

    // 标准流：只验证写 stdout 经过 stdio 缓冲，句柄 1 不可关闭。
    CHECK(cm_io_write(1, bytes("[stdout]"), 8) == 8);
    CHECK(cm_io_flush(1) == 0);
    CHECK(cm_io_close(1) == 0);
    cm_print_nl();
}

int64_t g_sleepResult = 1;
void sleeper(void*) {
    cm_stack_check(128);
    g_sleepResult = cm_io_sleep(60 * 1000);
}

int64_t g_readResult = 1;
int64_t g_fifo = -1;
void fifoReader(void*) {
    cm_stack_check(128);
    g_readResult = cm_io_read_line(g_fifo);
}

// 被取消的任务在 sleep / 读 FIFO 的等待处展开，以取消状态结束；不会被当作 IO 错误。
void testIoCancel() {
    cm_stack_check(512);
    void* task = cm_go(sleeper, nullptr);
    cm_io_sleep(50);                       // 让任务先挂起
    cm_task_cancel(task);
    CHECK(cm_await(task) == 1);
    CHECK(g_sleepResult == -ECANCELED);
    void* cancelled = cm_exc_take();
    CHECK(cancelled != nullptr);
    CHECK(cm_catch_match(cancelled, nullptr) == 0);
    cm_task_release(task);

#if !defined(_WIN32)
    // Windows 无 POSIX FIFO；睡眠取消路径已覆盖取消展开。
    const char* fifo = "cabi_io_fifo";
    ::unlink(fifo);
    CHECK(::mkfifo(fifo, 0600) == 0);
    g_fifo = cm_io_open(bytes(fifo), std::strlen(fifo), bytes("r+"), 2);   // O_RDWR：打开不会阻塞
    CHECK(g_fifo >= 3);
    task = cm_go(fifoReader, nullptr);
    cm_io_sleep(50);
    cm_task_cancel(task);
    CHECK(cm_await(task) == 1);
    CHECK(g_readResult == -ECANCELED);
    CHECK(cm_exc_take() != nullptr);
    cm_task_release(task);
    // 取消之后流仍然可用：写入一行，再读回。
    CHECK(cm_io_write(g_fifo, bytes("again\n"), 6) == 6);
    CHECK(cm_io_read_line(g_fifo) == 1 && takeEquals(g_fifo, "again"));
    CHECK(cm_io_close(g_fifo) == 0);
    ::unlink(fifo);
#else
    (void)fifoReader;
    (void)g_fifo;
    (void)g_readResult;
#endif
}

} // 结束匿名命名空间

extern "C" int cm_main(void) {
    CHECK(buildAndSum(2000) == 1999000);
    CHECK(deep(4000) == 8002000);
    testAtomicVarSnapshot();
    testTasks();
    testExceptions();
    testStrings();
    testIo();
    testIoCancel();
    cm_print_str(reinterpret_cast<const uint8_t*>("cabi ok"), 7);
    cm_print_nl();
    return 0;
}

// CompileSession.h：编译会话的单实例守卫。
//
// 前端状态是**进程级单例**：Lexer 的源文件定位表、名字与类型的驻留表、
// 语义分析的绑定栈、Helper::pkg、诊断的警告开关都按「整个进程只做一次编译」
// 设计。同一进程内并发（或嵌套）编译会同时写这些表，症状是随机崩溃、
// 错位的文件名/行号、类型不再唯一化等难以定位的故障。
//
// 这个守卫把误用变成一条明确的诊断：第二个会话申请会立即抛 std::runtime_error，
// 而不是让两个线程静默写坏同一份状态。
//
// 需要并行编译时：为每个任务启动独立进程（命令行入口就是这样做的），
// 或先把上述状态收敛进会话对象后再放开并发。
#ifndef parse_CompileSession_h
#define parse_CompileSession_h

#include <atomic>
#include <stdexcept>

class CompileSession {
public:
    CompileSession() {
        if (busy().exchange(true, std::memory_order_acq_rel)) {
            throw std::runtime_error(
                "同一进程内不支持并发或嵌套编译。\n"
                "  原因: 前端状态（源文件定位表、名字/类型驻留、绑定栈）是进程级单例。\n"
                "  处理: 一次只运行一个编译会话；需要并行编译时为每个任务启动独立进程。");
        }
        active_ = true;
    }
    ~CompileSession() {
        if (active_) busy().store(false, std::memory_order_release);
    }
    CompileSession(const CompileSession&) = delete;
    CompileSession& operator=(const CompileSession&) = delete;

private:
    static std::atomic<bool>& busy() {
        static std::atomic<bool> flag{false};
        return flag;
    }
    // 构造抛异常时本对象不会析构，所以只有成功拿到会话才置 true。
    bool active_ = false;
};

#endif // 结束条件编译：parse_CompileSession_h。

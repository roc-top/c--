// 内核事件多路复用：macOS/BSD 用 kqueue，Linux 用 epoll。
// 套接字在创建时以边沿触发一次性登记读写并绑定 PollDesc* 指针；
// 收割直接写入调用方的栈数组，无红黑树分配、无逐次增删系统调用。
// 空闲等待由唯一竞选出的工作线程阻塞执行，通过 EVFILT_USER / eventfd 合并唤醒。
#ifndef runtime_EventPoller_h
#define runtime_EventPoller_h

#include <poll.h>
#include <fcntl.h>

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <stdexcept>

#if defined(__linux__)
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>
#else
#include <sys/event.h>
#include <sys/time.h>
#include <unistd.h>
#endif

namespace runtime {

struct PollEvent {
    void* token;
    short revents;
};

class EventPoller {
public:
    EventPoller() {
#if defined(__linux__)
        fd_ = ::epoll_create1(EPOLL_CLOEXEC);
        if (fd_ < 0) throw std::runtime_error("event poller unavailable");
        wakeFd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (wakeFd_ < 0) {
            ::close(fd_);
            fd_ = -1;
            throw std::runtime_error("eventfd unavailable");
        }
        struct epoll_event ev{};
        ev.events = EPOLLIN | EPOLLET;
        ev.data.ptr = nullptr;
        if (::epoll_ctl(fd_, EPOLL_CTL_ADD, wakeFd_, &ev) != 0) {
            ::close(wakeFd_);
            ::close(fd_);
            wakeFd_ = -1;
            fd_ = -1;
            throw std::runtime_error("epoll wake setup failed");
        }
#else
        fd_ = ::kqueue();
        if (fd_ < 0) throw std::runtime_error("event poller unavailable");
        ::fcntl(fd_, F_SETFD, FD_CLOEXEC);
        struct kevent ev;
        EV_SET(&ev, 0, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
        struct timespec zero = {0, 0};
        if (::kevent(fd_, &ev, 1, nullptr, 0, &zero) < 0) {
            ::close(fd_);
            fd_ = -1;
            throw std::runtime_error("kqueue wake setup failed");
        }
#endif
    }

    ~EventPoller() {
#if defined(__linux__)
        if (wakeFd_ >= 0) ::close(wakeFd_);
#endif
        if (fd_ >= 0) ::close(fd_);
    }

    EventPoller(const EventPoller&) = delete;
    EventPoller& operator=(const EventPoller&) = delete;

    // 边沿触发登记 fd 的读/写事件并关联 token（不能为 nullptr）。
    // 成功返回 0，失败返回正的 errno（例如 EBADF）。
    int add(int fd, short events, void* token) {
        if (fd < 0) return EBADF;
#if defined(__linux__)
        struct epoll_event ev{};
        ev.events = EPOLLET;
        if (events & POLLIN) ev.events |= EPOLLIN | EPOLLRDHUP;
        if (events & POLLOUT) ev.events |= EPOLLOUT;
        ev.data.ptr = token;
        if (::epoll_ctl(fd_, EPOLL_CTL_ADD, fd, &ev) == 0) return 0;
        if (errno == EEXIST) {
            if (::epoll_ctl(fd_, EPOLL_CTL_MOD, fd, &ev) == 0) return 0;
        }
        return errno ? errno : EIO;
#else
        struct kevent changes[2];
        struct kevent receipts[2];
        int count = 0;
        if (events & POLLIN)
            EV_SET(&changes[count++], fd, EVFILT_READ, EV_ADD | EV_ENABLE | EV_CLEAR | EV_RECEIPT, 0, 0, token);
        if (events & POLLOUT)
            EV_SET(&changes[count++], fd, EVFILT_WRITE, EV_ADD | EV_ENABLE | EV_CLEAR | EV_RECEIPT, 0, 0, token);
        if (count == 0) return 0;
        struct timespec zero = {0, 0};
        int n = ::kevent(fd_, changes, count, receipts, count, &zero);
        if (n < 0) return errno ? errno : EIO;
        int err = 0;
        for (int i = 0; i < n; ++i) {
            if ((receipts[i].flags & EV_ERROR) && receipts[i].data != 0) {
                if (err == 0) err = static_cast<int>(receipts[i].data);
            }
        }
        return err;
#endif
    }

    // 在关闭 fd 前从内核注销其登记。忽略未登记或已关闭错误。
    void remove(int fd, short events) {
        if (fd < 0) return;
#if defined(__linux__)
        (void)events;
        ::epoll_ctl(fd_, EPOLL_CTL_DEL, fd, nullptr);
#else
        struct kevent changes[2];
        struct kevent receipts[2];
        int count = 0;
        if (events & POLLIN)
            EV_SET(&changes[count++], fd, EVFILT_READ, EV_DELETE | EV_RECEIPT, 0, 0, nullptr);
        if (events & POLLOUT)
            EV_SET(&changes[count++], fd, EVFILT_WRITE, EV_DELETE | EV_RECEIPT, 0, 0, nullptr);
        if (count == 0) return;
        struct timespec zero = {0, 0};
        ::kevent(fd_, changes, count, receipts, count, &zero);
#endif
    }

    // 准备进入阻塞等待前复位逻辑唤醒标志（由调用方在调度器锁内调用）。
    void clearWake() {
        wakeSignaled_.store(false, std::memory_order_seq_cst);
    }

    // 打断正在阻塞（或即将进入阻塞）的 poll()。
    // wakeSignaled_ 防止非阻塞收割线程提前吃掉内核通知后阻塞等待者永久休眠；
    // kernelArmed_ 将多次并发唤醒合并为单次内核调用。
    void breakWait() {
        wakeSignaled_.store(true, std::memory_order_seq_cst);
        if (kernelArmed_.exchange(true, std::memory_order_acq_rel)) return;
#if defined(__linux__)
        uint64_t one = 1;
        ssize_t w = ::write(wakeFd_, &one, sizeof(one));
        (void)w;
#else
        struct kevent ev;
        EV_SET(&ev, 0, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
        struct timespec zero = {0, 0};
        ::kevent(fd_, &ev, 1, nullptr, 0, &zero);
#endif
    }

    // 收割就绪事件写入调用方栈缓冲 out[0..cap)。
    // timeoutMs < 0 无限阻塞，== 0 非阻塞立即返回，> 0 最多等待指定毫秒。
    int poll(int timeoutMs, PollEvent* out, size_t cap) {
        constexpr size_t kMaxBatch = 128;
        if (cap > kMaxBatch) cap = kMaxBatch;
        if (cap == 0) return 0;
        if (timeoutMs != 0 && wakeSignaled_.load(std::memory_order_seq_cst))
            timeoutMs = 0;
#if defined(__linux__)
        struct epoll_event events[kMaxBatch];
        int n = ::epoll_wait(fd_, events, static_cast<int>(cap), timeoutMs);
        if (n < 0) {
            if (errno == EINTR) return 0;
            throw std::runtime_error("epoll_wait failed");
        }
        int count = 0;
        for (int i = 0; i < n; ++i) {
            if (events[i].data.ptr == nullptr) {
                // 必须先排空 eventfd，再清除 kernelArmed_。反过来的话，生产者在两步之间
                // 抢到“未武装”并写入 eventfd，这次写入会被随后的排空吞掉，而 kernelArmed_
                // 却停在 true：之后所有 breakWait 都被合并掉，阻塞中的 epoll_wait(-1) 永不返回。
                // 先排空再清除时，在清除前到达的生产者会因看到“已武装”而不写入，
                // 但调用方在 poll 返回后总会重新检查队列，不会漏掉其入队的工作。
                uint64_t sink = 0;
                while (::read(wakeFd_, &sink, sizeof(sink)) > 0) {}
                kernelArmed_.store(false, std::memory_order_seq_cst);
                continue;
            }
            short rev = 0;
            if (events[i].events & (EPOLLIN | EPOLLRDHUP)) rev |= POLLIN;
            if (events[i].events & EPOLLOUT) rev |= POLLOUT;
            if (events[i].events & EPOLLERR) rev |= POLLERR;
            if (events[i].events & EPOLLHUP) rev |= POLLHUP;
            out[count++] = PollEvent{events[i].data.ptr, rev};
        }
        return count;
#else
        struct kevent events[kMaxBatch];
        struct timespec ts;
        struct timespec* tsPtr = nullptr;
        if (timeoutMs >= 0) {
            ts.tv_sec = timeoutMs / 1000;
            ts.tv_nsec = static_cast<long>(timeoutMs % 1000) * 1000000L;
            tsPtr = &ts;
        }
        int n = ::kevent(fd_, nullptr, 0, events, static_cast<int>(cap), tsPtr);
        if (n < 0) {
            if (errno == EINTR) return 0;
            throw std::runtime_error("kevent wait failed");
        }
        int count = 0;
        for (int i = 0; i < n; ++i) {
            if (events[i].filter == EVFILT_USER || events[i].udata == nullptr) {
                kernelArmed_.store(false, std::memory_order_seq_cst);
                continue;
            }
            short rev = 0;
            if (events[i].filter == EVFILT_READ) {
                rev |= POLLIN;
                if (events[i].flags & EV_EOF) rev |= POLLHUP;
            } else if (events[i].filter == EVFILT_WRITE) {
                rev |= POLLOUT;
                if (events[i].flags & EV_EOF) rev |= POLLHUP;
            }
            if (events[i].flags & EV_ERROR) {
                rev |= POLLERR;
                if (events[i].data == EBADF) rev |= POLLNVAL;
            }
            out[count++] = PollEvent{events[i].udata, rev};
        }
        return count;
#endif
    }

private:
    int fd_ = -1;
#if defined(__linux__)
    int wakeFd_ = -1;
#endif
    std::atomic<bool> wakeSignaled_{false};
    std::atomic<bool> kernelArmed_{false};
};

} // runtime 命名空间结束

#endif // runtime_EventPoller_h

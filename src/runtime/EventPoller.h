// 内核事件多路复用：macOS/BSD 用 kqueue，Linux 用 epoll，Windows 用 WSAPoll。
// 套接字在创建时以边沿触发一次性登记读写并绑定 PollDesc* 指针；
// 收割直接写入调用方的栈数组，无红黑树分配、无逐次增删系统调用。
// 空闲等待由唯一竞选出的工作线程阻塞执行，通过 EVFILT_USER / eventfd / 唤醒套接字合并唤醒。
#ifndef runtime_EventPoller_h
#define runtime_EventPoller_h

#include "Platform.h"

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <stdexcept>
#include <vector>

#if defined(_WIN32)
#elif defined(__linux__)
#include <sys/epoll.h>
#include <sys/eventfd.h>
#else
#include <sys/event.h>
#include <sys/time.h>
#endif

namespace runtime {

struct PollEvent {
    void* token;
    short revents;
};

class EventPoller {
public:
    EventPoller() {
#if defined(_WIN32)
        platform::ensureWinsock();
        wakeSend_ = INVALID_SOCKET;
        wakeRecv_ = INVALID_SOCKET;
        const char* stage = "unknown";
        int error = 0;
        if (!makeWakePair(wakeSend_, wakeRecv_, stage, error))
            throw std::runtime_error(std::string("event poller wake pair unavailable: ") +
                                     stage + " WSA=" + std::to_string(error));
        platform::setNonBlocking(static_cast<int>(wakeRecv_));
        platform::setNonBlocking(static_cast<int>(wakeSend_));
#elif defined(__linux__)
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
#if defined(_WIN32)
        platform::closeSocketAbortively(wakeSend_);
        platform::closeSocketAbortively(wakeRecv_);
#elif defined(__linux__)
        if (wakeFd_ >= 0) ::close(wakeFd_);
        if (fd_ >= 0) ::close(fd_);
#else
        if (fd_ >= 0) ::close(fd_);
#endif
    }

    EventPoller(const EventPoller&) = delete;
    EventPoller& operator=(const EventPoller&) = delete;

    // 边沿触发登记 fd 的读/写事件并关联 token（不能为 nullptr）。
    // 成功返回 0，失败返回正的 errno（例如 EBADF）。
    int add(int fd, short events, void* token) {
        if (fd < 0) return EBADF;
#if defined(_WIN32)
        {
            std::lock_guard<std::mutex> lock(mu_);
            for (auto& e : entries_) {
                if (e.fd == fd) {
                    e.events = events;
                    e.token = token;
                    return 0;
                }
            }
            entries_.push_back(Entry{fd, events, token});
        }
        // WSAPoll 用调用时的 entries_ 快照作参数：阻塞等待期间新增的 fd 不在本次
        // 快照里，其事件要到下一次收割才可见。必须打断当前等待让循环重建集合，
        // 否则新 fd（如非阻塞 connect 的套接字）的就绪事件可能永远无人观察。
        breakWait();
        return 0;
#elif defined(__linux__)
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
#if defined(_WIN32)
        (void)events;
        std::lock_guard<std::mutex> lock(mu_);
        for (size_t i = 0; i < entries_.size(); ++i) {
            if (entries_[i].fd == fd) {
                entries_[i] = entries_.back();
                entries_.pop_back();
                return;
            }
        }
#elif defined(__linux__)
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
    void breakWait() {
        wakeSignaled_.store(true, std::memory_order_seq_cst);
        if (kernelArmed_.exchange(true, std::memory_order_acq_rel)) return;
#if defined(_WIN32)
        char b = 1;
        ::send(wakeSend_, &b, 1, 0);
#elif defined(__linux__)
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
#if defined(_WIN32)
        std::vector<pollfd> pfds;
        std::vector<void*> tokens;
        {
            std::lock_guard<std::mutex> lock(mu_);
            pfds.reserve(entries_.size() + 1);
            tokens.reserve(entries_.size() + 1);
            pollfd wake{};
            wake.fd = wakeRecv_;
            wake.events = POLLIN;
            wake.revents = 0;
            pfds.push_back(wake);
            tokens.push_back(nullptr);
            for (const auto& e : entries_) {
                pollfd p{};
                p.fd = static_cast<SOCKET>(e.fd);
                p.events = 0;
                if (e.events & POLLIN) p.events = static_cast<short>(p.events | POLLIN);
                if (e.events & POLLOUT) p.events = static_cast<short>(p.events | POLLOUT);
                p.revents = 0;
                pfds.push_back(p);
                tokens.push_back(e.token);
            }
        }
        int n = platform::poll(pfds.data(), static_cast<unsigned long>(pfds.size()), timeoutMs);
        {
            static const bool trace = [] {
                const char* v = std::getenv("CMINUS_NET_TRACE");
                return v && v[0] && v[0] != '0';
            }();
            if (trace) {
                std::fprintf(stderr, "[poller] wsapoll nfd=%zu timeout=%d n=%d\n", pfds.size(), timeoutMs, n);
                for (size_t i = 0; i < pfds.size(); ++i)
                    std::fprintf(stderr, "[poller]   fd=%lld want=%04x rev=%04x\n",
                                 static_cast<long long>(pfds[i].fd),
                                 static_cast<unsigned>(pfds[i].events),
                                 static_cast<unsigned>(pfds[i].revents));
                std::fflush(stderr);
            }
        }
        if (n < 0) {
            // 登记表与 closesocket 之间的竞态：WSAPoll 对已关闭套接字返回 WSAEINVAL/ENOTSOCK。
            if (errno == EINTR || errno == EINVAL || errno == ENOTSOCK) return 0;
            throw std::runtime_error("WSAPoll failed");
        }
        int count = 0;
        for (size_t i = 0; i < pfds.size() && count < static_cast<int>(cap); ++i) {
            if (pfds[i].revents == 0) continue;
            if (tokens[i] == nullptr) {
                char sink[64];
                while (::recv(wakeRecv_, sink, sizeof(sink), 0) > 0) {}
                kernelArmed_.store(false, std::memory_order_seq_cst);
                continue;
            }
            short rev = pfds[i].revents;
            // WSAPoll 边沿语义弱于 epoll ET；调用方仍靠 ready 标志过滤。
            out[count++] = PollEvent{tokens[i], rev};
        }
        return count;
#elif defined(__linux__)
        struct epoll_event events[kMaxBatch];
        int n = ::epoll_wait(fd_, events, static_cast<int>(cap), timeoutMs);
        if (n < 0) {
            if (errno == EINTR) return 0;
            throw std::runtime_error("epoll_wait failed");
        }
        int count = 0;
        for (int i = 0; i < n; ++i) {
            if (events[i].data.ptr == nullptr) {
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
#if defined(_WIN32)
    struct Entry {
        int fd;
        short events;
        void* token;
    };

    static bool makeWakePair(SOCKET& sendSock, SOCKET& recvSock,
                             const char*& stage, int& error) {
        SOCKET listener = INVALID_SOCKET, client = INVALID_SOCKET, accepted = INVALID_SOCKET;
        auto fail = [&](const char* operation) {
            stage = operation;
            error = ::WSAGetLastError(); // Capture before cleanup changes it.
            if (listener != INVALID_SOCKET) ::closesocket(listener);
            platform::closeSocketAbortively(client);
            platform::closeSocketAbortively(accepted);
            return false;
        };
        listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listener == INVALID_SOCKET) return fail("socket(listener)");
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (::bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0)
            return fail("bind");
        int alen = sizeof(addr);
        if (::getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &alen) != 0)
            return fail("getsockname");
        if (::listen(listener, 1) != 0) return fail("listen");
        client = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (client == INVALID_SOCKET) return fail("socket(client)");
        if (::connect(client, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0)
            return fail("connect");
        accepted = ::accept(listener, nullptr, nullptr);
        if (accepted == INVALID_SOCKET) return fail("accept");
        ::closesocket(listener);
        sendSock = client;
        recvSock = accepted;
        return true;
    }

    SOCKET wakeSend_ = INVALID_SOCKET;
    SOCKET wakeRecv_ = INVALID_SOCKET;
    std::mutex mu_;
    std::vector<Entry> entries_;
#elif defined(__linux__)
    int fd_ = -1;
    int wakeFd_ = -1;
#else
    int fd_ = -1;
#endif
    std::atomic<bool> wakeSignaled_{false};
    std::atomic<bool> kernelArmed_{false};
};

} // runtime 命名空间结束

#endif // 结束条件编译：runtime_EventPoller_h。

// 运行时宿主平台差异：POSIX（macOS/Linux）与 Windows（MinGW UCRT）。
#pragma once

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <stdexcept>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#include <malloc.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <pthread.h>
#include <string>

#ifndef POLLRDHUP
#define POLLRDHUP 0x2000
#endif

#ifndef PROT_NONE
#define PROT_NONE 0
#endif
#ifndef PROT_READ
#define PROT_READ 1
#endif
#ifndef PROT_WRITE
#define PROT_WRITE 2
#endif

#ifndef SHUT_RD
#define SHUT_RD SD_RECEIVE
#endif
#ifndef SHUT_WR
#define SHUT_WR SD_SEND
#endif
#ifndef SHUT_RDWR
#define SHUT_RDWR SD_BOTH
#endif

#ifndef _SC_PAGESIZE
#define _SC_PAGESIZE 1
#endif

namespace runtime {
namespace platform {

inline void ensureWinsock() {
    static int ready = [] {
        WSADATA data{};
        return ::WSAStartup(MAKEWORD(2, 2), &data) == 0 ? 1 : -1;
    }();
    if (ready < 0) throw std::runtime_error("WSAStartup failed");
}

// Only for private wake channels / fully consumed test connections. Never use
// this for a user stream whose peer still expects queued data or graceful EOF.
inline void closeSocketAbortively(SOCKET socket) {
    if (socket == INVALID_SOCKET) return;
    linger reset{1, 0};
    if (::setsockopt(socket, SOL_SOCKET, SO_LINGER,
                     reinterpret_cast<const char*>(&reset), sizeof(reset)) != 0)
        std::fprintf(stderr, "SO_LINGER reset failed: WSA=%d\n", ::WSAGetLastError());
    ::closesocket(socket);
}

// C++ 异常 / chkstk 读 TEB 的 StackBase/StackLimit/DeallocationStack。
// 切到自定义栈时必须一并改写，否则 RtlRaiseException→.chkstk 会按错误边界探测。
// DeallocationStack 在 x64 与 ARM64 的 TEB 中均为固定偏移 0x1478（Win10/11）。
enum : uintptr_t { kTebDeallocationStack = 0x1478 };

inline void* tibDeallocationStack() {
    return *reinterpret_cast<void**>(reinterpret_cast<unsigned char*>(::NtCurrentTeb()) + kTebDeallocationStack);
}

inline void setTibDeallocationStack(void* dealloc) {
    *reinterpret_cast<void**>(reinterpret_cast<unsigned char*>(::NtCurrentTeb()) + kTebDeallocationStack) = dealloc;
}

inline void tibStackBounds(void** base, void** limit, void** dealloc = nullptr) {
    auto* tib = reinterpret_cast<NT_TIB*>(::NtCurrentTeb());
    if (base) *base = tib->StackBase;
    if (limit) *limit = tib->StackLimit;
    if (dealloc) *dealloc = tibDeallocationStack();
}

inline void setTibStackBounds(void* base, void* limit, void* dealloc = nullptr) {
    auto* tib = reinterpret_cast<NT_TIB*>(::NtCurrentTeb());
    tib->StackBase = base;
    tib->StackLimit = limit;
    if (dealloc) setTibDeallocationStack(dealloc);
}

inline int mapWsaError(int wsa = ::WSAGetLastError()) {
    switch (wsa) {
    case WSAEINTR: return EINTR;
    case WSAEWOULDBLOCK: return EAGAIN;
    case WSAEINPROGRESS: return EINPROGRESS;
    case WSAEALREADY: return EALREADY;
    case WSAECONNABORTED: return ECONNABORTED;
    case WSAECONNRESET: return ECONNRESET;
    case WSAETIMEDOUT: return ETIMEDOUT;
    case WSAECONNREFUSED: return ECONNREFUSED;
    case WSAENOTSOCK: return ENOTSOCK;
    case WSAEINVAL: return EINVAL;
    case WSAEADDRINUSE: return EADDRINUSE;
    case WSAENETUNREACH: return ENETUNREACH;
    case WSAEHOSTUNREACH: return EHOSTUNREACH;
    case WSAEMFILE: return EMFILE;
    case WSAENOBUFS: return ENOBUFS;
    default: return wsa ? wsa : EIO;
    }
}

inline void setErrnoFromWsa(int wsa = ::WSAGetLastError()) {
    errno = mapWsaError(wsa);
}

inline long sysconf(int name) {
    if (name == _SC_PAGESIZE) {
        SYSTEM_INFO info{};
        ::GetSystemInfo(&info);
        return static_cast<long>(info.dwPageSize);
    }
    errno = EINVAL;
    return -1;
}

// VirtualAlloc 才能配合 VirtualProtect 做 PROT_NONE 保护页；CRT 对齐分配不行。
inline int posix_memalign(void** memptr, size_t alignment, size_t size) {
    if (!memptr || alignment == 0 || (alignment & (alignment - 1)) != 0) return EINVAL;
    SYSTEM_INFO info{};
    ::GetSystemInfo(&info);
    size_t page = info.dwPageSize ? static_cast<size_t>(info.dwPageSize) : 4096;
    size_t align = alignment < page ? page : alignment;
    size_t bytes = (size + align - 1) & ~(align - 1);
    void* p = ::VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!p) return ENOMEM;
    *memptr = p;
    return 0;
}

inline void freeAligned(void* p) {
    if (p) ::VirtualFree(p, 0, MEM_RELEASE);
}

inline void* mapAnonymous(size_t bytes) {
    return ::VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
}

inline void unmapAnonymous(void* p, size_t) {
    if (p) ::VirtualFree(p, 0, MEM_RELEASE);
}

// 语言栈的预留/提交分离：一次性预留上限大小的地址空间，只提交真正用到的部分。
// 提交/撤销提交都保持地址不变，栈因此不需要搬迁。
inline void* reserveStackMemory(size_t bytes) {
    return ::VirtualAlloc(nullptr, bytes, MEM_RESERVE, PAGE_NOACCESS);
}

inline bool commitStackMemory(void* p, size_t bytes) {
    if (!p || !bytes) return true;
    return ::VirtualAlloc(p, bytes, MEM_COMMIT, PAGE_READWRITE) != nullptr;
}

inline void decommitStackMemory(void* p, size_t bytes) {
    if (p && bytes) ::VirtualFree(p, bytes, MEM_DECOMMIT);
}

inline void releaseStackMemory(void* p, size_t) {
    if (p) ::VirtualFree(p, 0, MEM_RELEASE);
}

inline int mprotect(void* addr, size_t len, int prot) {
    DWORD fl = PAGE_NOACCESS;
    if (prot == PROT_NONE) fl = PAGE_NOACCESS;
    else if ((prot & PROT_WRITE) != 0) fl = PAGE_READWRITE;
    else if ((prot & PROT_READ) != 0) fl = PAGE_READONLY;
    DWORD old = 0;
    if (!::VirtualProtect(addr, len, fl, &old)) {
        errno = EINVAL;
        return -1;
    }
    return 0;
}

inline int closeFd(int fd) {
    if (fd < 0) {
        errno = EBADF;
        return -1;
    }
    if (::closesocket(static_cast<SOCKET>(fd)) == 0) return 0;
    int wsa = ::WSAGetLastError();
    if (wsa == WSAENOTSOCK) return ::close(fd);
    setErrnoFromWsa(wsa);
    return -1;
}

inline int setNonBlocking(int fd) {
    ensureWinsock();
    u_long one = 1;
    if (::ioctlsocket(static_cast<SOCKET>(fd), FIONBIO, &one) != 0) {
        setErrnoFromWsa();
        return -1;
    }
    return 0;
}

inline int poll(pollfd* fds, unsigned long nfds, int timeoutMs) {
    ensureWinsock();
    int n = ::WSAPoll(reinterpret_cast<WSAPOLLFD*>(fds), static_cast<ULONG>(nfds), timeoutMs);
    if (n == SOCKET_ERROR) {
        setErrnoFromWsa();
        return -1;
    }
    return n;
}

// Winsock 的 pollfd::fd 是 64 位 SOCKET（x64 与 ARM64 均是），
// 由文件描述符 int 初始化必须显式转换，否则 clang 按窄化报错。
inline SOCKET pollFd(int fd) { return static_cast<SOCKET>(fd); }

inline int setsockoptInt(int fd, int level, int optname, int value) {
    int rc = ::setsockopt(static_cast<SOCKET>(fd), level, optname,
                          reinterpret_cast<const char*>(&value), sizeof(value));
    if (rc == SOCKET_ERROR) { setErrnoFromWsa(); return -1; }
    return 0;
}

inline int getsockoptInt(int fd, int level, int optname, int* value, socklen_t* len) {
    int rc = ::getsockopt(static_cast<SOCKET>(fd), level, optname,
                          reinterpret_cast<char*>(value), len);
    if (rc == SOCKET_ERROR) { setErrnoFromWsa(); return -1; }
    return 0;
}

// CRT 默认文本模式会把 \n 写成 \r\n；语言运行时统一按字节语义输出。
// 控制台默认 ACP（如 GBK）打中文时，stdin 会收到非 UTF-8 字节，严格读文本会
// EILSEQ→未捕获 IOError→窗口闪退；交互控制台一并切到 UTF-8。
inline void setStdioBinary() {
    static int once = [] {
        if (::GetFileType(reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(stdin)))) == FILE_TYPE_CHAR ||
            ::GetFileType(reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(stdout)))) == FILE_TYPE_CHAR ||
            ::GetFileType(reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(stderr)))) == FILE_TYPE_CHAR) {
            ::SetConsoleCP(CP_UTF8);
            ::SetConsoleOutputCP(CP_UTF8);
        }
        _setmode(_fileno(stdin), _O_BINARY);
        _setmode(_fileno(stdout), _O_BINARY);
        _setmode(_fileno(stderr), _O_BINARY);
        return 1;
    }();
    (void)once;
}

// Winsock 失败写 WSAGetLastError，不写 errno；下列包装统一映射到 errno。
inline int bindSocket(int fd, const sockaddr* addr, socklen_t len) {
    if (::bind(static_cast<SOCKET>(fd), addr, len) == SOCKET_ERROR) { setErrnoFromWsa(); return -1; }
    return 0;
}
inline int listenSocket(int fd, int backlog) {
    if (::listen(static_cast<SOCKET>(fd), backlog) == SOCKET_ERROR) { setErrnoFromWsa(); return -1; }
    return 0;
}
inline int connectSocket(int fd, const sockaddr* addr, socklen_t len) {
    if (::connect(static_cast<SOCKET>(fd), addr, len) == SOCKET_ERROR) { setErrnoFromWsa(); return -1; }
    return 0;
}
inline int acceptSocket(int fd, sockaddr* addr, socklen_t* len) {
    SOCKET s = ::accept(static_cast<SOCKET>(fd), addr, len);
    if (s == INVALID_SOCKET) { setErrnoFromWsa(); return -1; }
    return static_cast<int>(s);
}
inline int shutdownSocket(int fd, int how) {
    if (::shutdown(static_cast<SOCKET>(fd), how) == SOCKET_ERROR) { setErrnoFromWsa(); return -1; }
    return 0;
}
inline int getpeernameSocket(int fd, sockaddr* addr, socklen_t* len) {
    if (::getpeername(static_cast<SOCKET>(fd), addr, len) == SOCKET_ERROR) { setErrnoFromWsa(); return -1; }
    return 0;
}
inline int getsocknameSocket(int fd, sockaddr* addr, socklen_t* len) {
    if (::getsockname(static_cast<SOCKET>(fd), addr, len) == SOCKET_ERROR) { setErrnoFromWsa(); return -1; }
    return 0;
}
inline ssize_t recvSocket(int fd, void* buf, size_t len, int flags) {
    int n = ::recv(static_cast<SOCKET>(fd), static_cast<char*>(buf), static_cast<int>(len), flags);
    if (n == SOCKET_ERROR) { setErrnoFromWsa(); return -1; }
    return n;
}
inline ssize_t sendSocket(int fd, const void* buf, size_t len, int flags) {
    int n = ::send(static_cast<SOCKET>(fd), static_cast<const char*>(buf), static_cast<int>(len), flags);
    if (n == SOCKET_ERROR) { setErrnoFromWsa(); return -1; }
    return n;
}
inline ssize_t sendtoSocket(int fd, const void* buf, size_t len, int flags, const sockaddr* to, socklen_t tolen) {
    int n = ::sendto(static_cast<SOCKET>(fd), static_cast<const char*>(buf), static_cast<int>(len), flags, to, tolen);
    if (n == SOCKET_ERROR) { setErrnoFromWsa(); return -1; }
    return n;
}
inline ssize_t recvfromSocket(int fd, void* buf, size_t len, int flags, sockaddr* from, socklen_t* fromlen) {
    int n = ::recvfrom(static_cast<SOCKET>(fd), static_cast<char*>(buf), static_cast<int>(len), flags, from, fromlen);
    if (n == SOCKET_ERROR) { setErrnoFromWsa(); return -1; }
    return n;
}

// UTF-8 路径打开；带 FILE_SHARE_DELETE，使仍被打开的文件可 unlink（贴近 POSIX）。
inline int openFileUtf8(const char* path, int flags, int mode = 0666) {
    if (!path || !*path) {
        errno = EINVAL;
        return -1;
    }
    int wlen = ::MultiByteToWideChar(CP_UTF8, 0, path, -1, nullptr, 0);
    if (wlen <= 0) {
        errno = EINVAL;
        return -1;
    }
    std::wstring wpath(static_cast<size_t>(wlen), L'\0');
    if (::MultiByteToWideChar(CP_UTF8, 0, path, -1, &wpath[0], wlen) <= 0) {
        errno = EINVAL;
        return -1;
    }
    DWORD access = 0;
    if ((flags & O_RDWR) == O_RDWR) access = GENERIC_READ | GENERIC_WRITE;
    else if (flags & O_WRONLY) access = GENERIC_WRITE;
    else access = GENERIC_READ;
    DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    DWORD creat = OPEN_EXISTING;
    if (flags & O_CREAT) {
        if (flags & O_TRUNC) creat = CREATE_ALWAYS;
        else if (flags & O_EXCL) creat = CREATE_NEW;
        else creat = OPEN_ALWAYS;
    } else if (flags & O_TRUNC) {
        creat = TRUNCATE_EXISTING;
    }
    DWORD attr = FILE_ATTRIBUTE_NORMAL;
    if (!(flags & (O_WRONLY | O_RDWR)) && !(flags & O_CREAT)) attr = FILE_ATTRIBUTE_NORMAL;
    HANDLE handle = ::CreateFileW(wpath.c_str(), access, share, nullptr, creat, attr, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        DWORD err = ::GetLastError();
        switch (err) {
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND: errno = ENOENT; break;
        case ERROR_ACCESS_DENIED: errno = EACCES; break;
        case ERROR_SHARING_VIOLATION: errno = EACCES; break;
        case ERROR_FILE_EXISTS:
        case ERROR_ALREADY_EXISTS: errno = EEXIST; break;
        case ERROR_DIRECTORY: errno = EISDIR; break;
        default: errno = EIO; break;
        }
        return -1;
    }
    int oflags = O_BINARY;
    if (flags & O_APPEND) oflags |= O_APPEND;
    if ((flags & O_RDWR) == O_RDWR) oflags |= O_RDWR;
    else if (flags & O_WRONLY) oflags |= O_WRONLY;
    else oflags |= O_RDONLY;
    int fd = ::_open_osfhandle(reinterpret_cast<intptr_t>(handle), oflags);
    if (fd < 0) {
        ::CloseHandle(handle);
        errno = EIO;
        return -1;
    }
    (void)mode;
    if ((flags & O_APPEND) && (access & GENERIC_WRITE)) {
        if (::_lseek(fd, 0, SEEK_END) < 0) {
            int saved = errno;
            ::_close(fd);
            errno = saved;
            return -1;
        }
    }
    return fd;
}

} // 结束 platform 命名空间。
} // 结束 runtime 命名空间。

using runtime::platform::mprotect;
using runtime::platform::poll;
using runtime::platform::posix_memalign;
using runtime::platform::sysconf;

inline int cm_os_close(int fd) { return runtime::platform::closeFd(fd); }

#else // !_WIN32

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <unistd.h>
#include <csignal>

#ifndef POLLRDHUP
#define POLLRDHUP 0
#endif

namespace runtime {
namespace platform {
inline void ensureWinsock() {}
inline void setErrnoFromWsa(int = 0) {}
inline void freeAligned(void* p) { std::free(p); }

inline void* mapAnonymous(size_t bytes) {
    void* p = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    return p == MAP_FAILED ? nullptr : p;
}

inline void unmapAnonymous(void* p, size_t bytes) {
    if (p && bytes) ::munmap(p, bytes);
}

// 语言栈预留：整块映射成可读写但 MAP_NORESERVE，页面在首次触达时才真正分配，
// 所以预留 2 MiB 的地址空间几乎不占物理内存，也不计入提交量（进程/容器不会因为
// 并发任务多而 OOM）。扩缩栈只改哨兵边界，不搬内存。
inline void* reserveStackMemory(size_t bytes) {
#ifdef MAP_NORESERVE
    const int flags = MAP_PRIVATE | MAP_ANON | MAP_NORESERVE;
#else
    const int flags = MAP_PRIVATE | MAP_ANON;
#endif
    void* p = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, flags, -1, 0);
    return p == MAP_FAILED ? nullptr : p;
}

// POSIX 上预留即可写，提交是隐式的。
inline bool commitStackMemory(void*, size_t) { return true; }
inline void decommitStackMemory(void* p, size_t bytes) {
    // 页内容立即丢弃，下次触达重新清零；映射与地址保持不变。
    if (p && bytes) ::madvise(p, bytes, MADV_DONTNEED);
}
inline void disableHugePagesForStackArena(void* p, size_t bytes) {
#if defined(__linux__) && defined(MADV_NOHUGEPAGE)
    // THP=always 时，64 MiB 的栈 arena 容易被折叠成 2 MiB 大页，按 touched
    // 页面放大 RSS；语言栈只需要普通 4 KiB 页。
    if (p && bytes) (void)::madvise(p, bytes, MADV_NOHUGEPAGE);
#else
    (void)p;
    (void)bytes;
#endif
}
inline void releaseStackMemory(void* p, size_t bytes) {
    if (p && bytes) ::munmap(p, bytes);
}
inline int setNonBlocking(int fd) {
    int flags = ::fcntl(fd, F_GETFL);
    if (flags < 0) return -1;
    return ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}
inline int closeFd(int fd) { return ::close(fd); }
inline int poll(struct pollfd* fds, nfds_t nfds, int timeoutMs) {
    return ::poll(fds, nfds, timeoutMs);
}
inline int pollFd(int fd) { return fd; }
inline int setsockoptInt(int fd, int level, int optname, int value) {
    return ::setsockopt(fd, level, optname, &value, sizeof(value));
}
inline int getsockoptInt(int fd, int level, int optname, int* value, socklen_t* len) {
    return ::getsockopt(fd, level, optname, value, len);
}
inline void setStdioBinary() {}
inline int bindSocket(int fd, const sockaddr* addr, socklen_t len) { return ::bind(fd, addr, len); }
inline int listenSocket(int fd, int backlog) { return ::listen(fd, backlog); }
inline int connectSocket(int fd, const sockaddr* addr, socklen_t len) { return ::connect(fd, addr, len); }
inline int acceptSocket(int fd, sockaddr* addr, socklen_t* len) { return ::accept(fd, addr, len); }
inline int shutdownSocket(int fd, int how) { return ::shutdown(fd, how); }
inline int getpeernameSocket(int fd, sockaddr* addr, socklen_t* len) { return ::getpeername(fd, addr, len); }
inline int getsocknameSocket(int fd, sockaddr* addr, socklen_t* len) { return ::getsockname(fd, addr, len); }
inline ssize_t recvSocket(int fd, void* buf, size_t len, int flags) { return ::recv(fd, buf, len, flags); }
inline ssize_t sendSocket(int fd, const void* buf, size_t len, int flags) { return ::send(fd, buf, len, flags); }
inline ssize_t sendtoSocket(int fd, const void* buf, size_t len, int flags, const sockaddr* to, socklen_t tolen) {
    return ::sendto(fd, buf, len, flags, to, tolen);
}
inline ssize_t recvfromSocket(int fd, void* buf, size_t len, int flags, sockaddr* from, socklen_t* fromlen) {
    return ::recvfrom(fd, buf, len, flags, from, fromlen);
}
} // 结束 platform 命名空间。
} // 结束 runtime 命名空间。

inline int cm_os_close(int fd) { return ::close(fd); }

#endif // 结束条件编译：_WIN32。

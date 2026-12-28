// 运行时 I/O 性能基准：文件读路径和本机 UDP 收包路径。
//
//   CMINUS_WORKERS=1 ./build-test/runtime_io_bench
//   CMINUS_WORKERS=1 ./build-test/runtime_io_bench file
//   CMINUS_WORKERS=1 ./build-test/runtime_io_bench udp
//
// 基准在 C ABI 层调用，入口像生成代码一样运行在语言栈上。
// UDP 发送方是操作系统线程，报文先排入内核，接收计时不包含发送和等待。

#include "runtime_cabi.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#if !defined(_WIN32)
#include <arpa/inet.h>
#include <cerrno>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace {
constexpr int kLines = 100000;
constexpr int kLineLen = 80;
constexpr int kUdpPackets = 1000;

std::string g_filePath;
int g_modes = 3; // 1 = file, 2 = udp
std::atomic<bool> g_udpStart{false};
std::atomic<int> g_udpPort{0};
std::atomic<int> g_udpSendResult{0}; // 0 未完成，1 失败，2 已发送

long long untagLen(int64_t stored) {
    if (stored >= 0) return stored;
    return stored & 0x7fffffffffffffffLL;
}

double steadyMs(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - start).count();
}

int runFileBench() {
    static const uint8_t mode[] = {'r'};
    int64_t h = cm_io_open(reinterpret_cast<const uint8_t*>(g_filePath.c_str()),
                           static_cast<int64_t>(g_filePath.size()), mode, 1);
    if (h < 0) {
        std::printf("file open failed: %lld\n", (long long)h);
        return 1;
    }
    bool ok = true;

    {
        auto start = std::chrono::steady_clock::now();
        long long lines = 0;
        long long bytes = 0;
        for (;;) {
            int64_t rc = cm_io_read_line(h);
            if (rc < 0) {
                std::printf("file read_line failed: %lld\n", (long long)rc);
                ok = false;
                break;
            }
            if (rc == 0) break;
            CmStr text;
            cm_io_take(&text, h);
            bytes += untagLen(text.length);
            ++lines;
        }
        double ms = steadyMs(start);
        std::printf("file read_line: %lld lines, %lld bytes, %.2f ms, %.1f MB/s\n",
                    lines, bytes, ms, ms > 0 ? bytes / (ms * 1000.0) : 0.0);
    }

    if (cm_io_seek(h, 0, 0) < 0) ok = false;
    {
        auto start = std::chrono::steady_clock::now();
        long long reads = 0;
        long long bytes = 0;
        for (;;) {
            int64_t rc = cm_io_read(h, 65536);
            if (rc < 0) {
                std::printf("file read failed: %lld\n", (long long)rc);
                ok = false;
                break;
            }
            if (rc == 0) break;
            CmStr text;
            cm_io_take(&text, h);
            bytes += untagLen(text.length);
            ++reads;
        }
        double ms = steadyMs(start);
        std::printf("file read 64 KiB chunks: %lld reads, %lld bytes, %.2f ms, %.1f MB/s\n",
                    reads, bytes, ms, ms > 0 ? bytes / (ms * 1000.0) : 0.0);
    }

    if (cm_io_seek(h, 0, 0) < 0) ok = false;
    {
        auto start = std::chrono::steady_clock::now();
        int64_t rc = cm_io_read_all(h);
        long long bytes = 0;
        if (rc < 0) {
            std::printf("file read_all failed: %lld\n", (long long)rc);
            ok = false;
        } else if (rc > 0) {
            CmStr text;
            cm_io_take(&text, h);
            bytes = untagLen(text.length);
        }
        double ms = steadyMs(start);
        std::printf("file read_all: %lld bytes, %.2f ms, %.1f MB/s\n",
                    bytes, ms, ms > 0 ? bytes / (ms * 1000.0) : 0.0);
    }

    cm_io_close(h);
    return ok ? 0 : 1;
}

#if !defined(_WIN32)
int runUdpBench() {
    const uint8_t host[] = "127.0.0.1";
    int64_t h = cm_net_udp_listen(host, 9, 0);
    if (h < 0) {
        g_udpPort.store(-1, std::memory_order_release);
        std::printf("udp listen failed: %lld\n", (long long)h);
        return 1;
    }
    int64_t port = cm_net_local_port(h);
    if (port <= 0) {
        g_udpPort.store(-1, std::memory_order_release);
        cm_net_close(h);
        std::printf("udp local port failed: %lld\n", (long long)port);
        return 1;
    }
    g_udpPort.store(static_cast<int>(port), std::memory_order_release);
    while (g_udpSendResult.load(std::memory_order_acquire) == 0)
        std::this_thread::yield();
    if (g_udpSendResult.load(std::memory_order_acquire) != 2) {
        cm_net_close(h);
        std::printf("udp sender failed\n");
        return 1;
    }

    auto start = std::chrono::steady_clock::now();
    long long got = 0;
    for (int i = 0; i < kUdpPackets; ++i) {
        int64_t token = cm_net_udp_receive(h, 65535);
        if (token < 0) {
            std::printf("udp receive failed at %lld: %lld\n", got, (long long)token);
            break;
        }
        void* data = cm_net_packet_data(token);
        CmStr hostText;
        cm_net_packet_host(&hostText, token);
        (void)cm_net_packet_port(token);
        cm_net_packet_free(token);
        (void)data;
        (void)hostText;
        ++got;
    }
    double ms = steadyMs(start);
    std::printf("udp receiveFrom: %lld packets, %.2f ms, %.1f ns/packet\n",
                got, ms, got > 0 ? ms * 1e6 / got : 0.0);
    cm_net_close(h);
    return got == kUdpPackets ? 0 : 1;
}
#else
int runUdpBench() {
    std::puts("udp benchmark skipped on Windows");
    return 0;
}
#endif

int benchEntry() {
    if (g_modes & 2) g_udpStart.store(true, std::memory_order_release);
    int fileResult = 0;
    if (g_modes & 1) fileResult = runFileBench();
    if (g_modes & 2) runUdpBench();
    // cm_rt_run 在入口返回后会直接退出进程，清理必须在入口内完成。
    if (g_modes & 1) {
        cm_io_remove(reinterpret_cast<const uint8_t*>(g_filePath.c_str()),
                     static_cast<int64_t>(g_filePath.size()));
    }
    return fileResult;
}

int createInputFile() {
    auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    g_filePath = "cminus_io_bench_" + std::to_string(stamp) + ".tmp";
    std::FILE* f = std::fopen(g_filePath.c_str(), "wb");
    if (!f) return 0;
    std::string line(kLineLen, 'x');
    for (int i = 0; i < kLines; ++i) {
        std::fwrite(line.data(), 1, line.size(), f);
        std::fputc('\n', f);
    }
    std::fclose(f);
    return 1;
}

#if !defined(_WIN32)
void startUdpSender(std::thread& sender) {
    sender = std::thread([] {
        while (!g_udpStart.load(std::memory_order_acquire))
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        int port = 0;
        while ((port = g_udpPort.load(std::memory_order_acquire)) == 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (port < 0) {
            g_udpSendResult.store(1, std::memory_order_release);
            return;
        }
        int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (fd < 0) {
            g_udpSendResult.store(1, std::memory_order_release);
            return;
        }
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<uint16_t>(port));
        ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        static const char payload[] = "0123456789abcdef";
        int sent = 0;
        while (sent < kUdpPackets) {
            ssize_t r = ::sendto(fd, payload, sizeof(payload) - 1, 0,
                                 reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
            if (r < 0) {
                if (errno == EINTR) continue;
                break;
            }
            ++sent;
        }
        ::close(fd);
        g_udpSendResult.store(sent == kUdpPackets ? 2 : 1, std::memory_order_release);
    });
}
#endif
} // namespace

int main(int argc, char** argv) {
    if (argc > 1) {
        if (std::strcmp(argv[1], "file") == 0) g_modes = 1;
        else if (std::strcmp(argv[1], "udp") == 0) g_modes = 2;
        else if (std::strcmp(argv[1], "all") == 0) g_modes = 3;
        else {
            std::fprintf(stderr, "usage: %s [file|udp|all]\n", argv[0]);
            return 2;
        }
    }

    bool fileCreated = false;
    if (g_modes & 1) {
        fileCreated = createInputFile() != 0;
        if (!fileCreated) {
            std::fprintf(stderr, "cannot create benchmark input in current directory\n");
            if (g_modes == 1) return 2;
            g_modes &= ~1;
        }
    }

    std::thread sender;
#if !defined(_WIN32)
    if (g_modes & 2) startUdpSender(sender);
#endif

    int rc = cm_rt_run(benchEntry);
    if (sender.joinable()) sender.join();
    if (fileCreated) std::remove(g_filePath.c_str());
    return rc;
}

#pragma once
// 任务控制块使用 slab 加按尺寸分桶的空闲链表。池的生命周期
// 长于调度器，以便调用者仍持有 Handle 时可用。
#include "RuntimeSupport.h"

namespace runtime {
// 任务控制块使用 slab 加按尺寸分桶的空闲链表。池的生命周期
// 长于调度器，以便调用者仍持有 Handle 时可用。
struct BlockPool {
    std::mutex mu;
    std::map<size_t, std::vector<void*>> bins;
    std::vector<void*> chunks;
    char* bump = nullptr;
    size_t left = 0;
    // 保留量包含未切分的 bump 区域与空闲链表；live = reserved - free。
    size_t reservedBytes = 0, freeBytes = 0;
    struct Stats {
        size_t chunks = 0, reservedBytes = 0, freeBytes = 0;
    };
    Stats stats() {
        std::lock_guard<std::mutex> lock(mu);
        return Stats{chunks.size(), reservedBytes, freeBytes};
    }
    void* alloc(size_t bytes) {
        bytes = (bytes + 15) & ~size_t(15);
        std::lock_guard<std::mutex> lock(mu);
        auto& bin = bins[bytes];
        if (!bin.empty()) {
            void* p = bin.back();
            bin.pop_back();
            freeBytes -= bytes;
            return p;
        }
        if (left < bytes) {
            size_t chunk = std::max(bytes, size_t(1 << 16));
            void* mem = nullptr;
            if (posix_memalign(&mem, 16, chunk) != 0) throw std::bad_alloc();
            chunks.push_back(mem);
            reservedBytes += chunk;
            freeBytes += chunk;
            bump = static_cast<char*>(mem);
            left = chunk;
        }
        void* p = bump;
        bump += bytes;
        left -= bytes;
        freeBytes -= bytes;
        return p;
    }
    void release(void* p, size_t bytes) {
        bytes = (bytes + 15) & ~size_t(15);
        std::lock_guard<std::mutex> lock(mu);
        bins[bytes].push_back(p);
        freeBytes += bytes;
    }
    ~BlockPool() { for (void* chunk : chunks) runtime::platform::freeAligned(chunk); }
};
}  // namespace runtime

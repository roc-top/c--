#pragma once

#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace runtime {

// 可复用的常驻工作线程池。一次 run 让所有 worker 各处理一个分片并等待全部完成；
// 不在每次标记批次重新创建线程。run 不可重入，调用方负责串行化。
class WorkerPool {
public:
    explicit WorkerPool(unsigned workers) : workers_(workers ? workers : 1) {
        threads_.reserve(workers_);
        for (unsigned i = 0; i < workers_; ++i)
            threads_.emplace_back([this, i] { workerLoop(i); });
    }

    ~WorkerPool() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        wake_.notify_all();
        for (std::thread& thread : threads_)
            if (thread.joinable()) thread.join();
    }

    WorkerPool(const WorkerPool&) = delete;
    WorkerPool& operator=(const WorkerPool&) = delete;

    unsigned size() const { return workers_; }

    void run(const std::function<void(unsigned)>& job) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            job_ = &job;
            error_ = nullptr;
            ++generation_;
            remaining_ = workers_;
        }
        wake_.notify_all();
        {
            std::unique_lock<std::mutex> lock(mutex_);
            done_.wait(lock, [this] { return remaining_ == 0; });
            job_ = nullptr;
            if (error_) {
                std::exception_ptr error = error_;
                error_ = nullptr;
                std::rethrow_exception(error);
            }
        }
    }

private:
    void workerLoop(unsigned index) {
        uint64_t seen = 0;
        for (;;) {
            const std::function<void(unsigned)>* job = nullptr;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                wake_.wait(lock, [this, seen] {
                    return stop_ || generation_ != seen;
                });
                if (stop_) return;
                seen = generation_;
                job = job_;
            }
            try {
                (*job)(index);
            } catch (...) {
                std::lock_guard<std::mutex> lock(mutex_);
                if (!error_) error_ = std::current_exception();
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (--remaining_ == 0) done_.notify_all();
            }
        }
    }

    unsigned workers_;
    std::vector<std::thread> threads_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::condition_variable done_;
    const std::function<void(unsigned)>* job_ = nullptr;
    std::exception_ptr error_;
    uint64_t generation_ = 0;
    size_t remaining_ = 0;
    bool stop_ = false;
};

}  // namespace runtime

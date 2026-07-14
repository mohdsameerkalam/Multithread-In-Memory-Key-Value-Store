#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace memkv::concurrency {

using Task = std::function<void()>;

/** Bounded, blocking MPMC task queue with close-and-drain semantics. */
class BoundedTaskQueue final {
public:
    explicit BoundedTaskQueue(std::size_t capacity);

    BoundedTaskQueue(const BoundedTaskQueue&) = delete;
    BoundedTaskQueue& operator=(const BoundedTaskQueue&) = delete;

    /** Blocks for back-pressure. Returns false when the queue is closed. */
    [[nodiscard]] bool push(Task task);
    [[nodiscard]] bool push_for(Task task, std::chrono::milliseconds timeout);
    /** Returns queued work after close, then nullopt once drained. */
    [[nodiscard]] std::optional<Task> pop();

    void close() noexcept;
    [[nodiscard]] bool closed() const noexcept;
    [[nodiscard]] std::size_t size() const noexcept;
    [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }

private:
    const std::size_t capacity_;
    mutable std::mutex mutex_;
    std::condition_variable not_empty_;
    std::condition_variable not_full_;
    std::deque<Task> tasks_;
    bool closed_{false};
};

struct ThreadPoolStats final {
    std::size_t worker_count{0U};
    std::size_t queue_capacity{0U};
    std::size_t queue_depth{0U};
    std::size_t peak_queue_depth{0U};
    std::uint64_t submitted{0U};
    std::uint64_t completed{0U};
    std::uint64_t failed{0U};
    std::uint64_t rejected{0U};
    std::uint64_t total_queue_latency_ns{0U};
    std::uint64_t total_busy_ns{0U};
    double worker_utilization{0.0};
};

struct ThreadPoolOptions final {
    std::size_t worker_count{1U};
    std::size_t queue_capacity{1024U};
    std::function<void(std::exception_ptr)> exception_handler;
};

/** Fixed-size, exception-safe worker pool backed by a bounded task queue. */
class ThreadPool final {
public:
    explicit ThreadPool(ThreadPoolOptions options);
    ~ThreadPool();

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    /** Blocks while full and therefore applies producer back-pressure. */
    [[nodiscard]] bool submit(Task task);
    [[nodiscard]] bool submit_for(Task task, std::chrono::milliseconds timeout);

    /** Stops accepting, drains queued work, and joins every worker. */
    void shutdown() noexcept;
    [[nodiscard]] ThreadPoolStats stats() const noexcept;

private:
    using Clock = std::chrono::steady_clock;
    void worker_loop() noexcept;
    [[nodiscard]] Task instrument(Task task);

    BoundedTaskQueue queue_;
    std::function<void(std::exception_ptr)> exception_handler_;
    std::vector<std::thread> workers_;
    const Clock::time_point started_at_;
    std::atomic<bool> accepting_{true};
    std::atomic<std::size_t> peak_queue_depth_{0U};
    std::atomic<std::uint64_t> submitted_{0U};
    std::atomic<std::uint64_t> completed_{0U};
    std::atomic<std::uint64_t> failed_{0U};
    std::atomic<std::uint64_t> rejected_{0U};
    std::atomic<std::uint64_t> total_queue_latency_ns_{0U};
    std::atomic<std::uint64_t> total_busy_ns_{0U};
    std::once_flag shutdown_once_;
};

}  // namespace memkv::concurrency

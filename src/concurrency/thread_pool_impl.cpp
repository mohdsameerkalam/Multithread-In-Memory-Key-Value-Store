#include "memkv/concurrency/thread_pool.hpp"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace memkv::concurrency {

BoundedTaskQueue::BoundedTaskQueue(const std::size_t capacity) : capacity_(capacity) {
    if (capacity_ == 0U) {
        throw std::invalid_argument{"task queue: capacity must be greater than zero"};
    }
}

bool BoundedTaskQueue::push(Task task) {
    if (!task) throw std::invalid_argument{"task queue: task must not be empty"};
    std::unique_lock lock{mutex_};
    not_full_.wait(lock, [this] { return closed_ || tasks_.size() < capacity_; });
    if (closed_) return false;
    tasks_.push_back(std::move(task));
    lock.unlock();
    not_empty_.notify_one();
    return true;
}

bool BoundedTaskQueue::push_for(Task task, const std::chrono::milliseconds timeout) {
    if (!task) throw std::invalid_argument{"task queue: task must not be empty"};
    std::unique_lock lock{mutex_};
    const bool ready = not_full_.wait_for(
        lock, timeout, [this] { return closed_ || tasks_.size() < capacity_; });
    if (!ready || closed_) return false;
    tasks_.push_back(std::move(task));
    lock.unlock();
    not_empty_.notify_one();
    return true;
}

std::optional<Task> BoundedTaskQueue::pop() {
    std::unique_lock lock{mutex_};
    not_empty_.wait(lock, [this] { return closed_ || !tasks_.empty(); });
    if (tasks_.empty()) return std::nullopt;
    Task task = std::move(tasks_.front());
    tasks_.pop_front();
    lock.unlock();
    not_full_.notify_one();
    return task;
}

void BoundedTaskQueue::close() noexcept {
    {
        const std::lock_guard lock{mutex_};
        closed_ = true;
    }
    not_empty_.notify_all();
    not_full_.notify_all();
}

bool BoundedTaskQueue::closed() const noexcept {
    const std::lock_guard lock{mutex_};
    return closed_;
}

std::size_t BoundedTaskQueue::size() const noexcept {
    const std::lock_guard lock{mutex_};
    return tasks_.size();
}

ThreadPool::ThreadPool(ThreadPoolOptions options)
    : queue_(options.queue_capacity),
      exception_handler_(std::move(options.exception_handler)),
      started_at_(Clock::now()) {
    if (options.worker_count == 0U) {
        throw std::invalid_argument{"thread pool: worker_count must be greater than zero"};
    }
    workers_.reserve(options.worker_count);
    try {
        for (std::size_t index = 0U; index < options.worker_count; ++index) {
            workers_.emplace_back([this] { worker_loop(); });
        }
    } catch (...) {
        accepting_.store(false, std::memory_order_release);
        queue_.close();
        for (std::thread& worker : workers_) {
            if (worker.joinable()) worker.join();
        }
        throw;
    }
}

ThreadPool::~ThreadPool() { shutdown(); }

Task ThreadPool::instrument(Task task) {
    const Clock::time_point enqueued_at = Clock::now();
    return [this, enqueued_at, task = std::move(task)]() mutable noexcept {
        const Clock::time_point started = Clock::now();
        const auto queue_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  started - enqueued_at).count();
        total_queue_latency_ns_.fetch_add(static_cast<std::uint64_t>(queue_ns),
                                          std::memory_order_relaxed);
        try {
            task();
        } catch (...) {
            failed_.fetch_add(1U, std::memory_order_relaxed);
            if (exception_handler_) {
                try {
                    exception_handler_(std::current_exception());
                } catch (...) {
                    // Diagnostic hooks must never terminate a worker.
                }
            }
        }
        const auto busy_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 Clock::now() - started).count();
        total_busy_ns_.fetch_add(static_cast<std::uint64_t>(busy_ns),
                                 std::memory_order_relaxed);
        completed_.fetch_add(1U, std::memory_order_relaxed);
    };
}

bool ThreadPool::submit(Task task) {
    if (!task) throw std::invalid_argument{"thread pool: task must not be empty"};
    if (!accepting_.load(std::memory_order_acquire) ||
        !queue_.push(instrument(std::move(task)))) {
        rejected_.fetch_add(1U, std::memory_order_relaxed);
        return false;
    }
    submitted_.fetch_add(1U, std::memory_order_relaxed);
    const std::size_t depth = queue_.size();
    std::size_t peak = peak_queue_depth_.load(std::memory_order_relaxed);
    while (peak < depth && !peak_queue_depth_.compare_exchange_weak(
                               peak, depth, std::memory_order_relaxed)) {}
    return true;
}

bool ThreadPool::submit_for(Task task, const std::chrono::milliseconds timeout) {
    if (!task) throw std::invalid_argument{"thread pool: task must not be empty"};
    if (!accepting_.load(std::memory_order_acquire) ||
        !queue_.push_for(instrument(std::move(task)), timeout)) {
        rejected_.fetch_add(1U, std::memory_order_relaxed);
        return false;
    }
    submitted_.fetch_add(1U, std::memory_order_relaxed);
    const std::size_t depth = queue_.size();
    std::size_t peak = peak_queue_depth_.load(std::memory_order_relaxed);
    while (peak < depth && !peak_queue_depth_.compare_exchange_weak(
                               peak, depth, std::memory_order_relaxed)) {}
    return true;
}

void ThreadPool::shutdown() noexcept {
    std::call_once(shutdown_once_, [this] {
        accepting_.store(false, std::memory_order_release);
        queue_.close();
        for (std::thread& worker : workers_) {
            if (worker.joinable()) worker.join();
        }
    });
}

ThreadPoolStats ThreadPool::stats() const noexcept {
    ThreadPoolStats result;
    result.worker_count = workers_.size();
    result.queue_capacity = queue_.capacity();
    result.queue_depth = queue_.size();
    result.peak_queue_depth = peak_queue_depth_.load(std::memory_order_relaxed);
    result.submitted = submitted_.load(std::memory_order_relaxed);
    result.completed = completed_.load(std::memory_order_relaxed);
    result.failed = failed_.load(std::memory_order_relaxed);
    result.rejected = rejected_.load(std::memory_order_relaxed);
    result.total_queue_latency_ns =
        total_queue_latency_ns_.load(std::memory_order_relaxed);
    result.total_busy_ns = total_busy_ns_.load(std::memory_order_relaxed);
    const double elapsed_ns = static_cast<double>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - started_at_)
            .count());
    const double capacity_ns = elapsed_ns * static_cast<double>(result.worker_count);
    if (capacity_ns > 0.0) {
        result.worker_utilization = std::min(
            1.0, static_cast<double>(result.total_busy_ns) / capacity_ns);
    }
    return result;
}

void ThreadPool::worker_loop() noexcept {
    while (true) {
        try {
            std::optional<Task> task = queue_.pop();
            if (!task) return;
            (*task)();
        } catch (...) {
            failed_.fetch_add(1U, std::memory_order_relaxed);
        }
    }
}

}  // namespace memkv::concurrency

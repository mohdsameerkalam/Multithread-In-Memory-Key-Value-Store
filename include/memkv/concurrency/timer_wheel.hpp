#pragma once

#include "memkv/concurrency/thread_pool.hpp"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

namespace memkv::concurrency {

/**
 * Single-level hashed timing wheel.
 *
 * Scheduling is amortized O(1). Long deadlines stay in their hashed bucket
 * with a rotation count, avoiding a global O(log n) heap operation per key.
 * This value type is externally synchronized by BackgroundScheduler.
 */
class HashedTimerWheel final {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;

    HashedTimerWheel(std::chrono::milliseconds tick,
                     std::size_t slot_count,
                     TimePoint origin = Clock::now());

    void schedule(TimePoint deadline, Task task);
    [[nodiscard]] std::vector<Task> advance(TimePoint now);

    [[nodiscard]] TimePoint next_tick_deadline() const noexcept;
    [[nodiscard]] std::size_t pending() const noexcept { return pending_; }
    [[nodiscard]] std::uint64_t current_tick() const noexcept { return current_tick_; }
    [[nodiscard]] std::size_t slot_count() const noexcept { return buckets_.size(); }
    [[nodiscard]] std::chrono::milliseconds tick_duration() const noexcept { return tick_; }

private:
    struct Entry final {
        std::uint64_t remaining_rotations{0U};
        Task task;
    };

    [[nodiscard]] std::uint64_t deadline_tick(TimePoint deadline) const noexcept;

    std::chrono::milliseconds tick_;
    TimePoint origin_;
    std::vector<std::deque<Entry>> buckets_;
    std::uint64_t current_tick_{0U};
    std::size_t pending_{0U};
};

struct SchedulerStats final {
    std::uint64_t scheduled{0U};
    std::uint64_t dispatched{0U};
    std::uint64_t rejected{0U};
    std::uint64_t total_scheduler_latency_ns{0U};
    std::uint64_t maximum_scheduler_latency_ns{0U};
    std::size_t pending_timers{0U};
};

/** Dedicated condition-variable scheduler; due callbacks execute in a pool. */
class BackgroundScheduler final {
public:
    using Clock = HashedTimerWheel::Clock;
    using TimePoint = HashedTimerWheel::TimePoint;

    BackgroundScheduler(ThreadPool& workers,
                        std::chrono::milliseconds tick,
                        std::size_t wheel_slots);
    ~BackgroundScheduler();

    BackgroundScheduler(const BackgroundScheduler&) = delete;
    BackgroundScheduler& operator=(const BackgroundScheduler&) = delete;

    [[nodiscard]] bool schedule(TimePoint deadline, Task task);
    void shutdown() noexcept;
    [[nodiscard]] SchedulerStats stats() const noexcept;

private:
    void run() noexcept;
    static void update_maximum(std::atomic<std::uint64_t>& target,
                               std::uint64_t candidate) noexcept;

    ThreadPool& workers_;
    mutable std::mutex mutex_;
    std::condition_variable wakeup_;
    HashedTimerWheel wheel_;
    std::thread thread_;
    bool accepting_{true};
    bool stopping_{false};
    std::atomic<std::uint64_t> scheduled_{0U};
    std::atomic<std::uint64_t> dispatched_{0U};
    std::atomic<std::uint64_t> rejected_{0U};
    std::atomic<std::uint64_t> total_scheduler_latency_ns_{0U};
    std::atomic<std::uint64_t> maximum_scheduler_latency_ns_{0U};
};

}  // namespace memkv::concurrency

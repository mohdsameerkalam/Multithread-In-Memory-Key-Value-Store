#include "memkv/concurrency/timer_wheel.hpp"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace memkv::concurrency {

HashedTimerWheel::HashedTimerWheel(const std::chrono::milliseconds tick,
                                   const std::size_t slot_count,
                                   const TimePoint origin)
    : tick_(tick), origin_(origin), buckets_(slot_count) {
    if (tick_ <= std::chrono::milliseconds::zero()) {
        throw std::invalid_argument{"timer wheel: tick must be positive"};
    }
    if (slot_count == 0U) {
        throw std::invalid_argument{"timer wheel: slot_count must be positive"};
    }
}

std::uint64_t HashedTimerWheel::deadline_tick(const TimePoint deadline) const noexcept {
    if (deadline <= origin_) return 0U;
    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
        deadline - origin_).count();
    const auto tick_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(tick_).count();
    const auto rounded = (elapsed + tick_ns - 1) / tick_ns;
    return static_cast<std::uint64_t>(rounded);
}

void HashedTimerWheel::schedule(const TimePoint deadline, Task task) {
    if (!task) throw std::invalid_argument{"timer wheel: task must not be empty"};
    const std::uint64_t due_tick =
        std::max(current_tick_ + 1U, deadline_tick(deadline));
    const std::uint64_t distance = due_tick - current_tick_;
    const std::uint64_t rotations =
        (distance - 1U) / static_cast<std::uint64_t>(buckets_.size());
    const std::size_t slot = static_cast<std::size_t>(
        due_tick % static_cast<std::uint64_t>(buckets_.size()));
    buckets_[slot].push_back(Entry{rotations, std::move(task)});
    ++pending_;
}

std::vector<Task> HashedTimerWheel::advance(const TimePoint now) {
    std::vector<Task> due;
    if (now <= origin_) return due;
    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
        now - origin_).count();
    const auto tick_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(tick_).count();
    const std::uint64_t target_tick =
        static_cast<std::uint64_t>(elapsed / tick_ns);
    if (pending_ == 0U) {
        current_tick_ = std::max(current_tick_, target_tick);
        return due;
    }
    while (current_tick_ < target_tick) {
        ++current_tick_;
        auto& bucket = buckets_[static_cast<std::size_t>(
            current_tick_ % static_cast<std::uint64_t>(buckets_.size()))];
        const std::size_t entries = bucket.size();
        for (std::size_t index = 0U; index < entries; ++index) {
            Entry entry = std::move(bucket.front());
            bucket.pop_front();
            if (entry.remaining_rotations > 0U) {
                --entry.remaining_rotations;
                bucket.push_back(std::move(entry));
            } else {
                due.push_back(std::move(entry.task));
                --pending_;
            }
        }
    }
    return due;
}

HashedTimerWheel::TimePoint HashedTimerWheel::next_tick_deadline() const noexcept {
    const auto ticks =
        static_cast<std::chrono::milliseconds::rep>(current_tick_ + 1U);
    return origin_ + tick_ * ticks;
}

BackgroundScheduler::BackgroundScheduler(ThreadPool& workers,
                                         const std::chrono::milliseconds tick,
                                         const std::size_t wheel_slots)
    : workers_(workers), wheel_(tick, wheel_slots) {
    // Launch only after every member, including the stop flags and counters, is
    // fully initialized. A thread created in the member-initializer list may
    // execute before later-declared members have begun their lifetime.
    thread_ = std::thread([this] { run(); });
}

BackgroundScheduler::~BackgroundScheduler() { shutdown(); }

bool BackgroundScheduler::schedule(const TimePoint deadline, Task task) {
    if (!task) throw std::invalid_argument{"scheduler: task must not be empty"};
    const std::lock_guard lock{mutex_};
    if (!accepting_) {
        rejected_.fetch_add(1U, std::memory_order_relaxed);
        return false;
    }
    wheel_.schedule(deadline, [this, deadline, task = std::move(task)]() mutable {
        const TimePoint now = Clock::now();
        const auto latency = now > deadline
            ? std::chrono::duration_cast<std::chrono::nanoseconds>(now - deadline)
                  .count()
            : 0;
        const auto latency_ns = static_cast<std::uint64_t>(latency);
        total_scheduler_latency_ns_.fetch_add(latency_ns, std::memory_order_relaxed);
        update_maximum(maximum_scheduler_latency_ns_, latency_ns);
        task();
    });
    scheduled_.fetch_add(1U, std::memory_order_relaxed);
    wakeup_.notify_one();
    return true;
}

void BackgroundScheduler::shutdown() noexcept {
    {
        const std::lock_guard lock{mutex_};
        if (!stopping_) {
            accepting_ = false;
            stopping_ = true;
        }
    }
    wakeup_.notify_all();
    if (thread_.joinable()) thread_.join();
}

SchedulerStats BackgroundScheduler::stats() const noexcept {
    SchedulerStats result;
    result.scheduled = scheduled_.load(std::memory_order_relaxed);
    result.dispatched = dispatched_.load(std::memory_order_relaxed);
    result.rejected = rejected_.load(std::memory_order_relaxed);
    result.total_scheduler_latency_ns =
        total_scheduler_latency_ns_.load(std::memory_order_relaxed);
    result.maximum_scheduler_latency_ns =
        maximum_scheduler_latency_ns_.load(std::memory_order_relaxed);
    const std::lock_guard lock{mutex_};
    result.pending_timers = wheel_.pending();
    return result;
}

void BackgroundScheduler::run() noexcept {
    try {
        std::unique_lock lock{mutex_};
        while (!stopping_) {
            const TimePoint next_tick = wheel_.next_tick_deadline();
            static_cast<void>(wakeup_.wait_until(
                lock, next_tick, [this] { return stopping_; }));
            if (stopping_) break;
            std::vector<Task> due = wheel_.advance(Clock::now());
            lock.unlock();
            for (Task& task : due) {
                if (workers_.submit(std::move(task))) {
                    dispatched_.fetch_add(1U, std::memory_order_relaxed);
                } else {
                    rejected_.fetch_add(1U, std::memory_order_relaxed);
                }
            }
            lock.lock();
        }
    } catch (...) {
        const std::lock_guard lock{mutex_};
        accepting_ = false;
        stopping_ = true;
    }
}

void BackgroundScheduler::update_maximum(
    std::atomic<std::uint64_t>& target, const std::uint64_t candidate) noexcept {
    std::uint64_t value = target.load(std::memory_order_relaxed);
    while (value < candidate && !target.compare_exchange_weak(
                                    value, candidate, std::memory_order_relaxed)) {}
}

}  // namespace memkv::concurrency

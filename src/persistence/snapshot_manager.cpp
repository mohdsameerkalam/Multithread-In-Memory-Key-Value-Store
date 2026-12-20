#include "memkv/persistence/snapshot.hpp"

#include "memkv/persistence/wal.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>

namespace memkv::persistence {
namespace {

using Clock = std::chrono::steady_clock;

[[nodiscard]] Clock::time_point next_automatic_time(
    const std::chrono::milliseconds interval) noexcept {
    const Clock::time_point now = Clock::now();
    if (interval <= std::chrono::milliseconds::zero()) return now;
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
        Clock::time_point::max() - now);
    if (interval >= remaining) return Clock::time_point::max();
    return now + std::chrono::duration_cast<Clock::duration>(interval);
}

[[nodiscard]] Status invoke_fault(const SnapshotOptions& options,
                                  const SnapshotFaultPoint point) noexcept {
    if (!options.fault_injector) return Status::success();
    try {
        return options.fault_injector(point);
    } catch (const std::exception& exception) {
        return Status::error(ErrorCode::internal_error,
                             "snapshot: fault injector threw: " +
                                 std::string{exception.what()});
    } catch (...) {
        return Status::error(ErrorCode::internal_error,
                             "snapshot: fault injector threw");
    }
}

}  // namespace

class SnapshotManager::Impl final {
public:
    Impl(storage::KVStore& store, std::shared_ptr<WALManager> wal,
         SnapshotOptions options)
        : store_(store), wal_(std::move(wal)), options_(std::move(options)),
          next_automatic_(next_automatic_time(options_.automatic_interval)),
          worker_([this](const std::stop_token token) { run(token); }) {}

    ~Impl() { static_cast<void>(shutdown(false)); }

    [[nodiscard]] Status trigger() { return request_snapshot(false); }

    [[nodiscard]] Status request_snapshot(const bool require_new_generation) {
        std::unique_lock lock{mutex_};
        if (stopping_ || stopped_) {
            return Status::error(ErrorCode::io_error,
                                 "snapshot: manager is stopping");
        }
        if (require_new_generation && requested_generation_ > completed_generation_) {
            condition_.wait(lock, [this] {
                return requested_generation_ == completed_generation_ || stopping_ ||
                       stopped_;
            });
            if (stopping_ || stopped_) {
                return Status::error(ErrorCode::io_error,
                                     "snapshot: request cancelled by shutdown");
            }
        }
        if (require_new_generation || requested_generation_ == completed_generation_) {
            if (requested_generation_ == std::numeric_limits<std::uint64_t>::max()) {
                return Status::error(ErrorCode::overflow,
                                     "snapshot: request generation exhausted");
            }
            ++requested_generation_;
        }
        const std::uint64_t target = requested_generation_;
        condition_.notify_all();
        condition_.wait(lock, [this, target] {
            return completed_generation_ >= target || stopping_ || stopped_;
        });
        if (completed_generation_ < target) {
            return Status::error(ErrorCode::io_error,
                                 "snapshot: request cancelled by shutdown");
        }
        return last_result_;
    }

    [[nodiscard]] Status shutdown(const bool final_snapshot) {
        const std::lock_guard lifecycle_lock{shutdown_mutex_};
        if (stopped_) return shutdown_result_;
        Status result = Status::success();
        if (final_snapshot) result = request_snapshot(true);
        {
            const std::lock_guard lock{mutex_};
            stopping_ = true;
        }
        condition_.notify_all();
        worker_.request_stop();
        if (worker_.joinable()) worker_.join();
        {
            const std::lock_guard lock{mutex_};
            stopped_ = true;
            running_ = false;
            shutdown_result_ = result;
        }
        condition_.notify_all();
        return result;
    }

    [[nodiscard]] SnapshotStats stats() const {
        const std::lock_guard lock{mutex_};
        SnapshotStats result = stats_;
        result.running = running_;
        return result;
    }

private:
    [[nodiscard]] Status create_one() noexcept {
        try {
            auto captured = store_.capture_snapshot([this] {
                return wal_->stats().last_sequence;
            });
            if (!captured.has_value()) {
                return Status::error(*captured.error().error_code(),
                                     std::string{captured.error().message()});
            }
            const Status flushed = wal_->flush();
            if (!flushed.ok()) return flushed;
            if (wal_->stats().last_flushed_sequence <
                captured.value().recovery_position) {
                return Status::error(
                    ErrorCode::io_error,
                    "snapshot: WAL flush did not reach captured sequence");
            }
            auto published = SnapshotWriter::publish(captured.value(), options_);
            if (!published.has_value()) {
                return Status::error(*published.error().error_code(),
                                     std::string{published.error().message()});
            }
            {
                const std::lock_guard lock{mutex_};
                stats_.last_snapshot = published.value();
                stats_.bytes_published = snapshot_header_size +
                                         published.value().payload_bytes;
                stats_.last_capture_lock_duration_ns =
                    captured.value().capture_lock_duration_ns;
            }
            const Status retention = invoke_fault(
                options_, SnapshotFaultPoint::wal_cleanup);
            if (!retention.ok()) return retention;
            return Status::success();
        } catch (const std::exception& exception) {
            return Status::error(ErrorCode::internal_error,
                                 "snapshot: background failure: " +
                                     std::string{exception.what()});
        } catch (...) {
            return Status::error(ErrorCode::internal_error,
                                 "snapshot: unknown background failure");
        }
    }

    void run(const std::stop_token token) noexcept {
        try {
            while (!token.stop_requested()) {
                std::uint64_t generation = 0U;
                {
                    std::unique_lock lock{mutex_};
                    const bool periodic =
                        options_.automatic_interval > std::chrono::milliseconds::zero();
                    if (periodic) {
                        static_cast<void>(condition_.wait_until(
                            lock, next_automatic_, [this, &token] {
                                return stopping_ || token.stop_requested() ||
                                       requested_generation_ > completed_generation_;
                            }));
                    } else {
                        condition_.wait(lock, [this, &token] {
                            return stopping_ || token.stop_requested() ||
                                   requested_generation_ > completed_generation_;
                        });
                    }
                    if (stopping_ || token.stop_requested()) return;
                    if (periodic && Clock::now() >= next_automatic_ &&
                        requested_generation_ == completed_generation_) {
                        if (requested_generation_ ==
                            std::numeric_limits<std::uint64_t>::max()) {
                            last_result_ = Status::error(
                                ErrorCode::overflow,
                                "snapshot: automatic request generation exhausted");
                            stats_.last_error = last_result_.message();
                            ++stats_.failures;
                            stopping_ = true;
                            condition_.notify_all();
                            return;
                        }
                        ++requested_generation_;
                    }
                    if (requested_generation_ == completed_generation_) continue;
                    generation = requested_generation_;
                    running_ = true;
                    ++stats_.attempts;
                }
                const Clock::time_point started = Clock::now();
                const Status result = create_one();
                const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    Clock::now() - started).count();
                {
                    const std::lock_guard lock{mutex_};
                    last_result_ = result;
                    completed_generation_ = generation;
                    running_ = false;
                    stats_.last_duration_ns = static_cast<std::uint64_t>(elapsed);
                    if (result.ok()) {
                        ++stats_.completed;
                        stats_.last_error.clear();
                    } else {
                        ++stats_.failures;
                        stats_.last_error = result.message();
                    }
                    next_automatic_ = next_automatic_time(options_.automatic_interval);
                }
                condition_.notify_all();
            }
        } catch (...) {
            const std::lock_guard lock{mutex_};
            last_result_ = Status::error(
                ErrorCode::internal_error,
                "snapshot: exception escaped worker entry point");
            stats_.last_error = last_result_.message();
            ++stats_.failures;
            running_ = false;
            completed_generation_ = requested_generation_;
            stopping_ = true;
            condition_.notify_all();
        }
    }

    storage::KVStore& store_;
    std::shared_ptr<WALManager> wal_;
    SnapshotOptions options_;
    mutable std::mutex mutex_;
    std::mutex shutdown_mutex_;
    std::condition_variable condition_;
    SnapshotStats stats_;
    Status last_result_{Status::success()};
    Status shutdown_result_{Status::success()};
    std::uint64_t requested_generation_{0U};
    std::uint64_t completed_generation_{0U};
    bool running_{false};
    bool stopping_{false};
    bool stopped_{false};
    Clock::time_point next_automatic_;
    std::jthread worker_;
};

Result<std::unique_ptr<SnapshotManager>> SnapshotManager::create(
    storage::KVStore& store, std::shared_ptr<WALManager> wal,
    SnapshotOptions options) {
    const Status configured = validate_snapshot_options(options);
    if (!configured.ok()) {
        return Result<std::unique_ptr<SnapshotManager>>::failure(
            *configured.error_code(), std::string{configured.message()});
    }
    if (!options.enabled || !wal) {
        return Result<std::unique_ptr<SnapshotManager>>::failure(
            ErrorCode::invalid_argument,
            "snapshot: enabled manager requires a WAL");
    }
    const Status injected = invoke_fault(
        options, SnapshotFaultPoint::background_thread_start);
    if (!injected.ok()) {
        return Result<std::unique_ptr<SnapshotManager>>::failure(
            *injected.error_code(), std::string{injected.message()});
    }
    try {
        return Result<std::unique_ptr<SnapshotManager>>::success(
            std::unique_ptr<SnapshotManager>{new SnapshotManager{
                std::make_unique<Impl>(store, std::move(wal), std::move(options))}});
    } catch (const std::exception& exception) {
        return Result<std::unique_ptr<SnapshotManager>>::failure(
            ErrorCode::internal_error,
            "snapshot: cannot start worker: " + std::string{exception.what()});
    }
}

SnapshotManager::SnapshotManager(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

SnapshotManager::~SnapshotManager() = default;

Status SnapshotManager::trigger() { return impl_->trigger(); }

Status SnapshotManager::shutdown(const bool create_final_snapshot) {
    return impl_->shutdown(create_final_snapshot);
}

SnapshotStats SnapshotManager::stats() const { return impl_->stats(); }

}  // namespace memkv::persistence

#include "memkv/persistence/wal.hpp"

#include "wal_internal.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace memkv::persistence {
namespace {

using Clock = std::chrono::steady_clock;

[[nodiscard]] Status io_status(const std::string& operation,
                               const int error_number = errno) {
    return Status::error(ErrorCode::io_error,
                         "wal: " + operation + ": " +
                             std::system_category().message(error_number));
}

[[nodiscard]] Status write_all(const int descriptor,
                               const std::span<const std::byte> bytes) {
    std::size_t written = 0U;
    while (written < bytes.size()) {
        const std::size_t remaining = bytes.size() - written;
        const unsigned int request = static_cast<unsigned int>(std::min(
            remaining, static_cast<std::size_t>(
                           std::numeric_limits<unsigned int>::max())));
        const auto result = ::write(descriptor, bytes.data() + written, request);
        if (result > 0) {
            written += static_cast<std::size_t>(result);
        } else if (result < 0 && errno == EINTR) {
            continue;
        } else {
            return io_status("write segment");
        }
    }
    return Status::success();
}

[[nodiscard]] std::int64_t unix_time_ms() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch()).count();
}

[[nodiscard]] std::size_t estimated_record_size(
    const storage::MutationRecord& record) noexcept {
    std::size_t size = detail::record_header_size + detail::record_trailer_size;
    for (const storage::Mutation& mutation : record.mutations) {
        constexpr std::size_t mutation_header = 28U;
        if (size > std::numeric_limits<std::size_t>::max() - mutation_header -
                       mutation.key.size() - mutation.value.size()) {
            return std::numeric_limits<std::size_t>::max();
        }
        size += mutation_header + mutation.key.size() + mutation.value.size();
    }
    return size;
}

}  // namespace

FlushPolicy FlushPolicy::always() noexcept { return FlushPolicy{}; }

FlushPolicy FlushPolicy::every_n_operations(const std::size_t count) {
    if (count == 0U) {
        throw std::invalid_argument{"wal: flush operation count must be positive"};
    }
    return FlushPolicy{FlushPolicyKind::every_operations, count,
                       std::chrono::milliseconds{100}};
}

FlushPolicy FlushPolicy::every(const std::chrono::milliseconds interval) {
    if (interval <= std::chrono::milliseconds::zero()) {
        throw std::invalid_argument{"wal: flush interval must be positive"};
    }
    return FlushPolicy{FlushPolicyKind::every_interval, 1U, interval};
}

class WALManager::Impl final {
public:
    struct Completion final {
        std::mutex mutex;
        std::condition_variable ready;
        Status status{Status::success()};
        bool done{false};
    };

    struct Pending final {
        storage::MutationRecord record;
        std::uint64_t sequence{0U};
        std::size_t estimated_bytes{0U};
        Clock::time_point submitted_at;
        std::shared_ptr<Completion> completion;
    };

    Impl(WALOptions options, detail::ScanSummary scan)
        : options_(std::move(options)),
          next_sequence_(scan.last_sequence + 1U),
          segment_id_(scan.last_segment_id),
          next_interval_flush_(Clock::now() + options_.flush_policy.interval),
          last_sequence_(scan.last_sequence),
          last_flushed_sequence_(scan.last_sequence) {
        partial_tails_repaired_.store(scan.partial_tail ? 1U : 0U,
                                      std::memory_order_relaxed);
        corrupted_tails_repaired_.store(scan.corrupted_tail ? 1U : 0U,
                                        std::memory_order_relaxed);
        if ((scan.partial_tail || scan.corrupted_tail) && !scan.tail_path.empty()) {
            std::error_code error;
            std::filesystem::resize_file(scan.tail_path,
                                         scan.last_valid_tail_offset, error);
            if (error) {
                throw std::system_error{error, "wal: truncate invalid tail"};
            }
            const std::string tail_text = scan.tail_path.string();
            const int tail_descriptor = ::open(
                tail_text.c_str(), O_RDWR | O_CLOEXEC);
            if (tail_descriptor < 0) {
                throw std::system_error{errno, std::system_category(),
                                        "wal: open repaired tail"};
            }
            int sync_result = 0;
            do {
                sync_result = ::fdatasync(tail_descriptor);
            } while (sync_result != 0 && errno == EINTR);
            const int sync_error = errno;
            static_cast<void>(::close(tail_descriptor));
            if (sync_result != 0) {
                throw std::system_error{sync_error, std::system_category(),
                                        "wal: sync repaired tail"};
            }
        }
        const Status opened = open_next_segment(next_sequence_);
        if (!opened.ok()) {
            if (descriptor_ >= 0) {
                static_cast<void>(::close(descriptor_));
                descriptor_ = -1;
            }
            throw std::runtime_error{std::string{opened.message()}};
        }
        try {
            writer_ = std::thread{[this] { writer_loop(); }};
        } catch (...) {
            static_cast<void>(::close(descriptor_));
            descriptor_ = -1;
            throw;
        }
    }

    ~Impl() {
        try { static_cast<void>(close()); } catch (...) {}
    }

    [[nodiscard]] Status append(storage::MutationRecord record) {
        const Clock::time_point started = Clock::now();
        const std::size_t estimate = estimated_record_size(record);
        if (estimate > options_.maximum_record_bytes ||
            estimate > options_.maximum_pending_bytes) {
            return Status::error(ErrorCode::invalid_argument,
                                 "wal: mutation exceeds configured queue or record limit");
        }
        auto completion = std::make_shared<Completion>();
        {
            std::unique_lock lock{mutex_};
            space_available_.wait(lock, [this, estimate] {
                return !accepting_ || fatal_error_ ||
                       pending_bytes_ <= options_.maximum_pending_bytes - estimate;
            });
            if (fatal_error_) return *fatal_error_;
            if (next_sequence_ == 0U) {
                return Status::error(ErrorCode::overflow,
                                     "wal: sequence number space exhausted");
            }
            if (!accepting_) {
                return Status::error(ErrorCode::io_error, "wal: manager is closed");
            }
            const std::uint64_t sequence = next_sequence_++;
            queue_.push_back(Pending{std::move(record), sequence, estimate,
                                     started, completion});
            pending_bytes_ += estimate;
        }
        work_available_.notify_one();
        std::unique_lock completion_lock{completion->mutex};
        completion->ready.wait(completion_lock, [&completion] { return completion->done; });
        const auto latency = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 Clock::now() - started).count();
        total_append_latency_ns_.fetch_add(static_cast<std::uint64_t>(latency),
                                           std::memory_order_relaxed);
        return completion->status;
    }

    [[nodiscard]] Status flush() {
        std::unique_lock lock{mutex_};
        if (fatal_error_) return *fatal_error_;
        const std::uint64_t target = next_sequence_ - 1U;
        flush_requested_ = true;
        work_available_.notify_one();
        state_changed_.wait(lock, [this, target] {
            return fatal_error_.has_value() ||
                   last_flushed_sequence_.load(std::memory_order_acquire) >= target;
        });
        return fatal_error_ ? *fatal_error_ : Status::success();
    }

    [[nodiscard]] Status rotate() {
        std::unique_lock lock{mutex_};
        if (fatal_error_) return *fatal_error_;
        if (rotation_generation_ == std::numeric_limits<std::uint64_t>::max()) {
            return Status::error(ErrorCode::overflow,
                                 "wal: rotation generation space exhausted");
        }
        const std::uint64_t generation = rotation_generation_ + 1U;
        requested_rotation_generation_ = generation;
        requested_rotation_sequence_ = next_sequence_ - 1U;
        flush_requested_ = true;
        work_available_.notify_one();
        state_changed_.wait(lock, [this, generation] {
            return fatal_error_.has_value() || rotation_generation_ >= generation;
        });
        return fatal_error_ ? *fatal_error_ : Status::success();
    }

    [[nodiscard]] Status close() {
        {
            const std::lock_guard lock{mutex_};
            if (!accepting_ && !writer_.joinable()) {
                return fatal_error_ ? *fatal_error_ : Status::success();
            }
            accepting_ = false;
            stopping_ = true;
            flush_requested_ = true;
        }
        work_available_.notify_all();
        space_available_.notify_all();
        if (writer_.joinable()) writer_.join();
        if (descriptor_ >= 0) {
            static_cast<void>(::close(descriptor_));
            descriptor_ = -1;
        }
        const std::lock_guard lock{mutex_};
        return fatal_error_ ? *fatal_error_ : Status::success();
    }

    [[nodiscard]] WALStats stats() const noexcept {
        WALStats result;
        result.records_appended = records_appended_.load(std::memory_order_relaxed);
        result.bytes_written = bytes_written_.load(std::memory_order_relaxed);
        result.write_batches = write_batches_.load(std::memory_order_relaxed);
        result.sync_count = sync_count_.load(std::memory_order_relaxed);
        result.rotations = rotations_.load(std::memory_order_relaxed);
        result.partial_tails_repaired =
            partial_tails_repaired_.load(std::memory_order_relaxed);
        result.corrupted_tails_repaired =
            corrupted_tails_repaired_.load(std::memory_order_relaxed);
        result.last_sequence = last_sequence_.load(std::memory_order_relaxed);
        result.last_flushed_sequence =
            last_flushed_sequence_.load(std::memory_order_relaxed);
        result.total_append_latency_ns =
            total_append_latency_ns_.load(std::memory_order_relaxed);
        result.total_sync_latency_ns =
            total_sync_latency_ns_.load(std::memory_order_relaxed);
        const std::lock_guard lock{mutex_};
        result.pending_bytes = pending_bytes_;
        return result;
    }

private:
    [[nodiscard]] Status open_next_segment(const std::uint64_t first_sequence) {
        if (descriptor_ >= 0) {
            static_cast<void>(::close(descriptor_));
            descriptor_ = -1;
        }
        if (segment_id_ == std::numeric_limits<std::uint64_t>::max()) {
            return Status::error(ErrorCode::overflow,
                                 "wal: segment ID space exhausted");
        }
        ++segment_id_;
        const auto path = detail::segment_path(options_.directory, segment_id_);
        const std::string path_text = path.string();
        descriptor_ = ::open(path_text.c_str(),
                             O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0640);
        if (descriptor_ < 0) return io_status("create segment " + path.string());
        const auto header = detail::encode_segment_header(segment_id_, first_sequence);
        const Status written = write_all(descriptor_, header);
        if (!written.ok()) return written;
        while (::fdatasync(descriptor_) != 0) {
            if (errno != EINTR) return io_status("sync new segment header");
        }
        const std::string directory_text = options_.directory.string();
        const int directory_descriptor = ::open(
            directory_text.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (directory_descriptor < 0) return io_status("open WAL directory");
        int sync_result = 0;
        do {
            sync_result = ::fsync(directory_descriptor);
        } while (sync_result != 0 && errno == EINTR);
        const int sync_error = errno;
        static_cast<void>(::close(directory_descriptor));
        if (sync_result != 0) return io_status("sync WAL directory", sync_error);
        segment_bytes_ = header.size();
        bytes_written_.fetch_add(header.size(), std::memory_order_relaxed);
        return Status::success();
    }

    [[nodiscard]] Status sync_file() {
        if (unsynced_operations_ == 0U) {
            last_flushed_sequence_.store(last_sequence_.load(std::memory_order_acquire),
                                         std::memory_order_release);
            return Status::success();
        }
        const Clock::time_point started = Clock::now();
        while (::fdatasync(descriptor_) != 0) {
            if (errno != EINTR) return io_status("fdatasync");
        }
        const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 Clock::now() - started).count();
        total_sync_latency_ns_.fetch_add(static_cast<std::uint64_t>(elapsed),
                                         std::memory_order_relaxed);
        sync_count_.fetch_add(1U, std::memory_order_relaxed);
        unsynced_operations_ = 0U;
        last_flushed_sequence_.store(last_sequence_.load(std::memory_order_acquire),
                                     std::memory_order_release);
        next_interval_flush_ = Clock::now() + options_.flush_policy.interval;
        return Status::success();
    }

    void complete(Pending& pending, const Status& status) noexcept {
        {
            const std::lock_guard lock{pending.completion->mutex};
            pending.completion->status = status;
            pending.completion->done = true;
        }
        pending.completion->ready.notify_one();
    }

    void fail(const Status& status, std::vector<Pending>& batch) noexcept {
        {
            const std::lock_guard lock{mutex_};
            fatal_error_ = status;
            accepting_ = false;
            for (Pending& pending : queue_) complete(pending, status);
            queue_.clear();
            pending_bytes_ = 0U;
        }
        for (Pending& pending : batch) complete(pending, status);
        space_available_.notify_all();
        state_changed_.notify_all();
    }

    [[nodiscard]] Status write_pending(Pending& pending) {
        auto encoded = detail::encode_record(pending.record, pending.sequence,
                                             unix_time_ms(),
                                             options_.maximum_record_bytes);
        if (!encoded.has_value()) {
            return Status::error(*encoded.error().error_code(),
                                 std::string{encoded.error().message()});
        }
        const auto& bytes = encoded.value();
        if (segment_bytes_ > detail::segment_header_size &&
            bytes.size() > options_.maximum_segment_bytes - segment_bytes_) {
            Status status = sync_file();
            if (!status.ok()) return status;
            status = open_next_segment(pending.sequence);
            if (!status.ok()) return status;
            rotations_.fetch_add(1U, std::memory_order_relaxed);
        }
        const Status status = write_all(descriptor_, bytes);
        if (!status.ok()) return status;
        segment_bytes_ += bytes.size();
        bytes_written_.fetch_add(bytes.size(), std::memory_order_relaxed);
        write_batches_.fetch_add(1U, std::memory_order_relaxed);
        records_appended_.fetch_add(1U, std::memory_order_relaxed);
        last_sequence_.store(pending.sequence, std::memory_order_release);
        ++unsynced_operations_;
        return Status::success();
    }

    [[nodiscard]] Status write_grouped(std::vector<Pending>& batch) {
        std::vector<std::vector<std::byte>> records;
        records.reserve(batch.size());
        for (const Pending& pending : batch) {
            auto encoded = detail::encode_record(pending.record, pending.sequence,
                                                 unix_time_ms(),
                                                 options_.maximum_record_bytes);
            if (!encoded.has_value()) {
                return Status::error(*encoded.error().error_code(),
                                     std::string{encoded.error().message()});
            }
            records.push_back(std::move(encoded).value());
        }
        std::size_t index = 0U;
        while (index < records.size()) {
            if (segment_bytes_ > detail::segment_header_size &&
                records[index].size() > options_.maximum_segment_bytes - segment_bytes_) {
                Status status = sync_file();
                if (!status.ok()) return status;
                status = open_next_segment(batch[index].sequence);
                if (!status.ok()) return status;
                rotations_.fetch_add(1U, std::memory_order_relaxed);
            }
            std::size_t end = index;
            std::size_t group_bytes = 0U;
            const std::size_t segment_available =
                options_.maximum_segment_bytes - segment_bytes_;
            while (end < records.size() && group_bytes <= segment_available &&
                   records[end].size() <= segment_available - group_bytes &&
                   (end == index ||
                    (group_bytes <= options_.maximum_batch_bytes &&
                     records[end].size() <=
                         options_.maximum_batch_bytes - group_bytes))) {
                group_bytes += records[end].size();
                ++end;
            }
            std::vector<std::byte> output;
            output.reserve(group_bytes);
            for (std::size_t item = index; item < end; ++item) {
                output.insert(output.end(), records[item].begin(), records[item].end());
            }
            Status status = write_all(descriptor_, output);
            if (!status.ok()) return status;
            segment_bytes_ += output.size();
            bytes_written_.fetch_add(output.size(), std::memory_order_relaxed);
            write_batches_.fetch_add(1U, std::memory_order_relaxed);
            for (std::size_t item = index; item < end; ++item) {
                records_appended_.fetch_add(1U, std::memory_order_relaxed);
                last_sequence_.store(batch[item].sequence, std::memory_order_release);
                ++unsynced_operations_;
            }
            if (options_.flush_policy.kind == FlushPolicyKind::every_operations &&
                unsynced_operations_ >= options_.flush_policy.operation_count) {
                status = sync_file();
                if (!status.ok()) return status;
            }
            for (std::size_t item = index; item < end; ++item) {
                complete(batch[item], Status::success());
            }
            index = end;
        }
        return Status::success();
    }
    void writer_loop() noexcept {
        std::vector<Pending> batch;
        while (true) {
            bool explicit_flush = false;
            std::uint64_t rotation_request = 0U;
            std::uint64_t rotation_sequence = 0U;
            {
                std::unique_lock lock{mutex_};
                const auto predicate = [this] {
                    return stopping_ || flush_requested_ ||
                           requested_rotation_generation_ > rotation_generation_ ||
                           !queue_.empty();
                };
                if (options_.flush_policy.kind == FlushPolicyKind::every_interval &&
                    unsynced_operations_ > 0U) {
                    static_cast<void>(work_available_.wait_until(
                        lock, next_interval_flush_, predicate));
                } else {
                    work_available_.wait(lock, predicate);
                }
                const std::size_t limit = options_.maximum_batch_bytes;
                std::size_t selected = 0U;
                while (!queue_.empty() &&
                       (batch.empty() ||
                        (selected <= limit &&
                         queue_.front().estimated_bytes <= limit - selected))) {
                    selected += queue_.front().estimated_bytes;
                    batch.push_back(std::move(queue_.front()));
                    queue_.pop_front();
                }
                if (selected <= pending_bytes_) pending_bytes_ -= selected;
                explicit_flush = std::exchange(flush_requested_, false);
                rotation_request = requested_rotation_generation_;
                rotation_sequence = requested_rotation_sequence_;
            }
            space_available_.notify_all();

            Status status = Status::success();
            if (options_.flush_policy.kind == FlushPolicyKind::always) {
                for (Pending& pending : batch) {
                    status = write_pending(pending);
                    if (!status.ok()) break;
                    status = sync_file();
                    if (!status.ok()) break;
                    complete(pending, Status::success());
                }
            } else {
                status = write_grouped(batch);
            }
            if (!status.ok()) {
                fail(status, batch);
                return;
            }
            batch.clear();

            const bool interval_due =
                options_.flush_policy.kind == FlushPolicyKind::every_interval &&
                unsynced_operations_ > 0U && Clock::now() >= next_interval_flush_;
            const bool rotation_ready = rotation_request > rotation_generation_ &&
                last_sequence_.load(std::memory_order_acquire) >= rotation_sequence;
            if (explicit_flush || interval_due || stopping_ || rotation_ready) {
                status = sync_file();
                if (!status.ok()) {
                    fail(status, batch);
                    return;
                }
            }
            if (rotation_ready) {
                status = open_next_segment(
                    last_sequence_.load(std::memory_order_acquire) + 1U);
                if (!status.ok()) {
                    fail(status, batch);
                    return;
                }
                rotations_.fetch_add(1U, std::memory_order_relaxed);
                {
                    const std::lock_guard lock{mutex_};
                    rotation_generation_ = rotation_request;
                }
            }
            state_changed_.notify_all();
            {
                const std::lock_guard lock{mutex_};
                if (stopping_ && queue_.empty()) return;
            }
        }
    }

    WALOptions options_;
    mutable std::mutex mutex_;
    std::condition_variable work_available_;
    std::condition_variable space_available_;
    std::condition_variable state_changed_;
    std::deque<Pending> queue_;
    std::thread writer_;
    std::optional<Status> fatal_error_;
    std::size_t pending_bytes_{0U};
    std::uint64_t next_sequence_{1U};
    std::uint64_t segment_id_{0U};
    std::size_t segment_bytes_{0U};
    std::size_t unsynced_operations_{0U};
    std::uint64_t requested_rotation_generation_{0U};
    std::uint64_t requested_rotation_sequence_{0U};
    std::uint64_t rotation_generation_{0U};
    Clock::time_point next_interval_flush_;
    int descriptor_{-1};
    bool accepting_{true};
    bool stopping_{false};
    bool flush_requested_{false};
    std::atomic<std::uint64_t> records_appended_{0U};
    std::atomic<std::uint64_t> bytes_written_{0U};
    std::atomic<std::uint64_t> write_batches_{0U};
    std::atomic<std::uint64_t> sync_count_{0U};
    std::atomic<std::uint64_t> rotations_{0U};
    std::atomic<std::uint64_t> partial_tails_repaired_{0U};
    std::atomic<std::uint64_t> corrupted_tails_repaired_{0U};
    std::atomic<std::uint64_t> last_sequence_{0U};
    std::atomic<std::uint64_t> last_flushed_sequence_{0U};
    std::atomic<std::uint64_t> total_append_latency_ns_{0U};
    std::atomic<std::uint64_t> total_sync_latency_ns_{0U};
};

Result<std::shared_ptr<WALManager>> WALManager::open(WALOptions options) {
    if (options.directory.empty() ||
        options.maximum_segment_bytes <= detail::segment_header_size ||
        options.maximum_record_bytes <=
            detail::record_header_size + detail::record_trailer_size ||
        options.maximum_batch_bytes == 0U || options.maximum_pending_bytes == 0U ||
        options.maximum_record_bytes > options.maximum_segment_bytes -
                                           detail::segment_header_size ||
        (options.flush_policy.kind != FlushPolicyKind::always &&
         options.flush_policy.kind != FlushPolicyKind::every_operations &&
         options.flush_policy.kind != FlushPolicyKind::every_interval) ||
        (options.flush_policy.kind == FlushPolicyKind::every_operations &&
         options.flush_policy.operation_count == 0U) ||
        (options.flush_policy.kind == FlushPolicyKind::every_interval &&
         options.flush_policy.interval <= std::chrono::milliseconds::zero())) {
        return Result<std::shared_ptr<WALManager>>::failure(
            ErrorCode::invalid_argument, "wal: invalid manager options");
    }
    try {
        std::error_code error;
        std::filesystem::create_directories(options.directory, error);
        if (error) {
            return Result<std::shared_ptr<WALManager>>::failure(
                ErrorCode::io_error, "wal: cannot create directory: " + error.message());
        }
        auto scan = detail::scan_segments(options.directory,
                                          options.maximum_record_bytes,
                                          options.maximum_segment_bytes);
        if (!scan.has_value()) {
            return Result<std::shared_ptr<WALManager>>::failure(
                *scan.error().error_code(), std::string{scan.error().message()});
        }
        if (scan.value().last_sequence == std::numeric_limits<std::uint64_t>::max()) {
            return Result<std::shared_ptr<WALManager>>::failure(
                ErrorCode::overflow, "wal: sequence number space exhausted");
        }
        auto manager = std::shared_ptr<WALManager>{
            new WALManager{std::make_unique<Impl>(std::move(options), scan.value())}};
        return Result<std::shared_ptr<WALManager>>::success(std::move(manager));
    } catch (const std::exception& exception) {
        return Result<std::shared_ptr<WALManager>>::failure(
            ErrorCode::io_error, "wal: open failed: " + std::string{exception.what()});
    }
}

WALManager::WALManager(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
WALManager::~WALManager() = default;
Status WALManager::append(storage::MutationRecord record) {
    return impl_->append(std::move(record));
}
Status WALManager::flush() { return impl_->flush(); }
Status WALManager::rotate() { return impl_->rotate(); }
Status WALManager::close() { return impl_->close(); }
WALStats WALManager::stats() const noexcept { return impl_->stats(); }

}  // namespace memkv::persistence

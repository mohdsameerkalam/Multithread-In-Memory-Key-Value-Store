#pragma once

#include "memkv/common/result.hpp"
#include "memkv/storage/kv_store.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace memkv::persistence {

inline constexpr std::uint16_t snapshot_format_version = 1U;
inline constexpr std::size_t snapshot_header_size = 64U;
inline constexpr std::size_t snapshot_record_header_size = 32U;

enum class SnapshotValidationMode : std::uint8_t {
    checksum = 1U,
    strict = 2U,
};

/** Deterministic test seam; production leaves the callback empty. */
enum class SnapshotFaultPoint : std::uint8_t {
    temporary_file_create,
    header_write,
    record_write,
    userspace_flush,
    file_synchronization,
    validation,
    rename,
    directory_synchronization,
    restore,
    background_thread_start,
    temporary_cleanup,
    wal_cleanup,
};

using SnapshotFaultInjector = std::function<Status(SnapshotFaultPoint)>;

struct SnapshotOptions final {
    bool enabled{false};
    std::filesystem::path file_path{"snapshot.bin"};
    std::filesystem::path temporary_path{"snapshot.tmp"};
    std::chrono::milliseconds automatic_interval{std::chrono::minutes{5}};
    bool snapshot_on_shutdown{true};
    std::uint64_t maximum_snapshot_bytes{1024ULL * 1024ULL * 1024ULL};
    std::uint32_t maximum_key_bytes{1024U * 1024U};
    std::uint32_t maximum_value_bytes{16U * 1024U * 1024U};
    SnapshotValidationMode validation_mode{SnapshotValidationMode::strict};
    std::size_t retained_snapshot_count{1U};
    SnapshotFaultInjector fault_injector;
};

struct SnapshotMetadata final {
    std::uint16_t format_version{snapshot_format_version};
    std::int64_t created_at_unix_ms{0};
    std::uint64_t record_count{0U};
    std::uint64_t wal_sequence{0U};
    std::uint64_t payload_bytes{0U};
    std::uint32_t payload_checksum{0U};
};

struct SnapshotImage final {
    SnapshotMetadata metadata;
    std::vector<storage::SnapshotRecord> records;
};

struct SnapshotStats final {
    std::uint64_t attempts{0U};
    std::uint64_t completed{0U};
    std::uint64_t failures{0U};
    std::uint64_t bytes_published{0U};
    std::uint64_t last_duration_ns{0U};
    bool running{false};
    std::uint64_t last_capture_lock_duration_ns{0U};
    std::optional<SnapshotMetadata> last_snapshot;
    std::string last_error;
};

[[nodiscard]] Status validate_snapshot_options(const SnapshotOptions& options);

class SnapshotReader final {
public:
    /** Missing files are reported as io_error; callers decide whether absence is normal. */
    [[nodiscard]] static Result<SnapshotImage> read(
        const std::filesystem::path& path, const SnapshotOptions& options);
    [[nodiscard]] static Result<SnapshotMetadata> validate(
        const std::filesystem::path& path, const SnapshotOptions& options);
};

class SnapshotWriter final {
public:
    /** Writes, syncs, validates, atomically publishes, then syncs the directory. */
    [[nodiscard]] static Result<SnapshotMetadata> publish(
        const storage::CapturedSnapshot& snapshot, const SnapshotOptions& options);
};

class WALManager;

/** One condition-variable-driven worker coordinating capture and publication. */
class SnapshotManager final {
public:
    [[nodiscard]] static Result<std::unique_ptr<SnapshotManager>> create(
        storage::KVStore& store,
        std::shared_ptr<WALManager> wal,
        SnapshotOptions options);
    ~SnapshotManager();

    SnapshotManager(const SnapshotManager&) = delete;
    SnapshotManager& operator=(const SnapshotManager&) = delete;

    /** Coalesces concurrent callers and waits for the shared attempt to finish. */
    [[nodiscard]] Status trigger();
    /** Waits for active work, optionally publishes a final snapshot, and joins. */
    [[nodiscard]] Status shutdown(bool create_final_snapshot);
    [[nodiscard]] SnapshotStats stats() const;

private:
    class Impl;
    explicit SnapshotManager(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

}  // namespace memkv::persistence

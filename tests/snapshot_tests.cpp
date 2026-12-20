#include "memkv/persistence/persistent_store.hpp"
#include "memkv/persistence/snapshot.hpp"
#include "test_support.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using memkv::persistence::PersistentStore;
using memkv::persistence::PersistentStoreOptions;
using memkv::persistence::SnapshotFaultPoint;
using memkv::persistence::SnapshotReader;

class TemporaryDirectory final {
public:
    explicit TemporaryDirectory(const std::string& label) {
        static std::atomic<std::uint64_t> next{0U};
        path_ = std::filesystem::temp_directory_path() /
            ("memkv-snapshot-" + label + '-' +
             std::to_string(next.fetch_add(1U)));
        std::filesystem::create_directories(path_);
    }
    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
private:
    std::filesystem::path path_;
};

[[nodiscard]] PersistentStoreOptions options_for(
    const std::filesystem::path& directory) {
    PersistentStoreOptions options;
    options.storage.shard_count = 8U;
    options.storage.initial_capacity_per_shard = 8U;
    options.wal.directory = directory / "wal";
    options.wal.flush_policy = memkv::persistence::FlushPolicy::always();
    options.snapshot.enabled = true;
    options.snapshot.file_path = directory / "state.snap";
    options.snapshot.temporary_path = directory / "state.tmp";
    options.snapshot.automatic_interval = 0ms;
    options.snapshot.snapshot_on_shutdown = false;
    options.snapshot.maximum_snapshot_bytes = 64U * 1024U * 1024U;
    options.snapshot.maximum_key_bytes = 1024U * 1024U;
    options.snapshot.maximum_value_bytes = 4U * 1024U * 1024U;
    return options;
}

void flip_byte(const std::filesystem::path& path, const std::uint64_t offset) {
    std::fstream file{path, std::ios::binary | std::ios::in | std::ios::out};
    file.seekg(static_cast<std::streamoff>(offset));
    char byte = 0;
    file.read(&byte, 1);
    memkv::test::require(file.good(), "corruption target must be readable");
    byte ^= 0x5A;
    file.seekp(static_cast<std::streamoff>(offset));
    file.write(&byte, 1);
    file.flush();
}

void verify_empty_and_full_snapshot_restore() {
    TemporaryDirectory empty_directory{"empty"};
    auto empty_options = options_for(empty_directory.path());
    auto empty_opened = PersistentStore::open(empty_options);
    memkv::test::require(empty_opened.has_value(), "empty store must open");
    auto empty = std::move(empty_opened).value();
    memkv::test::require(empty->trigger_snapshot().ok(),
                         "empty snapshot must publish");
    auto empty_image = SnapshotReader::read(
        empty_options.snapshot.file_path, empty_options.snapshot);
    memkv::test::require(empty_image.has_value() &&
                             empty_image.value().metadata.record_count == 0U &&
                             empty_image.value().metadata.format_version == 1U,
                         "empty snapshot metadata must be exact");
    static_cast<void>(empty->close());

    TemporaryDirectory directory{"correctness"};
    auto options = options_for(directory.path());
    auto opened = PersistentStore::open(options);
    memkv::test::require(opened.has_value(), "snapshot store must open");
    auto store = std::move(opened).value();
    const std::string binary_key{"a\0b", 3U};
    const std::string binary_value{"x\0y\xFF", 4U};
    memkv::test::require(store->storage().set(binary_key, binary_value).has_value(),
                         "binary SET must succeed");
    memkv::test::require(store->storage().set("empty", "").has_value(),
                         "empty value SET must succeed");
    static_cast<void>(store->storage().set("overwrite", "old"));
    const auto overwritten = store->storage().set("overwrite", "new");
    static_cast<void>(store->storage().set("deleted", "gone"));
    static_cast<void>(store->storage().erase("deleted"));
    static_cast<void>(store->storage().set("ttl", "live", 30s));
    static_cast<void>(store->storage().set("large", std::string(256U * 1024U, 'v')));
    const std::uint64_t checkpoint = store->wal_stats().last_sequence;
    memkv::test::require(store->trigger_snapshot().ok(), "manual snapshot must succeed");
    const auto stats = store->snapshot_stats();
    memkv::test::require(stats.completed == 1U && stats.last_snapshot &&
                             stats.last_snapshot->wal_sequence == checkpoint,
                         "snapshot status must expose the published checkpoint");
    auto image = SnapshotReader::read(options.snapshot.file_path, options.snapshot);
    memkv::test::require(image.has_value() && image.value().metadata.record_count == 5U &&
                             image.value().metadata.payload_checksum != 0U,
                         "snapshot must contain only current logical records");
    static_cast<void>(store->close());

    auto reopened = PersistentStore::open(options);
    memkv::test::require(reopened.has_value(), "valid snapshot must restore");
    auto recovered = std::move(reopened).value();
    const auto binary = recovered->storage().get(binary_key);
    memkv::test::require(binary.has_value() && binary.value() &&
                             binary.value()->value == binary_value,
                         "binary key and value must round trip exactly");
    memkv::test::require(recovered->storage().get("empty").value()->value.empty() &&
                             recovered->storage().get("overwrite").value()->value == "new" &&
                             recovered->storage().get("overwrite").value()->version ==
                                 overwritten.value().version &&
                             !recovered->storage().exists("deleted").value() &&
                             recovered->storage().ttl("ttl").value().status ==
                                 memkv::storage::TtlStatus::expiring,
                         "restore must preserve values, versions, deletes, and TTL");
    memkv::test::require(recovered->recovery_report().snapshot_loaded &&
                             recovered->recovery_report().records_replayed == 0U,
                         "WAL records included in the snapshot must not replay");
}

void verify_snapshot_plus_wal_tail() {
    TemporaryDirectory directory{"wal-tail"};
    auto options = options_for(directory.path());
    {
        auto opened = PersistentStore::open(options);
        auto store = std::move(opened).value();
        static_cast<void>(store->storage().set("base", "snapshot"));
        memkv::test::require(store->trigger_snapshot().ok(), "base snapshot must succeed");
        static_cast<void>(store->storage().set("base", "newer"));
        static_cast<void>(store->storage().set("tail", "wal"));
        static_cast<void>(store->close());
    }
    auto reopened = PersistentStore::open(options);
    memkv::test::require(reopened.has_value() &&
                             reopened.value()->storage().get("base").value()->value == "newer" &&
                             reopened.value()->storage().get("tail").value()->value == "wal" &&
                             reopened.value()->recovery_report().records_replayed == 2U,
                         "recovery must replay only WAL records newer than the snapshot");
}

void verify_corruption_and_partial_detection() {
    TemporaryDirectory directory{"corruption"};
    auto options = options_for(directory.path());
    {
        auto opened = PersistentStore::open(options);
        auto store = std::move(opened).value();
        static_cast<void>(store->storage().set("key", "value"));
        memkv::test::require(store->trigger_snapshot().ok(), "test snapshot must succeed");
        static_cast<void>(store->close());
    }
    const auto active = options.snapshot.file_path;
    const auto backup = directory.path() / "backup.snap";
    std::filesystem::copy_file(active, backup);
    const auto restore_backup = [&] {
        std::filesystem::copy_file(
            backup, active, std::filesystem::copy_options::overwrite_existing);
    };

    flip_byte(active, 0U);
    memkv::test::require(!SnapshotReader::read(active, options.snapshot).has_value(),
                         "invalid magic must be rejected");
    restore_backup();
    flip_byte(active, 8U);
    memkv::test::require(!SnapshotReader::read(active, options.snapshot).has_value(),
                         "unsupported version must be rejected");
    restore_backup();
    flip_byte(active, 20U);
    memkv::test::require(!SnapshotReader::read(active, options.snapshot).has_value(),
                         "corrupted header must be rejected");
    restore_backup();
    flip_byte(active, std::filesystem::file_size(active) - 1U);
    memkv::test::require(!SnapshotReader::read(active, options.snapshot).has_value(),
                         "corrupted record payload must fail checksum validation");
    restore_backup();
    std::filesystem::resize_file(active, 20U);
    memkv::test::require(!SnapshotReader::read(active, options.snapshot).has_value(),
                         "truncated header must be rejected");
    restore_backup();
    std::filesystem::resize_file(active, std::filesystem::file_size(active) - 1U);
    memkv::test::require(!SnapshotReader::read(active, options.snapshot).has_value(),
                         "truncated record must be rejected");
    restore_backup();
    {
        std::ofstream trailing{active, std::ios::binary | std::ios::app};
        trailing.put('x');
    }
    memkv::test::require(!SnapshotReader::read(active, options.snapshot).has_value(),
                         "trailing garbage must be rejected");
    restore_backup();

    flip_byte(active, std::filesystem::file_size(active) - 1U);
    auto corrupt_startup = PersistentStore::open(options);
    memkv::test::require(!corrupt_startup.has_value(),
                         "corrupted active snapshot must fail safe startup");
}

void verify_atomic_failure_preserves_previous_snapshot() {
    TemporaryDirectory directory{"atomic"};
    auto options = options_for(directory.path());
    std::atomic<bool> fail_rename{false};
    options.snapshot.fault_injector = [&](const SnapshotFaultPoint point) {
        if (point == SnapshotFaultPoint::rename && fail_rename.load()) {
            return memkv::Status::error(memkv::ErrorCode::io_error,
                                        "injected rename failure");
        }
        return memkv::Status::success();
    };
    auto opened = PersistentStore::open(options);
    auto store = std::move(opened).value();
    static_cast<void>(store->storage().set("key", "old"));
    memkv::test::require(store->trigger_snapshot().ok(),
                         "initial snapshot must publish");
    auto before = SnapshotReader::read(options.snapshot.file_path, options.snapshot);
    memkv::test::require(before.has_value(), "initial snapshot must validate");
    static_cast<void>(store->storage().set("key", "new"));
    fail_rename.store(true);
    memkv::test::require(!store->trigger_snapshot().ok(),
                         "injected rename failure must be reported");
    fail_rename.store(false);
    auto after = SnapshotReader::read(options.snapshot.file_path, options.snapshot);
    memkv::test::require(after.has_value() &&
                             after.value().metadata.wal_sequence ==
                                 before.value().metadata.wal_sequence &&
                             after.value().records.front().value == "old" &&
                             !std::filesystem::exists(options.snapshot.temporary_path),
                         "failed publication must preserve the previous active snapshot");
    static_cast<void>(store->close());
}

void verify_prepublication_faults_preserve_active_snapshot() {
    const std::vector<SnapshotFaultPoint> points{
        SnapshotFaultPoint::temporary_cleanup,
        SnapshotFaultPoint::temporary_file_create,
        SnapshotFaultPoint::header_write,
        SnapshotFaultPoint::record_write,
        SnapshotFaultPoint::userspace_flush,
        SnapshotFaultPoint::file_synchronization,
        SnapshotFaultPoint::validation,
        SnapshotFaultPoint::rename,
    };
    for (const SnapshotFaultPoint failure_point : points) {
        TemporaryDirectory directory{"fault-matrix"};
        auto options = options_for(directory.path());
        std::atomic<bool> armed{false};
        options.snapshot.fault_injector = [failure_point, &armed](
                                              const SnapshotFaultPoint point) {
            if (armed.load() && point == failure_point) {
                return memkv::Status::error(memkv::ErrorCode::io_error,
                                            "injected publication failure");
            }
            return memkv::Status::success();
        };
        auto opened = PersistentStore::open(options);
        memkv::test::require(opened.has_value(), "fault-matrix store must open");
        auto store = std::move(opened).value();
        static_cast<void>(store->storage().set("key", "previous"));
        memkv::test::require(store->trigger_snapshot().ok(),
                             "fault-matrix baseline must publish");
        const auto before = SnapshotReader::read(
            options.snapshot.file_path, options.snapshot);
        static_cast<void>(store->storage().set("key", "unpublished"));
        armed.store(true);
        memkv::test::require(!store->trigger_snapshot().ok(),
                             "injected prepublication failure must be returned");
        armed.store(false);
        const auto after = SnapshotReader::read(
            options.snapshot.file_path, options.snapshot);
        memkv::test::require(
            before.has_value() && after.has_value() &&
                after.value().metadata.wal_sequence ==
                    before.value().metadata.wal_sequence &&
                after.value().records.size() == 1U &&
                after.value().records.front().value == "previous" &&
                !std::filesystem::exists(options.snapshot.temporary_path),
            "every prepublication failure must retain the prior active snapshot");
        static_cast<void>(store->close());
    }
}
void verify_interrupted_temporary_file_is_ignored() {
    TemporaryDirectory directory{"temporary"};
    auto options = options_for(directory.path());
    std::filesystem::create_directories(options.snapshot.temporary_path.parent_path());
    {
        std::ofstream partial{options.snapshot.temporary_path, std::ios::binary};
        partial << "partial";
    }
    auto opened = PersistentStore::open(options);
    memkv::test::require(opened.has_value() &&
                             !std::filesystem::exists(options.snapshot.temporary_path),
                         "startup must remove and ignore an interrupted temporary file");
}

void verify_requests_continue_during_serialization() {
    TemporaryDirectory directory{"concurrent"};
    auto options = options_for(directory.path());
    std::promise<void> serialization_entered;
    std::promise<void> release_serialization;
    const auto release = release_serialization.get_future().share();
    std::atomic<bool> blocked{false};
    options.snapshot.fault_injector = [&](const SnapshotFaultPoint point) {
        if (point == SnapshotFaultPoint::record_write && !blocked.exchange(true)) {
            serialization_entered.set_value();
            release.wait();
        }
        return memkv::Status::success();
    };
    auto opened = PersistentStore::open(options);
    auto store = std::move(opened).value();
    for (std::size_t index = 0U; index < 1000U; ++index) {
        static_cast<void>(store->storage().set(
            "base-" + std::to_string(index), std::string(256U, 'v')));
    }
    auto snapshot = std::async(std::launch::async, [&] {
        return store->trigger_snapshot();
    });
    serialization_entered.get_future().wait();
    auto writer = std::async(std::launch::async, [&] {
        return store->storage().set("after-capture", "wal-tail");
    });
    auto reader = std::async(std::launch::async, [&] {
        return store->storage().get("base-1");
    });
    memkv::test::require(writer.wait_for(2s) == std::future_status::ready &&
                             writer.get().has_value() &&
                             reader.wait_for(2s) == std::future_status::ready &&
                             reader.get().value()->value == std::string(256U, 'v'),
                         "reads and writes must continue while disk serialization blocks");
    release_serialization.set_value();
    memkv::test::require(snapshot.get().ok(), "concurrent snapshot must finish");
    static_cast<void>(store->close());

    auto reopened = PersistentStore::open(options);
    memkv::test::require(reopened.has_value() &&
                             reopened.value()->storage().exists("after-capture").value() &&
                             reopened.value()->recovery_report().records_replayed == 1U,
                         "a concurrent post-capture mutation must recover from the WAL tail");
}

void verify_simultaneous_requests_and_shutdown() {
    TemporaryDirectory directory{"triggers"};
    auto options = options_for(directory.path());
    std::promise<void> entered;
    std::promise<void> release_write;
    const auto release = release_write.get_future().share();
    std::atomic<bool> blocked{false};
    options.snapshot.fault_injector = [&](const SnapshotFaultPoint point) {
        if (point == SnapshotFaultPoint::record_write && !blocked.exchange(true)) {
            entered.set_value();
            release.wait();
        }
        return memkv::Status::success();
    };
    auto opened = PersistentStore::open(options);
    auto store = std::move(opened).value();
    static_cast<void>(store->storage().set("key", "value"));
    auto first = std::async(std::launch::async, [&] {
        return store->trigger_snapshot();
    });
    entered.get_future().wait();
    std::vector<std::future<memkv::Status>> requests;
    for (std::size_t index = 0U; index < 3U; ++index) {
        requests.push_back(std::async(std::launch::async, [&] {
            return store->trigger_snapshot();
        }));
    }
    release_write.set_value();
    memkv::test::require(first.get().ok(), "first simultaneous request must succeed");
    for (auto& request : requests) {
        memkv::test::require(request.get().ok(),
                             "simultaneous requests must be safely serialized or coalesced");
    }
    const auto stats = store->snapshot_stats();
    memkv::test::require(stats.completed >= 1U && stats.failures == 0U && !stats.running,
                         "snapshot worker must never overlap attempts");
    memkv::test::require(store->close().ok() && store->close().ok(),
                         "snapshot shutdown must be idempotent");
}

void verify_expired_records_are_skipped() {
    TemporaryDirectory directory{"expired"};
    auto options = options_for(directory.path());
    memkv::storage::CapturedSnapshot captured;
    captured.created_at_unix_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    auto wal_opened = memkv::persistence::WALManager::open(options.wal);
    memkv::test::require(wal_opened.has_value(), "expired TTL WAL fixture must open");
    auto wal = std::move(wal_opened).value();
    memkv::storage::MutationRecord mutation;
    mutation.shard_id = 0U;
    mutation.mutations.push_back(memkv::storage::Mutation{
        memkv::storage::MutationKind::put, "short", "ttl", 1U,
        captured.created_at_unix_ms - 1});
    memkv::test::require(wal->append(std::move(mutation)).ok(),
                         "expired TTL WAL fixture must append");
    captured.recovery_position = wal->stats().last_sequence;
    memkv::test::require(wal->close().ok(), "expired TTL WAL fixture must close");
    captured.records.push_back(memkv::storage::SnapshotRecord{
        "short", "ttl", 1U, captured.created_at_unix_ms - 1});
    const auto published = memkv::persistence::SnapshotWriter::publish(
        captured, options.snapshot);
    memkv::test::require(published.has_value(),
                         "expired TTL fixture must publish deterministically");
    const auto reopened = PersistentStore::open(options);
    memkv::test::require(reopened.has_value() &&
                             !reopened.value()->storage().exists("short").value() &&
                             reopened.value()->recovery_report()
                                     .snapshot_expired_records_skipped == 1U,
                         "restore must skip expired records without extending TTL");
}

void verify_automatic_and_shutdown_snapshots() {
    TemporaryDirectory automatic_directory{"automatic"};
    auto automatic_options = options_for(automatic_directory.path());
    automatic_options.snapshot.automatic_interval = 1ms;
    std::promise<void> automatic_started;
    std::atomic<bool> notified{false};
    automatic_options.snapshot.fault_injector = [&](const SnapshotFaultPoint point) {
        if (point == SnapshotFaultPoint::header_write && !notified.exchange(true)) {
            automatic_started.set_value();
        }
        return memkv::Status::success();
    };
    auto automatic = PersistentStore::open(automatic_options);
    memkv::test::require(automatic.has_value(), "automatic snapshot store must open");
    static_cast<void>(automatic.value()->storage().set("key", "value"));
    memkv::test::require(automatic_started.get_future().wait_for(2s) ==
                             std::future_status::ready,
                         "configured interval must wake the background worker");
    static_cast<void>(automatic.value()->close());

    TemporaryDirectory shutdown_directory{"shutdown"};
    auto shutdown_options = options_for(shutdown_directory.path());
    shutdown_options.snapshot.snapshot_on_shutdown = true;
    auto shutdown = PersistentStore::open(shutdown_options);
    memkv::test::require(shutdown.has_value(), "shutdown snapshot store must open");
    static_cast<void>(shutdown.value()->storage().set("final", "value"));
    memkv::test::require(shutdown.value()->close().ok(),
                         "graceful shutdown snapshot must publish");
    auto final_image = SnapshotReader::read(
        shutdown_options.snapshot.file_path, shutdown_options.snapshot);
    memkv::test::require(final_image.has_value() &&
                             final_image.value().metadata.record_count == 1U,
                         "shutdown snapshot must contain final storage state");
}

void verify_shutdown_after_inflight_snapshot_captures_final_state() {
    TemporaryDirectory directory{"shutdown-inflight"};
    auto options = options_for(directory.path());
    options.snapshot.snapshot_on_shutdown = true;
    std::promise<void> serialization_started;
    std::promise<void> release_serialization;
    std::atomic<bool> first_record{true};
    options.snapshot.fault_injector = [&](const SnapshotFaultPoint point) {
        if (point == SnapshotFaultPoint::record_write && first_record.exchange(false)) {
            serialization_started.set_value();
            release_serialization.get_future().wait();
        }
        return memkv::Status::success();
    };

    auto opened = PersistentStore::open(options);
    memkv::test::require(opened.has_value(), "in-flight shutdown store must open");
    auto store = std::move(opened).value();
    static_cast<void>(store->storage().set("captured", "first"));
    auto active = std::async(std::launch::async, [&] {
        return store->trigger_snapshot();
    });
    serialization_started.get_future().wait();
    static_cast<void>(store->storage().set("after-capture", "final"));
    auto closing = std::async(std::launch::async, [&] { return store->close(); });
    release_serialization.set_value();

    memkv::test::require(active.get().ok(), "active snapshot must finish during shutdown");
    memkv::test::require(closing.get().ok(), "shutdown final snapshot must finish");
    auto image = SnapshotReader::read(options.snapshot.file_path, options.snapshot);
    memkv::test::require(image.has_value() && image.value().metadata.record_count == 2U,
                         "shutdown must publish a new generation containing final state");
}
void verify_snapshot_wal_metadata_disagreement() {
    TemporaryDirectory directory{"metadata"};
    auto options = options_for(directory.path());
    memkv::storage::CapturedSnapshot captured;
    captured.created_at_unix_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    captured.records.push_back(memkv::storage::SnapshotRecord{
        "key", "value", 1U, std::nullopt});
    const auto invalid = memkv::persistence::SnapshotWriter::publish(
        captured, options.snapshot);
    memkv::test::require(!invalid.has_value(),
                         "non-empty snapshot checkpoint zero must be rejected");
    captured.recovery_position = 42U;
    auto published = memkv::persistence::SnapshotWriter::publish(
        captured, options.snapshot);
    memkv::test::require(published.has_value(),
                         "valid disagreement fixture must publish");
    auto opened = PersistentStore::open(options);
    memkv::test::require(!opened.has_value(),
                         "snapshot checkpoint newer than available WAL must fail startup");
}

void verify_startup_faults_are_reported() {
    TemporaryDirectory restore_directory{"restore-fault"};
    auto restore_options = options_for(restore_directory.path());
    {
        auto opened = PersistentStore::open(restore_options);
        memkv::test::require(opened.has_value(), "restore-fault fixture must open");
        static_cast<void>(opened.value()->storage().set("key", "value"));
        memkv::test::require(opened.value()->trigger_snapshot().ok(),
                             "restore-fault fixture must publish");
        static_cast<void>(opened.value()->close());
    }
    restore_options.snapshot.fault_injector = [](const SnapshotFaultPoint point) {
        return point == SnapshotFaultPoint::restore
            ? memkv::Status::error(memkv::ErrorCode::io_error,
                                   "injected restore failure")
            : memkv::Status::success();
    };
    memkv::test::require(!PersistentStore::open(restore_options).has_value(),
                         "restore fault must fail startup before exposure");

    TemporaryDirectory worker_directory{"worker-start-fault"};
    auto worker_options = options_for(worker_directory.path());
    worker_options.snapshot.fault_injector = [](const SnapshotFaultPoint point) {
        return point == SnapshotFaultPoint::background_thread_start
            ? memkv::Status::error(memkv::ErrorCode::internal_error,
                                   "injected worker start failure")
            : memkv::Status::success();
    };
    memkv::test::require(!PersistentStore::open(worker_options).has_value(),
                         "background thread startup failure must be reported");
}
void verify_directory_sync_failure_leaves_valid_state() {
    TemporaryDirectory directory{"directory-sync"};
    auto options = options_for(directory.path());
    std::atomic<bool> fail_sync{true};
    options.snapshot.fault_injector = [&](const SnapshotFaultPoint point) {
        if (point == SnapshotFaultPoint::directory_synchronization &&
            fail_sync.exchange(false)) {
            return memkv::Status::error(memkv::ErrorCode::io_error,
                                        "injected directory sync failure");
        }
        return memkv::Status::success();
    };
    auto opened = PersistentStore::open(options);
    auto store = std::move(opened).value();
    static_cast<void>(store->storage().set("key", "value"));
    memkv::test::require(!store->trigger_snapshot().ok(),
                         "directory synchronization failure must be reported");
    auto image = SnapshotReader::read(options.snapshot.file_path, options.snapshot);
    memkv::test::require(image.has_value() && image.value().metadata.record_count == 1U,
                         "post-rename failure must never expose a corrupt snapshot");
    memkv::test::require(!std::filesystem::is_empty(options.wal.directory),
                         "failed post-publication cleanup must retain recovery WAL");
}

void verify_wal_cleanup_failure_retains_recovery_data() {
    TemporaryDirectory directory{"wal-cleanup"};
    auto options = options_for(directory.path());
    std::atomic<bool> fail_cleanup{true};
    options.snapshot.fault_injector = [&](const SnapshotFaultPoint point) {
        if (point == SnapshotFaultPoint::wal_cleanup &&
            fail_cleanup.exchange(false)) {
            return memkv::Status::error(memkv::ErrorCode::io_error,
                                        "injected WAL cleanup failure");
        }
        return memkv::Status::success();
    };
    auto opened = PersistentStore::open(options);
    memkv::test::require(opened.has_value(), "WAL-cleanup store must open");
    auto store = std::move(opened).value();
    static_cast<void>(store->storage().set("key", "value"));
    memkv::test::require(!store->trigger_snapshot().ok(),
                         "WAL cleanup failure must be reported");
    const auto image = SnapshotReader::read(
        options.snapshot.file_path, options.snapshot);
    memkv::test::require(image.has_value() &&
                             image.value().metadata.record_count == 1U &&
                             !std::filesystem::is_empty(options.wal.directory),
                         "cleanup failure must retain a valid snapshot and complete WAL");
}
}  // namespace

int main() {
    try {
        verify_empty_and_full_snapshot_restore();
        verify_snapshot_plus_wal_tail();
        verify_corruption_and_partial_detection();
        verify_atomic_failure_preserves_previous_snapshot();
        verify_interrupted_temporary_file_is_ignored();
        verify_prepublication_faults_preserve_active_snapshot();
        verify_requests_continue_during_serialization();
        verify_simultaneous_requests_and_shutdown();
        verify_expired_records_are_skipped();
        verify_automatic_and_shutdown_snapshots();
        verify_snapshot_wal_metadata_disagreement();
        verify_shutdown_after_inflight_snapshot_captures_final_state();
        verify_directory_sync_failure_leaves_valid_state();
        verify_wal_cleanup_failure_retains_recovery_data();
        verify_startup_faults_are_reported();
        std::cout << "[PASS] snapshot persistence\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "[FAIL] snapshot persistence: " << exception.what() << '\n';
        return 1;
    }
}

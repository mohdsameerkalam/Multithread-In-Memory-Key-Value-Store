#include "memkv/persistence/persistent_store.hpp"

#include <filesystem>
#include <stdexcept>
#include <string>
#include <utility>

namespace memkv::persistence {

PersistentStore::PersistentStore(std::unique_ptr<storage::KVStore> store,
                                 std::shared_ptr<WALManager> wal,
                                 std::unique_ptr<SnapshotManager> snapshot_manager,
                                 const bool snapshot_on_shutdown,
                                 RecoveryReport report) noexcept
    : store_(std::move(store)), wal_(std::move(wal)),
      snapshot_manager_(std::move(snapshot_manager)),
      snapshot_on_shutdown_(snapshot_on_shutdown),
      recovery_report_(report) {}

PersistentStore::~PersistentStore() {
    try { static_cast<void>(close()); } catch (...) {}
}

Result<std::unique_ptr<PersistentStore>> PersistentStore::open(
    PersistentStoreOptions options) {
    try {
        const Status snapshot_configuration =
            validate_snapshot_options(options.snapshot);
        if (!snapshot_configuration.ok()) {
            return Result<std::unique_ptr<PersistentStore>>::failure(
                *snapshot_configuration.error_code(),
                std::string{snapshot_configuration.message()});
        }
        auto store = std::make_unique<storage::KVStore>(options.storage);
        RecoveryReport snapshot_report;
        std::uint64_t snapshot_sequence = 0U;
        if (options.snapshot.enabled) {
            std::error_code error;
            std::filesystem::remove(options.snapshot.temporary_path, error);
            if (error) {
                return Result<std::unique_ptr<PersistentStore>>::failure(
                    ErrorCode::io_error,
                    "snapshot: cannot remove interrupted temporary file: " +
                        error.message());
            }
            const bool exists = std::filesystem::exists(
                options.snapshot.file_path, error);
            if (error) {
                return Result<std::unique_ptr<PersistentStore>>::failure(
                    ErrorCode::io_error,
                    "snapshot: cannot inspect active file: " + error.message());
            }
            if (exists) {
                if (options.snapshot.fault_injector) {
                    const Status injected = options.snapshot.fault_injector(
                        SnapshotFaultPoint::restore);
                    if (!injected.ok()) {
                        return Result<std::unique_ptr<PersistentStore>>::failure(
                            *injected.error_code(), std::string{injected.message()});
                    }
                }
                auto image = SnapshotReader::read(
                    options.snapshot.file_path, options.snapshot);
                if (!image.has_value()) {
                    return Result<std::unique_ptr<PersistentStore>>::failure(
                        *image.error().error_code(),
                        std::string{image.error().message()});
                }
                snapshot_sequence = image.value().metadata.wal_sequence;
                auto restored = store->restore_snapshot(image.value().records);
                if (!restored.has_value()) {
                    return Result<std::unique_ptr<PersistentStore>>::failure(
                        *restored.error().error_code(),
                        std::string{restored.error().message()});
                }
                snapshot_report.snapshot_loaded = true;
                snapshot_report.snapshot_records_restored =
                    restored.value().records_restored;
                snapshot_report.snapshot_expired_records_skipped =
                    restored.value().expired_records_skipped;
                snapshot_report.snapshot_wal_sequence = snapshot_sequence;
            }
        }
        auto recovered = RecoveryEngine::recover(
            RecoveryOptions{options.wal.directory, options.wal.maximum_record_bytes,
                            options.wal.maximum_segment_bytes, snapshot_sequence},
            *store);
        if (!recovered.has_value()) {
            return Result<std::unique_ptr<PersistentStore>>::failure(
                *recovered.error().error_code(),
                std::string{recovered.error().message()});
        }
        RecoveryReport report = recovered.value();
        report.snapshot_loaded = snapshot_report.snapshot_loaded;
        report.snapshot_records_restored =
            snapshot_report.snapshot_records_restored;
        report.snapshot_expired_records_skipped =
            snapshot_report.snapshot_expired_records_skipped;
        report.snapshot_wal_sequence = snapshot_report.snapshot_wal_sequence;
        auto opened_wal = WALManager::open(std::move(options.wal));
        if (!opened_wal.has_value()) {
            return Result<std::unique_ptr<PersistentStore>>::failure(
                *opened_wal.error().error_code(),
                std::string{opened_wal.error().message()});
        }
        std::shared_ptr<WALManager> wal = std::move(opened_wal).value();
        store->set_mutation_sink(wal);
        std::unique_ptr<SnapshotManager> snapshot_manager;
        if (options.snapshot.enabled) {
            auto created = SnapshotManager::create(*store, wal, options.snapshot);
            if (!created.has_value()) {
                return Result<std::unique_ptr<PersistentStore>>::failure(
                    *created.error().error_code(),
                    std::string{created.error().message()});
            }
            snapshot_manager = std::move(created).value();
        }
        return Result<std::unique_ptr<PersistentStore>>::success(
            std::unique_ptr<PersistentStore>{new PersistentStore{
                std::move(store), std::move(wal), std::move(snapshot_manager),
                options.snapshot.snapshot_on_shutdown, report}});
    } catch (const std::exception& exception) {
        return Result<std::unique_ptr<PersistentStore>>::failure(
            ErrorCode::internal_error,
            "persistence: startup failed: " + std::string{exception.what()});
    }
}

storage::KVStore& PersistentStore::storage() {
    if (!store_) throw std::logic_error{"persistence: store is closed"};
    return *store_;
}

const storage::KVStore& PersistentStore::storage() const {
    if (!store_) throw std::logic_error{"persistence: store is closed"};
    return *store_;
}

WALStats PersistentStore::wal_stats() const noexcept {
    return wal_ ? wal_->stats() : WALStats{};
}

SnapshotStats PersistentStore::snapshot_stats() const {
    return snapshot_manager_ ? snapshot_manager_->stats() : SnapshotStats{};
}

const RecoveryReport& PersistentStore::recovery_report() const noexcept {
    return recovery_report_;
}

Status PersistentStore::trigger_snapshot() {
    if (!snapshot_manager_) {
        return Status::error(ErrorCode::invalid_argument,
                             "snapshot: persistence is disabled");
    }
    return snapshot_manager_->trigger();
}

Status PersistentStore::close() {
    Status result = Status::success();
    if (snapshot_manager_) {
        result = snapshot_manager_->shutdown(snapshot_on_shutdown_);
        snapshot_manager_.reset();
    }
    store_.reset();
    if (wal_) {
        const Status wal_status = wal_->close();
        wal_.reset();
        if (result.ok()) result = wal_status;
    }
    return result;
}

}  // namespace memkv::persistence

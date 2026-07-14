#include "memkv/persistence/persistent_store.hpp"

#include <stdexcept>
#include <string>
#include <utility>

namespace memkv::persistence {

PersistentStore::PersistentStore(std::unique_ptr<storage::KVStore> store,
                                 std::shared_ptr<WALManager> wal,
                                 RecoveryReport report) noexcept
    : store_(std::move(store)), wal_(std::move(wal)),
      recovery_report_(report) {}

PersistentStore::~PersistentStore() {
    try { static_cast<void>(close()); } catch (...) {}
}

Result<std::unique_ptr<PersistentStore>> PersistentStore::open(
    PersistentStoreOptions options) {
    try {
        auto store = std::make_unique<storage::KVStore>(options.storage);
        auto recovered = RecoveryEngine::recover(
            RecoveryOptions{options.wal.directory, options.wal.maximum_record_bytes,
                            options.wal.maximum_segment_bytes},
            *store);
        if (!recovered.has_value()) {
            return Result<std::unique_ptr<PersistentStore>>::failure(
                *recovered.error().error_code(),
                std::string{recovered.error().message()});
        }
        auto opened_wal = WALManager::open(std::move(options.wal));
        if (!opened_wal.has_value()) {
            return Result<std::unique_ptr<PersistentStore>>::failure(
                *opened_wal.error().error_code(),
                std::string{opened_wal.error().message()});
        }
        std::shared_ptr<WALManager> wal = std::move(opened_wal).value();
        store->set_mutation_sink(wal);
        return Result<std::unique_ptr<PersistentStore>>::success(
            std::unique_ptr<PersistentStore>{new PersistentStore{
                std::move(store), std::move(wal), recovered.value()}});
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

const RecoveryReport& PersistentStore::recovery_report() const noexcept {
    return recovery_report_;
}

Status PersistentStore::close() {
    store_.reset();
    if (!wal_) return Status::success();
    const Status status = wal_->close();
    wal_.reset();
    return status;
}

}  // namespace memkv::persistence

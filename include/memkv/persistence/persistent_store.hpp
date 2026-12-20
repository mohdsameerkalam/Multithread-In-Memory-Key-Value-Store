#pragma once

#include "memkv/common/result.hpp"
#include "memkv/persistence/recovery.hpp"
#include "memkv/persistence/snapshot.hpp"
#include "memkv/persistence/wal.hpp"
#include "memkv/storage/kv_store.hpp"

#include <memory>

namespace memkv::persistence {

struct PersistentStoreOptions final {
    storage::StoreOptions storage;
    WALOptions wal;
    SnapshotOptions snapshot;
};

/** Owns startup replay, the storage engine, WAL lifecycle, and shutdown order. */
class PersistentStore final {
public:
    [[nodiscard]] static Result<std::unique_ptr<PersistentStore>> open(
        PersistentStoreOptions options);
    ~PersistentStore();

    PersistentStore(const PersistentStore&) = delete;
    PersistentStore& operator=(const PersistentStore&) = delete;

    [[nodiscard]] storage::KVStore& storage();
    [[nodiscard]] const storage::KVStore& storage() const;
    [[nodiscard]] WALStats wal_stats() const noexcept;
    [[nodiscard]] SnapshotStats snapshot_stats() const;
    [[nodiscard]] const RecoveryReport& recovery_report() const noexcept;
    [[nodiscard]] Status trigger_snapshot();
    [[nodiscard]] Status close();

private:
    PersistentStore(std::unique_ptr<storage::KVStore> store,
                    std::shared_ptr<WALManager> wal,
                    std::unique_ptr<SnapshotManager> snapshot_manager,
                    bool snapshot_on_shutdown,
                    RecoveryReport report) noexcept;

    std::unique_ptr<storage::KVStore> store_;
    std::shared_ptr<WALManager> wal_;
    std::unique_ptr<SnapshotManager> snapshot_manager_;
    bool snapshot_on_shutdown_{false};
    RecoveryReport recovery_report_;
};

}  // namespace memkv::persistence

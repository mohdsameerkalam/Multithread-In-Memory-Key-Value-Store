#pragma once

#include "memkv/common/result.hpp"
#include "memkv/persistence/recovery.hpp"
#include "memkv/persistence/wal.hpp"
#include "memkv/storage/kv_store.hpp"

#include <memory>

namespace memkv::persistence {

struct PersistentStoreOptions final {
    storage::StoreOptions storage;
    WALOptions wal;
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
    [[nodiscard]] const RecoveryReport& recovery_report() const noexcept;
    [[nodiscard]] Status close();

private:
    PersistentStore(std::unique_ptr<storage::KVStore> store,
                    std::shared_ptr<WALManager> wal,
                    RecoveryReport report) noexcept;

    std::unique_ptr<storage::KVStore> store_;
    std::shared_ptr<WALManager> wal_;
    RecoveryReport recovery_report_;
};

}  // namespace memkv::persistence

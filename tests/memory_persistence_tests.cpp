#include "memkv/memory/memory.hpp"
#include "memkv/persistence/persistent_store.hpp"
#include "test_support.hpp"

#include <atomic>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <iostream>
#include <string>

namespace {

class TemporaryDirectory final {
public:
    TemporaryDirectory() {
        static std::atomic<std::uint64_t> next{0U};
        path_ = std::filesystem::temp_directory_path() /
                ("memkv-memory-persistence-" +
                 std::to_string(next.fetch_add(1U, std::memory_order_relaxed)));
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

[[nodiscard]] memkv::persistence::PersistentStoreOptions options_for(
    const std::filesystem::path& directory) {
    memkv::persistence::PersistentStoreOptions options;
    options.storage.shard_count = 1U;
    options.storage.initial_capacity_per_shard = 8U;
    options.storage.expiration_worker_count = 1U;
    options.storage.memory.limit_enabled = true;
    options.storage.memory.eviction_policy = memkv::memory::EvictionPolicyKind::lru;
    options.storage.memory.validation_enabled = true;
    memkv::storage::StoreOptions probe_options = options.storage;
    probe_options.memory.limit_enabled = false;
    memkv::storage::KVStore probe{probe_options};
    const auto charge = memkv::memory::estimate_entry_charge(
        "a", "value", false, memkv::memory::EvictionPolicyKind::lru).total();
    memkv::test::require(charge.has_value(), "persistence charge must fit");
    options.storage.memory.maximum_bytes =
        probe.memory_stats().non_evictable_bytes + 2U * *charge;
    options.wal.directory = directory / "wal";
    options.snapshot.enabled = true;
    options.snapshot.file_path = directory / "state.snap";
    options.snapshot.temporary_path = directory / "state.tmp";
    options.snapshot.automatic_interval = std::chrono::milliseconds::zero();
    options.snapshot.snapshot_on_shutdown = false;
    return options;
}

void verify_eviction_survives_wal_and_snapshot_recovery() {
    TemporaryDirectory directory;
    const auto options = options_for(directory.path());
    {
        auto opened = memkv::persistence::PersistentStore::open(options);
        memkv::test::require(opened.has_value(), "persistent memory store must open");
        auto store = std::move(opened).value();
        static_cast<void>(store->storage().set("a", "value"));
        static_cast<void>(store->storage().set("b", "value"));
        static_cast<void>(store->storage().get("a"));
        memkv::test::require(store->storage().set("c", "value").has_value() &&
                                 !store->storage().exists("b").value(),
                             "durable eviction must remove the selected victim");
        memkv::test::require(store->trigger_snapshot().ok(),
                             "post-eviction snapshot must publish");
        memkv::test::require(store->close().ok(), "persistent store must close cleanly");
    }
    auto reopened = memkv::persistence::PersistentStore::open(options);
    memkv::test::require(reopened.has_value(), "evicted state must recover");
    memkv::test::require(reopened.value()->storage().exists("a").value() &&
                             reopened.value()->storage().exists("c").value() &&
                             !reopened.value()->storage().exists("b").value() &&
                             reopened.value()->storage().validate_memory_accounting().ok(),
                         "snapshot plus WAL must not resurrect a durable victim");
}

void verify_over_limit_recovery_policy() {
    TemporaryDirectory directory;
    memkv::persistence::PersistentStoreOptions options;
    options.storage.shard_count = 1U;
    options.storage.initial_capacity_per_shard = 8U;
    options.storage.expiration_worker_count = 1U;
    options.storage.memory.validation_enabled = true;
    options.wal.directory = directory.path() / "wal";
    const auto charge = memkv::memory::estimate_entry_charge(
        "a", "value", false, memkv::memory::EvictionPolicyKind::none).total();
    memkv::test::require(charge.has_value(), "recovery charge must fit");
    std::uint64_t baseline = 0U;
    {
        auto opened = memkv::persistence::PersistentStore::open(options);
        memkv::test::require(opened.has_value(), "recovery setup must open");
        auto store = std::move(opened).value();
        baseline = store->storage().memory_stats().non_evictable_bytes;
        memkv::test::require(store->storage().set("a", "value").has_value() &&
                                 store->storage().set("b", "value").has_value() &&
                                 store->close().ok(),
                             "recovery setup must persist two entries");
    }

    options.storage.memory.limit_enabled = true;
    options.storage.memory.maximum_bytes = baseline + *charge;
    options.storage.memory.recovery_behavior =
        memkv::memory::RecoveryMemoryBehavior::fail_startup;
    const auto rejected = memkv::persistence::PersistentStore::open(options);
    memkv::test::require(!rejected.has_value() &&
                             rejected.error().error_code() ==
                                 memkv::ErrorCode::memory_limit_exceeded,
                         "default recovery must fail clearly above the configured limit");

    options.storage.memory.recovery_behavior =
        memkv::memory::RecoveryMemoryBehavior::allow_over_limit;
    auto allowed = memkv::persistence::PersistentStore::open(options);
    memkv::test::require(allowed.has_value() &&
                             allowed.value()->storage().memory_stats().over_limit &&
                             allowed.value()->storage().validate_memory_accounting().ok(),
                         "explicit recovery override must expose exact over-limit state");
    memkv::test::require(allowed.value()->close().ok(),
                         "over-limit recovered store must close cleanly");
}

}  // namespace

int main() {
    try {
        verify_eviction_survives_wal_and_snapshot_recovery();
        verify_over_limit_recovery_policy();
        std::cout << "[PASS] memory persistence\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "[FAIL] memory persistence: " << exception.what() << '\n';
        return 1;
    }
}

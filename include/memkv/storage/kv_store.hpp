#pragma once

#include "memkv/common/result.hpp"
#include "memkv/storage/mutation.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace memkv::storage {

using Key = std::string;
using Value = std::string;
using Version = std::uint64_t;

struct StoreOptions final {
    std::size_t shard_count{64U};
    std::size_t initial_capacity_per_shard{64U};
    std::size_t expiration_worker_count{2U};
    std::size_t expiration_queue_capacity{4096U};
    std::chrono::milliseconds timer_tick{10};
    std::size_t timer_wheel_slots{4096U};
};

enum class TtlStatus {
    missing,
    persistent,
    expiring,
};

struct TtlResult final {
    TtlStatus status{TtlStatus::missing};
    std::chrono::milliseconds remaining{0};
};

struct ValueRecord final {
    Value value;
    Version version{0U};

    friend bool operator==(const ValueRecord&, const ValueRecord&) = default;
};

struct SetResult final {
    Version version{0U};
    bool inserted{false};
};

struct NumericResult final {
    std::int64_t value{0};
    Version version{0U};
    bool inserted{false};
};

enum class CasStatus {
    updated,
    not_found,
    version_mismatch,
};

struct CasResult final {
    CasStatus status{CasStatus::not_found};
    std::optional<Version> current_version;
};

struct KeyValue final {
    Key key;
    Value value;
};

struct MSetResult final {
    std::size_t inserted{0U};
    std::size_t updated{0U};
    std::vector<Version> versions;
};

struct StoreStats final {
    std::size_t shard_count{0U};
    std::size_t key_count{0U};
    std::size_t bucket_count{0U};
    std::size_t tombstone_count{0U};
    std::size_t key_bytes{0U};
    std::size_t value_bytes{0U};
    std::size_t estimated_memory_bytes{0U};
    std::uint64_t shared_lock_contentions{0U};
    std::uint64_t exclusive_lock_contentions{0U};
    std::uint64_t resize_count{0U};
    std::size_t keys_with_ttl{0U};
    std::uint64_t lazy_expirations{0U};
    std::uint64_t active_expirations{0U};
    std::uint64_t expiration_tasks_scheduled{0U};
    std::uint64_t expiration_tasks_dispatched{0U};
    std::uint64_t expiration_tasks_pending{0U};
    std::uint64_t worker_tasks_completed{0U};
    std::uint64_t worker_task_failures{0U};
    std::uint64_t worker_queue_latency_ns{0U};
    std::uint64_t scheduler_latency_ns{0U};
    std::uint64_t scheduler_maximum_latency_ns{0U};
    double expiration_worker_utilization{0.0};
};

/**
 * Binary-safe, sharded in-memory key-value store.
 *
 * Every public operation is safe to call concurrently. Returned values are
 * owned copies and never reference internal storage. Empty keys are rejected.
 * Moving or destroying a store requires external lifecycle synchronization.
 */
class KVStore final {
public:
    explicit KVStore(StoreOptions options = {});
    ~KVStore();

    KVStore(const KVStore&) = delete;
    KVStore& operator=(const KVStore&) = delete;
    KVStore(KVStore&&) noexcept;
    KVStore& operator=(KVStore&&) noexcept;

    [[nodiscard]] Result<std::optional<ValueRecord>> get(std::string_view key) const;
    [[nodiscard]] Result<SetResult> set(Key key, Value value);
    [[nodiscard]] Result<SetResult> set(Key key,
                                        Value value,
                                        std::chrono::milliseconds ttl);
    [[nodiscard]] Result<bool> erase(std::string_view key);
    [[nodiscard]] Result<bool> exists(std::string_view key) const;
    /** EXPIRE uses a relative TTL; non-positive durations delete immediately. */
    [[nodiscard]] Result<bool> expire(std::string_view key,
                                      std::chrono::milliseconds ttl);
    [[nodiscard]] Result<TtlResult> ttl(std::string_view key) const;

    [[nodiscard]] Result<NumericResult> incr(std::string_view key,
                                             std::int64_t delta = 1);
    [[nodiscard]] Result<NumericResult> decr(std::string_view key,
                                             std::int64_t delta = 1);
    [[nodiscard]] Result<CasResult> cas(std::string_view key,
                                        Version expected_version,
                                        Value replacement);

    /** MGET preserves input order but is not a cross-shard snapshot. */
    [[nodiscard]] Result<std::vector<std::optional<ValueRecord>>> mget(
        const std::vector<Key>& keys) const;

    /** Atomically applies a non-empty batch when every key maps to one shard. */
    [[nodiscard]] Result<MSetResult> mset(std::vector<KeyValue> items);

    [[nodiscard]] std::size_t size() const;
    [[nodiscard]] StoreStats stats() const;
    void set_mutation_sink(std::shared_ptr<MutationSink> sink);
    [[nodiscard]] Status restore(const MutationRecord& record);

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace memkv::storage

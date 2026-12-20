#pragma once

#include "memkv/common/result.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace memkv::memory {

enum class EvictionPolicyKind : std::uint8_t { none, lru, lfu };
enum class OversizedEntryBehavior : std::uint8_t { reject };
enum class RecoveryMemoryBehavior : std::uint8_t { fail_startup, allow_over_limit };

/** Test-only failure seams. Commit-related points are checked before WAL append. */
enum class MemoryFaultPoint : std::uint8_t {
    candidate_selection,
    candidate_validation,
    victim_deletion,
    incoming_mutation,
    policy_update,
    accounting_update,
    background_worker_start,
};

struct MemoryOptions final {
    bool limit_enabled{false};
    std::uint64_t maximum_bytes{256ULL * 1024ULL * 1024ULL};
    EvictionPolicyKind eviction_policy{EvictionPolicyKind::none};
    std::size_t eviction_batch_size{16U};
    std::size_t maximum_candidate_retries{128U};
    std::uint64_t lfu_decay_interval{10'000U};
    std::uint8_t low_watermark_percent{100U};
    OversizedEntryBehavior oversized_entry_behavior{OversizedEntryBehavior::reject};
    RecoveryMemoryBehavior recovery_behavior{RecoveryMemoryBehavior::fail_startup};
    bool validation_enabled{false};
    std::function<Status(MemoryFaultPoint)> fault_injector;
};

[[nodiscard]] Status validate_memory_options(const MemoryOptions& options);
[[nodiscard]] std::optional<EvictionPolicyKind> parse_eviction_policy(
    std::string_view text) noexcept;
[[nodiscard]] constexpr std::string_view to_string(EvictionPolicyKind kind) noexcept {
    switch (kind) {
        case EvictionPolicyKind::none: return "none";
        case EvictionPolicyKind::lru: return "lru";
        case EvictionPolicyKind::lfu: return "lfu";
    }
    return "none";
}

struct MemoryCharge final {
    std::uint64_t key_bytes{0U};
    std::uint64_t value_bytes{0U};
    std::uint64_t entry_metadata_bytes{0U};
    std::uint64_t ttl_metadata_bytes{0U};
    std::uint64_t policy_metadata_bytes{0U};
    std::uint64_t storage_bookkeeping_bytes{0U};
    std::uint64_t allocator_overhead_bytes{0U};

    [[nodiscard]] std::optional<std::uint64_t> total() const noexcept;
    friend bool operator==(const MemoryCharge&, const MemoryCharge&) = default;
};

struct MemoryStats final {
    MemoryCharge components;
    std::uint64_t logical_bytes{0U};
    std::uint64_t maximum_bytes{0U};
    std::uint64_t evictable_bytes{0U};
    std::uint64_t non_evictable_bytes{0U};
    std::uint64_t entry_count{0U};
    bool limit_enabled{false};
    bool over_limit{false};
};

/** Checked, centralized logical accounting. All charges are deterministic estimates. */
class MemoryAccounting final {
public:
    explicit MemoryAccounting(MemoryOptions options = {},
                              std::uint64_t non_evictable_bytes = 0U);

    [[nodiscard]] Status replace(const MemoryCharge& old_charge,
                                 const MemoryCharge& new_charge,
                                 bool old_present,
                                 bool new_present);
    void reset(std::uint64_t non_evictable_bytes = 0U) noexcept;
    [[nodiscard]] MemoryStats stats() const noexcept;
    [[nodiscard]] const MemoryOptions& options() const noexcept { return options_; }

private:
    MemoryOptions options_;
    MemoryStats stats_;
};

[[nodiscard]] MemoryCharge estimate_entry_charge(std::string_view key,
                                                  std::string_view value,
                                                  bool has_ttl,
                                                  EvictionPolicyKind policy) noexcept;

struct PolicyDiagnostics final {
    std::size_t size{0U};
    std::uint64_t operations{0U};
    std::uint64_t decays{0U};
    std::uint64_t maximum_frequency{0U};
};

/** Policy state is advisory; copied keys are always validated against storage. */
class EvictionPolicy {
public:
    virtual ~EvictionPolicy() = default;
    virtual void on_insert(std::string key) = 0;
    virtual void on_access(std::string_view key) = 0;
    virtual void on_update(std::string_view key) = 0;
    virtual void on_remove(std::string_view key) noexcept = 0;
    [[nodiscard]] virtual std::optional<std::string> select_candidate(
        std::span<const std::string> excluded) const = 0;
    virtual void reset() noexcept = 0;
    [[nodiscard]] virtual PolicyDiagnostics diagnostics() const noexcept = 0;
};

[[nodiscard]] std::unique_ptr<EvictionPolicy> make_eviction_policy(
    EvictionPolicyKind kind, std::uint64_t lfu_decay_interval);

enum class EvictionResult : std::uint8_t {
    success,
    no_eviction_required,
    insufficient_evictable_memory,
    policy_disabled,
    candidate_invalidated,
    internal_failure,
};

struct EvictionStats final {
    std::uint64_t cycles{0U};
    std::uint64_t keys_evicted{0U};
    std::uint64_t bytes_reclaimed{0U};
    std::uint64_t candidate_retries{0U};
    std::uint64_t failures{0U};
};

/** Focused cycle accounting used by the store's transactional eviction path. */
class EvictionManager final {
public:
    [[nodiscard]] EvictionResult begin(bool required, bool policy_enabled) noexcept;
    void record_candidate_retry() noexcept;
    void complete(std::uint64_t keys, std::uint64_t bytes) noexcept;
    void fail() noexcept;
    [[nodiscard]] EvictionStats stats() const noexcept { return stats_; }

private:
    EvictionStats stats_;
};

}  // namespace memkv::memory

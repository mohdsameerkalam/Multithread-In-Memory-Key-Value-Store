#include "memkv/memory/memory.hpp"

#include <algorithm>
#include <limits>
#include <list>
#include <map>
#include <mutex>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

namespace memkv::memory {
namespace {

[[nodiscard]] bool checked_add(std::uint64_t& target,
                               const std::uint64_t value) noexcept {
    if (value > std::numeric_limits<std::uint64_t>::max() - target) return false;
    target += value;
    return true;
}

[[nodiscard]] bool checked_sub(std::uint64_t& target,
                               const std::uint64_t value) noexcept {
    if (value > target) return false;
    target -= value;
    return true;
}

[[nodiscard]] bool excluded_key(const std::string_view key,
                                const std::span<const std::string> excluded) {
    return std::any_of(excluded.begin(), excluded.end(), [key](const std::string& item) {
        return item == key;
    });
}

class NoEvictionPolicy final : public EvictionPolicy {
public:
    void on_insert(std::string) override {}
    void on_access(std::string_view) override {}
    void on_update(std::string_view) override {}
    void on_remove(std::string_view) noexcept override {}
    [[nodiscard]] std::optional<std::string> select_candidate(
        std::span<const std::string>) const override { return std::nullopt; }
    void reset() noexcept override {}
    [[nodiscard]] PolicyDiagnostics diagnostics() const noexcept override { return {}; }
};

class LRUEvictionPolicy final : public EvictionPolicy {
public:
    void on_insert(std::string key) override {
        std::scoped_lock lock{mutex_};
        const auto found = index_.find(key);
        if (found != index_.end()) {
            order_.splice(order_.begin(), order_, found->second);
        } else {
            order_.push_front(std::move(key));
            index_.emplace(order_.front(), order_.begin());
        }
        ++operations_;
    }

    void on_access(const std::string_view key) override { touch(key); }
    void on_update(const std::string_view key) override { touch(key); }

    void on_remove(const std::string_view key) noexcept override {
        try {
            std::scoped_lock lock{mutex_};
            const auto found = index_.find(std::string{key});
            if (found == index_.end()) return;
            order_.erase(found->second);
            index_.erase(found);
            ++operations_;
        } catch (...) {}
    }

    [[nodiscard]] std::optional<std::string> select_candidate(
        const std::span<const std::string> excluded) const override {
        std::scoped_lock lock{mutex_};
        for (auto iterator = order_.rbegin(); iterator != order_.rend(); ++iterator) {
            if (!excluded_key(*iterator, excluded)) return *iterator;
        }
        return std::nullopt;
    }

    void reset() noexcept override {
        std::scoped_lock lock{mutex_};
        index_.clear();
        order_.clear();
        operations_ = 0U;
    }

    [[nodiscard]] PolicyDiagnostics diagnostics() const noexcept override {
        std::scoped_lock lock{mutex_};
        return PolicyDiagnostics{index_.size(), operations_, 0U, 0U};
    }

private:
    void touch(const std::string_view key) {
        std::scoped_lock lock{mutex_};
        const auto found = index_.find(std::string{key});
        if (found == index_.end()) return;
        order_.splice(order_.begin(), order_, found->second);
        ++operations_;
    }

    mutable std::mutex mutex_;
    std::list<std::string> order_;
    std::unordered_map<std::string, std::list<std::string>::iterator> index_;
    std::uint64_t operations_{0U};
};

class LFUEvictionPolicy final : public EvictionPolicy {
public:
    explicit LFUEvictionPolicy(const std::uint64_t decay_interval)
        : decay_interval_(decay_interval) {}

    void on_insert(std::string key) override {
        std::scoped_lock lock{mutex_};
        const auto found = index_.find(key);
        if (found != index_.end()) {
            increment(found);
        } else {
            auto& bucket = buckets_[1U];
            bucket.push_front(std::move(key));
            index_.emplace(bucket.front(), Location{1U, bucket.begin()});
            maximum_frequency_ = std::max<std::uint64_t>(maximum_frequency_, 1U);
            after_operation();
        }
    }

    void on_access(const std::string_view key) override { touch(key); }
    void on_update(const std::string_view key) override { touch(key); }

    void on_remove(const std::string_view key) noexcept override {
        try {
            std::scoped_lock lock{mutex_};
            const auto found = index_.find(std::string{key});
            if (found == index_.end()) return;
            erase_location(found);
            after_operation();
        } catch (...) {}
    }

    [[nodiscard]] std::optional<std::string> select_candidate(
        const std::span<const std::string> excluded) const override {
        std::scoped_lock lock{mutex_};
        for (const auto& [frequency, bucket] : buckets_) {
            static_cast<void>(frequency);
            for (auto iterator = bucket.rbegin(); iterator != bucket.rend(); ++iterator) {
                if (!excluded_key(*iterator, excluded)) return *iterator;
            }
        }
        return std::nullopt;
    }

    void reset() noexcept override {
        std::scoped_lock lock{mutex_};
        index_.clear();
        buckets_.clear();
        operations_ = 0U;
        operations_since_decay_ = 0U;
        decays_ = 0U;
        maximum_frequency_ = 0U;
    }

    [[nodiscard]] PolicyDiagnostics diagnostics() const noexcept override {
        std::scoped_lock lock{mutex_};
        return PolicyDiagnostics{index_.size(), operations_, decays_, maximum_frequency_};
    }

private:
    using Bucket = std::list<std::string>;
    struct Location final {
        std::uint64_t frequency{1U};
        Bucket::iterator iterator;
    };
    using Index = std::unordered_map<std::string, Location>;

    void touch(const std::string_view key) {
        std::scoped_lock lock{mutex_};
        const auto found = index_.find(std::string{key});
        if (found == index_.end()) return;
        increment(found);
    }

    void increment(const Index::iterator found) {
        const std::uint64_t current = found->second.frequency;
        const std::uint64_t next = current == std::numeric_limits<std::uint64_t>::max()
                                       ? current
                                       : current + 1U;
        if (next != current) {
            std::string key = std::move(*found->second.iterator);
            auto bucket = buckets_.find(current);
            bucket->second.erase(found->second.iterator);
            if (bucket->second.empty()) buckets_.erase(bucket);
            auto& destination = buckets_[next];
            destination.push_front(std::move(key));
            found->second = Location{next, destination.begin()};
            maximum_frequency_ = std::max(maximum_frequency_, next);
        }
        after_operation();
    }

    void erase_location(const Index::iterator found) {
        const std::uint64_t frequency = found->second.frequency;
        auto bucket = buckets_.find(frequency);
        bucket->second.erase(found->second.iterator);
        if (bucket->second.empty()) buckets_.erase(bucket);
        index_.erase(found);
    }

    void after_operation() {
        ++operations_;
        ++operations_since_decay_;
        if (operations_since_decay_ >= decay_interval_) decay();
    }

    void decay() {
        std::vector<std::pair<std::string, std::uint64_t>> entries;
        entries.reserve(index_.size());
        // Map order plus oldest-to-newest traversal makes rebuilding deterministic.
        for (const auto& [frequency, bucket] : buckets_) {
            for (auto iterator = bucket.rbegin(); iterator != bucket.rend(); ++iterator) {
                entries.emplace_back(*iterator, std::max<std::uint64_t>(1U, frequency / 2U));
            }
        }
        index_.clear();
        buckets_.clear();
        maximum_frequency_ = 0U;
        for (auto& [key, frequency] : entries) {
            auto& bucket = buckets_[frequency];
            bucket.push_front(std::move(key));
            index_.emplace(bucket.front(), Location{frequency, bucket.begin()});
            maximum_frequency_ = std::max(maximum_frequency_, frequency);
        }
        operations_since_decay_ = 0U;
        ++decays_;
    }

    mutable std::mutex mutex_;
    std::map<std::uint64_t, Bucket> buckets_;
    Index index_;
    std::uint64_t decay_interval_;
    std::uint64_t operations_{0U};
    std::uint64_t operations_since_decay_{0U};
    std::uint64_t decays_{0U};
    std::uint64_t maximum_frequency_{0U};
};

}  // namespace

Status validate_memory_options(const MemoryOptions& options) {
    if (options.limit_enabled && options.maximum_bytes == 0U) {
        return Status::error(ErrorCode::invalid_argument,
                             "memory: enabled limit must be non-zero");
    }
    if (options.eviction_batch_size == 0U) {
        return Status::error(ErrorCode::invalid_argument,
                             "memory: eviction batch size must be non-zero");
    }
    if (options.maximum_candidate_retries == 0U) {
        return Status::error(ErrorCode::invalid_argument,
                             "memory: candidate retries must be non-zero");
    }
    if (options.lfu_decay_interval == 0U) {
        return Status::error(ErrorCode::invalid_argument,
                             "memory: LFU decay interval must be non-zero");
    }
    if (options.low_watermark_percent == 0U ||
        options.low_watermark_percent > 100U) {
        return Status::error(ErrorCode::invalid_argument,
                             "memory: low watermark must be from 1 to 100 percent");
    }
    return Status::success();
}

std::optional<EvictionPolicyKind> parse_eviction_policy(
    const std::string_view text) noexcept {
    if (text == "none") return EvictionPolicyKind::none;
    if (text == "lru") return EvictionPolicyKind::lru;
    if (text == "lfu") return EvictionPolicyKind::lfu;
    return std::nullopt;
}

std::optional<std::uint64_t> MemoryCharge::total() const noexcept {
    std::uint64_t result = 0U;
    if (!checked_add(result, key_bytes) || !checked_add(result, value_bytes) ||
        !checked_add(result, entry_metadata_bytes) ||
        !checked_add(result, ttl_metadata_bytes) ||
        !checked_add(result, policy_metadata_bytes) ||
        !checked_add(result, storage_bookkeeping_bytes) ||
        !checked_add(result, allocator_overhead_bytes)) return std::nullopt;
    return result;
}

MemoryAccounting::MemoryAccounting(MemoryOptions options,
                                   const std::uint64_t non_evictable_bytes)
    : options_(options) {
    const Status valid = validate_memory_options(options_);
    if (!valid.ok()) throw std::invalid_argument{std::string{valid.message()}};
    reset(non_evictable_bytes);
}

Status MemoryAccounting::replace(const MemoryCharge& old_charge,
                                 const MemoryCharge& new_charge,
                                 const bool old_present,
                                 const bool new_present) {
    const auto old_total = old_charge.total();
    const auto new_total = new_charge.total();
    if (!old_total || !new_total) {
        return Status::error(ErrorCode::overflow, "memory: charge overflow");
    }
    MemoryStats next = stats_;
    const auto replace_component = [old_present, new_present](
                                       std::uint64_t& current,
                                       const std::uint64_t old_value,
                                       const std::uint64_t new_value) {
        return (!old_present || checked_sub(current, old_value)) &&
               (!new_present || checked_add(current, new_value));
    };
    if (!replace_component(next.components.key_bytes, old_charge.key_bytes,
                           new_charge.key_bytes) ||
        !replace_component(next.components.value_bytes, old_charge.value_bytes,
                           new_charge.value_bytes) ||
        !replace_component(next.components.entry_metadata_bytes,
                           old_charge.entry_metadata_bytes,
                           new_charge.entry_metadata_bytes) ||
        !replace_component(next.components.ttl_metadata_bytes,
                           old_charge.ttl_metadata_bytes,
                           new_charge.ttl_metadata_bytes) ||
        !replace_component(next.components.policy_metadata_bytes,
                           old_charge.policy_metadata_bytes,
                           new_charge.policy_metadata_bytes) ||
        !replace_component(next.components.storage_bookkeeping_bytes,
                           old_charge.storage_bookkeeping_bytes,
                           new_charge.storage_bookkeeping_bytes) ||
        !replace_component(next.components.allocator_overhead_bytes,
                           old_charge.allocator_overhead_bytes,
                           new_charge.allocator_overhead_bytes) ||
        (old_present && next.entry_count == 0U)) {
        return Status::error(ErrorCode::internal_error,
                             "memory: accounting underflow");
    }
    if (old_present) --next.entry_count;
    if (new_present) {
        if (next.entry_count == std::numeric_limits<std::uint64_t>::max()) {
            return Status::error(ErrorCode::overflow,
                                 "memory: entry counter overflow");
        }
        ++next.entry_count;
    }
    const auto evictable = next.components.total();
    if (!evictable) return Status::error(ErrorCode::overflow, "memory: total overflow");
    next.evictable_bytes = *evictable;
    next.logical_bytes = next.non_evictable_bytes;
    if (!checked_add(next.logical_bytes, next.evictable_bytes)) {
        return Status::error(ErrorCode::overflow, "memory: total overflow");
    }
    next.over_limit = next.limit_enabled && next.logical_bytes > next.maximum_bytes;
    stats_ = next;
    return Status::success();
}

void MemoryAccounting::reset(const std::uint64_t non_evictable_bytes) noexcept {
    stats_ = MemoryStats{};
    stats_.non_evictable_bytes = non_evictable_bytes;
    stats_.logical_bytes = non_evictable_bytes;
    stats_.maximum_bytes = options_.maximum_bytes;
    stats_.limit_enabled = options_.limit_enabled;
    stats_.over_limit = options_.limit_enabled &&
                        non_evictable_bytes > options_.maximum_bytes;
}

MemoryStats MemoryAccounting::stats() const noexcept { return stats_; }

MemoryCharge estimate_entry_charge(const std::string_view key,
                                   const std::string_view value,
                                   const bool has_ttl,
                                   const EvictionPolicyKind policy) noexcept {
    constexpr std::uint64_t object_metadata =
        sizeof(std::uint64_t) * 3U + sizeof(std::string) * 2U;
    constexpr std::uint64_t ttl_metadata =
        sizeof(std::int64_t) * 2U + sizeof(std::uint64_t);
    constexpr std::uint64_t storage_bookkeeping =
        sizeof(std::unique_ptr<void>) + sizeof(std::uint8_t) + sizeof(std::uint64_t);
    constexpr std::uint64_t allocator_estimate = sizeof(void*) * 2U;
    const std::uint64_t policy_base = policy == EvictionPolicyKind::none
                                          ? 0U
                                          : sizeof(void*) * 6U + sizeof(std::uint64_t) * 2U;
    return MemoryCharge{
        static_cast<std::uint64_t>(key.size()),
        static_cast<std::uint64_t>(value.size()),
        object_metadata,
        has_ttl ? ttl_metadata : 0U,
        policy_base + (policy == EvictionPolicyKind::none
                           ? 0U
                           : static_cast<std::uint64_t>(key.size())),
        storage_bookkeeping,
        allocator_estimate,
    };
}

std::unique_ptr<EvictionPolicy> make_eviction_policy(
    const EvictionPolicyKind kind, const std::uint64_t lfu_decay_interval) {
    switch (kind) {
        case EvictionPolicyKind::none:
            return std::make_unique<NoEvictionPolicy>();
        case EvictionPolicyKind::lru:
            return std::make_unique<LRUEvictionPolicy>();
        case EvictionPolicyKind::lfu:
            return std::make_unique<LFUEvictionPolicy>(lfu_decay_interval);
    }
    throw std::invalid_argument{"memory: unknown eviction policy"};
}

EvictionResult EvictionManager::begin(const bool required,
                                      const bool policy_enabled) noexcept {
    if (!required) return EvictionResult::no_eviction_required;
    ++stats_.cycles;
    if (!policy_enabled) {
        ++stats_.failures;
        return EvictionResult::policy_disabled;
    }
    return EvictionResult::success;
}

void EvictionManager::record_candidate_retry() noexcept {
    ++stats_.candidate_retries;
}

void EvictionManager::complete(const std::uint64_t keys,
                               const std::uint64_t bytes) noexcept {
    stats_.keys_evicted += keys;
    stats_.bytes_reclaimed += bytes;
}

void EvictionManager::fail() noexcept { ++stats_.failures; }

}  // namespace memkv::memory

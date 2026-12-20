#include "memkv/storage/kv_store.hpp"

#include "memkv/concurrency/thread_pool.hpp"
#include "memkv/concurrency/timer_wheel.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

namespace memkv::storage {
namespace {

using ExpirationClock = std::chrono::steady_clock;

constexpr std::size_t bucket_group_width = 8U;
constexpr std::size_t minimum_bucket_count = 8U;
constexpr std::size_t maximum_shards = 65'536U;
constexpr std::size_t maximum_initial_capacity = 1U << 30U;

[[nodiscard]] std::uint64_t hash_key(const std::string_view key) noexcept {
    constexpr std::uint64_t offset_basis = 14'695'981'039'346'656'037ULL;
    constexpr std::uint64_t prime = 1'099'511'628'211ULL;
    std::uint64_t hash = offset_basis;
    for (const unsigned char byte : key) {
        hash ^= byte;
        hash *= prime;
    }
    return hash;
}

[[nodiscard]] std::uint8_t fingerprint(const std::uint64_t hash) noexcept {
    std::uint8_t value = static_cast<std::uint8_t>(hash >> 56U);
    if (value < 2U) {
        value = static_cast<std::uint8_t>(value + 2U);
    }
    return value;
}
[[nodiscard]] std::size_t initial_group(const std::uint64_t hash,
                                        const std::size_t mask) noexcept {
    const std::uint64_t mixed = hash ^ (hash >> 32U) ^ (hash >> 16U);
    return static_cast<std::size_t>(mixed) & mask;
}

[[nodiscard]] std::size_t next_power_of_two(std::size_t value) {
    if (value <= 1U) {
        return 1U;
    }
    --value;
    for (std::size_t shift = 1U; shift < std::numeric_limits<std::size_t>::digits;
         shift <<= 1U) {
        value |= value >> shift;
    }
    if (value == std::numeric_limits<std::size_t>::max()) {
        throw std::length_error{"storage: capacity is too large"};
    }
    return value + 1U;
}

struct StoredObject final {
    std::uint64_t hash{0U};
    Key key;
    Value value;
    Version version{0U};
    std::optional<ExpirationClock::time_point> expire_at;
    std::optional<std::int64_t> expire_at_unix_ms;
    std::uint64_t expiration_generation{0U};
};

struct BucketGroup final {
    std::array<std::uint8_t, bucket_group_width> controls{};
    std::array<std::unique_ptr<StoredObject>, bucket_group_width> objects{};
};

class BucketTable final {
public:
    explicit BucketTable(const std::size_t initial_capacity) {
        const std::size_t buckets = std::max(minimum_bucket_count, initial_capacity);
        const std::size_t groups = next_power_of_two(
            (buckets + bucket_group_width - 1U) / bucket_group_width);
        groups_.resize(groups);
    }

    [[nodiscard]] StoredObject* find(const std::string_view key,
                                     const std::uint64_t hash) noexcept {
        return const_cast<StoredObject*>(std::as_const(*this).find(key, hash));
    }

    [[nodiscard]] const StoredObject* find(const std::string_view key,
                                           const std::uint64_t hash) const noexcept {
        const std::uint8_t tag = fingerprint(hash);
        const std::size_t mask = groups_.size() - 1U;
        const std::size_t first = initial_group(hash, mask);
        for (std::size_t probe = 0U; probe < groups_.size(); ++probe) {
            const BucketGroup& group = groups_[(first + probe) & mask];
            bool saw_empty = false;
            for (std::size_t slot = 0U; slot < bucket_group_width; ++slot) {
                const std::uint8_t control = group.controls[slot];
                saw_empty = saw_empty || control == empty_control;
                if (control != tag) {
                    continue;
                }
                const StoredObject* object = group.objects[slot].get();
                if (object != nullptr && object->hash == hash && object->key == key) {
                    return object;
                }
            }
            if (saw_empty) {
                return nullptr;
            }
        }
        return nullptr;
    }

    void ensure_capacity(const std::size_t additional) {
        if (additional == 0U) {
            return;
        }
        std::size_t target_groups = groups_.size();
        const auto exceeds_load = [this, additional](const std::size_t group_count) {
            const std::size_t capacity = group_count * bucket_group_width;
            const std::size_t maximum_occupied = (capacity * 7U) / 10U;
            return size_ + additional > maximum_occupied;
        };
        while (exceeds_load(target_groups)) {
            if (target_groups > std::numeric_limits<std::size_t>::max() / 2U) {
                throw std::length_error{"storage: hash table capacity exhausted"};
            }
            target_groups *= 2U;
        }
        if (target_groups != groups_.size() || tombstones_ > size_ / 2U) {
            rehash(target_groups);
        }
    }

    void insert(std::unique_ptr<StoredObject> object) noexcept {
        const std::uint8_t tag = fingerprint(object->hash);
        const std::size_t mask = groups_.size() - 1U;
        const std::size_t first = initial_group(object->hash, mask);
        BucketGroup* tombstone_group = nullptr;
        std::size_t tombstone_slot = 0U;

        for (std::size_t probe = 0U; probe < groups_.size(); ++probe) {
            BucketGroup& group = groups_[(first + probe) & mask];
            for (std::size_t slot = 0U; slot < bucket_group_width; ++slot) {
                if (group.controls[slot] == tombstone_control && tombstone_group == nullptr) {
                    tombstone_group = &group;
                    tombstone_slot = slot;
                }
                if (group.controls[slot] != empty_control) {
                    continue;
                }
                BucketGroup* destination = tombstone_group == nullptr ? &group : tombstone_group;
                const std::size_t destination_slot =
                    tombstone_group == nullptr ? slot : tombstone_slot;
                if (destination->controls[destination_slot] == tombstone_control) {
                    --tombstones_;
                }
                destination->objects[destination_slot] = std::move(object);
                destination->controls[destination_slot] = tag;
                ++size_;
                return;
            }
        }

        if (tombstone_group != nullptr) {
            tombstone_group->objects[tombstone_slot] = std::move(object);
            tombstone_group->controls[tombstone_slot] = tag;
            --tombstones_;
            ++size_;
        }
    }

    [[nodiscard]] bool erase(const std::string_view key,
                             const std::uint64_t hash) noexcept {
        const std::uint8_t tag = fingerprint(hash);
        const std::size_t mask = groups_.size() - 1U;
        const std::size_t first = initial_group(hash, mask);
        for (std::size_t probe = 0U; probe < groups_.size(); ++probe) {
            BucketGroup& group = groups_[(first + probe) & mask];
            bool saw_empty = false;
            for (std::size_t slot = 0U; slot < bucket_group_width; ++slot) {
                const std::uint8_t control = group.controls[slot];
                saw_empty = saw_empty || control == empty_control;
                if (control != tag) {
                    continue;
                }
                StoredObject* object = group.objects[slot].get();
                if (object != nullptr && object->hash == hash && object->key == key) {
                    group.objects[slot].reset();
                    group.controls[slot] = tombstone_control;
                    --size_;
                    ++tombstones_;
                    return true;
                }
            }
            if (saw_empty) {
                return false;
            }
        }
        return false;
    }

    [[nodiscard]] std::size_t size() const noexcept { return size_; }
    [[nodiscard]] std::size_t bucket_count() const noexcept {
        return groups_.size() * bucket_group_width;
    }
    [[nodiscard]] std::size_t tombstone_count() const noexcept { return tombstones_; }
    [[nodiscard]] std::uint64_t resize_count() const noexcept { return resize_count_; }

    template <typename Visitor>
    void for_each(Visitor&& visitor) const {
        for (const BucketGroup& group : groups_) {
            for (const auto& object : group.objects) {
                if (object != nullptr) visitor(*object);
            }
        }
    }

    void accumulate_stats(StoreStats& stats) const noexcept {
        stats.bucket_count += bucket_count();
        stats.tombstone_count += tombstones_;
        stats.resize_count += resize_count_;
        stats.resize_duration_ns += resize_duration_ns_;
        stats.estimated_memory_bytes += groups_.capacity() * sizeof(BucketGroup);
        const std::size_t mask = groups_.size() - 1U;
        for (std::size_t group_index = 0U; group_index < groups_.size(); ++group_index) {
            const BucketGroup& group = groups_[group_index];
            for (const auto& object : group.objects) {
                if (object == nullptr) {
                    continue;
                }
                const std::size_t first = initial_group(object->hash, mask);
                const std::uint64_t probes = static_cast<std::uint64_t>(
                    ((group_index + groups_.size() - first) & mask) + 1U);
                ++stats.probe_entries;
                stats.probe_groups_total += probes;
                stats.maximum_probe_groups = std::max(stats.maximum_probe_groups, probes);
                stats.key_bytes += object->key.size();
                stats.value_bytes += object->value.size();
                stats.keys_with_ttl += object->expire_at.has_value() ? 1U : 0U;
                stats.estimated_memory_bytes += sizeof(StoredObject) +
                                                object->key.capacity() + 1U +
                                                object->value.capacity() + 1U;
            }
        }
    }

private:
    void rehash(const std::size_t group_count) {
        const auto started = std::chrono::steady_clock::now();
        std::vector<BucketGroup> replacement(group_count);
        const std::size_t mask = group_count - 1U;
        for (BucketGroup& old_group : groups_) {
            for (std::size_t old_slot = 0U; old_slot < bucket_group_width; ++old_slot) {
                std::unique_ptr<StoredObject>& object = old_group.objects[old_slot];
                if (object == nullptr) {
                    continue;
                }
                const std::uint8_t tag = fingerprint(object->hash);
                const std::size_t first = initial_group(object->hash, mask);
                bool inserted = false;
                for (std::size_t probe = 0U; probe < group_count && !inserted; ++probe) {
                    BucketGroup& group = replacement[(first + probe) & mask];
                    for (std::size_t slot = 0U; slot < bucket_group_width; ++slot) {
                        if (group.controls[slot] == empty_control) {
                            group.objects[slot] = std::move(object);
                            group.controls[slot] = tag;
                            inserted = true;
                            break;
                        }
                    }
                }
            }
        }
        groups_.swap(replacement);
        tombstones_ = 0U;
        ++resize_count_;
        resize_duration_ns_ += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - started).count());
    }

    static constexpr std::uint8_t empty_control = 0U;
    static constexpr std::uint8_t tombstone_control = 1U;

    std::vector<BucketGroup> groups_;
    std::size_t size_{0U};
    std::size_t tombstones_{0U};
    std::uint64_t resize_count_{0U};
    std::uint64_t resize_duration_ns_{0U};
};

struct alignas(64) Shard final {
    explicit Shard(const std::size_t initial_capacity, const bool enable_lock_probes)
        : instrument_locks(enable_lock_probes), table(initial_capacity) {}

    mutable std::shared_mutex mutex;
    mutable std::atomic<std::uint64_t> shared_contentions{0U};
    mutable std::atomic<std::uint64_t> exclusive_contentions{0U};
    bool instrument_locks{false};
    BucketTable table;
    Version next_version{1U};
    bool version_exhausted{false};
    std::uint64_t next_expiration_generation{1U};
    mutable std::atomic<std::uint64_t> lazy_expirations{0U};
    mutable std::atomic<std::uint64_t> active_expirations{0U};
};

[[nodiscard]] std::shared_lock<std::shared_mutex> lock_shared(const Shard& shard) {
    if (!shard.instrument_locks) {
        return std::shared_lock<std::shared_mutex>{shard.mutex};
    }
#ifdef MEMKV_DISABLE_LOCK_CONTENTION_PROBES
    return std::shared_lock<std::shared_mutex>{shard.mutex};
#else
    if (shard.mutex.try_lock_shared()) {
        return std::shared_lock<std::shared_mutex>{shard.mutex, std::adopt_lock};
    }
    shard.shared_contentions.fetch_add(1U, std::memory_order_relaxed);
    shard.mutex.lock_shared();
    return std::shared_lock<std::shared_mutex>{shard.mutex, std::adopt_lock};
#endif
}

[[nodiscard]] std::unique_lock<std::shared_mutex> lock_exclusive(Shard& shard) {
    if (!shard.instrument_locks) {
        return std::unique_lock<std::shared_mutex>{shard.mutex};
    }
#ifdef MEMKV_DISABLE_LOCK_CONTENTION_PROBES
    return std::unique_lock<std::shared_mutex>{shard.mutex};
#else
    if (shard.mutex.try_lock()) {
        return std::unique_lock<std::shared_mutex>{shard.mutex, std::adopt_lock};
    }
    shard.exclusive_contentions.fetch_add(1U, std::memory_order_relaxed);
    shard.mutex.lock();
    return std::unique_lock<std::shared_mutex>{shard.mutex, std::adopt_lock};
#endif
}

[[nodiscard]] bool can_allocate_versions(const Shard& shard,
                                         const std::size_t count) noexcept {
    if (count == 0U) {
        return true;
    }
    if (shard.version_exhausted) {
        return false;
    }
    const Version remaining_after_current =
        std::numeric_limits<Version>::max() - shard.next_version;
    return count - 1U <= remaining_after_current;
}

[[nodiscard]] Version allocate_version(Shard& shard) noexcept {
    const Version version = shard.next_version;
    if (version == std::numeric_limits<Version>::max()) {
        shard.version_exhausted = true;
    } else {
        ++shard.next_version;
    }
    return version;
}

[[nodiscard]] std::uint64_t allocate_expiration_generation(Shard& shard) noexcept {
    const std::uint64_t generation = shard.next_expiration_generation++;
    if (shard.next_expiration_generation == 0U) {
        shard.next_expiration_generation = 1U;
    }
    return generation;
}

[[nodiscard]] std::int64_t unix_time_ms() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch()).count();
}

[[nodiscard]] bool is_expired(
    const StoredObject& object,
    const ExpirationClock::time_point now = ExpirationClock::now()) noexcept {
    return object.expire_at.has_value() && *object.expire_at <= now;
}

template <typename T>
[[nodiscard]] Result<T> invalid_key_result() {
    return Result<T>::failure(ErrorCode::invalid_argument,
                              "storage: keys must not be empty");
}

template <typename T>
[[nodiscard]] Result<T> version_overflow_result() {
    return Result<T>::failure(ErrorCode::overflow,
                              "storage: object version space exhausted");
}

template <typename T>
[[nodiscard]] Result<T> journal_error(const Status& status) {
    return Result<T>::failure(*status.error_code(), std::string{status.message()});
}

[[nodiscard]] Result<std::int64_t> parse_integer(const std::string_view value) {
    if (value.empty()) {
        return Result<std::int64_t>::failure(
            ErrorCode::invalid_value, "storage: value is not a signed decimal integer");
    }
    std::int64_t parsed = 0;
    const char* const begin = value.data();
    const char* const end = begin + value.size();
    const auto conversion = std::from_chars(begin, end, parsed, 10);
    if (conversion.ec != std::errc{} || conversion.ptr != end) {
        return Result<std::int64_t>::failure(
            ErrorCode::invalid_value, "storage: value is not a signed decimal integer");
    }
    return Result<std::int64_t>::success(parsed);
}

[[nodiscard]] Result<std::int64_t> checked_arithmetic(const std::int64_t current,
                                                       const std::int64_t delta,
                                                       const bool subtract) {
    constexpr std::int64_t minimum = std::numeric_limits<std::int64_t>::min();
    constexpr std::int64_t maximum = std::numeric_limits<std::int64_t>::max();
    bool overflow = false;
    if (!subtract) {
        overflow = (delta > 0 && current > maximum - delta) ||
                   (delta < 0 && current < minimum - delta);
    } else {
        overflow = (delta > 0 && current < minimum + delta) ||
                   (delta < 0 && current > maximum + delta);
    }
    if (overflow) {
        return Result<std::int64_t>::failure(
            ErrorCode::overflow, "storage: signed integer operation overflowed");
    }
    return Result<std::int64_t>::success(subtract ? current - delta : current + delta);
}

[[nodiscard]] Value format_integer(const std::int64_t value) {
    std::array<char, 32U> buffer{};
    const auto converted = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
    if (converted.ec != std::errc{}) {
        throw std::logic_error{"storage: integer formatting failed"};
    }
    return Value{buffer.data(), converted.ptr};
}

}  // namespace

class KVStore::Impl final {
public:
    explicit Impl(const StoreOptions options)
        : memory_options_(options.memory),
          accounting_(options.memory,
                      static_cast<std::uint64_t>(sizeof(Impl)) +
                          static_cast<std::uint64_t>(options.shard_count) *
                              (sizeof(Shard) + sizeof(std::unique_ptr<Shard>))),
          policy_(memory::make_eviction_policy(options.memory.eviction_policy,
                                               options.memory.lfu_decay_interval)),
          expiration_workers_(checked_worker_options(options)),
          expiration_scheduler_(
              expiration_workers_, options.timer_tick, options.timer_wheel_slots) {
        if (options.shard_count == 0U || options.shard_count > maximum_shards) {
            throw std::invalid_argument{"storage: shard_count must be between 1 and 65536"};
        }
        if (options.initial_capacity_per_shard == 0U ||
            options.initial_capacity_per_shard > maximum_initial_capacity) {
            throw std::invalid_argument{
                "storage: initial_capacity_per_shard must be between 1 and 1073741824"};
        }
        shards_.reserve(options.shard_count);
        for (std::size_t index = 0U; index < options.shard_count; ++index) {
            shards_.push_back(std::make_unique<Shard>(
                options.initial_capacity_per_shard, options.lock_contention_instrumentation));
        }
    }

    [[nodiscard]] std::size_t shard_index(const std::uint64_t hash) const noexcept {
        return static_cast<std::size_t>(hash % shards_.size());
    }

    [[nodiscard]] Shard& shard(const std::size_t index) noexcept { return *shards_[index]; }
    [[nodiscard]] const Shard& shard(const std::size_t index) const noexcept {
        return *shards_[index];
    }
    [[nodiscard]] std::size_t shard_count() const noexcept { return shards_.size(); }

    struct Victim final {
        Key key;
        std::uint64_t hash{0U};
        std::size_t shard_index{0U};
        Version observed_version{0U};
        memory::MemoryCharge charge;
    };

    struct EvictionPlan final {
        std::vector<Victim> victims;
        std::uint64_t reclaimed_bytes{0U};
    };

    [[nodiscard]] static memkv::concurrency::ThreadPoolOptions checked_worker_options(
        const StoreOptions& options) {
        if (options.memory.fault_injector) {
            const Status injected = options.memory.fault_injector(
                memory::MemoryFaultPoint::background_worker_start);
            if (!injected.ok()) {
                throw std::runtime_error{std::string{injected.message()}};
            }
        }
        return memkv::concurrency::ThreadPoolOptions{
            .worker_count = options.expiration_worker_count,
            .queue_capacity = options.expiration_queue_capacity,
            .exception_handler = {}};
    }

    [[nodiscard]] Status inject(const memory::MemoryFaultPoint point) const {
        if (!memory_options_.fault_injector) return Status::success();
        return memory_options_.fault_injector(point);
    }

    /** All fallible commit seams are exercised before the durable record. */
    [[nodiscard]] Status preflight_commit(const bool has_victims) const {
        if (has_victims) {
            const Status victim = inject(memory::MemoryFaultPoint::victim_deletion);
            if (!victim.ok()) return victim;
        }
        for (const auto point : {memory::MemoryFaultPoint::incoming_mutation,
                                 memory::MemoryFaultPoint::policy_update,
                                 memory::MemoryFaultPoint::accounting_update}) {
            const Status status = inject(point);
            if (!status.ok()) return status;
        }
        return Status::success();
    }

    [[nodiscard]] memory::MemoryCharge charge(const StoredObject& object) const noexcept {
        return memory::estimate_entry_charge(object.key, object.value,
                                             object.expire_at.has_value(),
                                             memory_options_.eviction_policy);
    }

    [[nodiscard]] Status account(const StoredObject* old_object,
                                 const StoredObject* new_object) {
        const memory::MemoryCharge empty;
        return accounting_.replace(old_object ? charge(*old_object) : empty,
                                   new_object ? charge(*new_object) : empty,
                                   old_object != nullptr, new_object != nullptr);
    }

    [[nodiscard]] Status account_charges(const memory::MemoryCharge& old_charge,
                                         const memory::MemoryCharge& new_charge,
                                         const bool old_present,
                                         const bool new_present) {
        return accounting_.replace(old_charge, new_charge, old_present, new_present);
    }

    void policy_insert(const std::string& key) { policy_->on_insert(key); }
    void policy_update(const std::string_view key) { policy_->on_update(key); }
    void policy_access(const std::string_view key) const { policy_->on_access(key); }
    void policy_remove(const std::string_view key) noexcept { policy_->on_remove(key); }

    [[nodiscard]] Status append_record(MutationRecord record) {
        if (!mutation_sink_) return Status::success();
        return mutation_sink_->append(std::move(record));
    }

    [[nodiscard]] const memory::MemoryOptions& memory_options() const noexcept {
        return memory_options_;
    }
    [[nodiscard]] Result<EvictionPlan> plan_eviction(
        const std::string_view incoming_key,
        const memory::MemoryCharge& old_charge,
        const bool old_present,
        const memory::MemoryCharge& new_charge,
        const std::size_t locked_shard_index,
        Shard& locked_shard) {
        const auto old_total = old_charge.total();
        const auto new_total = new_charge.total();
        if (!old_total || !new_total) {
            return Result<EvictionPlan>::failure(ErrorCode::overflow,
                                                 "memory: entry charge overflow");
        }
        const memory::MemoryStats current = accounting_.stats();
        std::uint64_t projected = current.logical_bytes;
        if (old_present) {
            if (*old_total > projected) {
                return Result<EvictionPlan>::failure(
                    ErrorCode::internal_error, "memory: accounting underflow");
            }
            projected -= *old_total;
        }
        if (*new_total > std::numeric_limits<std::uint64_t>::max() - projected) {
            return Result<EvictionPlan>::failure(ErrorCode::overflow,
                                                 "memory: projected usage overflow");
        }
        projected += *new_total;
        if (!memory_options_.limit_enabled || projected <= memory_options_.maximum_bytes) {
            static_cast<void>(eviction_manager_.begin(false, true));
            return Result<EvictionPlan>::success({});
        }
        if (*new_total > memory_options_.maximum_bytes ||
            current.non_evictable_bytes > memory_options_.maximum_bytes - *new_total) {
            eviction_manager_.fail();
            return Result<EvictionPlan>::failure(
                ErrorCode::memory_limit_exceeded,
                "memory: entry is larger than the configured usable limit");
        }
        const bool enabled = memory_options_.eviction_policy !=
                             memory::EvictionPolicyKind::none;
        if (eviction_manager_.begin(true, enabled) ==
            memory::EvictionResult::policy_disabled) {
            return Result<EvictionPlan>::failure(
                ErrorCode::memory_limit_exceeded,
                "memory: limit exceeded and eviction policy is disabled");
        }
        const std::uint64_t configured_target =
            (memory_options_.maximum_bytes / 100U) *
                memory_options_.low_watermark_percent +
            ((memory_options_.maximum_bytes % 100U) *
             memory_options_.low_watermark_percent) / 100U;
        // A percentage below fixed overhead is unreachable. Preserve the incoming
        // value and reclaim as close to the configured watermark as possible.
        const std::uint64_t minimum_target = current.non_evictable_bytes + *new_total;
        const std::uint64_t target = std::max(configured_target, minimum_target);
        const std::uint64_t required = projected - target;
        const Status selection_fault =
            inject(memory::MemoryFaultPoint::candidate_selection);
        if (!selection_fault.ok()) {
            eviction_manager_.fail();
            return Result<EvictionPlan>::failure(*selection_fault.error_code(),
                                                  std::string{selection_fault.message()});
        }
        const Status validation_fault =
            inject(memory::MemoryFaultPoint::candidate_validation);
        if (!validation_fault.ok()) {
            eviction_manager_.fail();
            return Result<EvictionPlan>::failure(*validation_fault.error_code(),
                                                  std::string{validation_fault.message()});
        }
        EvictionPlan plan;
        std::vector<std::string> excluded;
        excluded.emplace_back(incoming_key);
        const auto collect_expired = [&](Shard& source, const std::size_t source_index) {
            source.table.for_each([&](const StoredObject& object) {
                if (plan.reclaimed_bytes >= required || object.key == incoming_key ||
                    !is_expired(object)) return;
                const auto victim_charge = charge(object);
                const auto total = victim_charge.total();
                if (!total || *total > std::numeric_limits<std::uint64_t>::max() -
                                          plan.reclaimed_bytes) return;
                plan.victims.push_back(Victim{object.key, object.hash, source_index,
                                              object.version, victim_charge});
                plan.reclaimed_bytes += *total;
                excluded.push_back(object.key);
            });
        };
        // Full scans occur only under memory pressure; expired objects are reclaimed first.
        collect_expired(locked_shard, locked_shard_index);
        for (std::size_t index = 0U;
             index < shard_count() && plan.reclaimed_bytes < required; ++index) {
            if (index == locked_shard_index) continue;
            Shard& source = shard(index);
            const auto source_lock = lock_exclusive(source);
            collect_expired(source, index);
        }
        if (plan.reclaimed_bytes >= required) {
            return Result<EvictionPlan>::success(std::move(plan));
        }
        std::size_t retry = 0U;
        while (retry < memory_options_.maximum_candidate_retries &&
               plan.reclaimed_bytes < required) {
            // A batch bounds policy-lock churn before admission rechecks progress.
            for (std::size_t batch_index = 0U;
                 batch_index < memory_options_.eviction_batch_size &&
                 retry < memory_options_.maximum_candidate_retries &&
                 plan.reclaimed_bytes < required;
                 ++batch_index, ++retry) {
                const auto candidate = policy_->select_candidate(excluded);
                if (!candidate) {
                    retry = memory_options_.maximum_candidate_retries;
                    break;
                }
                excluded.push_back(*candidate);
                const std::uint64_t hash = hash_key(*candidate);
                const std::size_t candidate_shard_index = shard_index(hash);
                StoredObject* object = nullptr;
                if (candidate_shard_index == locked_shard_index) {
                    object = locked_shard.table.find(*candidate, hash);
                    if (object != nullptr) {
                        const auto victim_charge = charge(*object);
                        const auto total = victim_charge.total();
                        if (!total || *total > std::numeric_limits<std::uint64_t>::max() -
                                                  plan.reclaimed_bytes) {
                            return Result<EvictionPlan>::failure(
                                ErrorCode::overflow, "memory: victim charge overflow");
                        }
                        plan.victims.push_back(Victim{object->key, hash,
                            candidate_shard_index, object->version, victim_charge});
                        plan.reclaimed_bytes += *total;
                    }
                } else {
                    Shard& candidate_shard = shard(candidate_shard_index);
                    const auto candidate_lock = lock_exclusive(candidate_shard);
                    object = candidate_shard.table.find(*candidate, hash);
                    if (object != nullptr) {
                        const auto victim_charge = charge(*object);
                        const auto total = victim_charge.total();
                        if (!total || *total > std::numeric_limits<std::uint64_t>::max() -
                                                  plan.reclaimed_bytes) {
                            return Result<EvictionPlan>::failure(
                                ErrorCode::overflow, "memory: victim charge overflow");
                        }
                        plan.victims.push_back(Victim{object->key, hash,
                            candidate_shard_index, object->version, victim_charge});
                        plan.reclaimed_bytes += *total;
                    }
                }
                if (object == nullptr) {
                    policy_->on_remove(*candidate);
                    eviction_manager_.record_candidate_retry();
                }
            }
        }
        if (plan.reclaimed_bytes < required) {
            eviction_manager_.fail();
            return Result<EvictionPlan>::failure(
                ErrorCode::memory_limit_exceeded,
                "memory: insufficient evictable memory");
        }
        return Result<EvictionPlan>::success(std::move(plan));
    }

    [[nodiscard]] Status apply_victims(const EvictionPlan& plan,
                                       const std::size_t locked_shard_index,
                                       Shard& locked_shard) {
        for (const Victim& victim : plan.victims) {
            if (victim.shard_index == locked_shard_index) {
                StoredObject* object = locked_shard.table.find(victim.key, victim.hash);
                if (object == nullptr || object->version != victim.observed_version) {
                    return Status::error(ErrorCode::internal_error,
                                         "memory: eviction candidate invalidated");
                }
                const Status accounted = account(object, nullptr);
                if (!accounted.ok()) return accounted;
                policy_->on_remove(victim.key);
                static_cast<void>(allocate_version(locked_shard));
                if (!locked_shard.table.erase(victim.key, victim.hash)) {
                    return Status::error(ErrorCode::internal_error,
                                         "memory: victim deletion failed");
                }

            } else {
                Shard& target = shard(victim.shard_index);
                const auto lock = lock_exclusive(target);
                StoredObject* object = target.table.find(victim.key, victim.hash);
                if (object == nullptr || object->version != victim.observed_version) {
                    return Status::error(ErrorCode::internal_error,
                                         "memory: eviction candidate invalidated");
                }
                const Status accounted = account(object, nullptr);
                if (!accounted.ok()) return accounted;
                policy_->on_remove(victim.key);
                static_cast<void>(allocate_version(target));
                if (!target.table.erase(victim.key, victim.hash)) {
                    return Status::error(ErrorCode::internal_error,
                                         "memory: victim deletion failed");
                }
            }
        }
        eviction_manager_.complete(static_cast<std::uint64_t>(plan.victims.size()),
                                   plan.reclaimed_bytes);
        return Status::success();
    }

    void reset_memory_state() noexcept {
        accounting_.reset(accounting_.stats().non_evictable_bytes);
        policy_->reset();
    }

    void rebuild_policy_key(std::string key) { policy_->on_insert(std::move(key)); }

    [[nodiscard]] std::mutex& mutation_mutex() const noexcept {
        return mutation_mutex_;
    }
    [[nodiscard]] memory::MemoryStats memory_stats() const noexcept {
        return accounting_.stats();
    }
    [[nodiscard]] memory::PolicyDiagnostics policy_stats() const noexcept {
        return policy_->diagnostics();
    }
    [[nodiscard]] memory::EvictionStats eviction_stats() const noexcept {
        return eviction_manager_.stats();
    }

    void set_mutation_sink(std::shared_ptr<MutationSink> sink) {
        mutation_sink_ = std::move(sink);
    }

    [[nodiscard]] Status append(std::size_t shard_index,
                                std::vector<Mutation> mutations) {
        if (!mutation_sink_) return Status::success();
        return mutation_sink_->append(MutationRecord{
            0U, static_cast<std::uint32_t>(shard_index), std::move(mutations)});
    }

    [[nodiscard]] bool schedule_expiration(
        Key key,
        const std::uint64_t hash,
        const std::uint64_t generation,
        const ExpirationClock::time_point deadline) {
        return expiration_scheduler_.schedule(
            deadline, [this, key = std::move(key), hash, generation, deadline] {
                static_cast<void>(expire_if_matches(key, hash, generation, deadline, false));
            });
    }

    [[nodiscard]] bool expire_if_matches(
        const std::string_view key,
        const std::uint64_t hash,
        const std::uint64_t generation,
        const ExpirationClock::time_point deadline,
        const bool lazy) noexcept {
        Shard& target = shard(shard_index(hash));
        const std::scoped_lock mutation_guard{mutation_mutex_};
        const auto lock = lock_exclusive(target);
        StoredObject* object = target.table.find(key, hash);
        if (object == nullptr || object->expiration_generation != generation ||
            !object->expire_at.has_value() || *object->expire_at != deadline ||
            ExpirationClock::now() < deadline) {
            return false;
        }
        if (!can_allocate_versions(target, 1U)) return false;
        const Version version = target.next_version;
        try {
            const Status logged = append(shard_index(hash), {Mutation{
                MutationKind::erase, std::string{key}, {}, version, std::nullopt}});
            if (!logged.ok()) return false;
        } catch (...) {
            return false;
        }
        static_cast<void>(allocate_version(target));
        const Status accounted = account(object, nullptr);
        if (!accounted.ok()) return false;
        policy_->on_remove(key);
        const bool erased = target.table.erase(key, hash);
        if (erased) {
            auto& counter = lazy
                ? target.lazy_expirations
                : target.active_expirations;
            counter.fetch_add(1U, std::memory_order_relaxed);
        }
        return erased;
    }

    [[nodiscard]] memkv::concurrency::ThreadPoolStats worker_stats() const noexcept {
        return expiration_workers_.stats();
    }
    [[nodiscard]] memkv::concurrency::SchedulerStats scheduler_stats() const noexcept {
        return expiration_scheduler_.stats();
    }

private:
    memory::MemoryOptions memory_options_;
    memory::MemoryAccounting accounting_;
    std::unique_ptr<memory::EvictionPolicy> policy_;
    memory::EvictionManager eviction_manager_;
    mutable std::mutex mutation_mutex_;
    std::shared_ptr<MutationSink> mutation_sink_;
    std::vector<std::unique_ptr<Shard>> shards_;
    memkv::concurrency::ThreadPool expiration_workers_;
    memkv::concurrency::BackgroundScheduler expiration_scheduler_;
};

KVStore::KVStore(const StoreOptions options) : impl_(std::make_unique<Impl>(options)) {}
KVStore::~KVStore() = default;
KVStore::KVStore(KVStore&&) noexcept = default;
KVStore& KVStore::operator=(KVStore&&) noexcept = default;

Result<std::optional<ValueRecord>> KVStore::get(const std::string_view key) const {
    if (key.empty()) {
        return invalid_key_result<std::optional<ValueRecord>>();
    }
    const std::uint64_t hash = hash_key(key);
    std::optional<ExpirationClock::time_point> deadline;
    std::uint64_t generation = 0U;
    {
        const Shard& shard = impl_->shard(impl_->shard_index(hash));
        const auto lock = lock_shared(shard);
        const StoredObject* object = shard.table.find(key, hash);
        if (object == nullptr) {
            return Result<std::optional<ValueRecord>>::success(std::nullopt);
        }
        if (!is_expired(*object)) {
            impl_->policy_access(object->key);
            return Result<std::optional<ValueRecord>>::success(
                ValueRecord{object->value, object->version});
        }
        deadline = object->expire_at;
        generation = object->expiration_generation;
    }
    static_cast<void>(impl_->expire_if_matches(
        key, hash, generation, *deadline, true));
    return Result<std::optional<ValueRecord>>::success(std::nullopt);
}

Result<SetResult> KVStore::set(Key key, Value value) {
    if (key.empty()) return invalid_key_result<SetResult>();
    const std::scoped_lock mutation_guard{impl_->mutation_mutex()};
    const std::uint64_t hash = hash_key(key);
    auto prepared = std::make_unique<StoredObject>(StoredObject{
        hash, std::move(key), std::move(value), 0U, std::nullopt, std::nullopt, 0U});
    const std::size_t shard_index = impl_->shard_index(hash);
    Shard& shard = impl_->shard(shard_index);
    const auto lock = lock_exclusive(shard);
    StoredObject* existing = shard.table.find(prepared->key, hash);
    const memory::MemoryCharge empty_charge;
    const memory::MemoryCharge old_charge = existing ? impl_->charge(*existing) : empty_charge;
    const memory::MemoryCharge new_charge = impl_->charge(*prepared);
    auto planned = impl_->plan_eviction(prepared->key, old_charge, existing != nullptr,
                                        new_charge, shard_index, shard);
    if (!planned.has_value()) {
        return Result<SetResult>::failure(*planned.error().error_code(),
                                          std::string{planned.error().message()});
    }
    auto plan = std::move(planned).value();
    std::vector<std::size_t> versions_needed(impl_->shard_count(), 0U);
    for (const auto& victim : plan.victims) ++versions_needed[victim.shard_index];
    ++versions_needed[shard_index];
    for (std::size_t index = 0U; index < versions_needed.size(); ++index) {
        if (!can_allocate_versions(impl_->shard(index), versions_needed[index])) {
            return version_overflow_result<SetResult>();
        }
    }
    if (existing == nullptr) shard.table.ensure_capacity(1U);
    std::vector<std::size_t> offsets(impl_->shard_count(), 0U);
    MutationRecord record;
    record.shard_id = static_cast<std::uint32_t>(shard_index);
    record.kind = plan.victims.empty() ? MutationRecordKind::user
                                       : MutationRecordKind::eviction_transaction;
    for (const auto& victim : plan.victims) {
        const Version victim_version = impl_->shard(victim.shard_index).next_version +
                                       offsets[victim.shard_index]++;
        record.mutations.push_back(Mutation{MutationKind::erase, victim.key, {},
                                            victim_version, std::nullopt});
        if (victim.shard_index != shard_index) record.shard_id = multi_shard_mutation;
    }
    const Version version = shard.next_version + offsets[shard_index];
    record.mutations.push_back(Mutation{MutationKind::put, prepared->key,
                                        prepared->value, version, std::nullopt});
    const Status preflight = impl_->preflight_commit(!plan.victims.empty());
    if (!preflight.ok()) return journal_error<SetResult>(preflight);
    const Status logged = impl_->append_record(std::move(record));
    if (!logged.ok()) return journal_error<SetResult>(logged);
    const Status evicted = impl_->apply_victims(plan, shard_index, shard);
    if (!evicted.ok()) return journal_error<SetResult>(evicted);
    if (existing != nullptr) {
        existing->value.swap(prepared->value);
        existing->version = allocate_version(shard);
        existing->expire_at.reset();
        existing->expire_at_unix_ms.reset();
        existing->expiration_generation = allocate_expiration_generation(shard);
        const Status accounted = impl_->account_charges(old_charge, new_charge, true, true);
        if (!accounted.ok()) return journal_error<SetResult>(accounted);
        impl_->policy_update(existing->key);
        return Result<SetResult>::success(SetResult{existing->version, false});
    }
    prepared->version = allocate_version(shard);
    const std::string policy_key = prepared->key;
    shard.table.insert(std::move(prepared));
    const Status accounted = impl_->account_charges(empty_charge, new_charge, false, true);
    if (!accounted.ok()) return journal_error<SetResult>(accounted);
    impl_->policy_insert(policy_key);
    return Result<SetResult>::success(SetResult{version, true});
}

Result<SetResult> KVStore::set(
    Key key, Value value, const std::chrono::milliseconds ttl_value) {
    if (key.empty()) return invalid_key_result<SetResult>();
    if (ttl_value <= std::chrono::milliseconds::zero()) {
        return Result<SetResult>::failure(
            ErrorCode::invalid_argument, "storage: SET TTL must be positive");
    }
    const std::scoped_lock mutation_guard{impl_->mutation_mutex()};
    const std::uint64_t hash = hash_key(key);
    const ExpirationClock::time_point deadline = ExpirationClock::now() + ttl_value;
    const std::int64_t deadline_unix_ms = unix_time_ms() + ttl_value.count();
    auto prepared = std::make_unique<StoredObject>(StoredObject{
        hash, std::move(key), std::move(value), 0U, deadline,
        deadline_unix_ms, 0U});
    const std::size_t shard_index = impl_->shard_index(hash);
    Shard& shard = impl_->shard(shard_index);
    const auto lock = lock_exclusive(shard);
    StoredObject* existing = shard.table.find(prepared->key, hash);
    const memory::MemoryCharge empty_charge;
    const memory::MemoryCharge old_charge = existing ? impl_->charge(*existing) : empty_charge;
    const memory::MemoryCharge new_charge = impl_->charge(*prepared);
    auto planned = impl_->plan_eviction(prepared->key, old_charge, existing != nullptr,
                                        new_charge, shard_index, shard);
    if (!planned.has_value()) {
        return Result<SetResult>::failure(*planned.error().error_code(),
                                          std::string{planned.error().message()});
    }
    auto plan = std::move(planned).value();
    std::vector<std::size_t> versions_needed(impl_->shard_count(), 0U);
    for (const auto& victim : plan.victims) ++versions_needed[victim.shard_index];
    ++versions_needed[shard_index];
    for (std::size_t index = 0U; index < versions_needed.size(); ++index) {
        if (!can_allocate_versions(impl_->shard(index), versions_needed[index])) {
            return version_overflow_result<SetResult>();
        }
    }
    if (existing == nullptr) shard.table.ensure_capacity(1U);
    const std::uint64_t generation = allocate_expiration_generation(shard);
    if (!impl_->schedule_expiration(prepared->key, hash, generation, deadline)) {
        return Result<SetResult>::failure(
            ErrorCode::internal_error, "storage: expiration scheduler stopped");
    }
    std::vector<std::size_t> offsets(impl_->shard_count(), 0U);
    MutationRecord record;
    record.shard_id = static_cast<std::uint32_t>(shard_index);
    record.kind = plan.victims.empty() ? MutationRecordKind::user
                                       : MutationRecordKind::eviction_transaction;
    for (const auto& victim : plan.victims) {
        const Version victim_version = impl_->shard(victim.shard_index).next_version +
                                       offsets[victim.shard_index]++;
        record.mutations.push_back(Mutation{MutationKind::erase, victim.key, {},
                                            victim_version, std::nullopt});
        if (victim.shard_index != shard_index) record.shard_id = multi_shard_mutation;
    }
    const Version version = shard.next_version + offsets[shard_index];
    record.mutations.push_back(Mutation{MutationKind::put, prepared->key,
                                        prepared->value, version, deadline_unix_ms});
    const Status preflight = impl_->preflight_commit(!plan.victims.empty());
    if (!preflight.ok()) return journal_error<SetResult>(preflight);
    const Status logged = impl_->append_record(std::move(record));
    if (!logged.ok()) return journal_error<SetResult>(logged);
    const Status evicted = impl_->apply_victims(plan, shard_index, shard);
    if (!evicted.ok()) return journal_error<SetResult>(evicted);
    if (existing != nullptr) {
        existing->value.swap(prepared->value);
        existing->version = allocate_version(shard);
        existing->expire_at = deadline;
        existing->expire_at_unix_ms = deadline_unix_ms;
        existing->expiration_generation = generation;
        const Status accounted = impl_->account_charges(old_charge, new_charge, true, true);
        if (!accounted.ok()) return journal_error<SetResult>(accounted);
        impl_->policy_update(existing->key);
        return Result<SetResult>::success(SetResult{existing->version, false});
    }
    prepared->version = allocate_version(shard);
    prepared->expiration_generation = generation;
    const std::string policy_key = prepared->key;
    shard.table.insert(std::move(prepared));
    const Status accounted = impl_->account_charges(empty_charge, new_charge, false, true);
    if (!accounted.ok()) return journal_error<SetResult>(accounted);
    impl_->policy_insert(policy_key);
    return Result<SetResult>::success(SetResult{version, true});
}

Result<bool> KVStore::erase(const std::string_view key) {
    if (key.empty()) return invalid_key_result<bool>();
    const std::uint64_t hash = hash_key(key);
    const std::scoped_lock mutation_guard{impl_->mutation_mutex()};
    const std::size_t shard_index = impl_->shard_index(hash);
    Shard& shard = impl_->shard(shard_index);
    const auto lock = lock_exclusive(shard);
    StoredObject* object = shard.table.find(key, hash);
    if (object == nullptr) return Result<bool>::success(false);
    if (!can_allocate_versions(shard, 1U)) return version_overflow_result<bool>();
    const Version version = shard.next_version;
    const Status logged = impl_->append(shard_index, {Mutation{
        MutationKind::erase, std::string{key}, {}, version, std::nullopt}});
    if (!logged.ok()) return journal_error<bool>(logged);
    static_cast<void>(allocate_version(shard));
    const Status accounted = impl_->account(object, nullptr);
    if (!accounted.ok()) return journal_error<bool>(accounted);
    impl_->policy_remove(key);
    return Result<bool>::success(shard.table.erase(key, hash));
}

Result<bool> KVStore::exists(const std::string_view key) const {
    if (key.empty()) return invalid_key_result<bool>();
    const std::uint64_t hash = hash_key(key);
    std::optional<ExpirationClock::time_point> deadline;
    std::uint64_t generation = 0U;
    {
        const Shard& shard = impl_->shard(impl_->shard_index(hash));
        const auto lock = lock_shared(shard);
        const StoredObject* object = shard.table.find(key, hash);
        if (object == nullptr) return Result<bool>::success(false);
        if (!is_expired(*object)) return Result<bool>::success(true);
        deadline = object->expire_at;
        generation = object->expiration_generation;
    }
    static_cast<void>(impl_->expire_if_matches(
        key, hash, generation, *deadline, true));
    return Result<bool>::success(false);
}

Result<bool> KVStore::expire(
    const std::string_view key, const std::chrono::milliseconds ttl_value) {
    if (key.empty()) return invalid_key_result<bool>();
    const std::uint64_t hash = hash_key(key);
    const std::scoped_lock mutation_guard{impl_->mutation_mutex()};
    const std::size_t shard_index = impl_->shard_index(hash);
    Shard& shard = impl_->shard(shard_index);
    const auto lock = lock_exclusive(shard);
    StoredObject* object = shard.table.find(key, hash);
    if (object == nullptr) return Result<bool>::success(false);
    const bool object_expired = is_expired(*object);
    if (object_expired || ttl_value <= std::chrono::milliseconds::zero()) {
        if (!can_allocate_versions(shard, 1U)) return version_overflow_result<bool>();
        const Version version = shard.next_version;
        const Status logged = impl_->append(shard_index, {Mutation{
            MutationKind::erase, std::string{key}, {}, version, std::nullopt}});
        if (!logged.ok()) return journal_error<bool>(logged);
        static_cast<void>(allocate_version(shard));
        const Status accounted = impl_->account(object, nullptr);
        if (!accounted.ok()) return journal_error<bool>(accounted);
        impl_->policy_remove(key);
        const bool erased = shard.table.erase(key, hash);
        if (erased && object_expired) {
            shard.lazy_expirations.fetch_add(1U, std::memory_order_relaxed);
        }
        return Result<bool>::success(ttl_value <= std::chrono::milliseconds::zero() && erased);
    }

    const ExpirationClock::time_point deadline = ExpirationClock::now() + ttl_value;
    const memory::MemoryCharge old_charge = impl_->charge(*object);
    const memory::MemoryCharge planned_charge = memory::estimate_entry_charge(
        object->key, object->value, true, impl_->memory_options().eviction_policy);
    auto planned = impl_->plan_eviction(key, old_charge, true, planned_charge,
                                        shard_index, shard);
    if (!planned.has_value()) {
        return Result<bool>::failure(*planned.error().error_code(),
                                     std::string{planned.error().message()});
    }
    if (!planned.value().victims.empty()) {
        return Result<bool>::failure(
            ErrorCode::memory_limit_exceeded,
            "memory: EXPIRE cannot reclaim atomically");
    }
    const std::int64_t deadline_unix_ms = unix_time_ms() + ttl_value.count();
    const std::uint64_t generation = allocate_expiration_generation(shard);
    if (!impl_->schedule_expiration(object->key, hash, generation, deadline)) {
        return Result<bool>::failure(
            ErrorCode::internal_error, "storage: expiration scheduler stopped");
    }
    const Status logged = impl_->append(shard_index, {Mutation{
        MutationKind::put, object->key, object->value, object->version,
        deadline_unix_ms}});
    if (!logged.ok()) return journal_error<bool>(logged);
    object->expire_at = deadline;
    object->expire_at_unix_ms = deadline_unix_ms;
    object->expiration_generation = generation;
    const memory::MemoryCharge new_charge = impl_->charge(*object);
    const Status accounted = impl_->account_charges(old_charge, new_charge, true, true);
    if (!accounted.ok()) return journal_error<bool>(accounted);
    impl_->policy_update(key);
    return Result<bool>::success(true);
}

Result<TtlResult> KVStore::ttl(const std::string_view key) const {
    if (key.empty()) return invalid_key_result<TtlResult>();
    const std::uint64_t hash = hash_key(key);
    std::optional<ExpirationClock::time_point> deadline;
    std::uint64_t generation = 0U;
    {
        const Shard& shard = impl_->shard(impl_->shard_index(hash));
        const auto lock = lock_shared(shard);
        const StoredObject* object = shard.table.find(key, hash);
        if (object == nullptr) {
            return Result<TtlResult>::success(TtlResult{TtlStatus::missing, {}});
        }
        if (!object->expire_at.has_value()) {
            return Result<TtlResult>::success(TtlResult{TtlStatus::persistent, {}});
        }
        const ExpirationClock::time_point now = ExpirationClock::now();
        if (*object->expire_at > now) {
            const auto remaining_ns =
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    *object->expire_at - now).count();
            const auto rounded_ms = (remaining_ns + 999'999) / 1'000'000;
            return Result<TtlResult>::success(TtlResult{
                TtlStatus::expiring, std::chrono::milliseconds{rounded_ms}});
        }
        deadline = object->expire_at;
        generation = object->expiration_generation;
    }
    static_cast<void>(impl_->expire_if_matches(
        key, hash, generation, *deadline, true));
    return Result<TtlResult>::success(TtlResult{TtlStatus::missing, {}});
}

namespace {

template <typename ImplType>
[[nodiscard]] Result<NumericResult> mutate_numeric(ImplType& impl,
                                                    const std::string_view key,
                                                    const std::int64_t delta,
                                                    const bool subtract) {
    if (key.empty()) return invalid_key_result<NumericResult>();
    const std::uint64_t hash = hash_key(key);
    const std::scoped_lock mutation_guard{impl.mutation_mutex()};
    const std::size_t shard_index = impl.shard_index(hash);
    Shard& shard = impl.shard(shard_index);
    const auto lock = lock_exclusive(shard);
    StoredObject* stored = shard.table.find(key, hash);
    StoredObject* existing = stored;
    if (existing != nullptr && is_expired(*existing)) existing = nullptr;
    std::int64_t current = 0;
    if (existing != nullptr) {
        auto parsed = parse_integer(existing->value);
        if (!parsed.has_value()) {
            return Result<NumericResult>::failure(
                *parsed.error().error_code(), std::string{parsed.error().message()});
        }
        current = parsed.value();
    }
    auto calculated = checked_arithmetic(current, delta, subtract);
    if (!calculated.has_value()) {
        return Result<NumericResult>::failure(
            *calculated.error().error_code(), std::string{calculated.error().message()});
    }
    Value formatted = format_integer(calculated.value());
    const memory::MemoryCharge empty_charge;
    const memory::MemoryCharge old_charge = stored ? impl.charge(*stored) : empty_charge;
    const memory::MemoryCharge new_charge = memory::estimate_entry_charge(
        key, formatted, false, impl.memory_options().eviction_policy);
    auto planned = impl.plan_eviction(key, old_charge, stored != nullptr,
                                      new_charge, shard_index, shard);
    if (!planned.has_value()) {
        return Result<NumericResult>::failure(*planned.error().error_code(),
                                              std::string{planned.error().message()});
    }
    if (!planned.value().victims.empty()) {
        return Result<NumericResult>::failure(ErrorCode::memory_limit_exceeded,
            "memory: numeric mutation cannot reclaim atomically");
    }
    if (!can_allocate_versions(shard, 1U)) return version_overflow_result<NumericResult>();
    if (existing == nullptr) shard.table.ensure_capacity(1U);
    const Version version = shard.next_version;
    const Status logged = impl.append(shard_index, {Mutation{
        MutationKind::put, std::string{key}, formatted, version, std::nullopt}});
    if (!logged.ok()) return journal_error<NumericResult>(logged);
    if (existing != nullptr) {
        existing->value.swap(formatted);
        existing->version = allocate_version(shard);
        existing->expire_at.reset();
        existing->expire_at_unix_ms.reset();
        existing->expiration_generation = allocate_expiration_generation(shard);
        const Status accounted = impl.account_charges(old_charge, new_charge, true, true);
        if (!accounted.ok()) return journal_error<NumericResult>(accounted);
        impl.policy_update(key);
        return Result<NumericResult>::success(
            NumericResult{calculated.value(), existing->version, false});
    }
    static_cast<void>(shard.table.erase(key, hash));
    impl.policy_remove(key);
    auto prepared = std::make_unique<StoredObject>(StoredObject{
        hash, Key{key}, std::move(formatted), allocate_version(shard),
        std::nullopt, std::nullopt, 0U});
    shard.table.insert(std::move(prepared));
    const Status accounted = impl.account_charges(
        old_charge, new_charge, stored != nullptr, true);
    if (!accounted.ok()) return journal_error<NumericResult>(accounted);
    impl.policy_insert(std::string{key});
    return Result<NumericResult>::success(
        NumericResult{calculated.value(), version, true});
}

}  // namespace

Result<NumericResult> KVStore::incr(const std::string_view key, const std::int64_t delta) {
    return mutate_numeric(*impl_, key, delta, false);
}

Result<NumericResult> KVStore::decr(const std::string_view key, const std::int64_t delta) {
    return mutate_numeric(*impl_, key, delta, true);
}

Result<CasResult> KVStore::cas(const std::string_view key,
                               const Version expected_version,
                               Value replacement) {
    if (key.empty()) return invalid_key_result<CasResult>();
    const std::uint64_t hash = hash_key(key);
    const std::scoped_lock mutation_guard{impl_->mutation_mutex()};
    const std::size_t shard_index = impl_->shard_index(hash);
    Shard& shard = impl_->shard(shard_index);
    const auto lock = lock_exclusive(shard);
    StoredObject* existing = shard.table.find(key, hash);
    if (existing != nullptr && is_expired(*existing)) {
        if (!can_allocate_versions(shard, 1U)) return version_overflow_result<CasResult>();
        const Version version = shard.next_version;
        const Status logged = impl_->append(shard_index, {Mutation{
            MutationKind::erase, std::string{key}, {}, version, std::nullopt}});
        if (!logged.ok()) return journal_error<CasResult>(logged);
        static_cast<void>(allocate_version(shard));
        const Status accounted = impl_->account(existing, nullptr);
        if (!accounted.ok()) return journal_error<CasResult>(accounted);
        impl_->policy_remove(key);
        static_cast<void>(shard.table.erase(key, hash));
        shard.lazy_expirations.fetch_add(1U, std::memory_order_relaxed);
        existing = nullptr;
    }
    if (existing == nullptr) {
        return Result<CasResult>::success(CasResult{CasStatus::not_found, std::nullopt});
    }
    if (existing->version != expected_version) {
        return Result<CasResult>::success(
            CasResult{CasStatus::version_mismatch, existing->version});
    }
    if (!can_allocate_versions(shard, 1U)) return version_overflow_result<CasResult>();
    const memory::MemoryCharge old_charge = impl_->charge(*existing);
    const memory::MemoryCharge new_charge = memory::estimate_entry_charge(
        key, replacement, false, impl_->memory_options().eviction_policy);
    auto planned = impl_->plan_eviction(key, old_charge, true, new_charge,
                                        shard_index, shard);
    if (!planned.has_value()) {
        return Result<CasResult>::failure(*planned.error().error_code(),
                                          std::string{planned.error().message()});
    }
    if (!planned.value().victims.empty()) {
        return Result<CasResult>::failure(
            ErrorCode::memory_limit_exceeded,
            "memory: CAS cannot reclaim atomically");
    }
    const Version version = shard.next_version;
    const Status logged = impl_->append(shard_index, {Mutation{
        MutationKind::put, std::string{key}, replacement, version, std::nullopt}});
    if (!logged.ok()) return journal_error<CasResult>(logged);
    existing->value.swap(replacement);
    existing->version = allocate_version(shard);
    existing->expire_at.reset();
    existing->expire_at_unix_ms.reset();
    existing->expiration_generation = allocate_expiration_generation(shard);
    const Status accounted = impl_->account_charges(old_charge, new_charge, true, true);
    if (!accounted.ok()) return journal_error<CasResult>(accounted);
    impl_->policy_update(key);
    return Result<CasResult>::success(CasResult{CasStatus::updated, existing->version});
}

Result<std::vector<std::optional<ValueRecord>>> KVStore::mget(
    const std::vector<Key>& keys) const {
    if (keys.empty()) {
        return Result<std::vector<std::optional<ValueRecord>>>::failure(
            ErrorCode::invalid_argument, "storage: MGET requires at least one key");
    }
    for (const Key& key : keys) {
        if (key.empty()) {
            return invalid_key_result<std::vector<std::optional<ValueRecord>>>();
        }
    }

    struct ExpiredCandidate final {
        std::size_t key_index{0U};
        std::uint64_t hash{0U};
        std::uint64_t generation{0U};
        ExpirationClock::time_point deadline;
    };
    std::vector<std::optional<ValueRecord>> values(keys.size());
    std::vector<std::vector<std::size_t>> grouped(impl_->shard_count());
    for (std::size_t index = 0U; index < keys.size(); ++index) {
        grouped[impl_->shard_index(hash_key(keys[index]))].push_back(index);
    }
    std::vector<ExpiredCandidate> expired;
    for (std::size_t shard_index = 0U; shard_index < grouped.size(); ++shard_index) {
        if (grouped[shard_index].empty()) continue;
        const Shard& shard = impl_->shard(shard_index);
        const auto lock = lock_shared(shard);
        for (const std::size_t index : grouped[shard_index]) {
            const std::uint64_t hash = hash_key(keys[index]);
            const StoredObject* object = shard.table.find(keys[index], hash);
            if (object == nullptr) continue;
            if (is_expired(*object)) {
                expired.push_back(ExpiredCandidate{
                    index, hash, object->expiration_generation, *object->expire_at});
            } else {
                values[index] = ValueRecord{object->value, object->version};
                impl_->policy_access(object->key);
            }
        }
    }
    for (const ExpiredCandidate& candidate : expired) {
        static_cast<void>(impl_->expire_if_matches(
            keys[candidate.key_index],
            candidate.hash,
            candidate.generation,
            candidate.deadline,
            true));
    }
    return Result<std::vector<std::optional<ValueRecord>>>::success(std::move(values));
}

Result<MSetResult> KVStore::mset(std::vector<KeyValue> items) {
    if (items.empty()) {
        return Result<MSetResult>::failure(ErrorCode::invalid_argument,
                                           "storage: MSET requires at least one item");
    }
    std::unordered_set<std::string_view> unique_keys;
    const std::scoped_lock mutation_guard{impl_->mutation_mutex()};
    unique_keys.reserve(items.size());
    std::vector<std::uint64_t> hashes;
    hashes.reserve(items.size());
    std::optional<std::size_t> destination_shard;
    for (const KeyValue& item : items) {
        if (item.key.empty()) return invalid_key_result<MSetResult>();
        if (!unique_keys.insert(item.key).second) {
            return Result<MSetResult>::failure(
                ErrorCode::invalid_argument, "storage: MSET keys must be unique");
        }
        const std::uint64_t hash = hash_key(item.key);
        hashes.push_back(hash);
        const std::size_t shard_index = impl_->shard_index(hash);
        if (destination_shard && *destination_shard != shard_index) {
            return Result<MSetResult>::failure(
                ErrorCode::invalid_argument,
                "storage: atomic MSET requires all keys to map to one shard");
        }
        destination_shard = shard_index;
    }
    std::vector<std::unique_ptr<StoredObject>> prepared;
    prepared.reserve(items.size());
    for (std::size_t index = 0U; index < items.size(); ++index) {
        prepared.push_back(std::make_unique<StoredObject>(StoredObject{
            hashes[index], std::move(items[index].key), std::move(items[index].value),
            0U, std::nullopt, std::nullopt, 0U}));
    }
    MSetResult result;
    result.versions.resize(prepared.size());
    Shard& shard = impl_->shard(*destination_shard);
    const auto lock = lock_exclusive(shard);
    if (impl_->memory_options().limit_enabled) {
        std::uint64_t projected = impl_->memory_stats().logical_bytes;
        for (const auto& object : prepared) {
            const StoredObject* current = shard.table.find(object->key, object->hash);
            if (current != nullptr) {
                const auto old_total = impl_->charge(*current).total();
                if (!old_total || *old_total > projected) {
                    return Result<MSetResult>::failure(
                        ErrorCode::internal_error, "memory: batch accounting underflow");
                }
                projected -= *old_total;
            }
            const auto new_total = impl_->charge(*object).total();
            if (!new_total || *new_total >
                    std::numeric_limits<std::uint64_t>::max() - projected) {
                return Result<MSetResult>::failure(
                    ErrorCode::overflow, "memory: batch charge overflow");
            }
            projected += *new_total;
        }
        if (projected > impl_->memory_options().maximum_bytes) {
            return Result<MSetResult>::failure(
                ErrorCode::memory_limit_exceeded,
                "memory: MSET exceeds the configured limit");
        }
    }
    std::size_t insertions = 0U;
    for (const auto& object : prepared) {
        const StoredObject* current = shard.table.find(object->key, object->hash);
        insertions += current == nullptr || is_expired(*current) ? 1U : 0U;
    }
    if (!can_allocate_versions(shard, prepared.size())) {
        return version_overflow_result<MSetResult>();
    }
    shard.table.ensure_capacity(insertions);
    std::vector<Mutation> mutations;
    mutations.reserve(prepared.size());
    Version version = shard.next_version;
    for (const auto& object : prepared) {
        mutations.push_back(Mutation{MutationKind::put, object->key, object->value,
                                     version, std::nullopt});
        if (version != std::numeric_limits<Version>::max()) ++version;
    }
    const Status logged = impl_->append(*destination_shard, std::move(mutations));
    if (!logged.ok()) return journal_error<MSetResult>(logged);
    for (std::size_t index = 0U; index < prepared.size(); ++index) {
        std::unique_ptr<StoredObject>& object = prepared[index];
        StoredObject* existing = shard.table.find(object->key, object->hash);
        if (existing != nullptr && is_expired(*existing)) {
            const Status accounted = impl_->account(existing, nullptr);
            if (!accounted.ok()) return journal_error<MSetResult>(accounted);
            impl_->policy_remove(existing->key);
            static_cast<void>(shard.table.erase(object->key, object->hash));
            shard.lazy_expirations.fetch_add(1U, std::memory_order_relaxed);
            existing = nullptr;
        }
        const Version assigned = allocate_version(shard);
        result.versions[index] = assigned;
        if (existing != nullptr) {
            const memory::MemoryCharge old_charge = impl_->charge(*existing);
            const memory::MemoryCharge new_charge = impl_->charge(*object);
            existing->value.swap(object->value);
            existing->version = assigned;
            existing->expire_at.reset();
            existing->expire_at_unix_ms.reset();
            existing->expiration_generation = allocate_expiration_generation(shard);
            const Status accounted = impl_->account_charges(
                old_charge, new_charge, true, true);
            if (!accounted.ok()) return journal_error<MSetResult>(accounted);
            impl_->policy_update(existing->key);
            ++result.updated;
        } else {
            const memory::MemoryCharge new_charge = impl_->charge(*object);
            const std::string policy_key = object->key;
            object->version = assigned;
            shard.table.insert(std::move(object));
            const memory::MemoryCharge empty_charge;
            const Status accounted = impl_->account_charges(
                empty_charge, new_charge, false, true);
            if (!accounted.ok()) return journal_error<MSetResult>(accounted);
            impl_->policy_insert(policy_key);
            ++result.inserted;
        }
    }
    return Result<MSetResult>::success(std::move(result));
}

void KVStore::set_mutation_sink(std::shared_ptr<MutationSink> sink) {
    impl_->set_mutation_sink(std::move(sink));
}

Status KVStore::restore(const MutationRecord& record) {
    if (record.mutations.empty()) {
        return Status::error(ErrorCode::invalid_argument,
                             "storage recovery: invalid mutation record");
    }
    if (record.shard_id == multi_shard_mutation) {
        std::unordered_set<std::string_view> keys;
        for (const Mutation& mutation : record.mutations) {
            if (!keys.insert(mutation.key).second) {
                return Status::error(ErrorCode::io_error,
                                     "storage recovery: duplicate multi-shard key");
            }
            MutationRecord single;
            single.shard_id = static_cast<std::uint32_t>(
                impl_->shard_index(hash_key(mutation.key)));
            single.kind = record.kind;
            single.mutations.push_back(mutation);
            const Status restored = restore(single);
            if (!restored.ok()) return restored;
        }
        return Status::success();
    }
    if (record.shard_id >= impl_->shard_count()) {
        return Status::error(ErrorCode::invalid_argument,
                             "storage recovery: invalid shard identifier");
    }
    const std::size_t shard_index = record.shard_id;
    std::unordered_set<std::string_view> unique_keys;
    unique_keys.reserve(record.mutations.size());
    const std::scoped_lock mutation_guard{impl_->mutation_mutex()};
    for (const Mutation& mutation : record.mutations) {
        if (mutation.key.empty() || mutation.version == 0U ||
            (mutation.kind != MutationKind::put &&
             mutation.kind != MutationKind::erase) ||
            impl_->shard_index(hash_key(mutation.key)) != shard_index ||
            !unique_keys.insert(mutation.key).second ||
            (mutation.kind == MutationKind::erase &&
             (!mutation.value.empty() || mutation.expire_at_unix_ms)) ||
            (mutation.expire_at_unix_ms && *mutation.expire_at_unix_ms <= 0)) {
            return Status::error(ErrorCode::io_error,
                                 "storage recovery: malformed mutation record");
        }
    }

    const std::int64_t now_unix_ms = unix_time_ms();
    const ExpirationClock::time_point now = ExpirationClock::now();
    const auto maximum_future_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        ExpirationClock::time_point::max() - now).count();
    std::vector<std::unique_ptr<StoredObject>> prepared(record.mutations.size());
    std::vector<bool> skip_expired(record.mutations.size(), false);
    for (std::size_t index = 0U; index < record.mutations.size(); ++index) {
        const Mutation& mutation = record.mutations[index];
        if (mutation.kind == MutationKind::erase) continue;
        if (mutation.expire_at_unix_ms &&
            *mutation.expire_at_unix_ms <= now_unix_ms) {
            skip_expired[index] = true;
            continue;
        }
        std::optional<ExpirationClock::time_point> deadline;
        if (mutation.expire_at_unix_ms) {
            if (now_unix_ms < 0 && *mutation.expire_at_unix_ms >
                    std::numeric_limits<std::int64_t>::max() + now_unix_ms) {
                return Status::error(ErrorCode::io_error,
                                     "storage recovery: expiration delta overflow");
            }
            const std::int64_t delta = *mutation.expire_at_unix_ms - now_unix_ms;
            if (delta > maximum_future_ms) {
                return Status::error(ErrorCode::io_error,
                                     "storage recovery: expiration is not representable");
            }
        }
        if (mutation.expire_at_unix_ms) {
            deadline = now + std::chrono::milliseconds{
                *mutation.expire_at_unix_ms - now_unix_ms};
        }
        prepared[index] = std::make_unique<StoredObject>(StoredObject{
            hash_key(mutation.key), mutation.key, mutation.value, mutation.version,
            deadline, mutation.expire_at_unix_ms, 0U});
    }

    Shard& shard = impl_->shard(shard_index);
    const auto lock = lock_exclusive(shard);
    std::size_t insertions = 0U;
    for (std::size_t index = 0U; index < prepared.size(); ++index) {
        if (!prepared[index]) continue;
        insertions += shard.table.find(prepared[index]->key, prepared[index]->hash) == nullptr
                          ? 1U : 0U;
    }
    try {
        shard.table.ensure_capacity(insertions);
        for (auto& object : prepared) {
            if (!object || !object->expire_at) continue;
            object->expiration_generation = allocate_expiration_generation(shard);
            if (!impl_->schedule_expiration(object->key, object->hash,
                                            object->expiration_generation,
                                            *object->expire_at)) {
                return Status::error(ErrorCode::internal_error,
                                     "storage recovery: expiration scheduler stopped");
            }
        }
    } catch (const std::exception& exception) {
        return Status::error(ErrorCode::internal_error,
                             "storage recovery: preparation failed: " +
                                 std::string{exception.what()});
    }

    for (std::size_t index = 0U; index < record.mutations.size(); ++index) {
        const Mutation& mutation = record.mutations[index];
        if (mutation.version == std::numeric_limits<Version>::max()) {
            shard.next_version = mutation.version;
            shard.version_exhausted = true;
        } else if (!shard.version_exhausted && shard.next_version <= mutation.version) {
            shard.next_version = mutation.version + 1U;
        }
        if (mutation.kind == MutationKind::erase || skip_expired[index]) {
            StoredObject* existing = shard.table.find(mutation.key, hash_key(mutation.key));
            if (existing != nullptr) {
                const Status accounted = impl_->account(existing, nullptr);
                if (!accounted.ok()) return accounted;
                impl_->policy_remove(mutation.key);
            }
            static_cast<void>(shard.table.erase(mutation.key, hash_key(mutation.key)));
            continue;
        }
        std::unique_ptr<StoredObject>& object = prepared[index];
        StoredObject* existing = shard.table.find(object->key, object->hash);
        if (existing != nullptr) {
            const memory::MemoryCharge old_charge = impl_->charge(*existing);
            const memory::MemoryCharge new_charge = impl_->charge(*object);
            existing->value.swap(object->value);
            existing->version = object->version;
            existing->expire_at = object->expire_at;
            existing->expire_at_unix_ms = object->expire_at_unix_ms;
            existing->expiration_generation = object->expiration_generation;
            const Status accounted = impl_->account_charges(
                old_charge, new_charge, true, true);
            if (!accounted.ok()) return accounted;
            impl_->policy_update(existing->key);
        } else {
            const memory::MemoryCharge new_charge = impl_->charge(*object);
            const std::string policy_key = object->key;
            shard.table.insert(std::move(object));
            const memory::MemoryCharge empty_charge;
            const Status accounted = impl_->account_charges(
                empty_charge, new_charge, false, true);
            if (!accounted.ok()) return accounted;
            impl_->policy_insert(policy_key);
        }
    }
    return Status::success();
}

Result<CapturedSnapshot> KVStore::capture_snapshot(
    const std::function<std::uint64_t()>& recovery_position_supplier) const {
    if (!recovery_position_supplier) {
        return Result<CapturedSnapshot>::failure(
            ErrorCode::invalid_argument,
            "storage snapshot: recovery position supplier is required");
    }
    try {
        const std::scoped_lock mutation_guard{impl_->mutation_mutex()};
        std::vector<std::shared_lock<std::shared_mutex>> locks;
        locks.reserve(impl_->shard_count());
        for (std::size_t index = 0U; index < impl_->shard_count(); ++index) {
            locks.push_back(lock_shared(impl_->shard(index)));
        }
        const auto lock_acquired = std::chrono::steady_clock::now();

        CapturedSnapshot snapshot;
        snapshot.recovery_position = recovery_position_supplier();
        snapshot.created_at_unix_ms = unix_time_ms();
        std::size_t record_count = 0U;
        for (std::size_t index = 0U; index < impl_->shard_count(); ++index) {
            const std::size_t shard_size = impl_->shard(index).table.size();
            if (shard_size > std::numeric_limits<std::size_t>::max() - record_count) {
                return Result<CapturedSnapshot>::failure(
                    ErrorCode::overflow,
                    "storage snapshot: record count overflow");
            }
            record_count += shard_size;
        }
        snapshot.records.reserve(record_count);
        const ExpirationClock::time_point now = ExpirationClock::now();
        for (std::size_t index = 0U; index < impl_->shard_count(); ++index) {
            impl_->shard(index).table.for_each([&](const StoredObject& object) {
                if (!is_expired(object, now)) {
                    snapshot.records.push_back(SnapshotRecord{
                        object.key, object.value, object.version,
                        object.expire_at_unix_ms});
                }
            });
        }
        snapshot.capture_lock_duration_ns = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - lock_acquired).count());
        return Result<CapturedSnapshot>::success(std::move(snapshot));
    } catch (const std::exception& exception) {
        return Result<CapturedSnapshot>::failure(
            ErrorCode::internal_error,
            "storage snapshot: capture failed: " + std::string{exception.what()});
    }
}

Result<SnapshotRestoreReport> KVStore::restore_snapshot(
    const std::vector<SnapshotRecord>& records) {
    SnapshotRestoreReport report;
    const std::int64_t now = unix_time_ms();
    try {
        for (const SnapshotRecord& record : records) {
            if (record.key.empty() || record.version == 0U ||
                (record.expire_at_unix_ms && *record.expire_at_unix_ms <= 0)) {
                return Result<SnapshotRestoreReport>::failure(
                    ErrorCode::io_error,
                    "storage snapshot: malformed restore record");
            }
            const bool expired = record.expire_at_unix_ms &&
                                 *record.expire_at_unix_ms <= now;
            const std::uint64_t hash = hash_key(record.key);
            MutationRecord mutation;
            mutation.shard_id = static_cast<std::uint32_t>(impl_->shard_index(hash));
            mutation.mutations.push_back(Mutation{
                MutationKind::put, record.key, record.value, record.version,
                record.expire_at_unix_ms});
            const Status restored = restore(mutation);
            if (!restored.ok()) {
                return Result<SnapshotRestoreReport>::failure(
                    *restored.error_code(), std::string{restored.message()});
            }
            if (expired) {
                ++report.expired_records_skipped;
            } else {
                ++report.records_restored;
            }
        }
        return Result<SnapshotRestoreReport>::success(report);
    } catch (const std::exception& exception) {
        return Result<SnapshotRestoreReport>::failure(
            ErrorCode::internal_error,
            "storage snapshot: restore failed: " + std::string{exception.what()});
    }
}
std::size_t KVStore::size() const {
    std::size_t total = 0U;
    for (std::size_t index = 0U; index < impl_->shard_count(); ++index) {
        const Shard& shard = impl_->shard(index);
        const auto lock = lock_shared(shard);
        total += shard.table.size();
    }
    return total;
}

StoreStats KVStore::stats() const {
    const std::scoped_lock mutation_guard{impl_->mutation_mutex()};
    StoreStats stats;
    stats.shard_count = impl_->shard_count();
    stats.estimated_memory_bytes = sizeof(Impl) +
                                   impl_->shard_count() * sizeof(std::unique_ptr<Shard>);
    for (std::size_t index = 0U; index < impl_->shard_count(); ++index) {
        const Shard& shard = impl_->shard(index);
        const auto lock = lock_shared(shard);
        stats.key_count += shard.table.size();
        stats.estimated_memory_bytes += sizeof(Shard);
        shard.table.accumulate_stats(stats);
        stats.shared_lock_contentions +=
            shard.shared_contentions.load(std::memory_order_relaxed);
        stats.exclusive_lock_contentions +=
            shard.exclusive_contentions.load(std::memory_order_relaxed);
        stats.lazy_expirations +=
            shard.lazy_expirations.load(std::memory_order_relaxed);
        stats.active_expirations +=
            shard.active_expirations.load(std::memory_order_relaxed);
    }
    const auto scheduler = impl_->scheduler_stats();
    const auto workers = impl_->worker_stats();
    stats.expiration_tasks_scheduled = scheduler.scheduled;
    stats.expiration_tasks_dispatched = scheduler.dispatched;
    stats.expiration_tasks_pending =
        static_cast<std::uint64_t>(scheduler.pending_timers);
    stats.scheduler_latency_ns = scheduler.total_scheduler_latency_ns;
    stats.scheduler_maximum_latency_ns = scheduler.maximum_scheduler_latency_ns;
    stats.worker_tasks_completed = workers.completed;
    stats.worker_task_failures = workers.failed;
    stats.worker_queue_latency_ns = workers.total_queue_latency_ns;
    stats.expiration_worker_utilization = workers.worker_utilization;
    stats.memory = impl_->memory_stats();
    stats.eviction_policy = impl_->policy_stats();
    stats.eviction = impl_->eviction_stats();
    return stats;
}

memory::MemoryStats KVStore::memory_stats() const {
    const std::scoped_lock mutation_guard{impl_->mutation_mutex()};
    return impl_->memory_stats();
}

Status KVStore::validate_memory_accounting() const {
    const std::scoped_lock mutation_guard{impl_->mutation_mutex()};
    if (!impl_->memory_options().validation_enabled) {
        return Status::error(
            ErrorCode::invalid_argument,
            "memory: accounting validation is disabled by configuration");
    }
    const auto tracked = impl_->memory_stats();
    memory::MemoryAccounting recomputed{impl_->memory_options(),
                                        tracked.non_evictable_bytes};
    const memory::MemoryCharge empty;
    for (std::size_t index = 0U; index < impl_->shard_count(); ++index) {
        const Shard& shard = impl_->shard(index);
        const auto lock = lock_shared(shard);
        Status status = Status::success();
        shard.table.for_each([&](const StoredObject& object) {
            if (status.ok()) {
                status = recomputed.replace(empty, impl_->charge(object), false, true);
            }
        });
        if (!status.ok()) return status;
    }
    const auto actual = recomputed.stats();
    if (actual.components != tracked.components ||
        actual.logical_bytes != tracked.logical_bytes ||
        actual.evictable_bytes != tracked.evictable_bytes ||
        actual.entry_count != tracked.entry_count) {
        return Status::error(ErrorCode::internal_error,
                             "memory: tracked accounting differs from storage recomputation");
    }
    return Status::success();
}

Status KVStore::finalize_recovery() {
    const std::scoped_lock mutation_guard{impl_->mutation_mutex()};
    impl_->reset_memory_state();
    std::vector<std::string> keys;
    const memory::MemoryCharge empty;
    for (std::size_t index = 0U; index < impl_->shard_count(); ++index) {
        const Shard& shard = impl_->shard(index);
        const auto lock = lock_shared(shard);
        Status status = Status::success();
        shard.table.for_each([&](const StoredObject& object) {
            if (!status.ok()) return;
            status = impl_->account_charges(empty, impl_->charge(object), false, true);
            if (status.ok()) keys.push_back(object.key);
        });
        if (!status.ok()) return status;
    }
    std::sort(keys.begin(), keys.end());
    for (std::string& key : keys) impl_->rebuild_policy_key(std::move(key));
    const auto current = impl_->memory_stats();
    if (current.over_limit &&
        impl_->memory_options().recovery_behavior ==
            memory::RecoveryMemoryBehavior::fail_startup) {
        return Status::error(ErrorCode::memory_limit_exceeded,
                             "memory: recovered state exceeds configured limit");
    }
    return Status::success();
}

}  // namespace memkv::storage

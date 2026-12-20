#include "memkv/memory/memory.hpp"
#include "memkv/storage/kv_store.hpp"
#include "test_support.hpp"

#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdint>
#include <exception>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using memkv::memory::EvictionPolicyKind;
using memkv::memory::MemoryFaultPoint;
using memkv::storage::KVStore;
using memkv::storage::StoreOptions;

class FailingMutationSink final : public memkv::storage::MutationSink {
public:
    [[nodiscard]] memkv::Status append(memkv::storage::MutationRecord) override {
        return memkv::Status::error(memkv::ErrorCode::io_error,
                                    "injected WAL append failure");
    }
};

[[nodiscard]] StoreOptions limited_options(const EvictionPolicyKind policy,
                                           const std::uint64_t entry_count,
                                           const std::string_view key = "a",
                                           const std::string_view value = "value") {
    StoreOptions probe_options;
    probe_options.shard_count = 1U;
    probe_options.initial_capacity_per_shard = 8U;
    probe_options.expiration_worker_count = 1U;
    KVStore probe{probe_options};
    const std::uint64_t baseline = probe.memory_stats().non_evictable_bytes;
    const auto charge = memkv::memory::estimate_entry_charge(key, value, false, policy).total();
    memkv::test::require(charge.has_value(), "test charge must be representable");
    StoreOptions options = probe_options;
    options.memory.limit_enabled = true;
    options.memory.eviction_policy = policy;
    options.memory.maximum_bytes = baseline + entry_count * *charge;
    options.memory.eviction_batch_size = 2U;
    options.memory.maximum_candidate_retries = 16U;
    options.memory.lfu_decay_interval = 100U;
    options.memory.validation_enabled = true;
    return options;
}

void verify_accounting_lifecycle() {
    StoreOptions lifecycle_options{.shard_count = 1U,
                                   .initial_capacity_per_shard = 8U,
                                   .expiration_worker_count = 1U, .memory = {}};
    lifecycle_options.memory.validation_enabled = true;
    KVStore store{lifecycle_options};
    const auto empty = store.memory_stats();
    memkv::test::require(empty.entry_count == 0U && empty.evictable_bytes == 0U,
                         "empty accounting must contain no evictable bytes");

    static_cast<void>(store.set(std::string{"a\0b", 3U}, std::string{"x\0y", 3U}));
    const auto inserted = store.memory_stats();
    memkv::test::require(inserted.entry_count == 1U && inserted.components.key_bytes == 3U &&
                             inserted.components.value_bytes == 3U,
                         "binary insert must charge exact logical payload bytes");
    static_cast<void>(store.set(std::string{"a\0b", 3U}, "longer-value"));
    const auto larger = store.memory_stats();
    memkv::test::require(larger.entry_count == 1U &&
                             larger.components.value_bytes == 12U,
                         "overwrite must charge only the new value");
    static_cast<void>(store.set(std::string{"a\0b", 3U}, ""));
    memkv::test::require(store.memory_stats().components.value_bytes == 0U,
                         "empty values must have zero logical value bytes");
    memkv::test::require(store.validate_memory_accounting().ok(),
                         "debug recomputation must match tracked accounting");
    static_cast<void>(store.erase(std::string{"a\0b", 3U}));
    memkv::test::require(store.memory_stats().entry_count == 0U &&
                             store.validate_memory_accounting().ok(),
                         "delete must release exactly one complete charge");
}

void verify_no_eviction_and_oversized_rejection() {
    auto options = limited_options(EvictionPolicyKind::none, 1U);
    KVStore store{options};
    memkv::test::require(store.set("a", "value").has_value(),
                         "first entry must fit exactly");
    const auto before = store.memory_stats();
    const auto rejected = store.set("b", "value");
    memkv::test::require(!rejected.has_value() &&
                             rejected.error().error_code() ==
                                 memkv::ErrorCode::memory_limit_exceeded &&
                             store.memory_stats().logical_bytes == before.logical_bytes &&
                             !store.exists("b").value(),
                         "no-eviction rejection must not alter storage or accounting");

    auto oversized_options = options;
    oversized_options.memory.eviction_policy = EvictionPolicyKind::lru;
    KVStore oversized{oversized_options};
    const auto result = oversized.set("huge", std::string(4096U, 'x'));
    memkv::test::require(!result.has_value() && oversized.size() == 0U &&
                             oversized.memory_stats().entry_count == 0U,
                         "an impossible entry must fail before evicting anything");
}

void verify_checked_accounting_and_validation_mode() {
    memkv::memory::MemoryCharge overflow;
    overflow.key_bytes = std::numeric_limits<std::uint64_t>::max();
    overflow.value_bytes = 1U;
    memkv::test::require(!overflow.total(),
                         "component summation must reject uint64 overflow");
    memkv::memory::MemoryAccounting accounting;
    memkv::memory::MemoryCharge one;
    one.key_bytes = 1U;
    memkv::test::require(!accounting.replace(one, {}, true, false).ok(),
                         "accounting must reject underflow without changing state");
    memkv::test::require(accounting.stats().logical_bytes == 0U &&
                             accounting.stats().entry_count == 0U,
                         "failed accounting updates must be atomic");

    StoreOptions disabled_options;
    disabled_options.shard_count = 1U;
    disabled_options.expiration_worker_count = 1U;
    KVStore disabled{disabled_options};
    memkv::test::require(!disabled.validate_memory_accounting().ok(),
                         "debug recomputation must honor its runtime configuration");
}

void verify_lru() {
    auto options = limited_options(EvictionPolicyKind::lru, 2U);
    KVStore store{options};
    static_cast<void>(store.set("a", "value"));
    static_cast<void>(store.set("b", "value"));
    static_cast<void>(store.get("a"));
    memkv::test::require(store.set("c", "value").has_value(),
                         "LRU pressure write must succeed");
    memkv::test::require(store.exists("a").value() && !store.exists("b").value() &&
                             store.exists("c").value(),
                         "GET must make a recent and evict the older b");
    memkv::test::require(store.stats().eviction.keys_evicted == 1U &&
                             store.validate_memory_accounting().ok(),
                         "LRU eviction must update diagnostics and accounting once");
}

void verify_lfu_and_decay() {
    auto options = limited_options(EvictionPolicyKind::lfu, 2U);
    KVStore store{options};
    static_cast<void>(store.set("a", "value"));
    static_cast<void>(store.set("b", "value"));
    static_cast<void>(store.get("a"));
    static_cast<void>(store.get("a"));
    memkv::test::require(store.set("c", "value").has_value(),
                         "LFU pressure write must succeed");
    memkv::test::require(store.exists("a").value() && !store.exists("b").value(),
                         "LFU must retain the more frequently read key");

    auto policy = memkv::memory::make_eviction_policy(EvictionPolicyKind::lfu, 4U);
    policy->on_insert("old-hot");
    policy->on_insert("new");
    policy->on_access("old-hot");
    policy->on_access("old-hot");
    policy->on_access("new");
    const auto diagnostics = policy->diagnostics();
    memkv::test::require(diagnostics.decays >= 1U && diagnostics.size == 2U,
                         "operation-count LFU aging must be deterministic and bounded");
}

void verify_low_watermark_and_batches() {
    auto options = limited_options(EvictionPolicyKind::lru, 4U);
    options.memory.low_watermark_percent = 50U;
    options.memory.eviction_batch_size = 1U;
    KVStore store{options};
    for (const std::string key : {"a", "b", "c", "d"}) {
        memkv::test::require(store.set(key, "value").has_value(),
                             "low-watermark setup must fit");
    }
    memkv::test::require(store.set("e", "value").has_value(),
                         "eviction must continue across configured batches");
    memkv::test::require(store.size() == 1U &&
                             store.stats().eviction.keys_evicted == 4U &&
                             store.validate_memory_accounting().ok(),
                         "an unreachable watermark must clamp to the incoming-entry floor");
}

void verify_precommit_faults_and_wal_failure() {
    const MemoryFaultPoint points[] = {
        MemoryFaultPoint::candidate_selection,
        MemoryFaultPoint::candidate_validation,
        MemoryFaultPoint::victim_deletion,
        MemoryFaultPoint::incoming_mutation,
        MemoryFaultPoint::policy_update,
        MemoryFaultPoint::accounting_update,
    };
    for (const MemoryFaultPoint selected : points) {
        bool armed = false;
        auto options = limited_options(EvictionPolicyKind::lru, 2U);
        options.memory.fault_injector = [selected, &armed](const MemoryFaultPoint point) {
            if (armed && point == selected) {
                return memkv::Status::error(memkv::ErrorCode::internal_error,
                                            "injected memory failure");
            }
            return memkv::Status::success();
        };
        KVStore store{options};
        memkv::test::require(store.set("a", "value").has_value() &&
                                 store.set("b", "value").has_value(),
                             "fault setup must fit");
        const auto before = store.memory_stats();
        armed = true;
        const auto rejected = store.set("c", "value");
        armed = false;
        memkv::test::require(!rejected.has_value() && store.size() == 2U &&
                                 store.exists("a").value() &&
                                 store.exists("b").value() &&
                                 !store.exists("c").value() &&
                                 store.memory_stats().logical_bytes == before.logical_bytes &&
                                 store.validate_memory_accounting().ok(),
                             "every precommit fault must leave storage and accounting intact");
    }

    auto options = limited_options(EvictionPolicyKind::lru, 2U);
    KVStore store{options};
    memkv::test::require(store.set("a", "value").has_value() &&
                             store.set("b", "value").has_value(),
                         "WAL failure setup must fit");
    store.set_mutation_sink(std::make_shared<FailingMutationSink>());
    const auto before = store.memory_stats();
    memkv::test::require(!store.set("c", "value").has_value() &&
                             store.size() == 2U &&
                             store.memory_stats().logical_bytes == before.logical_bytes &&
                             store.validate_memory_accounting().ok(),
                         "failed WAL append must not publish victims or incoming data");

    StoreOptions startup_options;
    startup_options.memory.fault_injector = [](const MemoryFaultPoint point) {
        return point == MemoryFaultPoint::background_worker_start
                   ? memkv::Status::error(memkv::ErrorCode::internal_error,
                                          "injected startup failure")
                   : memkv::Status::success();
    };
    bool threw = false;
    try {
        KVStore failed{startup_options};
    } catch (const std::exception&) {
        threw = true;
    }
    memkv::test::require(threw, "background worker startup faults must fail construction");
}

void verify_concurrent_eviction_accounting() {
    StoreOptions options;
    options.shard_count = 8U;
    options.initial_capacity_per_shard = 8U;
    options.expiration_worker_count = 2U;
    KVStore probe{options};
    const auto charge = memkv::memory::estimate_entry_charge(
        "000000000000", "value", false, EvictionPolicyKind::lru).total();
    memkv::test::require(charge.has_value(), "concurrency charge must fit");
    options.memory.limit_enabled = true;
    options.memory.eviction_policy = EvictionPolicyKind::lru;
    options.memory.maximum_bytes =
        probe.memory_stats().non_evictable_bytes + 24U * *charge;
    options.memory.validation_enabled = true;
    options.memory.eviction_batch_size = 4U;
    options.memory.maximum_candidate_retries = 512U;
    constexpr std::size_t thread_count = 4U;
    constexpr std::size_t operations = 150U;
    std::barrier start{static_cast<std::ptrdiff_t>(thread_count)};
    KVStore store{options};
    std::vector<std::thread> threads;
    for (std::size_t thread = 0U; thread < thread_count; ++thread) {
        threads.emplace_back([&, thread] {
            start.arrive_and_wait();
            for (std::size_t index = 0U; index < operations; ++index) {
                std::string key(12U, '0');
                const std::string number = std::to_string(thread * operations + index);
                key.replace(0U, number.size(), number);
                static_cast<void>(store.set(key, "value"));
                static_cast<void>(store.get(key));
            }
        });
    }
    for (auto& thread : threads) thread.join();
    const auto stats = store.memory_stats();
    memkv::test::require(stats.logical_bytes <= stats.maximum_bytes &&
                             store.stats().eviction.keys_evicted > 0U &&
                             store.validate_memory_accounting().ok(),
                         "concurrent writers under pressure must remain bounded and exact");
}

void verify_ttl_and_concurrent_accounting() {
    StoreOptions options;
    options.shard_count = 8U;
    options.initial_capacity_per_shard = 8U;
    options.expiration_worker_count = 2U;
    options.timer_tick = 1ms;
    options.memory.validation_enabled = true;
    KVStore store{options};
    static_cast<void>(store.set("ttl", "value", 10ms));
    for (std::size_t attempt = 0U; attempt < 1000U && store.exists("ttl").value(); ++attempt) {
        std::this_thread::sleep_for(1ms);
    }
    memkv::test::require(!store.exists("ttl").value() &&
                             store.validate_memory_accounting().ok(),
                         "expiration must remove storage, policy, and charge once");

    constexpr std::size_t threads = 4U;
    constexpr std::size_t keys_per_thread = 200U;
    std::vector<std::thread> workers;
    for (std::size_t thread = 0U; thread < threads; ++thread) {
        workers.emplace_back([&, thread] {
            for (std::size_t index = 0U; index < keys_per_thread; ++index) {
                const std::string key = std::to_string(thread) + '-' + std::to_string(index);
                static_cast<void>(store.set(key, "value"));
                if ((index & 1U) == 0U) static_cast<void>(store.erase(key));
            }
        });
    }
    for (auto& worker : workers) worker.join();
    memkv::test::require(store.validate_memory_accounting().ok(),
                         "concurrent insert/delete accounting must recompute exactly");
}

}  // namespace

int main() {
    try {
        verify_accounting_lifecycle();
        verify_no_eviction_and_oversized_rejection();
        verify_checked_accounting_and_validation_mode();
        verify_lru();
        verify_lfu_and_decay();
        verify_low_watermark_and_batches();
        verify_precommit_faults_and_wal_failure();
        verify_ttl_and_concurrent_accounting();
        verify_concurrent_eviction_accounting();
        std::cout << "[PASS] memory management and eviction\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "[FAIL] memory management and eviction: " << exception.what() << '\n';
        return 1;
    }
}

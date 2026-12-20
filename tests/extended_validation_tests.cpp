#include "memkv/storage/kv_store.hpp"
#include "test_support.hpp"

#include <array>
#include <atomic>
#include <barrier>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <limits>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

using memkv::storage::CasStatus;
using memkv::storage::KVStore;
using memkv::storage::Key;
using memkv::storage::KeyValue;
using memkv::storage::StoreOptions;
using memkv::storage::Version;

class Random final {
public:
    explicit Random(const std::uint64_t seed) : state_(seed) {}
    [[nodiscard]] std::uint64_t next() noexcept {
        state_ ^= state_ << 13U;
        state_ ^= state_ >> 7U;
        state_ ^= state_ << 17U;
        return state_;
    }

private:
    std::uint64_t state_;
};

struct ModelEntry final {
    std::string value;
    Version version{0U};
};

[[nodiscard]] std::string key_for(const std::size_t index) {
    std::string key = "property-key-" + std::to_string(index);
    if ((index % 17U) == 0U) key.insert(4U, 1U, '\0');
    return key;
}

[[nodiscard]] std::string random_value(Random& random) {
    const std::uint64_t choice = random.next() % 8U;
    if (choice == 0U) return {};
    if (choice <= 2U) return std::to_string(static_cast<std::int64_t>(random.next() % 2001U) - 1000);
    std::string value = "value-" + std::to_string(random.next());
    if (choice == 3U) value.insert(value.size() / 2U, 1U, '\0');
    return value;
}

[[nodiscard]] std::optional<std::int64_t> parse_integer(const std::string& value) {
    if (value.empty()) return std::nullopt;
    std::int64_t parsed = 0;
    const auto result = std::from_chars(value.data(), value.data() + value.size(), parsed);
    if (result.ec != std::errc{} || result.ptr != value.data() + value.size()) {
        return std::nullopt;
    }
    return parsed;
}

void compare_complete_state(KVStore& store,
                            const std::unordered_map<std::string, ModelEntry>& model,
                            const std::vector<std::string>& keys) {
    memkv::test::require(store.size() == model.size(),
                         "property model size must match storage");
    for (const std::string& key : keys) {
        const auto actual = store.get(key);
        memkv::test::require(actual.has_value(), "property GET must not fail");
        const auto expected = model.find(key);
        memkv::test::require(actual.value().has_value() == (expected != model.end()),
                             "property presence must match model");
        if (expected != model.end()) {
            memkv::test::require(actual.value()->value == expected->second.value &&
                                     actual.value()->version == expected->second.version,
                                 "property value and version must match model");
        }
    }
}

void verify_multiseed_reference_model() {
    constexpr std::array<std::uint64_t, 8U> seeds{
        1U, 7U, 42U, 0xC0FFEEU, 0x5EED1234U, 0xDEADBEEFU,
        0x4D454D4B560009ULL, 0x9E3779B97F4A7C15ULL};
    constexpr std::size_t operations_per_seed = 25'000U;
    constexpr std::size_t key_count = 257U;
    std::vector<std::string> keys;
    keys.reserve(key_count);
    for (std::size_t index = 0U; index < key_count; ++index) keys.push_back(key_for(index));

    for (const std::uint64_t seed : seeds) {
        Random random{seed};
        StoreOptions options;
        options.shard_count = 1U;
        options.initial_capacity_per_shard = 8U;
        options.expiration_worker_count = 1U;
        options.memory.validation_enabled = true;
        KVStore store{options};
        std::unordered_map<std::string, ModelEntry> model;
        Version next_version = 1U;

        for (std::size_t operation = 0U; operation < operations_per_seed; ++operation) {
            const std::string& key = keys[random.next() % keys.size()];
            const std::uint64_t choice = random.next() % 100U;
            if (choice < 25U) {
                const std::string value = random_value(random);
                const bool inserted = !model.contains(key);
                const auto result = store.set(key, value);
                memkv::test::require(result.has_value() && result.value().inserted == inserted &&
                                         result.value().version == next_version,
                                     "property SET result must match model");
                model[key] = ModelEntry{value, next_version++};
            } else if (choice < 40U) {
                const auto result = store.get(key);
                memkv::test::require(result.has_value(), "property GET must succeed");
                const auto expected = model.find(key);
                memkv::test::require(result.value().has_value() == (expected != model.end()),
                                     "property GET presence must match");
                if (expected != model.end()) {
                    memkv::test::require(result.value()->value == expected->second.value &&
                                             result.value()->version == expected->second.version,
                                         "property GET record must match");
                }
            } else if (choice < 52U) {
                const bool expected = model.erase(key) != 0U;
                const auto result = store.erase(key);
                memkv::test::require(result.has_value() && result.value() == expected,
                                     "property DELETE result must match");
                if (expected) ++next_version;
            } else if (choice < 70U) {
                const bool subtract = choice >= 61U;
                const std::int64_t delta = static_cast<std::int64_t>(random.next() % 7U) - 3;
                const auto existing = model.find(key);
                const auto parsed = existing == model.end()
                                        ? std::optional<std::int64_t>{0}
                                        : parse_integer(existing->second.value);
                const auto result = subtract ? store.decr(key, delta) : store.incr(key, delta);
                if (!parsed) {
                    memkv::test::require(!result.has_value() &&
                                             result.error().error_code() == memkv::ErrorCode::invalid_value,
                                         "property numeric rejection must match");
                } else {
                    const std::int64_t updated = subtract ? *parsed - delta : *parsed + delta;
                    memkv::test::require(result.has_value() && result.value().value == updated &&
                                             result.value().version == next_version,
                                         "property numeric result must match");
                    model[key] = ModelEntry{std::to_string(updated), next_version++};
                }
            } else if (choice < 82U) {
                const auto existing = model.find(key);
                const bool matching = existing != model.end() && (random.next() & 1U) != 0U;
                const Version expected_version = matching ? existing->second.version
                                                          : (random.next() | (1ULL << 63U));
                const std::string replacement = random_value(random);
                const auto result = store.cas(key, expected_version, replacement);
                memkv::test::require(result.has_value(), "property CAS must return a result");
                if (existing == model.end()) {
                    memkv::test::require(result.value().status == CasStatus::not_found,
                                         "property CAS missing status must match");
                } else if (!matching) {
                    memkv::test::require(result.value().status == CasStatus::version_mismatch &&
                                             result.value().current_version == existing->second.version,
                                         "property CAS mismatch must expose current version");
                } else {
                    memkv::test::require(result.value().status == CasStatus::updated &&
                                             result.value().current_version == next_version,
                                         "property CAS update must advance version");
                    existing->second = ModelEntry{replacement, next_version++};
                }
            } else if (choice < 90U) {
                std::vector<Key> requested;
                for (std::size_t index = 0U; index < 5U; ++index) {
                    requested.push_back(keys[random.next() % keys.size()]);
                }
                const auto result = store.mget(requested);
                memkv::test::require(result.has_value() && result.value().size() == requested.size(),
                                     "property MGET shape must match");
                for (std::size_t index = 0U; index < requested.size(); ++index) {
                    const auto expected = model.find(requested[index]);
                    memkv::test::require(result.value()[index].has_value() ==
                                             (expected != model.end()),
                                         "property MGET presence must match");
                    if (expected != model.end()) {
                        memkv::test::require(*result.value()[index] == memkv::storage::ValueRecord{
                                                                  expected->second.value,
                                                                  expected->second.version},
                                             "property MGET record must match");
                    }
                }
            } else {
                std::vector<KeyValue> items;
                std::unordered_set<std::string> selected;
                while (items.size() < 3U) {
                    const std::string& selected_key = keys[random.next() % keys.size()];
                    if (selected.insert(selected_key).second) {
                        items.push_back(KeyValue{selected_key, random_value(random)});
                    }
                }
                std::size_t inserted = 0U;
                for (const auto& item : items) inserted += model.contains(item.key) ? 0U : 1U;
                const auto result = store.mset(items);
                memkv::test::require(result.has_value() && result.value().inserted == inserted &&
                                         result.value().updated == items.size() - inserted &&
                                         result.value().versions.size() == items.size(),
                                     "property MSET counts must match");
                for (std::size_t index = 0U; index < items.size(); ++index) {
                    memkv::test::require(result.value().versions[index] == next_version,
                                         "property MSET versions must preserve input order");
                    model[items[index].key] = ModelEntry{items[index].value, next_version++};
                }
            }
            if ((operation % 997U) == 0U) compare_complete_state(store, model, keys);
        }
        compare_complete_state(store, model, keys);
        memkv::test::require(store.validate_memory_accounting().ok(),
                             "property sequence must preserve memory accounting");
    }
    std::cout << "property_sequences=" << seeds.size()
              << " operations_per_sequence=" << operations_per_seed
              << " total_operations=" << seeds.size() * operations_per_seed
              << " mismatches=0 invariant_violations=0\n";
}

void verify_hash_table_cycles_and_diagnostics() {
    StoreOptions options;
    options.shard_count = 1U;
    options.initial_capacity_per_shard = 8U;
    options.expiration_worker_count = 1U;
    KVStore store{options};
    constexpr std::size_t entries = 100'000U;
    for (std::size_t index = 0U; index < entries; ++index) {
        memkv::test::require(store.set(key_for(index), "v").has_value(),
                             "hash insert must succeed");
    }
    for (std::size_t index = 0U; index < entries; index += 2U) {
        memkv::test::require(store.erase(key_for(index)).value(),
                             "hash delete must create a tombstone");
    }
    const auto deleted = store.stats();
    memkv::test::require(deleted.tombstone_count > 0U,
                         "hash diagnostics must expose tombstones");
    for (std::size_t index = 0U; index < entries; index += 2U) {
        memkv::test::require(store.set("replacement-" + std::to_string(index), "v").has_value(),
                             "hash tombstones must be reusable");
    }
    const auto stats = store.stats();
    memkv::test::require(stats.key_count == entries && stats.probe_entries == entries &&
                             stats.resize_count > 0U && stats.resize_duration_ns > 0U &&
                             stats.probe_groups_total >= stats.probe_entries &&
                             stats.maximum_probe_groups >= 1U,
                         "hash structural diagnostics must be internally consistent");
    const double load = static_cast<double>(stats.key_count) /
                        static_cast<double>(stats.bucket_count);
    const double average_probe = static_cast<double>(stats.probe_groups_total) /
                                 static_cast<double>(stats.probe_entries);
    std::cout << "hash_entries=" << stats.key_count
              << " buckets=" << stats.bucket_count
              << " load_factor=" << load
              << " average_probe_groups=" << average_probe
              << " maximum_probe_groups=" << stats.maximum_probe_groups
              << " resize_count=" << stats.resize_count
              << " resize_duration_ns=" << stats.resize_duration_ns << '\n';
}

void verify_synchronized_concurrency_matrix() {
    constexpr std::array<std::size_t, 6U> worker_counts{1U, 2U, 4U, 8U, 16U, 32U};
    constexpr std::size_t increments_per_worker = 2'000U;
    constexpr std::size_t cas_per_worker = 200U;
    std::uint64_t total_operations = 0U;
    std::uint64_t cas_mismatches = 0U;

    for (const std::size_t workers : worker_counts) {
        StoreOptions options;
        options.shard_count = 16U;
        options.expiration_worker_count = 1U;
        options.memory.validation_enabled = true;
        KVStore hot{options};
        std::barrier start{static_cast<std::ptrdiff_t>(workers)};
        std::vector<std::thread> threads;
        for (std::size_t worker = 0U; worker < workers; ++worker) {
            threads.emplace_back([&] {
                start.arrive_and_wait();
                for (std::size_t operation = 0U; operation < increments_per_worker; ++operation) {
                    memkv::test::require(hot.incr("hot").has_value(),
                                         "concurrent INCR must succeed");
                }
            });
        }
        for (auto& thread : threads) thread.join();
        threads.clear();
        const auto hot_value = hot.get("hot").value();
        memkv::test::require(hot_value && hot_value->value ==
                                 std::to_string(workers * increments_per_worker),
                             "concurrent INCR must conserve every update");
        total_operations += workers * increments_per_worker;

        KVStore cas_store{options};
        const auto initial = cas_store.set("cas", "value").value();
        std::barrier cas_start{static_cast<std::ptrdiff_t>(workers)};
        std::atomic<std::uint64_t> mismatches{0U};
        for (std::size_t worker = 0U; worker < workers; ++worker) {
            threads.emplace_back([&] {
                cas_start.arrive_and_wait();
                for (std::size_t operation = 0U; operation < cas_per_worker; ++operation) {
                    for (;;) {
                        const auto current = cas_store.get("cas").value();
                        memkv::test::require(current.has_value(), "CAS key must remain present");
                        const auto result = cas_store.cas("cas", current->version, "value").value();
                        if (result.status == CasStatus::updated) break;
                        memkv::test::require(result.status == CasStatus::version_mismatch,
                                             "contended CAS may only mismatch");
                        mismatches.fetch_add(1U, std::memory_order_relaxed);
                    }
                }
            });
        }
        for (auto& thread : threads) thread.join();
        const auto final = cas_store.get("cas").value();
        memkv::test::require(final && final->version ==
                                 initial.version + workers * cas_per_worker,
                             "every successful CAS must advance exactly one version");
        total_operations += workers * cas_per_worker;
        cas_mismatches += mismatches.load(std::memory_order_relaxed);
        memkv::test::require(hot.validate_memory_accounting().ok() &&
                                 cas_store.validate_memory_accounting().ok(),
                             "concurrency matrix must preserve accounting invariants");
    }
    std::cout << "concurrency_worker_levels=" << worker_counts.size()
              << " maximum_workers=" << worker_counts.back()
              << " successful_mutations=" << total_operations
              << " expected_cas_mismatches=" << cas_mismatches
              << " failures=0 state_mismatches=0\n";
}

}  // namespace

int main() {
    try {
        verify_multiseed_reference_model();
        verify_hash_table_cycles_and_diagnostics();
        verify_synchronized_concurrency_matrix();
        std::cout << "[PASS] extended deterministic validation\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "[FAIL] extended deterministic validation: " << exception.what() << '\n';
        return 1;
    }
}

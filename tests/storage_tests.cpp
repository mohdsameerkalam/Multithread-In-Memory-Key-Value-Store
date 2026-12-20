#include "memkv/storage/kv_store.hpp"
#include "test_support.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <limits>
#include <string>
#include <thread>
#include <vector>

namespace {

using memkv::storage::CasStatus;
using memkv::storage::KVStore;
using memkv::storage::Key;
using memkv::storage::KeyValue;
using memkv::storage::StoreOptions;

void verify_get_set_delete_exists() {
    KVStore store{StoreOptions{.shard_count = 4U, .initial_capacity_per_shard = 8U, .memory = {}}};
    const auto missing = store.get("missing");
    memkv::test::require(missing.has_value() && !missing.value(),
                         "GET must report a missing key");

    const auto inserted = store.set("key", "value");
    memkv::test::require(inserted.has_value() && inserted.value().inserted,
                         "SET must insert a new key");
    const auto fetched = store.get("key");
    memkv::test::require(fetched.has_value() && fetched.value() &&
                             fetched.value()->value == "value" &&
                             fetched.value()->version == inserted.value().version,
                         "GET must return the value and version");
    memkv::test::require(store.exists("key").value(), "EXISTS must find a stored key");

    const auto overwritten = store.set("key", "replacement");
    memkv::test::require(overwritten.has_value() && !overwritten.value().inserted &&
                             overwritten.value().version != inserted.value().version,
                         "SET overwrite must advance the version");
    memkv::test::require(store.erase("key").value(), "DELETE must remove an existing key");
    memkv::test::require(!store.erase("key").value(),
                         "DELETE must report a missing key without error");
    memkv::test::require(!store.exists("key").value() && store.size() == 0U,
                         "deleted keys must not exist");
}

void verify_binary_and_large_values() {
    KVStore store;
    const std::string binary_key{"a\0b", 3U};
    const std::string binary_value{"x\0y\0z", 5U};
    memkv::test::require(store.set(binary_key, binary_value).has_value(),
                         "binary SET must succeed");
    memkv::test::require(store.get(binary_key).value()->value == binary_value,
                         "keys and values must remain binary-safe");

    const std::string large_value(1024U * 1024U, 'v');
    memkv::test::require(store.set("large", large_value).has_value(),
                         "large SET must succeed");
    memkv::test::require(store.get("large").value()->value == large_value,
                         "large GET must preserve the complete value");
    memkv::test::require(!store.get("").has_value() && !store.set("", "x").has_value(),
                         "empty keys must be rejected consistently");
}

void verify_numeric_operations() {
    KVStore store;
    const auto created = store.incr("counter");
    memkv::test::require(created.has_value() && created.value().inserted &&
                             created.value().value == 1,
                         "INCR must create a missing counter from zero");
    const auto incremented = store.incr("counter", 4);
    memkv::test::require(incremented.has_value() && incremented.value().value == 5,
                         "INCR must add its delta atomically");
    const auto decremented = store.decr("counter", 2);
    memkv::test::require(decremented.has_value() && decremented.value().value == 3 &&
                             store.get("counter").value()->value == "3",
                         "DECR must subtract its delta and store canonical decimal text");

    static_cast<void>(store.set("text", "12x"));
    const auto invalid = store.incr("text");
    memkv::test::require(!invalid.has_value() &&
                             invalid.error().error_code() == memkv::ErrorCode::invalid_value,
                         "numeric operations must reject non-integer values");
    static_cast<void>(store.set("maximum", std::to_string(
        std::numeric_limits<std::int64_t>::max())));
    const auto overflow = store.incr("maximum");
    memkv::test::require(!overflow.has_value() &&
                             overflow.error().error_code() == memkv::ErrorCode::overflow,
                         "INCR must reject signed overflow without changing the value");
    memkv::test::require(store.get("maximum").value()->value ==
                             std::to_string(std::numeric_limits<std::int64_t>::max()),
                         "failed numeric operations must leave storage unchanged");
}

void verify_cas() {
    KVStore store;
    const auto inserted = store.set("cas", "one").value();
    const auto mismatch = store.cas("cas", inserted.version + 1U, "wrong").value();
    memkv::test::require(mismatch.status == CasStatus::version_mismatch &&
                             mismatch.current_version == inserted.version &&
                             store.get("cas").value()->value == "one",
                         "CAS mismatch must return the current version without mutation");
    const auto updated = store.cas("cas", inserted.version, "two").value();
    memkv::test::require(updated.status == CasStatus::updated && updated.current_version &&
                             *updated.current_version != inserted.version &&
                             store.get("cas").value()->value == "two",
                         "matching CAS must update value and version atomically");
    memkv::test::require(store.cas("missing", 1U, "x").value().status ==
                             CasStatus::not_found,
                         "CAS must distinguish a missing key");

    const auto version_before_delete = *updated.current_version;
    static_cast<void>(store.erase("cas"));
    const auto recreated = store.set("cas", "three").value();
    memkv::test::require(recreated.version != version_before_delete &&
                             store.cas("cas", version_before_delete, "stale").value().status ==
                                 CasStatus::version_mismatch,
                         "delete and recreate must not permit a stale CAS version");
}

void verify_batches_and_resizing() {
    KVStore store{StoreOptions{.shard_count = 1U, .initial_capacity_per_shard = 8U, .memory = {}}};
    const auto batch = store.mset({KeyValue{"a", "1"}, KeyValue{"b", "2"}});
    memkv::test::require(batch.has_value() && batch.value().inserted == 2U &&
                             batch.value().versions.size() == 2U,
                         "MSET must atomically insert a single-shard batch");
    const auto updated_batch = store.mset(
        {KeyValue{"a", "3"}, KeyValue{"c", "4"}});
    memkv::test::require(updated_batch.has_value() &&
                             updated_batch.value().inserted == 1U &&
                             updated_batch.value().updated == 1U &&
                             store.get("a").value()->value == "3",
                         "MSET must update and insert as one atomic batch");
    const auto values = store.mget(std::vector<Key>{"b", "missing", "a", "b"});
    memkv::test::require(values.has_value() && values.value().size() == 4U &&
                             values.value()[0U]->value == "2" && !values.value()[1U] &&
                             values.value()[2U]->value == "3" &&
                             values.value()[3U]->value == "2",
                         "MGET must preserve order, misses, and duplicate requests");
    memkv::test::require(!store.mget({}).has_value(),
                         "MGET must reject an empty batch");
    memkv::test::require(!store.mset({KeyValue{"dup", "1"},
                                      KeyValue{"dup", "2"}}).has_value(),
                         "MSET must reject duplicate keys before mutation");

    KVStore sharded{StoreOptions{.shard_count = 8U, .initial_capacity_per_shard = 8U, .memory = {}}};
    bool rejected_cross_shard = false;
    for (std::size_t index = 0U; index < 64U && !rejected_cross_shard; ++index) {
        const std::string candidate = "candidate-" + std::to_string(index);
        const auto result = sharded.mset(
            {KeyValue{"anchor", "a"}, KeyValue{candidate, "b"}});
        if (!result.has_value()) {
            rejected_cross_shard = true;
            memkv::test::require(!sharded.exists("anchor").value() &&
                                     !sharded.exists(candidate).value(),
                                 "rejected cross-shard MSET must not mutate storage");
        } else {
            static_cast<void>(sharded.erase("anchor"));
            static_cast<void>(sharded.erase(candidate));
        }
    }
    memkv::test::require(rejected_cross_shard,
                         "MSET must reject a batch spanning multiple shards");

    for (std::size_t index = 0U; index < 1000U; ++index) {
        static_cast<void>(store.set("key-" + std::to_string(index),
                                    "value-" + std::to_string(index)));
    }
    for (std::size_t index = 0U; index < 1000U; ++index) {
        memkv::test::require(store.get("key-" + std::to_string(index)).value()->value ==
                                 "value-" + std::to_string(index),
                             "resized hash table must retain every key");
    }
    const auto stats = store.stats();
    memkv::test::require(stats.key_count == store.size() && stats.resize_count > 0U &&
                             stats.bucket_count > stats.key_count,
                         "stats must expose table size and resize behavior");
}

void verify_multiple_readers() {
    KVStore store;
    for (std::size_t index = 0U; index < 256U; ++index) {
        static_cast<void>(store.set("read-" + std::to_string(index),
                                    "value-" + std::to_string(index)));
    }
    std::atomic<bool> failed{false};
    std::vector<std::thread> readers;
    for (std::size_t thread = 0U; thread < 8U; ++thread) {
        readers.emplace_back([&] {
            for (std::size_t iteration = 0U; iteration < 20'000U; ++iteration) {
                const std::size_t index = iteration % 256U;
                const auto value = store.get("read-" + std::to_string(index));
                if (!value.has_value() || !value.value() ||
                    value.value()->value != "value-" + std::to_string(index)) {
                    failed.store(true, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& reader : readers) {
        reader.join();
    }
    memkv::test::require(!failed.load(), "concurrent readers must observe complete values");
}

void verify_multiple_writers_and_mixed_workload() {
    KVStore store;
    constexpr std::size_t thread_count = 8U;
    constexpr std::size_t keys_per_thread = 2000U;
    std::vector<std::thread> writers;
    for (std::size_t thread = 0U; thread < thread_count; ++thread) {
        writers.emplace_back([&, thread] {
            for (std::size_t index = 0U; index < keys_per_thread; ++index) {
                static_cast<void>(store.set("writer-" + std::to_string(thread) + '-' +
                                                std::to_string(index),
                                            "value"));
            }
        });
    }
    for (auto& writer : writers) {
        writer.join();
    }
    memkv::test::require(store.size() == thread_count * keys_per_thread,
                         "concurrent writers must retain every distinct key");

    for (std::size_t index = 0U; index < 128U; ++index) {
        static_cast<void>(store.set("mixed-" + std::to_string(index), "a"));
    }
    std::atomic<bool> failed{false};
    std::vector<std::thread> mixed;
    for (std::size_t thread = 0U; thread < thread_count; ++thread) {
        mixed.emplace_back([&, thread] {
            for (std::size_t iteration = 0U; iteration < 20'000U; ++iteration) {
                const std::string key = "mixed-" + std::to_string(
                    (iteration * 17U + thread) % 128U);
                if ((iteration + thread) % 4U == 0U) {
                    const auto set = store.set(key, (iteration & 1U) == 0U ? "a" : "b");
                    if (!set.has_value()) {
                        failed.store(true, std::memory_order_relaxed);
                    }
                } else {
                    const auto value = store.get(key);
                    if (!value.has_value() || !value.value() ||
                        (value.value()->value != "a" && value.value()->value != "b")) {
                        failed.store(true, std::memory_order_relaxed);
                    }
                }
            }
        });
    }
    for (auto& worker : mixed) {
        worker.join();
    }
    memkv::test::require(!failed.load(),
                         "mixed concurrent readers and writers must remain consistent");
}

void verify_high_contention_atomicity() {
    KVStore store{StoreOptions{.shard_count = 16U, .initial_capacity_per_shard = 8U, .memory = {}}};
    constexpr std::size_t thread_count = 8U;
    constexpr std::size_t increments_per_thread = 10'000U;
    std::vector<std::thread> workers;
    for (std::size_t thread = 0U; thread < thread_count; ++thread) {
        workers.emplace_back([&] {
            for (std::size_t iteration = 0U; iteration < increments_per_thread; ++iteration) {
                static_cast<void>(store.incr("hot-counter"));
            }
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }
    const auto final_value = store.get("hot-counter");
    memkv::test::require(final_value.has_value() && final_value.value() &&
                             final_value.value()->value ==
                                 std::to_string(thread_count * increments_per_thread),
                         "high-contention INCR must not lose updates");
}

}  // namespace

int main() {
    try {
        verify_get_set_delete_exists();
        verify_binary_and_large_values();
        verify_numeric_operations();
        verify_cas();
        verify_batches_and_resizing();
        verify_multiple_readers();
        verify_multiple_writers_and_mixed_workload();
        verify_high_contention_atomicity();
        std::cout << "[PASS] storage unit and concurrency\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "[FAIL] storage unit and concurrency: " << exception.what() << '\n';
        return 1;
    }
}

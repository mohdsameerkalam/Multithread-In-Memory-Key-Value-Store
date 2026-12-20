#include "memkv/build/build_info.hpp"
#include "memkv/memory/memory.hpp"
#include "memkv/storage/kv_store.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

namespace {

struct Options final {
    std::string policy{"lru"};
    std::string distribution{"uniform"};
    std::size_t keys{10'000U};
    std::size_t operations{100'000U};
    std::size_t value_size{64U};
    std::uint64_t seed{0x4D454D4B5638ULL};
};

class Random final {
public:
    explicit Random(std::uint64_t seed) : state_(seed == 0U ? 1U : seed) {}
    [[nodiscard]] std::uint64_t next() noexcept {
        state_ ^= state_ << 13U;
        state_ ^= state_ >> 7U;
        state_ ^= state_ << 17U;
        return state_;
    }
private:
    std::uint64_t state_;
};

[[nodiscard]] bool parse_unsigned(const std::string_view text, std::size_t& output) {
    char* end = nullptr;
    const std::string owned{text};
    const auto parsed = std::strtoull(owned.c_str(), &end, 10);
    if (end == nullptr || *end != '\0' || parsed == 0U) return false;
    output = static_cast<std::size_t>(parsed);
    return true;
}

[[nodiscard]] std::size_t percentile(std::vector<std::uint64_t>& values,
                                     const std::size_t numerator) {
    if (values.empty()) return 0U;
    const std::size_t index = std::min(values.size() - 1U,
        (values.size() * numerator + 99U) / 100U - 1U);
    return static_cast<std::size_t>(values[index]);
}

[[nodiscard]] std::size_t access_index(const Options& options, Random& random,
                                       const std::size_t operation) {
    if (options.distribution == "scan") return operation % options.keys;
    if (options.distribution == "hot") {
        const std::size_t hot = std::max<std::size_t>(1U, options.keys / 100U);
        if ((random.next() % 100U) < 90U) return random.next() % hot;
    }
    if (options.distribution == "zipfian") {
        const std::uint64_t first = random.next() % options.keys;
        const std::uint64_t second = random.next() % options.keys;
        return static_cast<std::size_t>(std::min(first, second));
    }
    return static_cast<std::size_t>(random.next() % options.keys);
}

int run(const Options& options) {
    const auto policy = memkv::memory::parse_eviction_policy(options.policy);
    if (!policy || *policy == memkv::memory::EvictionPolicyKind::none) {
        std::cerr << "--policy must be lru or lfu\n";
        return 2;
    }
    memkv::storage::StoreOptions probe_options;
    probe_options.shard_count = 1U;
    probe_options.initial_capacity_per_shard = options.keys;
    probe_options.expiration_worker_count = 1U;
    memkv::storage::KVStore probe{probe_options};
    const std::string value(options.value_size, 'v');
    const auto per_entry = memkv::memory::estimate_entry_charge(
        "benchmark-key-00000000", value, false, *policy).total();
    if (!per_entry) return 2;

    auto store_options = probe_options;
    store_options.memory.limit_enabled = true;
    store_options.memory.eviction_policy = *policy;
    store_options.memory.maximum_bytes = probe.memory_stats().non_evictable_bytes +
                                         *per_entry * (options.keys * 3U / 4U);
    store_options.memory.eviction_batch_size = 32U;
    store_options.memory.maximum_candidate_retries = options.keys;
    store_options.memory.lfu_decay_interval = 100'000U;
    memkv::storage::KVStore store{store_options};

    for (std::size_t index = 0U; index < options.keys; ++index) {
        static_cast<void>(store.set("benchmark-key-" + std::to_string(index), value));
    }
    Random random{options.seed};
    std::vector<std::uint64_t> latencies;
    latencies.reserve(options.operations);
    std::uint64_t hits = 0U;
    std::uint64_t misses = 0U;
    std::uint64_t errors = 0U;
    const auto started = std::chrono::steady_clock::now();
    for (std::size_t operation = 0U; operation < options.operations; ++operation) {
        const std::string key = "benchmark-key-" +
            std::to_string(access_index(options, random, operation));
        const auto operation_started = std::chrono::steady_clock::now();
        if ((operation % 5U) == 0U) {
            const auto result = store.set(key, value);
            errors += result.has_value() ? 0U : 1U;
        } else {
            const auto result = store.get(key);
            if (!result.has_value()) ++errors;
            else if (result.value()) ++hits;
            else ++misses;
        }
        latencies.push_back(static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - operation_started).count()));
    }
    const auto elapsed_ns = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - started).count());
    std::sort(latencies.begin(), latencies.end());
    const auto stats = store.stats();
    const double seconds = static_cast<double>(elapsed_ns) / 1'000'000'000.0;
    const double hit_ratio = hits + misses == 0U ? 0.0 :
        static_cast<double>(hits) / static_cast<double>(hits + misses);
    std::cout << "{\"benchmark\":\"eviction_memory_pressure\","
              << "\"policy\":\"" << options.policy << "\","
              << "\"distribution\":\"" << options.distribution << "\","
              << "\"seed\":" << options.seed << ','
              << "\"dataset_keys\":" << options.keys << ','
              << "\"value_bytes\":" << options.value_size << ','
              << "\"operations\":" << options.operations << ','
              << "\"operations_per_second\":"
              << static_cast<std::uint64_t>(static_cast<double>(options.operations) / seconds) << ','
              << "\"p50_ns\":" << percentile(latencies, 50U) << ','
              << "\"p95_ns\":" << percentile(latencies, 95U) << ','
              << "\"p99_ns\":" << percentile(latencies, 99U) << ','
              << "\"hit_ratio\":" << hit_ratio << ','
              << "\"evicted_keys\":" << stats.eviction.keys_evicted << ','
              << "\"logical_memory_bytes\":" << stats.memory.logical_bytes << ','
              << "\"policy_metadata_bytes\":"
              << stats.memory.components.policy_metadata_bytes << ','
              << "\"compiler\":\"" << memkv::BuildInfo::compiler() << "\","
              << "\"build_type\":\"" << memkv::BuildInfo::build_type() << "\","
              << "\"errors\":" << errors << "}\n";
    return errors == 0U ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    Options options;
    for (int index = 1; index < argc; ++index) {
        const std::string_view argument{argv[index]};
        if (argument == "--list") {
            std::cout << "eviction_memory_pressure\n";
            return 0;
        }
        if (index + 1 >= argc) return 2;
        const std::string_view value{argv[++index]};
        if (argument == "--policy") options.policy = value;
        else if (argument == "--distribution") options.distribution = value;
        else if (argument == "--keys") {
            if (!parse_unsigned(value, options.keys)) return 2;
        }
        else if (argument == "--operations") {
            if (!parse_unsigned(value, options.operations)) return 2;
        }
        else if (argument == "--value-size") {
            if (!parse_unsigned(value, options.value_size)) return 2;
        }
        else return 2;
    }
    return run(options);
}

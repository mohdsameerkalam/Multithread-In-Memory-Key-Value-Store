#include "memkv/build/build_info.hpp"
#include "memkv/storage/kv_store.hpp"

#include <algorithm>
#include <barrier>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <iomanip>
#include <iostream>
#include <limits>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

struct Options final {
    std::string workload{"mixed"};
    std::size_t threads{std::max(1U, std::thread::hardware_concurrency())};
    std::size_t operations{200'000U};
    std::size_t warmup_operations{20'000U};
    std::size_t keys{10'000U};
    std::size_t value_size{64U};
    std::size_t shards{64U};
    std::size_t read_percent{80U};
};

struct ThreadResult final {
    std::vector<double> latencies_us;
    std::size_t errors{0U};
};

struct Measurements final {
    double throughput_ops_sec{0.0};
    double p50_us{0.0};
    double p95_us{0.0};
    double p99_us{0.0};
    std::size_t memory_bytes{0U};
    std::size_t errors{0U};
    std::uint64_t shared_contentions{0U};
    std::uint64_t exclusive_contentions{0U};
    std::size_t storage_estimated_bytes{0U};
    std::size_t hash_entries{0U};
    std::size_t hash_buckets{0U};
    double hash_load_factor{0.0};
    double average_probe_groups{0.0};
    std::uint64_t maximum_probe_groups{0U};
    std::uint64_t resize_count{0U};
    std::uint64_t resize_duration_ns{0U};
};

class Random final {
public:
    explicit Random(std::uint64_t seed) : state_(seed) {}
    [[nodiscard]] std::uint64_t next() noexcept {
        state_ ^= state_ << 13U;
        state_ ^= state_ >> 7U;
        state_ ^= state_ << 17U;
        return state_;
    }

private:
    std::uint64_t state_;
};

void print_help() {
    std::cout
        << "Usage: memkv_storage_benchmark [--list] [--workload NAME] [options]\n"
        << "Workloads: get, set, mixed, scaling\n"
        << "Options:\n"
        << "  --threads N       concurrent workers\n"
        << "  --operations N    measured operations across all workers\n"
        << "  --warmup N        unmeasured warmup operations\n"
        << "  --keys N          populated key count\n"
        << "  --value-size N    bytes per value\n"
        << "  --shards N        storage shard count\n"
        << "  --read-percent N  mixed/scaling read percentage (0..100)\n";
}

[[nodiscard]] bool parse_size(const std::string_view text, std::size_t& output) {
    std::uint64_t value = 0U;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() ||
        value == 0U || value > std::numeric_limits<std::size_t>::max()) {
        return false;
    }
    output = static_cast<std::size_t>(value);
    return true;
}

[[nodiscard]] bool parse_options(const int argc, char* argv[], Options& options) {
    for (int index = 1; index < argc; ++index) {
        const std::string_view argument{argv[index]};
        if (argument == "--help") {
            print_help();
            std::exit(0);
        }
        if (argument == "--list") {
            std::cout << "get\nset\nmixed\nscaling\n";
            std::exit(0);
        }
        if (index + 1 >= argc) {
            return false;
        }
        const std::string_view value{argv[++index]};
        if (argument == "--workload") {
            options.workload = value;
        } else if (argument == "--threads") {
            if (!parse_size(value, options.threads)) return false;
        } else if (argument == "--operations") {
            if (!parse_size(value, options.operations)) return false;
        } else if (argument == "--warmup") {
            if (!parse_size(value, options.warmup_operations)) return false;
        } else if (argument == "--keys") {
            if (!parse_size(value, options.keys)) return false;
        } else if (argument == "--value-size") {
            if (!parse_size(value, options.value_size)) return false;
        } else if (argument == "--shards") {
            if (!parse_size(value, options.shards)) return false;
        } else if (argument == "--read-percent") {
            std::uint64_t read_percent = 0U;
            const auto parsed = std::from_chars(value.data(), value.data() + value.size(),
                                                read_percent);
            if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() ||
                read_percent > 100U) {
                return false;
            }
            options.read_percent = static_cast<std::size_t>(read_percent);
        } else {
            return false;
        }
    }
    const bool known_workload = options.workload == "get" ||
                                options.workload == "set" ||
                                options.workload == "mixed" ||
                                options.workload == "scaling";
    return known_workload && options.threads <
                                 static_cast<std::size_t>(
                                     std::numeric_limits<std::ptrdiff_t>::max());
}

[[nodiscard]] std::string make_key(const std::size_t index) {
    return "benchmark-key-" + std::to_string(index);
}

[[nodiscard]] bool execute_operation(memkv::storage::KVStore& store,
                                     const Options& options,
                                     Random& random,
                                     const std::size_t operation,
                                     const std::string& value) {
    const std::size_t key_index = static_cast<std::size_t>(random.next() % options.keys);
    const std::string key = make_key(key_index);
    bool read = options.workload == "get";
    if (options.workload == "mixed" || options.workload == "scaling") {
        read = (random.next() % 100U) < options.read_percent;
    }
    if (read) {
        const auto result = store.get(key);
        return result.has_value() && result.value().has_value();
    }
    std::string operation_value = value;
    operation_value.front() = static_cast<char>('a' + (operation % 26U));
    return store.set(key, std::move(operation_value)).has_value();
}

[[nodiscard]] double percentile(const std::vector<double>& sorted,
                                const double fraction) {
    if (sorted.empty()) {
        return 0.0;
    }
    const double rank = std::ceil(fraction * static_cast<double>(sorted.size()));
    const std::size_t index = static_cast<std::size_t>(std::max(1.0, rank)) - 1U;
    return sorted[std::min(index, sorted.size() - 1U)];
}


[[nodiscard]] Measurements run_benchmark(const Options& options) {
    memkv::storage::KVStore store{memkv::storage::StoreOptions{
        .shard_count = options.shards,
        .initial_capacity_per_shard =
            std::max<std::size_t>(8U, options.keys / options.shards),
        .lock_contention_instrumentation = true,
        .memory = {},
    }};
    const std::string base_value(options.value_size, 'v');
    for (std::size_t index = 0U; index < options.keys; ++index) {
        static_cast<void>(store.set(make_key(index), base_value));
    }

    Random warmup_random{0x5741524D5550ULL};
    for (std::size_t operation = 0U; operation < options.warmup_operations; ++operation) {
        static_cast<void>(execute_operation(
            store, options, warmup_random, operation, base_value));
    }

    const auto before = store.stats();
    std::barrier start_line{static_cast<std::ptrdiff_t>(options.threads + 1U)};
    std::vector<ThreadResult> results(options.threads);
    std::vector<std::thread> workers;
    workers.reserve(options.threads);
    for (std::size_t thread = 0U; thread < options.threads; ++thread) {
        workers.emplace_back([&, thread] {
            const std::size_t begin = (options.operations * thread) / options.threads;
            const std::size_t end = (options.operations * (thread + 1U)) / options.threads;
            ThreadResult& result = results[thread];
            result.latencies_us.reserve(end - begin);
            Random random{0x4D454D4B560000ULL + thread};
            start_line.arrive_and_wait();
            for (std::size_t operation = begin; operation < end; ++operation) {
                const auto started = Clock::now();
                const bool succeeded = execute_operation(
                    store, options, random, operation, base_value);
                const auto finished = Clock::now();
                const double latency = std::chrono::duration<double, std::micro>(
                                           finished - started).count();
                result.latencies_us.push_back(latency);
                result.errors += succeeded ? 0U : 1U;
            }
        });
    }

    const auto started = Clock::now();
    start_line.arrive_and_wait();
    for (auto& worker : workers) {
        worker.join();
    }
    const auto finished = Clock::now();

    std::vector<double> latencies;
    latencies.reserve(options.operations);
    Measurements measurements;
    for (ThreadResult& result : results) {
        measurements.errors += result.errors;
        latencies.insert(latencies.end(), result.latencies_us.begin(),
                         result.latencies_us.end());
    }
    std::sort(latencies.begin(), latencies.end());
    const double seconds = std::chrono::duration<double>(finished - started).count();
    measurements.throughput_ops_sec =
        seconds == 0.0 ? 0.0 : static_cast<double>(options.operations) / seconds;
    measurements.p50_us = percentile(latencies, 0.50);
    measurements.p95_us = percentile(latencies, 0.95);
    measurements.p99_us = percentile(latencies, 0.99);


    const auto after = store.stats();
    measurements.shared_contentions =
        after.shared_lock_contentions - before.shared_lock_contentions;
    measurements.exclusive_contentions =
        after.exclusive_lock_contentions - before.exclusive_lock_contentions;
    measurements.storage_estimated_bytes = after.estimated_memory_bytes;
    measurements.memory_bytes = after.estimated_memory_bytes;
    measurements.hash_entries = after.key_count;
    measurements.hash_buckets = after.bucket_count;
    measurements.hash_load_factor = after.bucket_count == 0U ? 0.0 :
        static_cast<double>(after.key_count) / static_cast<double>(after.bucket_count);
    measurements.average_probe_groups = after.probe_entries == 0U ? 0.0 :
        static_cast<double>(after.probe_groups_total) /
        static_cast<double>(after.probe_entries);
    measurements.maximum_probe_groups = after.maximum_probe_groups;
    measurements.resize_count = after.resize_count;
    measurements.resize_duration_ns = after.resize_duration_ns;
    return measurements;
}

void print_result(const Options& options, const Measurements& result) {
    const std::string benchmark_name =
        options.workload == "scaling" ? "concurrent_scaling" : options.workload;
    std::cout << std::fixed << std::setprecision(3)
              << "{\"benchmark\":\"storage_" << benchmark_name
              << "\",\"git_commit\":\"" << memkv::BuildInfo::git_commit()
              << "\",\"build_type\":\"" << memkv::BuildInfo::build_type()
              << "\",\"environment\":{\"logical_cores\":"
              << std::thread::hardware_concurrency()
              << "},\"config\":{\"threads\":" << options.threads
              << ",\"operations\":" << options.operations
              << ",\"warmup_operations\":" << options.warmup_operations
              << ",\"keys\":" << options.keys
              << ",\"value_size\":" << options.value_size
              << ",\"shards\":" << options.shards
              << ",\"read_percent\":" << options.read_percent
              << "},\"results\":{\"throughput_ops_sec\":"
              << result.throughput_ops_sec
              << ",\"latency_p50_us\":" << result.p50_us
              << ",\"latency_p95_us\":" << result.p95_us
              << ",\"latency_p99_us\":" << result.p99_us
              << ",\"latency_p999_us\":null"
              << ",\"memory_bytes\":" << result.memory_bytes
              << ",\"storage_estimated_bytes\":" << result.storage_estimated_bytes
              << ",\"hash_entries\":" << result.hash_entries
              << ",\"hash_buckets\":" << result.hash_buckets
              << ",\"hash_load_factor\":" << result.hash_load_factor
              << ",\"average_probe_groups\":" << result.average_probe_groups
              << ",\"maximum_probe_groups\":" << result.maximum_probe_groups
              << ",\"resize_count\":" << result.resize_count
              << ",\"resize_duration_ns\":" << result.resize_duration_ns
              << ",\"shared_lock_contentions\":" << result.shared_contentions
              << ",\"exclusive_lock_contentions\":" << result.exclusive_contentions
              << ",\"errors\":" << result.errors << "}}\n";
}

}  // namespace

int main(const int argc, char* argv[]) {
    try {
        Options options;
        if (!parse_options(argc, argv, options)) {
            std::cerr << "invalid arguments; use --help\n";
            return 2;
        }
        const Measurements measurements = run_benchmark(options);
        print_result(options, measurements);
        return measurements.errors == 0U ? 0 : 1;
    } catch (const std::exception& exception) {
        std::cerr << "storage benchmark failed: " << exception.what() << '\n';
        return 1;
    }
}

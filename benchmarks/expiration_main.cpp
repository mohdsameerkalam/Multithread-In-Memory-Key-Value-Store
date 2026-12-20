#include "memkv/build/build_info.hpp"
#include "memkv/storage/kv_store.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <limits>
#include <string>
#include <string_view>
#include <thread>

namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

struct Options final {
    std::string workload{"expiration_throughput"};
    std::size_t keys{100'000U};
    std::size_t workers{4U};
    std::size_t queue_capacity{4096U};
    std::size_t wheel_slots{4096U};
    std::chrono::milliseconds ttl{1000};
    std::chrono::milliseconds tick{10};
};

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

void print_help() {
    std::cout
        << "Usage: memkv_expiration_benchmark [--list] [options]\n"
        << "Workloads: ttl_overhead, expiration_throughput, worker_utilization, "
           "scheduler_latency, queue_latency\n"
        << "Options: --workload NAME --keys N --workers N --queue-capacity N "
           "--ttl-ms N --tick-ms N --wheel-slots N\n";
}

[[nodiscard]] bool parse_options(const int argc, char* argv[], Options& options) {
    for (int index = 1; index < argc; ++index) {
        const std::string_view argument{argv[index]};
        if (argument == "--help") {
            print_help();
            std::exit(0);
        }
        if (argument == "--list") {
            std::cout << "ttl_overhead\nexpiration_throughput\nworker_utilization\n"
                         "scheduler_latency\nqueue_latency\n";
            std::exit(0);
        }
        if (index + 1 >= argc) return false;
        const std::string_view value{argv[++index]};
        std::size_t parsed = 0U;
        if (argument == "--workload") {
            options.workload = value;
        } else if (!parse_size(value, parsed)) {
            return false;
        } else if (argument == "--keys") {
            options.keys = parsed;
        } else if (argument == "--workers") {
            options.workers = parsed;
        } else if (argument == "--queue-capacity") {
            options.queue_capacity = parsed;
        } else if (argument == "--wheel-slots") {
            options.wheel_slots = parsed;
        } else if (argument == "--ttl-ms") {
            options.ttl = std::chrono::milliseconds{parsed};
        } else if (argument == "--tick-ms") {
            options.tick = std::chrono::milliseconds{parsed};
        } else {
            return false;
        }
    }
    return options.workload == "ttl_overhead" ||
           options.workload == "expiration_throughput" ||
           options.workload == "worker_utilization" ||
           options.workload == "scheduler_latency" ||
           options.workload == "queue_latency";
}

[[nodiscard]] memkv::storage::StoreOptions store_options(const Options& options) {
    return memkv::storage::StoreOptions{
        .shard_count = 64U,
        .initial_capacity_per_shard =
            std::max<std::size_t>(8U, options.keys / 64U),
        .expiration_worker_count = options.workers,
        .expiration_queue_capacity = options.queue_capacity,
        .timer_tick = options.tick,
        .timer_wheel_slots = options.wheel_slots,
        .memory = {},
    };
}

[[nodiscard]] std::string key_for(const std::size_t index) {
    return "expiration-benchmark-key-" + std::to_string(index);
}

struct Result final {
    double ttl_overhead_ns_per_op{0.0};
    double expiration_throughput_keys_sec{0.0};
    double worker_utilization{0.0};
    double scheduler_latency_average_us{0.0};
    double scheduler_latency_maximum_us{0.0};
    double queue_latency_average_us{0.0};
    std::uint64_t expired{0U};
    std::uint64_t errors{0U};
};

[[nodiscard]] Result run_ttl_overhead(const Options& options) {
    memkv::storage::KVStore persistent{store_options(options)};
    const auto persistent_start = Clock::now();
    for (std::size_t index = 0U; index < options.keys; ++index) {
        if (!persistent.set(key_for(index), "value").has_value()) {
            return Result{.errors = 1U};
        }
    }
    const auto persistent_end = Clock::now();

    memkv::storage::KVStore expiring{store_options(options)};
    const auto ttl_start = Clock::now();
    for (std::size_t index = 0U; index < options.keys; ++index) {
        if (!expiring.set(key_for(index), "value", 1h).has_value()) {
            return Result{.errors = 1U};
        }
    }
    const auto ttl_end = Clock::now();
    const double persistent_ns = std::chrono::duration<double, std::nano>(
                                     persistent_end - persistent_start).count();
    const double ttl_ns =
        std::chrono::duration<double, std::nano>(ttl_end - ttl_start).count();
    Result result;
    result.ttl_overhead_ns_per_op =
        (ttl_ns - persistent_ns) / static_cast<double>(options.keys);
    return result;
}

[[nodiscard]] Result run_expiration_workload(const Options& options) {
    memkv::storage::KVStore store{store_options(options)};
    Result result;
    for (std::size_t index = 0U; index < options.keys; ++index) {
        if (!store.set(key_for(index), "value", options.ttl).has_value()) {
            ++result.errors;
        }
    }
    const auto nominal_cleanup_start = Clock::now() + options.ttl;
    const auto timeout = nominal_cleanup_start + std::max(30'000ms, options.ttl * 4);
    memkv::storage::StoreStats stats;
    do {
        std::this_thread::sleep_for(std::max(1ms, options.tick));
        stats = store.stats();
    } while (stats.active_expirations < options.keys && Clock::now() < timeout);
    const auto finished = Clock::now();

    result.expired = stats.active_expirations;
    result.errors += stats.active_expirations == options.keys ? 0U : 1U;
    const double cleanup_seconds =
        std::chrono::duration<double>(finished - nominal_cleanup_start).count();
    if (cleanup_seconds > 0.0) {
        result.expiration_throughput_keys_sec =
            static_cast<double>(stats.active_expirations) / cleanup_seconds;
    }
    result.worker_utilization = stats.expiration_worker_utilization;
    if (stats.expiration_tasks_dispatched > 0U) {
        result.scheduler_latency_average_us =
            static_cast<double>(stats.scheduler_latency_ns) /
            static_cast<double>(stats.expiration_tasks_dispatched) / 1000.0;
    }
    result.scheduler_latency_maximum_us =
        static_cast<double>(stats.scheduler_maximum_latency_ns) / 1000.0;
    if (stats.worker_tasks_completed > 0U) {
        result.queue_latency_average_us =
            static_cast<double>(stats.worker_queue_latency_ns) /
            static_cast<double>(stats.worker_tasks_completed) / 1000.0;
    }
    return result;
}

void print_result(const Options& options, const Result& result) {
    std::cout << std::fixed << std::setprecision(3)
              << "{\"benchmark\":\"expiration_" << options.workload
              << "\",\"git_commit\":\"" << memkv::BuildInfo::git_commit()
              << "\",\"build_type\":\"" << memkv::BuildInfo::build_type()
              << "\",\"config\":{\"keys\":" << options.keys
              << ",\"workers\":" << options.workers
              << ",\"queue_capacity\":" << options.queue_capacity
              << ",\"ttl_ms\":" << options.ttl.count()
              << ",\"tick_ms\":" << options.tick.count()
              << ",\"wheel_slots\":" << options.wheel_slots
              << "},\"results\":{\"ttl_overhead_ns_per_op\":"
              << result.ttl_overhead_ns_per_op
              << ",\"expiration_throughput_keys_sec\":"
              << result.expiration_throughput_keys_sec
              << ",\"worker_utilization\":" << result.worker_utilization
              << ",\"scheduler_latency_average_us\":"
              << result.scheduler_latency_average_us
              << ",\"scheduler_latency_maximum_us\":"
              << result.scheduler_latency_maximum_us
              << ",\"queue_latency_average_us\":"
              << result.queue_latency_average_us
              << ",\"expired\":" << result.expired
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
        const Result result = options.workload == "ttl_overhead"
            ? run_ttl_overhead(options)
            : run_expiration_workload(options);
        print_result(options, result);
        return result.errors == 0U ? 0 : 1;
    } catch (const std::exception& exception) {
        std::cerr << "expiration benchmark failed: " << exception.what() << '\n';
        return 1;
    }
}

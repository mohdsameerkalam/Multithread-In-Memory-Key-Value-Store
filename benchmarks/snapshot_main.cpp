#include "memkv/build/build_info.hpp"
#include "memkv/persistence/persistent_store.hpp"

#include <sys/utsname.h>
#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <iomanip>
#include <iostream>
#include <limits>
#include <string>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

struct Options final {
    std::string workload{"snapshot_time"};
    std::size_t keys{100'000U};
    std::size_t value_size{128U};
    std::size_t operations{50'000U};
    std::size_t wal_tail{10'000U};
    std::size_t ttl_percent{25U};
    std::filesystem::path directory;
};

[[nodiscard]] bool parse_size(const std::string_view text, std::size_t& output) {
    std::uint64_t value = 0U;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() ||
        value > std::numeric_limits<std::size_t>::max()) return false;
    output = static_cast<std::size_t>(value);
    return true;
}

void help() {
    std::cout << "Usage: memkv_snapshot_benchmark [--list] [options]\n"
                 "Workloads: snapshot_time, restore_time, runtime_impact\n"
                 "Options: --workload NAME --keys N --value-size N --operations N "
                 "--wal-tail N --ttl-percent N --directory PATH\n";
}

[[nodiscard]] bool parse(const int argc, char* argv[], Options& options) {
    for (int index = 1; index < argc; ++index) {
        const std::string_view argument{argv[index]};
        if (argument == "--help") { help(); std::exit(0); }
        if (argument == "--list") {
            std::cout << "snapshot_time\nrestore_time\nruntime_impact\n";
            std::exit(0);
        }
        if (index + 1 >= argc) return false;
        const std::string_view value{argv[++index]};
        std::size_t numeric = 0U;
        if (argument == "--workload") options.workload = value;
        else if (argument == "--directory") options.directory = value;
        else if (!parse_size(value, numeric)) return false;
        else if (argument == "--keys") options.keys = numeric;
        else if (argument == "--value-size") options.value_size = numeric;
        else if (argument == "--operations") options.operations = numeric;
        else if (argument == "--wal-tail") options.wal_tail = numeric;
        else if (argument == "--ttl-percent") options.ttl_percent = numeric;
        else return false;
    }
    return (options.workload == "snapshot_time" ||
            options.workload == "restore_time" ||
            options.workload == "runtime_impact") &&
           options.keys > 0U && options.value_size > 0U &&
           options.value_size <= std::numeric_limits<std::uint32_t>::max() -
                                     memkv::persistence::snapshot_record_header_size &&
           options.operations > 0U && options.ttl_percent <= 100U;
}

[[nodiscard]] memkv::persistence::PersistentStoreOptions store_options(
    const Options& options) {
    memkv::persistence::PersistentStoreOptions result;
    result.storage.shard_count = 64U;
    result.wal.directory = options.directory / "wal";
    result.wal.flush_policy =
        memkv::persistence::FlushPolicy::every_n_operations(64U);
    result.snapshot.enabled = true;
    result.snapshot.file_path = options.directory / "state.snap";
    result.snapshot.temporary_path = options.directory / "state.tmp";
    result.snapshot.automatic_interval = std::chrono::milliseconds{0};
    result.snapshot.snapshot_on_shutdown = false;
    result.snapshot.maximum_snapshot_bytes = 8ULL * 1024ULL * 1024ULL * 1024ULL;
    result.snapshot.maximum_value_bytes = static_cast<std::uint32_t>(
        std::min<std::size_t>(options.value_size,
                              std::numeric_limits<std::uint32_t>::max()));
    return result;
}

struct Measurements final {
    double snapshot_seconds{0.0};
    double restore_seconds{0.0};
    double before_ops_per_second{0.0};
    double during_ops_per_second{0.0};
    double after_ops_per_second{0.0};
    double during_p50_us{0.0};
    double during_p95_us{0.0};
    double during_p99_us{0.0};
    std::uint64_t snapshot_bytes{0U};
    std::uint64_t records_restored{0U};
    std::uint64_t wal_records_replayed{0U};
    std::uint64_t estimated_capture_memory_bytes{0U};
    double cpu_time_seconds{0.0};
    double total_wall_seconds{0.0};
    double cpu_utilization_percent{0.0};
    double capture_lock_hold_seconds{0.0};
    std::uint64_t errors{0U};
};

void populate(memkv::persistence::PersistentStore& store,
              const Options& options) {
    const std::string value(options.value_size, 'v');
    for (std::size_t index = 0U; index < options.keys; ++index) {
        const bool with_ttl = index % 100U < options.ttl_percent;
        const auto result = with_ttl
            ? store.storage().set("key-" + std::to_string(index), value,
                                  std::chrono::hours{1})
            : store.storage().set("key-" + std::to_string(index), value);
        if (!result.has_value()) throw std::runtime_error{"dataset population failed"};
    }
}

[[nodiscard]] double percentile(std::vector<std::uint64_t> values,
                                const double quantile) {
    if (values.empty()) return 0.0;
    std::sort(values.begin(), values.end());
    const std::size_t index = static_cast<std::size_t>(
        quantile * static_cast<double>(values.size() - 1U));
    return static_cast<double>(values[index]) / 1000.0;
}

[[nodiscard]] double operation_phase(memkv::persistence::PersistentStore& store,
                                     const std::size_t operations,
                                     std::vector<std::uint64_t>* latencies = nullptr) {
    const Clock::time_point started = Clock::now();
    for (std::size_t index = 0U; index < operations; ++index) {
        const Clock::time_point operation_started = Clock::now();
        static_cast<void>(store.storage().set(
            "impact-" + std::to_string(index), "value"));
        if (latencies) {
            latencies->push_back(static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    Clock::now() - operation_started).count()));
        }
    }
    const double seconds = std::chrono::duration<double>(Clock::now() - started).count();
    return seconds > 0.0 ? static_cast<double>(operations) / seconds : 0.0;
}

[[nodiscard]] Measurements run(const Options& options) {
    Measurements measured;
    const Clock::time_point wall_started = Clock::now();
    const std::clock_t cpu_started = std::clock();
    auto opened = memkv::persistence::PersistentStore::open(store_options(options));
    if (!opened.has_value()) { measured.errors = 1U; return measured; }
    auto store = std::move(opened).value();
    populate(*store, options);
    const auto memory = store->storage().stats();
    measured.estimated_capture_memory_bytes = static_cast<std::uint64_t>(
        memory.key_bytes + memory.value_bytes +
        memory.key_count * sizeof(memkv::storage::SnapshotRecord));

    if (options.workload == "runtime_impact") {
        measured.before_ops_per_second = operation_phase(*store, options.operations);
        auto snapshot = std::async(std::launch::async, [&] {
            const Clock::time_point started = Clock::now();
            const memkv::Status status = store->trigger_snapshot();
            measured.snapshot_seconds = std::chrono::duration<double>(
                Clock::now() - started).count();
            return status;
        });
        std::vector<std::uint64_t> latencies;
        latencies.reserve(options.operations);
        measured.during_ops_per_second = operation_phase(
            *store, options.operations, &latencies);
        if (!snapshot.get().ok()) ++measured.errors;
        measured.during_p50_us = percentile(latencies, 0.50);
        measured.during_p95_us = percentile(latencies, 0.95);
        measured.during_p99_us = percentile(latencies, 0.99);
        measured.after_ops_per_second = operation_phase(*store, options.operations);
    } else {
        const Clock::time_point snapshot_started = Clock::now();
        if (!store->trigger_snapshot().ok()) ++measured.errors;
        measured.snapshot_seconds = std::chrono::duration<double>(
            Clock::now() - snapshot_started).count();
    }
    const auto snapshot_stats = store->snapshot_stats();
    measured.snapshot_bytes = snapshot_stats.bytes_published;
    measured.capture_lock_hold_seconds = static_cast<double>(
        snapshot_stats.last_capture_lock_duration_ns) / 1'000'000'000.0;
    if (options.workload == "restore_time") {
        for (std::size_t index = 0U; index < options.wal_tail; ++index) {
            if (!store->storage().set(
                    "tail-" + std::to_string(index), "tail").has_value()) {
                ++measured.errors;
            }
        }
        static_cast<void>(store->close());
        const Clock::time_point restore_started = Clock::now();
        auto recovered = memkv::persistence::PersistentStore::open(
            store_options(options));
        measured.restore_seconds = std::chrono::duration<double>(
            Clock::now() - restore_started).count();
        if (!recovered.has_value()) {
            ++measured.errors;
        } else {
            measured.records_restored = recovered.value()->recovery_report()
                                             .snapshot_records_restored;
            measured.wal_records_replayed = recovered.value()->recovery_report()
                                                .records_replayed;
        }
    } else {
        static_cast<void>(store->close());
    }
    measured.cpu_time_seconds = static_cast<double>(std::clock() - cpu_started) /
                                static_cast<double>(CLOCKS_PER_SEC);
    measured.total_wall_seconds =
        std::chrono::duration<double>(Clock::now() - wall_started).count();
    if (measured.total_wall_seconds > 0.0) {
        measured.cpu_utilization_percent =
            100.0 * measured.cpu_time_seconds / measured.total_wall_seconds;
    }
    return measured;
}

void print(const Options& options, const Measurements& result) {
    struct utsname system {};
    const bool have_system = ::uname(&system) == 0;
    std::cout << std::fixed << std::setprecision(3)
              << "{\"benchmark\":\"" << options.workload
              << "\",\"git_commit\":\"" << memkv::BuildInfo::git_commit()
              << "\",\"build_type\":\"" << memkv::BuildInfo::build_type()
              << "\",\"compiler\":\"" << memkv::BuildInfo::compiler()
              << "\",\"environment\":{\"os\":\""
              << (have_system ? system.sysname : "unknown")
              << "\",\"kernel\":\"" << (have_system ? system.release : "unknown")
              << "\",\"logical_cpus\":" << std::thread::hardware_concurrency()
              << "},\"dataset\":{\"keys\":" << options.keys
              << ",\"value_size\":" << options.value_size
              << ",\"ttl_percent\":" << options.ttl_percent
              << ",\"wal_tail\":" << options.wal_tail
              << ",\"concurrency\":1},\"results\":{\"snapshot_wall_seconds\":"
              << result.snapshot_seconds
              << ",\"restore_wall_seconds\":" << result.restore_seconds
              << ",\"cpu_time_seconds\":" << result.cpu_time_seconds
              << ",\"total_wall_seconds\":" << result.total_wall_seconds
              << ",\"process_cpu_utilization_percent\":"
              << result.cpu_utilization_percent
              << ",\"capture_lock_hold_seconds\":" << result.capture_lock_hold_seconds
              << ",\"before_ops_per_second\":" << result.before_ops_per_second
              << ",\"during_ops_per_second\":" << result.during_ops_per_second
              << ",\"after_ops_per_second\":" << result.after_ops_per_second
              << ",\"during_latency_p50_us\":" << result.during_p50_us
              << ",\"during_latency_p95_us\":" << result.during_p95_us
              << ",\"during_latency_p99_us\":" << result.during_p99_us
              << ",\"snapshot_bytes\":" << result.snapshot_bytes
              << ",\"estimated_capture_memory_bytes\":"
              << result.estimated_capture_memory_bytes
              << ",\"snapshot_records_restored\":" << result.records_restored
              << ",\"wal_records_replayed\":" << result.wal_records_replayed
              << ",\"errors\":" << result.errors << "}}\n";
}

}  // namespace

int main(const int argc, char* argv[]) {
    try {
        Options options;
        if (!parse(argc, argv, options)) {
            std::cerr << "invalid arguments; use --help\n";
            return 2;
        }
        const bool temporary = options.directory.empty();
        if (temporary) {
            options.directory = std::filesystem::temp_directory_path() /
                ("memkv-snapshot-benchmark-" + std::to_string(::getpid()));
            std::filesystem::remove_all(options.directory);
        }
        const Measurements result = run(options);
        print(options, result);
        if (temporary) std::filesystem::remove_all(options.directory);
        return result.errors == 0U ? 0 : 1;
    } catch (const std::exception& exception) {
        std::cerr << "snapshot benchmark failed: " << exception.what() << '\n';
        return 1;
    }
}

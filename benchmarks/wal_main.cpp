#include "memkv/build/build_info.hpp"
#include "memkv/persistence/persistent_store.hpp"

#include <unistd.h>

#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

namespace {

using Clock = std::chrono::steady_clock;

struct Options final {
    std::string workload{"wal_write_throughput"};
    std::size_t operations{100'000U};
    std::size_t warmup{10'000U};
    std::size_t value_size{128U};
    std::size_t flush_every{64U};
    std::filesystem::path directory;
};

[[nodiscard]] bool parse_size(const std::string_view text, std::size_t& output) {
    std::uint64_t value = 0U;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() ||
        value == 0U || value > std::numeric_limits<std::size_t>::max()) return false;
    output = static_cast<std::size_t>(value);
    return true;
}

void print_help() {
    std::cout << "Usage: memkv_wal_benchmark [--list] [options]\n"
                 "Workloads: wal_write_throughput, recovery_speed, flush_latency, "
                 "replay_throughput\n"
                 "Options: --workload NAME --operations N --warmup N --value-size N "
                 "--flush-every N --directory PATH\n";
}

[[nodiscard]] bool parse_options(const int argc, char* argv[], Options& options) {
    for (int index = 1; index < argc; ++index) {
        const std::string_view argument{argv[index]};
        if (argument == "--help") { print_help(); std::exit(0); }
        if (argument == "--list") {
            std::cout << "wal_write_throughput\nrecovery_speed\nflush_latency\n"
                         "replay_throughput\n";
            std::exit(0);
        }
        if (index + 1 >= argc) return false;
        const std::string_view value{argv[++index]};
        std::size_t parsed = 0U;
        if (argument == "--workload") options.workload = value;
        else if (argument == "--directory") options.directory = value;
        else if (!parse_size(value, parsed)) return false;
        else if (argument == "--operations") options.operations = parsed;
        else if (argument == "--warmup") options.warmup = parsed;
        else if (argument == "--value-size") options.value_size = parsed;
        else if (argument == "--flush-every") options.flush_every = parsed;
        else return false;
    }
    return options.workload == "wal_write_throughput" ||
           options.workload == "recovery_speed" ||
           options.workload == "flush_latency" ||
           options.workload == "replay_throughput";
}

struct Result final {
    double write_operations_per_second{0.0};
    double recovery_seconds{0.0};
    double replay_records_per_second{0.0};
    double flush_latency_average_us{0.0};
    std::uint64_t bytes_written{0U};
    std::uint64_t records_replayed{0U};
    std::uint64_t errors{0U};
};

[[nodiscard]] memkv::persistence::PersistentStoreOptions store_options(
    const Options& options, const std::filesystem::path& directory) {
    memkv::persistence::PersistentStoreOptions result;
    result.storage.shard_count = 64U;
    result.wal.directory = directory;
    result.wal.flush_policy = options.workload == "flush_latency"
        ? memkv::persistence::FlushPolicy::always()
        : memkv::persistence::FlushPolicy::every_n_operations(options.flush_every);
    return result;
}

[[nodiscard]] Result run(const Options& options,
                         const std::filesystem::path& directory) {
    Result result;
    auto opened = memkv::persistence::PersistentStore::open(
        store_options(options, directory));
    if (!opened.has_value()) { result.errors = 1U; return result; }
    auto store = std::move(opened).value();
    const std::string value(options.value_size, 'v');
    for (std::size_t index = 0U; index < options.warmup; ++index) {
        if (!store->storage().set("wal-warmup-" + std::to_string(index), value)
                 .has_value()) ++result.errors;
    }    const auto write_started = Clock::now();
    for (std::size_t index = 0U; index < options.operations; ++index) {
        if (!store->storage().set("wal-benchmark-" + std::to_string(index), value)
                 .has_value()) ++result.errors;
    }
    const double write_seconds = std::chrono::duration<double>(
        Clock::now() - write_started).count();
    const auto stats = store->wal_stats();
    result.bytes_written = stats.bytes_written;
    if (write_seconds > 0.0) {
        result.write_operations_per_second =
            static_cast<double>(options.operations) / write_seconds;
    }
    if (stats.sync_count > 0U) {
        result.flush_latency_average_us =
            static_cast<double>(stats.total_sync_latency_ns) /
            static_cast<double>(stats.sync_count) / 1000.0;
    }
    static_cast<void>(store->close());

    const auto recovery_started = Clock::now();
    auto recovered = memkv::persistence::PersistentStore::open(
        store_options(options, directory));
    result.recovery_seconds = std::chrono::duration<double>(
        Clock::now() - recovery_started).count();
    if (!recovered.has_value()) { ++result.errors; return result; }
    result.records_replayed = recovered.value()->recovery_report().records_replayed;
    if (result.recovery_seconds > 0.0) {
        result.replay_records_per_second =
            static_cast<double>(result.records_replayed) / result.recovery_seconds;
    }
    return result;
}

void print_result(const Options& options, const Result& result) {
    std::cout << std::fixed << std::setprecision(3)
              << "{\"benchmark\":\"" << options.workload
              << "\",\"git_commit\":\"" << memkv::BuildInfo::git_commit()
              << "\",\"build_type\":\"" << memkv::BuildInfo::build_type()
              << "\",\"config\":{\"operations\":" << options.operations
              << ",\"value_size\":" << options.value_size
              << ",\"flush_every\":" << options.flush_every
              << ",\"warmup\":" << options.warmup
              << "},\"results\":{\"write_operations_per_second\":"
              << result.write_operations_per_second
              << ",\"recovery_seconds\":" << result.recovery_seconds
              << ",\"replay_records_per_second\":"
              << result.replay_records_per_second
              << ",\"flush_latency_average_us\":"
              << result.flush_latency_average_us
              << ",\"bytes_written\":" << result.bytes_written
              << ",\"records_replayed\":" << result.records_replayed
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
        bool remove_directory = options.directory.empty();
        if (remove_directory) {
            options.directory = std::filesystem::temp_directory_path() /
                ("memkv-wal-benchmark-" + std::to_string(::getpid()));
            std::filesystem::remove_all(options.directory);
        }
        const Result result = run(options, options.directory);
        print_result(options, result);
        if (remove_directory) std::filesystem::remove_all(options.directory);
        return result.errors == 0U ? 0 : 1;
    } catch (const std::exception& exception) {
        std::cerr << "WAL benchmark failed: " << exception.what() << '\n';
        return 1;
    }
}

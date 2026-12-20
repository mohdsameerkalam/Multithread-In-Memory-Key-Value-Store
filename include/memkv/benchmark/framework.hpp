#pragma once

#include "memkv/common/result.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace memkv::benchmark {

inline constexpr std::uint32_t result_schema_version = 2U;

enum class Mode : std::uint8_t { embedded, external, microbenchmark };
enum class RunLimit : std::uint8_t { operations, duration };
enum class ArrivalModel : std::uint8_t { closed_loop, open_loop };
enum class Distribution : std::uint8_t {
    uniform,
    zipfian,
    sequential,
    hot_set,
    changing_hot_set,
};
enum class OutputFormat : std::uint8_t { json, csv };

[[nodiscard]] std::string_view to_string(Mode value) noexcept;
[[nodiscard]] std::string_view to_string(RunLimit value) noexcept;
[[nodiscard]] std::string_view to_string(ArrivalModel value) noexcept;
[[nodiscard]] std::string_view to_string(Distribution value) noexcept;
[[nodiscard]] std::string_view to_string(OutputFormat value) noexcept;

struct OperationMix final {
    std::uint32_t get_percent{50U};
    std::uint32_t set_percent{40U};
    std::uint32_t delete_percent{10U};
    std::uint32_t ttl_percent{0U};
};

struct Config final {
    Mode mode{Mode::microbenchmark};
    std::string benchmark{"storage_mixed"};
    std::string host{"127.0.0.1"};
    std::uint16_t port{6379U};
    std::size_t clients{1U};
    std::size_t workers{1U};
    std::uint64_t operations{100'000U};
    std::chrono::milliseconds duration{0};
    std::chrono::milliseconds warmup{1000};
    std::chrono::milliseconds cooldown{0};
    std::size_t key_space{10'000U};
    std::size_t key_size{16U};
    std::size_t value_size{64U};
    OperationMix mix;
    Distribution distribution{Distribution::uniform};
    double zipfian_skew{0.99};
    std::uint32_t hot_set_percent{10U};
    std::uint32_t hot_set_access_percent{90U};
    std::chrono::milliseconds hot_set_rotation{1000};
    ArrivalModel arrival_model{ArrivalModel::closed_loop};
    double rate_limit{0.0};
    std::size_t maximum_lateness_queue{4096U};
    std::size_t pipeline_depth{1U};
    bool connection_reuse{true};
    std::chrono::milliseconds request_timeout{1000};
    std::uint64_t seed{0x4D454D4B5639ULL};
    std::size_t repetitions{1U};
    bool verify{false};
    bool lock_instrumentation{false};
    bool snapshot_enabled{false};
    std::string persistence_mode{"memory_only"};
    std::string wal_flush_policy{"always"};
    std::filesystem::path data_directory;
    std::uint64_t memory_limit_bytes{0U};
    std::string eviction_policy{"none"};
    std::filesystem::path output_path;
    OutputFormat output_format{OutputFormat::json};
    std::filesystem::path report_path;
    bool overwrite{false};
    std::optional<std::int64_t> server_pid;
};

[[nodiscard]] Result<Config> parse_config(int argc, char* argv[]);
[[nodiscard]] Status validate_config(const Config& config);
[[nodiscard]] std::string help_text();
[[nodiscard]] std::string resolved_config(const Config& config);

/**
 * Fixed-space mergeable latency histogram. Values are nanoseconds. The first
 * 64 buckets are exact; larger values use 64 logarithmic sub-buckets, keeping
 * the relative quantization error below approximately 1.6%.
 */
class LatencyHistogram final {
public:
    static constexpr std::size_t exact_buckets = 64U;
    static constexpr std::size_t sub_buckets = 64U;
    static constexpr std::size_t exponent_buckets = 58U;
    static constexpr std::size_t bucket_count =
        exact_buckets + sub_buckets * exponent_buckets;

    void record(std::uint64_t nanoseconds) noexcept;
    void merge(const LatencyHistogram& other) noexcept;
    [[nodiscard]] std::uint64_t count() const noexcept { return count_; }
    [[nodiscard]] std::optional<std::uint64_t> minimum() const noexcept;
    [[nodiscard]] std::optional<std::uint64_t> maximum() const noexcept;
    [[nodiscard]] std::optional<double> mean() const noexcept;
    [[nodiscard]] std::optional<double> standard_deviation() const noexcept;
    [[nodiscard]] std::optional<std::uint64_t> percentile(double quantile) const noexcept;

private:
    [[nodiscard]] static std::size_t index_for(std::uint64_t value) noexcept;
    [[nodiscard]] static std::uint64_t upper_bound_for(std::size_t index) noexcept;

    std::array<std::uint64_t, bucket_count> buckets_{};
    std::uint64_t count_{0U};
    std::uint64_t minimum_{0U};
    std::uint64_t maximum_{0U};
    long double sum_{0.0L};
    long double sum_squares_{0.0L};
};

enum class Operation : std::uint8_t { get, set, delete_key, ttl };
[[nodiscard]] std::string_view to_string(Operation value) noexcept;

class WorkloadGenerator final {
public:
    WorkloadGenerator(const Config& config, std::size_t client_index);
    [[nodiscard]] Operation next_operation() noexcept;
    [[nodiscard]] std::size_t next_key(std::uint64_t operation_index,
                                       std::chrono::nanoseconds phase_elapsed) noexcept;
    [[nodiscard]] std::string_view key(std::size_t index) const;
    [[nodiscard]] std::string_view value(std::size_t index) const;

private:
    [[nodiscard]] std::uint64_t next_random() noexcept;
    [[nodiscard]] double next_unit() noexcept;

    const Config* config_;
    std::uint64_t state_;
    std::size_t client_index_;
    mutable std::string key_buffer_;
    mutable std::string value_buffer_;
};

struct ErrorCounts final {
    std::uint64_t connection{0U};
    std::uint64_t timeout{0U};
    std::uint64_t protocol{0U};
    std::uint64_t validation{0U};
    std::uint64_t server{0U};
    std::uint64_t internal{0U};
    [[nodiscard]] std::uint64_t total() const noexcept;
    void merge(const ErrorCounts& other) noexcept;
};

struct OperationMetrics final {
    std::uint64_t attempted{0U};
    std::uint64_t successful{0U};
    std::uint64_t bytes_sent{0U};
    std::uint64_t bytes_received{0U};
    LatencyHistogram latency;
};

struct ProcessMetrics final {
    std::optional<double> user_cpu_seconds;
    std::optional<double> system_cpu_seconds;
    std::optional<double> cpu_percent_one_core;
    std::optional<double> cpu_percent_all_cores;
    std::optional<std::uint64_t> voluntary_context_switches;
    std::optional<std::uint64_t> involuntary_context_switches;
    std::optional<std::uint64_t> rss_before_bytes;
    std::optional<std::uint64_t> rss_after_warmup_bytes;
    std::optional<std::uint64_t> rss_steady_bytes;
    std::optional<std::uint64_t> peak_rss_bytes;
    std::optional<std::uint64_t> virtual_memory_bytes;
    std::optional<std::uint64_t> peak_thread_count;
};

struct ThreadPoolMetrics final {
    std::size_t worker_count{0U};
    std::size_t queue_capacity{0U};
    std::size_t peak_queue_depth{0U};
    std::uint64_t submitted{0U};
    std::uint64_t completed{0U};
    std::uint64_t failed{0U};
    std::uint64_t rejected{0U};
    std::uint64_t total_queue_latency_ns{0U};
    double worker_utilization{0.0};
};
struct ContentionMetrics final {
    bool enabled{false};
    bool approximate{true};
    std::uint64_t storage_shared_acquisitions_contended{0U};
    std::uint64_t storage_exclusive_acquisitions_contended{0U};
};

struct RepetitionResult final {
    std::size_t repetition{0U};
    bool complete{false};
    bool verified{false};
    double measurement_seconds{0.0};
    std::uint64_t attempted{0U};
    std::uint64_t successful{0U};
    std::uint64_t failed{0U};
    std::uint64_t late_requests{0U};
    std::uint64_t dropped_requests{0U};
    std::array<OperationMetrics, 4U> operations;
    LatencyHistogram aggregate_latency;
    ErrorCounts errors;
    ProcessMetrics process;
    ProcessMetrics server_process;
    ThreadPoolMetrics thread_pool;
    ContentionMetrics contention;
    std::optional<std::uint64_t> logical_database_bytes;
    std::optional<std::uint64_t> eviction_metadata_bytes;
    std::optional<std::uint64_t> wal_buffer_bytes;
    std::vector<std::string> warnings;
};

struct Environment final {
    std::string timestamp_utc;
    std::string git_commit;
    bool git_dirty{false};
    std::string build_type;
    std::string compiler;
    std::string compiler_flags;
    std::string cpp_standard{"C++20"};
    std::string link_time_optimization;
    std::string sanitizer_status;
    std::string operating_system;
    std::string kernel;
    std::string cpu_model;
    std::uint32_t logical_cpus{0U};
    std::optional<std::uint32_t> physical_cores;
    std::optional<std::uint64_t> total_memory_bytes;
    std::string filesystem;
    std::string storage_device;
    std::optional<std::uint64_t> open_file_limit;
    std::vector<std::string> warnings;
};

struct BenchmarkResult final {
    std::uint32_t schema_version{result_schema_version};
    std::string run_id;
    bool valid{false};
    Config config;
    Environment environment;
    std::vector<RepetitionResult> repetitions;
    std::vector<std::string> errors;
    std::vector<std::string> warnings;
    std::string reproduction_command;
};

[[nodiscard]] Environment capture_environment();
[[nodiscard]] Result<BenchmarkResult> run(const Config& config,
                                          std::string reproduction_command);
[[nodiscard]] std::string to_json(const BenchmarkResult& result);
[[nodiscard]] std::string to_csv(const BenchmarkResult& result);
[[nodiscard]] std::string to_markdown(const BenchmarkResult& result,
                                      std::string_view raw_result_reference);
[[nodiscard]] Status write_atomic(const std::filesystem::path& path,
                                  std::string_view contents,
                                  bool overwrite);
void print_console_summary(const BenchmarkResult& result);

}  // namespace memkv::benchmark

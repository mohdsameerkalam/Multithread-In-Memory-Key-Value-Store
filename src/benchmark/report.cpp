#include "memkv/benchmark/framework.hpp"

#include "memkv/build/build_info.hpp"

#ifndef _WIN32
#include <sys/resource.h>
#include <sys/statfs.h>
#include <sys/utsname.h>
#include <unistd.h>
#else
#include <process.h>
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <locale>
#include <numeric>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

namespace memkv::benchmark {
namespace {

[[nodiscard]] std::string json_escape(const std::string_view value) {
    std::ostringstream output;
    for (const unsigned char character : value) {
        switch (character) {
            case '"': output << "\\\""; break;
            case '\\': output << "\\\\"; break;
            case '\b': output << "\\b"; break;
            case '\f': output << "\\f"; break;
            case '\n': output << "\\n"; break;
            case '\r': output << "\\r"; break;
            case '\t': output << "\\t"; break;
            default:
                if (character < 0x20U) {
                    output << "\\u" << std::hex << std::setw(4) << std::setfill('0')
                           << static_cast<unsigned>(character) << std::dec;
                } else {
                    output << static_cast<char>(character);
                }
        }
    }
    return output.str();
}

void quoted(std::ostream& output, const std::string_view value) {
    output << '"' << json_escape(value) << '"';
}

template <typename T>
void optional_number(std::ostream& output, const std::optional<T>& value) {
    if (value) output << *value;
    else output << "null";
}

void optional_microseconds(std::ostream& output,
                           const std::optional<std::uint64_t>& nanoseconds) {
    if (nanoseconds) output << static_cast<double>(*nanoseconds) / 1000.0;
    else output << "null";
}

void string_array(std::ostream& output, const std::vector<std::string>& values) {
    output << '[';
    for (std::size_t index = 0U; index < values.size(); ++index) {
        if (index != 0U) output << ',';
        quoted(output, values[index]);
    }
    output << ']';
}

[[nodiscard]] std::uint64_t total_bytes_sent(const RepetitionResult& repetition) {
    return std::accumulate(repetition.operations.begin(), repetition.operations.end(),
        std::uint64_t{0U}, [](const std::uint64_t total, const OperationMetrics& metric) {
            return total + metric.bytes_sent;
        });
}

[[nodiscard]] std::uint64_t total_bytes_received(const RepetitionResult& repetition) {
    return std::accumulate(repetition.operations.begin(), repetition.operations.end(),
        std::uint64_t{0U}, [](const std::uint64_t total, const OperationMetrics& metric) {
            return total + metric.bytes_received;
        });
}

void histogram_json(std::ostream& output, const LatencyHistogram& histogram) {
    output << "{\"unit\":\"microseconds\",\"samples\":" << histogram.count()
           << ",\"minimum\":";
    optional_microseconds(output, histogram.minimum());
    output << ",\"maximum\":";
    optional_microseconds(output, histogram.maximum());
    output << ",\"mean\":";
    if (const auto value = histogram.mean()) output << *value / 1000.0;
    else output << "null";
    output << ",\"standard_deviation\":";
    if (const auto value = histogram.standard_deviation()) output << *value / 1000.0;
    else output << "null";
    output << ",\"p50\":";
    optional_microseconds(output, histogram.percentile(0.50));
    output << ",\"p90\":";
    optional_microseconds(output, histogram.percentile(0.90));
    output << ",\"p95\":";
    optional_microseconds(output, histogram.percentile(0.95));
    output << ",\"p99\":";
    optional_microseconds(output, histogram.percentile(0.99));
    output << ",\"p99_9\":";
    if (histogram.count() >= 1000U) optional_microseconds(output, histogram.percentile(0.999));
    else output << "null";
    output << ",\"percentile_method\":\"nearest-rank over merged logarithmic histogram\"}";
}

void operation_json(std::ostream& output, const Operation operation,
                    const OperationMetrics& metric, const double seconds) {
    output << "{\"operation\":";
    quoted(output, to_string(operation));
    output << ",\"attempted\":" << metric.attempted
           << ",\"successful\":" << metric.successful
           << ",\"failed\":" << (metric.attempted - metric.successful)
           << ",\"successful_throughput\":{\"value\":";
    if (seconds > 0.0) output << static_cast<double>(metric.successful) / seconds;
    else output << "null";
    output << ",\"unit\":\"operations/second\"},\"bytes_sent\":{\"value\":"
           << metric.bytes_sent << ",\"unit\":\"bytes\"},\"bytes_received\":{\"value\":"
           << metric.bytes_received << ",\"unit\":\"bytes\"},\"latency\":";
    histogram_json(output, metric.latency);
    output << '}';
}

void process_metrics_json(std::ostream& output, const ProcessMetrics& metrics) {
    output << "{\"cpu\":{\"user\":{\"value\":";
    optional_number(output, metrics.user_cpu_seconds);
    output << ",\"unit\":\"seconds\"},\"system\":{\"value\":";
    optional_number(output, metrics.system_cpu_seconds);
    output << ",\"unit\":\"seconds\"},\"utilization_one_core\":{\"value\":";
    optional_number(output, metrics.cpu_percent_one_core);
    output << ",\"unit\":\"percent\"},\"utilization_all_cores\":{\"value\":";
    optional_number(output, metrics.cpu_percent_all_cores);
    output << ",\"unit\":\"percent\"},\"voluntary_context_switches\":";
    optional_number(output, metrics.voluntary_context_switches);
    output << ",\"involuntary_context_switches\":";
    optional_number(output, metrics.involuntary_context_switches);
    output << "},\"memory\":{\"rss_before\":{\"value\":";
    optional_number(output, metrics.rss_before_bytes);
    output << ",\"unit\":\"bytes\"},\"rss_after_warmup\":{\"value\":";
    optional_number(output, metrics.rss_after_warmup_bytes);
    output << ",\"unit\":\"bytes\"},\"rss_steady\":{\"value\":";
    optional_number(output, metrics.rss_steady_bytes);
    output << ",\"unit\":\"bytes\"},\"peak_rss\":{\"value\":";
    optional_number(output, metrics.peak_rss_bytes);
    output << ",\"unit\":\"bytes\"},\"virtual\":{\"value\":";
    optional_number(output, metrics.virtual_memory_bytes);
    output << ",\"unit\":\"bytes\"},\"peak_thread_count\":";
    optional_number(output, metrics.peak_thread_count);
    output << "}}";
}

[[nodiscard]] std::string trim(std::string text) {
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) {
        text.pop_back();
    }
    const std::size_t start = text.find_first_not_of(" \t");
    return start == std::string::npos ? std::string{} : text.substr(start);
}

[[nodiscard]] std::optional<std::uint64_t> memory_total() {
    std::ifstream input{"/proc/meminfo"};
    std::string name;
    std::uint64_t kilobytes = 0U;
    std::string unit;
    while (input >> name >> kilobytes >> unit) {
        if (name == "MemTotal:") return kilobytes * 1024U;
        std::string ignored;
        std::getline(input, ignored);
    }
    return std::nullopt;
}

void read_cpu(Environment& environment) {
    std::ifstream input{"/proc/cpuinfo"};
    std::string line;
    std::string physical;
    std::string core;
    std::set<std::pair<std::string, std::string>> cores;
    while (std::getline(input, line)) {
        const std::size_t separator = line.find(':');
        if (separator == std::string::npos) {
            if (!physical.empty() || !core.empty()) cores.emplace(physical, core);
            physical.clear();
            core.clear();
            continue;
        }
        const std::string name = trim(line.substr(0U, separator));
        const std::string value = trim(line.substr(separator + 1U));
        if (name == "model name" && environment.cpu_model.empty()) environment.cpu_model = value;
        else if (name == "physical id") physical = value;
        else if (name == "core id") core = value;
    }
    if (!physical.empty() || !core.empty()) cores.emplace(physical, core);
    if (!cores.empty()) environment.physical_cores = static_cast<std::uint32_t>(cores.size());
}

[[nodiscard]] std::string utc_timestamp() {
    const std::time_t now = std::time(nullptr);
    std::tm broken_down{};
#ifdef _WIN32
    if (::gmtime_s(&broken_down, &now) != 0) return "unavailable";
#else
    if (::gmtime_r(&now, &broken_down) == nullptr) return "unavailable";
#endif
    std::ostringstream output;
    output << std::put_time(&broken_down, "%Y-%m-%dT%H:%M:%SZ");
    return output.str();
}

struct Series final {
    std::optional<double> minimum;
    std::optional<double> median;
    std::optional<double> maximum;
    std::optional<double> mean;
    std::optional<double> standard_deviation;
};

[[nodiscard]] Series summarize(std::vector<double> values) {
    Series result;
    if (values.empty()) return result;
    std::sort(values.begin(), values.end());
    result.minimum = values.front();
    result.maximum = values.back();
    const std::size_t middle = values.size() / 2U;
    result.median = values.size() % 2U == 0U
        ? (values[middle - 1U] + values[middle]) / 2.0
        : values[middle];
    const double sum = std::accumulate(values.begin(), values.end(), 0.0);
    result.mean = sum / static_cast<double>(values.size());
    double squares = 0.0;
    for (const double value : values) squares += (value - *result.mean) * (value - *result.mean);
    result.standard_deviation = std::sqrt(squares / static_cast<double>(values.size()));
    return result;
}

void series_json(std::ostream& output, const Series& series,
                 const std::string_view unit) {
    output << "{\"unit\":";
    quoted(output, unit);
    output << ",\"minimum\":";
    optional_number(output, series.minimum);
    output << ",\"median\":";
    optional_number(output, series.median);
    output << ",\"maximum\":";
    optional_number(output, series.maximum);
    output << ",\"mean\":";
    optional_number(output, series.mean);
    output << ",\"standard_deviation\":";
    optional_number(output, series.standard_deviation);
    output << '}';
}

}  // namespace

Environment capture_environment() {
    Environment result;
    result.timestamp_utc = utc_timestamp();
    result.git_commit = std::string{BuildInfo::git_commit()};
#ifdef MEMKV_GIT_DIRTY
    result.git_dirty = std::string_view{MEMKV_GIT_DIRTY} == "true";
#endif
    result.build_type = std::string{BuildInfo::build_type()};
    result.compiler = std::string{BuildInfo::compiler()};
    result.compiler_flags = std::string{BuildInfo::compiler_flags()};
    result.link_time_optimization = std::string{BuildInfo::link_time_optimization()};
    result.sanitizer_status = std::string{BuildInfo::sanitizer_status()};
    result.logical_cpus = std::thread::hardware_concurrency();
    result.total_memory_bytes = memory_total();
#ifndef _WIN32
    struct utsname system {};
    if (::uname(&system) == 0) {
        result.operating_system = system.sysname;
        result.kernel = system.release;
    } else {
        result.operating_system = "unavailable";
        result.kernel = "unavailable";
    }
#else
    result.operating_system = "Windows (local validation only)";
    result.kernel = "unavailable";
#endif
    read_cpu(result);
    if (result.cpu_model.empty()) result.cpu_model = "unavailable";
#ifndef _WIN32
    struct statfs filesystem {};
    if (::statfs(".", &filesystem) == 0) {
        std::ostringstream type;
        type << "linux-f_type:0x" << std::hex << filesystem.f_type;
        result.filesystem = type.str();
    } else {
        result.filesystem = "unavailable";
    }
#else
    result.filesystem = "unavailable";
#endif
    result.storage_device = "unavailable";
#ifndef _WIN32
    rlimit descriptor_limit{};
    if (::getrlimit(RLIMIT_NOFILE, &descriptor_limit) == 0 &&
        descriptor_limit.rlim_cur != RLIM_INFINITY) {
        result.open_file_limit = static_cast<std::uint64_t>(descriptor_limit.rlim_cur);
    }
#endif
    if (result.build_type != "Release" && result.build_type != "RelWithDebInfo") {
        result.warnings.push_back("non-release build: performance results may be misleading");
    }
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    result.warnings.push_back("sanitizer build: do not use results as production performance claims");
#endif
    result.warnings.push_back(
        "CPU frequency scaling and thermal throttling were not detectable by the portable monitor");
    return result;
}

std::string to_json(const BenchmarkResult& result) {
    std::ostringstream output;
    output.imbue(std::locale::classic());
    output << std::setprecision(9) << "{\"schema_version\":" << result.schema_version
           << ",\"run_id\":";
    quoted(output, result.run_id);
    output << ",\"valid\":" << std::boolalpha << result.valid
           << ",\"benchmark\":";
    quoted(output, result.config.benchmark);
    output << ",\"classification\":";
    quoted(output, result.config.mode == Mode::microbenchmark ? "microbenchmark" :
                   (result.config.mode == Mode::embedded ? "embedded_pipeline" : "end_to_end"));
    output << ",\"environment\":{\"timestamp_utc\":";
    quoted(output, result.environment.timestamp_utc);
    output << ",\"git_commit\":";
    quoted(output, result.environment.git_commit);
    output << ",\"git_dirty\":" << result.environment.git_dirty
           << ",\"build_type\":";
    quoted(output, result.environment.build_type);
    output << ",\"compiler\":";
    quoted(output, result.environment.compiler);
    output << ",\"compiler_flags\":";
    quoted(output, result.environment.compiler_flags);
    output << ",\"cpp_standard\":\"C++20\",\"link_time_optimization\":";
    quoted(output, result.environment.link_time_optimization);
    output << ",\"sanitizer_status\":";
    quoted(output, result.environment.sanitizer_status);
    output << ",\"operating_system\":";
    quoted(output, result.environment.operating_system);
    output << ",\"kernel\":";
    quoted(output, result.environment.kernel);
    output << ",\"cpu_model\":";
    quoted(output, result.environment.cpu_model);
    output << ",\"logical_cpus\":" << result.environment.logical_cpus
           << ",\"physical_cores\":";
    optional_number(output, result.environment.physical_cores);
    output << ",\"total_memory\":{\"value\":";
    optional_number(output, result.environment.total_memory_bytes);
    output << ",\"unit\":\"bytes\"},\"filesystem\":";
    quoted(output, result.environment.filesystem);
    output << ",\"storage_device\":";
    quoted(output, result.environment.storage_device);
    output << ",\"open_file_limit\":";
    optional_number(output, result.environment.open_file_limit);
    output << ",\"warnings\":";
    string_array(output, result.environment.warnings);
    output << "},\"config\":{\"mode\":";
    quoted(output, to_string(result.config.mode));
    output << ",\"run_limit\":";
    quoted(output, result.config.duration.count() > 0 ? "duration" : "operations");
    output << ",\"host\":";
    quoted(output, result.config.host);
    output << ",\"port\":" << result.config.port
           << ",\"server_pid\":";
    optional_number(output, result.config.server_pid);
    output << ",\"clients\":" << result.config.clients
           << ",\"workers\":" << result.config.workers
           << ",\"operations\":" << result.config.operations
           << ",\"duration\":{\"value\":" << result.config.duration.count()
           << ",\"unit\":\"milliseconds\"},\"warmup\":{\"value\":"
           << result.config.warmup.count() << ",\"unit\":\"milliseconds\"}"
           << ",\"cooldown\":{\"value\":" << result.config.cooldown.count()
           << ",\"unit\":\"milliseconds\"},\"key_space\":"
           << result.config.key_space << ",\"key_size\":{\"value\":"
           << result.config.key_size << ",\"unit\":\"bytes\"},\"value_size\":{\"value\":"
           << result.config.value_size << ",\"unit\":\"bytes\"},\"operation_mix_percent\":{"
           << "\"get\":" << result.config.mix.get_percent
           << ",\"set\":" << result.config.mix.set_percent
           << ",\"delete\":" << result.config.mix.delete_percent
           << ",\"ttl\":" << result.config.mix.ttl_percent << "},\"distribution\":";
    quoted(output, to_string(result.config.distribution));
    output << ",\"zipfian_skew\":" << result.config.zipfian_skew
           << ",\"hot_set_percent\":" << result.config.hot_set_percent
           << ",\"hot_set_access_percent\":" << result.config.hot_set_access_percent
           << ",\"arrival_model\":";
    quoted(output, to_string(result.config.arrival_model));
    output << ",\"rate_limit\":{\"value\":";
    if (result.config.rate_limit > 0.0) output << result.config.rate_limit;
    else output << "null";
    output << ",\"unit\":\"operations/second\"},\"pipeline_depth\":"
           << result.config.pipeline_depth << ",\"connection_reuse\":"
           << result.config.connection_reuse << ",\"request_timeout\":{\"value\":"
           << result.config.request_timeout.count() << ",\"unit\":\"milliseconds\"}"
           << ",\"seed\":" << result.config.seed
           << ",\"repetitions\":" << result.config.repetitions
           << ",\"verification\":" << result.config.verify
           << ",\"persistence_mode\":";
    quoted(output, result.config.persistence_mode);
    output << ",\"wal_flush_policy\":";
    quoted(output, result.config.wal_flush_policy);
    output << ",\"snapshot_enabled\":" << result.config.snapshot_enabled
           << ",\"memory_limit\":{\"value\":";
    if (result.config.memory_limit_bytes > 0U) output << result.config.memory_limit_bytes;
    else output << "null";
    output << ",\"unit\":\"bytes\"},\"eviction_policy\":";
    quoted(output, result.config.eviction_policy);
    output << "},\"repetitions\":[";

    LatencyHistogram merged;
    std::vector<double> throughputs;
    std::uint64_t total_successful = 0U;
    double total_seconds = 0.0;
    for (std::size_t index = 0U; index < result.repetitions.size(); ++index) {
        const RepetitionResult& repetition = result.repetitions[index];
        if (index != 0U) output << ',';
        merged.merge(repetition.aggregate_latency);
        total_successful += repetition.successful;
        total_seconds += repetition.measurement_seconds;
        if (repetition.measurement_seconds > 0.0) {
            throughputs.push_back(static_cast<double>(repetition.successful) /
                                  repetition.measurement_seconds);
        }
        output << "{\"repetition\":" << repetition.repetition
               << ",\"complete\":" << repetition.complete
               << ",\"verified\":" << repetition.verified
               << ",\"measurement_duration\":{\"value\":"
               << repetition.measurement_seconds << ",\"unit\":\"seconds\"}"
               << ",\"load\":{\"attempted\":" << repetition.attempted
               << ",\"server_accepted\":";
        if (result.config.mode == Mode::external) output << "null";
        else output << repetition.attempted;
        output << ",\"successful\":" << repetition.successful
               << ",\"failed\":" << repetition.failed
               << ",\"late\":" << repetition.late_requests
               << ",\"dropped\":" << repetition.dropped_requests << "}"
               << ",\"throughput\":{\"successful\":{\"value\":";
        if (repetition.measurement_seconds > 0.0) {
            output << static_cast<double>(repetition.successful) / repetition.measurement_seconds;
        } else output << "null";
        output << ",\"unit\":\"operations/second\"},\"attempted\":{\"value\":";
        if (repetition.measurement_seconds > 0.0) {
            output << static_cast<double>(repetition.attempted) / repetition.measurement_seconds;
        } else output << "null";
        output << ",\"unit\":\"operations/second\"},\"failed\":{\"value\":";
        if (repetition.measurement_seconds > 0.0) {
            output << static_cast<double>(repetition.failed) / repetition.measurement_seconds;
        } else output << "null";
        output << ",\"unit\":\"operations/second\"},\"bytes_sent\":{\"value\":";
        if (repetition.measurement_seconds > 0.0) {
            output << static_cast<double>(total_bytes_sent(repetition)) /
                      repetition.measurement_seconds;
        } else output << "null";
        output << ",\"unit\":\"bytes/second\"},\"bytes_received\":{\"value\":";
        if (repetition.measurement_seconds > 0.0) {
            output << static_cast<double>(total_bytes_received(repetition)) /
                      repetition.measurement_seconds;
        } else output << "null";
        output << ",\"unit\":\"bytes/second\"}},\"latency\":";
        histogram_json(output, repetition.aggregate_latency);
        output << ",\"operations\":[";
        for (std::size_t operation = 0U; operation < repetition.operations.size(); ++operation) {
            if (operation != 0U) output << ',';
            operation_json(output, static_cast<Operation>(operation),
                           repetition.operations[operation], repetition.measurement_seconds);
        }
        output << "],\"cpu\":{\"user\":{\"value\":";
        optional_number(output, repetition.process.user_cpu_seconds);
        output << ",\"unit\":\"seconds\"},\"system\":{\"value\":";
        optional_number(output, repetition.process.system_cpu_seconds);
        output << ",\"unit\":\"seconds\"},\"utilization_one_core\":{\"value\":";
        optional_number(output, repetition.process.cpu_percent_one_core);
        output << ",\"unit\":\"percent\"},\"utilization_all_cores\":{\"value\":";
        optional_number(output, repetition.process.cpu_percent_all_cores);
        output << ",\"unit\":\"percent\"},\"voluntary_context_switches\":";
        optional_number(output, repetition.process.voluntary_context_switches);
        output << ",\"involuntary_context_switches\":";
        optional_number(output, repetition.process.involuntary_context_switches);
        output << "},\"memory\":{\"rss_before\":{\"value\":";
        optional_number(output, repetition.process.rss_before_bytes);
        output << ",\"unit\":\"bytes\"},\"rss_after_warmup\":{\"value\":";
        optional_number(output, repetition.process.rss_after_warmup_bytes);
        output << ",\"unit\":\"bytes\"},\"rss_steady\":{\"value\":";
        optional_number(output, repetition.process.rss_steady_bytes);
        output << ",\"unit\":\"bytes\"},\"peak_rss\":{\"value\":";
        optional_number(output, repetition.process.peak_rss_bytes);
        output << ",\"unit\":\"bytes\"},\"virtual\":{\"value\":";
        optional_number(output, repetition.process.virtual_memory_bytes);
        output << ",\"unit\":\"bytes\"},\"logical_database\":{\"value\":";
        optional_number(output, repetition.logical_database_bytes);
        output << ",\"unit\":\"bytes\"},\"eviction_metadata\":{\"value\":";
        optional_number(output, repetition.eviction_metadata_bytes);
        output << ",\"unit\":\"bytes\"},\"wal_buffer\":{\"value\":";
        optional_number(output, repetition.wal_buffer_bytes);
        output << ",\"unit\":\"bytes\"},\"peak_thread_count\":";
        optional_number(output, repetition.process.peak_thread_count);
        output << "},\"server_process\":";
        process_metrics_json(output, repetition.server_process);
        output << ",\"thread_pool\":{\"worker_count\":"
               << repetition.thread_pool.worker_count
               << ",\"queue_capacity\":" << repetition.thread_pool.queue_capacity
               << ",\"peak_queue_depth\":" << repetition.thread_pool.peak_queue_depth
               << ",\"submitted\":" << repetition.thread_pool.submitted
               << ",\"completed\":" << repetition.thread_pool.completed
               << ",\"failed\":" << repetition.thread_pool.failed
               << ",\"rejected\":" << repetition.thread_pool.rejected
               << ",\"total_queue_latency\":{\"value\":"
               << repetition.thread_pool.total_queue_latency_ns
               << ",\"unit\":\"nanoseconds\"},\"worker_utilization\":{\"value\":"
               << repetition.thread_pool.worker_utilization
               << ",\"unit\":\"ratio\"}},\"contention\":{\"enabled\":"
               << repetition.contention.enabled
               << ",\"approximate\":" << repetition.contention.approximate
               << ",\"storage_shared_contended_acquisitions\":"
               << repetition.contention.storage_shared_acquisitions_contended
               << ",\"storage_exclusive_contended_acquisitions\":"
               << repetition.contention.storage_exclusive_acquisitions_contended
               << "},\"errors\":{\"connection\":" << repetition.errors.connection
               << ",\"timeout\":" << repetition.errors.timeout
               << ",\"protocol\":" << repetition.errors.protocol
               << ",\"validation\":" << repetition.errors.validation
               << ",\"server\":" << repetition.errors.server
               << ",\"internal\":" << repetition.errors.internal
               << "},\"warnings\":";
        string_array(output, repetition.warnings);
        output << '}';
    }
    output << "],\"aggregate\":{\"successful_total\":" << total_successful
           << ",\"measurement_seconds_total\":" << total_seconds
           << ",\"total_work_throughput\":{\"value\":";
    if (total_seconds > 0.0) output << static_cast<double>(total_successful) / total_seconds;
    else output << "null";
    output << ",\"unit\":\"operations/second\"},\"repetition_throughput\":";
    series_json(output, summarize(throughputs), "operations/second");
    output << ",\"merged_latency\":";
    histogram_json(output, merged);
    output << "},\"errors\":";
    string_array(output, result.errors);
    output << ",\"warnings\":";
    string_array(output, result.warnings);
    output << ",\"reproduction_command\":";
    quoted(output, result.reproduction_command);
    output << '}';
    return output.str();
}

std::string to_csv(const BenchmarkResult& result) {
    std::ostringstream output;
    output.imbue(std::locale::classic());
    output << "schema_version,run_id,benchmark,mode,repetition,valid,complete,seed,clients,workers,"
              "attempted,successful,failed,duration_seconds,throughput_ops_per_second,"
              "latency_samples,p50_us,p90_us,p95_us,p99_us,p999_us,cpu_one_core_percent,"
              "peak_rss_bytes,logical_database_bytes\n";
    for (const RepetitionResult& repetition : result.repetitions) {
        output << result.schema_version << ',' << result.run_id << ','
               << result.config.benchmark << ',' << to_string(result.config.mode) << ','
               << repetition.repetition << ',' << std::boolalpha << result.valid << ','
               << repetition.complete << ',' << result.config.seed << ','
               << result.config.clients << ',' << result.config.workers << ','
               << repetition.attempted << ',' << repetition.successful << ','
               << repetition.failed << ',' << repetition.measurement_seconds << ',';
        if (repetition.measurement_seconds > 0.0) {
            output << static_cast<double>(repetition.successful) / repetition.measurement_seconds;
        }
        output << ',' << repetition.aggregate_latency.count() << ',';
        const std::array<double, 5U> percentiles{0.50, 0.90, 0.95, 0.99, 0.999};
        for (std::size_t index = 0U; index < percentiles.size(); ++index) {
            if (index == 4U && repetition.aggregate_latency.count() < 1000U) {
                output << ',';
                continue;
            }
            if (const auto value = repetition.aggregate_latency.percentile(percentiles[index])) {
                output << static_cast<double>(*value) / 1000.0;
            }
            output << ',';
        }
        if (repetition.process.cpu_percent_one_core) output << *repetition.process.cpu_percent_one_core;
        output << ',';
        if (repetition.process.peak_rss_bytes) output << *repetition.process.peak_rss_bytes;
        output << ',';
        if (repetition.logical_database_bytes) output << *repetition.logical_database_bytes;
        output << '\n';
    }
    return output.str();
}

std::string to_markdown(const BenchmarkResult& result,
                        const std::string_view raw_result_reference) {
    std::ostringstream output;
    output.imbue(std::locale::classic());
    output << "# MemKV benchmark report\n\n"
           << "Status: **" << (result.valid ? "valid" : "invalid or incomplete") << "**  \n"
           << "Run ID: `" << result.run_id << "`  \n"
           << "Raw results: `" << raw_result_reference << "`\n\n"
           << "## Executive summary\n\n"
           << "This report contains only measurements recorded by the benchmark run. "
              "Unavailable metrics are shown as unavailable; no values were inferred.\n\n"
           << "## Environment\n\n"
           << "- Timestamp: " << result.environment.timestamp_utc << "\n"
           << "- Git: " << result.environment.git_commit
           << (result.environment.git_dirty ? " (dirty)" : " (clean at configure time)") << "\n"
           << "- Build: " << result.environment.build_type << "\n"
           << "- Compiler: " << result.environment.compiler << "\n"
           << "- Compiler flags: " << result.environment.compiler_flags << "\n"
           << "- LTO: " << result.environment.link_time_optimization << "\n"
           << "- Sanitizers: " << result.environment.sanitizer_status << "\n"
           << "- OS/kernel: " << result.environment.operating_system << " / "
           << result.environment.kernel << "\n"
           << "- CPU: " << result.environment.cpu_model << "\n"
           << "- Logical CPUs: " << result.environment.logical_cpus << "\n"
           << "- Physical cores: "
           << (result.environment.physical_cores
               ? std::to_string(*result.environment.physical_cores) : "unavailable") << "\n"
           << "- Total memory bytes: "
           << (result.environment.total_memory_bytes
               ? std::to_string(*result.environment.total_memory_bytes) : "unavailable") << "\n"
           << "- Filesystem: " << result.environment.filesystem << "\n"
           << "- Storage device: " << result.environment.storage_device << "\n"
           << "- Open-file limit: "
           << (result.environment.open_file_limit
               ? std::to_string(*result.environment.open_file_limit) : "unavailable") << "\n\n"
           << "## Methodology and workload\n\n"
           << "- Classification: "
           << (result.config.mode == Mode::microbenchmark ? "microbenchmark" :
               (result.config.mode == Mode::embedded ? "embedded pipeline" : "end-to-end"))
           << "\n- Mode: " << to_string(result.config.mode)
           << "\n- Arrival model: " << to_string(result.config.arrival_model)
           << "\n- Distribution: " << to_string(result.config.distribution)
           << "\n- Clients/workers: " << result.config.clients << " / " << result.config.workers
           << "\n- Run limit: "
           << (result.config.duration.count() > 0 ? "duration" : "operations")
           << "\n- Operations/duration: " << result.config.operations << " / "
           << result.config.duration.count() << " ms"
           << "\n- Warm-up: " << result.config.warmup.count() << " ms (excluded)"
           << "\n- Key space/key bytes/value bytes: " << result.config.key_space << " / "
           << result.config.key_size << " / " << result.config.value_size
           << "\n- GET/SET/DELETE/TTL percent: " << result.config.mix.get_percent << " / "
           << result.config.mix.set_percent << " / " << result.config.mix.delete_percent
           << " / " << result.config.mix.ttl_percent
           << "\n- Persistence/WAL/snapshot: " << result.config.persistence_mode << " / "
           << result.config.wal_flush_policy << " / " << result.config.snapshot_enabled
           << "\n- Seed: " << result.config.seed << "\n\n"
           << "Latency uses `steady_clock`. Client histograms are merged before percentiles. "
              "P99.9 is omitted below 1,000 samples. Closed-loop results are not corrected "
              "for coordinated omission.\n\n"
           << "## Throughput and latency\n\n"
           << "| Repetition | Complete | Success | Failure | ops/s | P50 us | P95 us | P99 us |\n"
           << "|---:|:---:|---:|---:|---:|---:|---:|---:|\n";
    for (const RepetitionResult& repetition : result.repetitions) {
        const auto metric = [&](const double percentile) -> std::string {
            const auto value = repetition.aggregate_latency.percentile(percentile);
            if (!value) return "unavailable";
            std::ostringstream number;
            number << std::fixed << std::setprecision(3)
                   << static_cast<double>(*value) / 1000.0;
            return number.str();
        };
        output << '|' << repetition.repetition << '|' << (repetition.complete ? "yes" : "no")
               << '|' << repetition.successful << '|' << repetition.failed << '|';
        if (repetition.measurement_seconds > 0.0) {
            output << std::fixed << std::setprecision(3)
                   << static_cast<double>(repetition.successful) / repetition.measurement_seconds;
        } else output << "unavailable";
        output << '|' << metric(0.50) << '|' << metric(0.95) << '|' << metric(0.99) << "|\n";
    }
    output << "\n## Scalability\n\n"
           << "This result contains the measured client count " << result.config.clients
           << ". A saturation point requires compatible result files from a client-count "
              "sweep; none is inferred from this single configuration.\n";

    const auto optional_text = [](const auto& value) -> std::string {
        if (!value) return "unavailable";
        std::ostringstream text;
        text.imbue(std::locale::classic());
        text << std::fixed << std::setprecision(3) << *value;
        return text.str();
    };
    output << "\n## CPU, memory, and lock contention\n\n"
           << "| Repetition | Client CPU % core | Server CPU % core | Peak RSS bytes | "
              "Logical DB bytes | Shared contention | Exclusive contention |\n"
           << "|---:|---:|---:|---:|---:|---:|---:|\n";
    for (const RepetitionResult& repetition : result.repetitions) {
        output << '|' << repetition.repetition
               << '|' << optional_text(repetition.process.cpu_percent_one_core)
               << '|' << optional_text(repetition.server_process.cpu_percent_one_core)
               << '|' << optional_text(repetition.process.peak_rss_bytes)
               << '|' << optional_text(repetition.logical_database_bytes) << '|';
        if (repetition.contention.enabled) {
            output << repetition.contention.storage_shared_acquisitions_contended
                   << '|' << repetition.contention.storage_exclusive_acquisitions_contended;
        } else {
            output << "unavailable|unavailable";
        }
        output << "|\n";
    }
    output << "\n"
           << "Process RSS is an OS/allocator observation and is distinct from deterministic "
              "logical database accounting. Contention counts are approximate failed try-lock "
              "probes; wait and hold time require external `perf lock`/eBPF profiling.\n\n"
           << "## Persistence, snapshot, and eviction\n\n"
           << "Scenario-specific measurements are present only when the selected benchmark "
              "exercised those systems. Missing measurements are not treated as zero.\n\n"
           << "## Errors and anomalies\n\n";
    if (result.errors.empty() && result.warnings.empty()) output << "None recorded.\n";
    for (const std::string& error : result.errors) output << "- Error: " << error << '\n';
    for (const std::string& warning : result.warnings) output << "- Warning: " << warning << '\n';
    for (const RepetitionResult& repetition : result.repetitions) {
        if (repetition.errors.total() != 0U) {
            output << "- Repetition " << repetition.repetition
                   << " errors (connection/timeout/protocol/validation/server/internal): "
                   << repetition.errors.connection << '/' << repetition.errors.timeout << '/'
                   << repetition.errors.protocol << '/' << repetition.errors.validation << '/'
                   << repetition.errors.server << '/' << repetition.errors.internal << '\n';
        }
        for (const std::string& warning : repetition.warnings) {
            output << "- Repetition " << repetition.repetition << ": " << warning << '\n';
        }
    }
    output << "\n## Limitations\n\n"
           << "Embedded mode does not include the production epoll reactor because the current "
              "Milestone 2 server is a raw-byte sink without response output. External mode is "
              "the full TCP protocol path and fails explicitly against an incompatible server. "
              "Storage device type, CPU governor, NUMA placement, filesystem cache warmth, and "
              "thermal throttling are not inferred.\n\n"
           << "## Reproduction\n\n```text\n" << result.reproduction_command << "\n```\n";
    return output.str();
}

Status write_atomic(const std::filesystem::path& path,
                    const std::string_view contents,
                    const bool overwrite) {
    if (path.empty() || path.filename().empty()) {
        return Status::error(ErrorCode::invalid_argument,
                             "benchmark report: output path must name a file");
    }
    std::error_code error;
    if (!overwrite && std::filesystem::exists(path, error)) {
        return Status::error(ErrorCode::io_error,
                             "benchmark report: refusing to overwrite existing file");
    }
    const std::filesystem::path parent = path.has_parent_path() ? path.parent_path() : ".";
    if (!std::filesystem::exists(parent, error) || error) {
        return Status::error(ErrorCode::io_error,
                             "benchmark report: output directory does not exist");
    }
    const std::filesystem::path temporary = path.string() + ".tmp." +
                                            std::to_string(
#ifdef _WIN32
                                                ::_getpid()
#else
                                                ::getpid()
#endif
                                            );
    if (std::filesystem::exists(temporary, error)) {
        return Status::error(ErrorCode::io_error,
                             "benchmark report: temporary output already exists");
    }
    {
        std::ofstream output{temporary, std::ios::binary | std::ios::trunc};
        output.imbue(std::locale::classic());
        output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
        output.flush();
        if (!output) {
            std::filesystem::remove(temporary, error);
            return Status::error(ErrorCode::io_error,
                                 "benchmark report: failed to write temporary output");
        }
    }
    if (overwrite) std::filesystem::remove(path, error);
    error.clear();
    std::filesystem::rename(temporary, path, error);
    if (error) {
        std::error_code cleanup;
        std::filesystem::remove(temporary, cleanup);
        return Status::error(ErrorCode::io_error,
                             "benchmark report: atomic rename failed: " + error.message());
    }
    return Status::success();
}

void print_console_summary(const BenchmarkResult& result) {
    std::cerr << "Benchmark: " << result.config.benchmark
              << " (" << to_string(result.config.mode) << ")\n"
              << "Validation: " << (result.valid ? "valid" : "invalid/incomplete") << '\n';
    for (const RepetitionResult& repetition : result.repetitions) {
        std::cerr << "  repetition " << repetition.repetition
                  << ": successful=" << repetition.successful
                  << " failed=" << repetition.failed << " throughput=";
        if (repetition.measurement_seconds > 0.0) {
            std::cerr << std::fixed << std::setprecision(3)
                      << static_cast<double>(repetition.successful) /
                             repetition.measurement_seconds << " ops/s";
        } else {
            std::cerr << "not available";
        }
        std::cerr << " p50=";
        if (const auto value = repetition.aggregate_latency.percentile(0.50)) {
            std::cerr << static_cast<double>(*value) / 1000.0 << " us";
        } else std::cerr << "not available";
        std::cerr << " p99=";
        if (const auto value = repetition.aggregate_latency.percentile(0.99)) {
            std::cerr << static_cast<double>(*value) / 1000.0 << " us";
        } else std::cerr << "not available";
        std::cerr << " duration=" << repetition.measurement_seconds << " s cpu=";
        if (repetition.process.cpu_percent_one_core) {
            std::cerr << *repetition.process.cpu_percent_one_core << "% core";
        } else {
            std::cerr << "not available";
        }
        std::cerr << " peak_rss=";
        if (repetition.process.peak_rss_bytes) {
            std::cerr << *repetition.process.peak_rss_bytes << " bytes";
        } else {
            std::cerr << "not available";
        }
        if (repetition.contention.enabled) {
            std::cerr << " lock_contention(shared/exclusive)="
                      << repetition.contention.storage_shared_acquisitions_contended
                      << '/'
                      << repetition.contention.storage_exclusive_acquisitions_contended;
        } else {
            std::cerr << " lock_contention=disabled";
        }
        std::cerr << '\n';
    }
}

}  // namespace memkv::benchmark

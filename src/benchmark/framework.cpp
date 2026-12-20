#include "memkv/benchmark/framework.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <iomanip>
#include <limits>
#include <sstream>
#include <system_error>

namespace memkv::benchmark {
namespace {

template <typename T>
[[nodiscard]] bool parse_integer(const std::string_view text, T& output) {
    T value{};
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size()) return false;
    output = value;
    return true;
}

[[nodiscard]] bool parse_double(const std::string_view text, double& output) {
    double value = 0.0;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size() ||
        !std::isfinite(value)) {
        return false;
    }
    output = value;
    return true;
}

[[nodiscard]] std::optional<bool> parse_bool(const std::string_view value) {
    if (value == "true" || value == "1" || value == "yes") return true;
    if (value == "false" || value == "0" || value == "no") return false;
    return std::nullopt;
}

[[nodiscard]] Result<Config> invalid(std::string message) {
    return Result<Config>::failure(ErrorCode::invalid_argument, std::move(message));
}

[[nodiscard]] std::string padded(std::string prefix,
                                 const std::size_t desired,
                                 const char fill) {
    if (prefix.size() < desired) prefix.append(desired - prefix.size(), fill);
    if (prefix.size() > desired) prefix.resize(desired);
    return prefix;
}

}  // namespace

std::string_view to_string(const Mode value) noexcept {
    switch (value) {
        case Mode::embedded: return "embedded";
        case Mode::external: return "external";
        case Mode::microbenchmark: return "microbenchmark";
    }
    return "microbenchmark";
}

std::string_view to_string(const RunLimit value) noexcept {
    return value == RunLimit::duration ? "duration" : "operations";
}

std::string_view to_string(const ArrivalModel value) noexcept {
    return value == ArrivalModel::open_loop ? "open_loop" : "closed_loop";
}

std::string_view to_string(const Distribution value) noexcept {
    switch (value) {
        case Distribution::uniform: return "uniform";
        case Distribution::zipfian: return "zipfian";
        case Distribution::sequential: return "sequential";
        case Distribution::hot_set: return "hot_set";
        case Distribution::changing_hot_set: return "changing_hot_set";
    }
    return "uniform";
}

std::string_view to_string(const OutputFormat value) noexcept {
    return value == OutputFormat::csv ? "csv" : "json";
}

std::string_view to_string(const Operation value) noexcept {
    switch (value) {
        case Operation::get: return "GET";
        case Operation::set: return "SET";
        case Operation::delete_key: return "DELETE";
        case Operation::ttl: return "TTL";
    }
    return "GET";
}

std::string help_text() {
    return
        "Usage: memkv_benchmark [options]\n"
        "\nModes and workload:\n"
        "  --mode microbenchmark|embedded|external\n"
        "  --benchmark storage_mixed|storage_get|storage_set|storage_delete|ttl|\n"
        "              eviction|wal_append|wal_replay|snapshot_create|snapshot_restore\n"
        "  --host HOST --port N             external server address\n"
        "\nLoad:\n"
        "  --clients N --workers N --operations N --duration-ms N\n"
        "  --warmup-ms N --cooldown-ms N --repetitions N\n"
        "  --keys N --key-size N --value-size N\n"
        "  --get-percent N --set-percent N --delete-percent N --ttl-percent N\n"
        "  --distribution uniform|zipfian|sequential|hot-set|changing-hot-set\n"
        "  --zipfian-skew F --hot-set-percent N --hot-set-access-percent N\n"
        "  --hot-set-rotation-ms N --seed N\n"
        "  --arrival closed-loop|open-loop --rate-limit OPS_PER_SECOND\n"
        "  --maximum-lateness-queue N\n"
        "  --pipeline-depth N --connection-reuse BOOL --timeout-ms N\n"
        "\nPersistence and memory:\n"
        "  --persistence memory-only|wal --wal-flush always|every-n|every-ms\n"
        "  --snapshot-enabled BOOL --data-directory PATH\n"
        "  --memory-limit N --eviction none|lru|lfu\n"
        "\nMeasurement and output:\n"
        "  --verify BOOL --lock-instrumentation BOOL --server-pid PID\n"
        "  --output PATH --format json|csv --report PATH --overwrite BOOL\n"
        "  --list --schema --help\n"
        "\nA non-zero --duration-ms selects fixed-duration mode; otherwise the exact\n"
        "operation budget is divided across clients. Request generation is outside\n"
        "the timed operation after deterministic key/value materialization.\n";
}

Result<Config> parse_config(const int argc, char* argv[]) {
    Config config;
    for (int index = 1; index < argc; ++index) {
        const std::string_view argument{argv[index]};
        if (argument == "--help" || argument == "--list" || argument == "--schema") {
            continue;
        }
        if (index + 1 >= argc) return invalid("benchmark: missing value for " + std::string{argument});
        const std::string_view value{argv[++index]};
        std::uint64_t unsigned_value = 0U;
        if (argument == "--mode") {
            if (value == "embedded") config.mode = Mode::embedded;
            else if (value == "external") config.mode = Mode::external;
            else if (value == "microbenchmark" || value == "micro") {
                config.mode = Mode::microbenchmark;
            } else return invalid("benchmark: invalid mode");
        } else if (argument == "--benchmark") config.benchmark = value;
        else if (argument == "--host") config.host = value;
        else if (argument == "--port") {
            if (!parse_integer(value, unsigned_value) || unsigned_value > 65535U) {
                return invalid("benchmark: port must be in 1..65535");
            }
            config.port = static_cast<std::uint16_t>(unsigned_value);
        } else if (argument == "--clients" || argument == "--workers" ||
                   argument == "--operations" || argument == "--duration-ms" ||
                   argument == "--warmup-ms" || argument == "--cooldown-ms" ||
                   argument == "--keys" || argument == "--key-size" ||
                   argument == "--value-size" || argument == "--get-percent" ||
                   argument == "--set-percent" || argument == "--delete-percent" ||
                   argument == "--ttl-percent" || argument == "--hot-set-percent" ||
                   argument == "--hot-set-access-percent" ||
                   argument == "--hot-set-rotation-ms" ||
                   argument == "--pipeline-depth" || argument == "--timeout-ms" ||
                   argument == "--seed" || argument == "--repetitions" ||
                   argument == "--memory-limit" ||
                   argument == "--maximum-lateness-queue") {
            if (!parse_integer(value, unsigned_value)) {
                return invalid("benchmark: expected unsigned integer for " +
                               std::string{argument});
            }
            if (argument == "--clients") config.clients = static_cast<std::size_t>(unsigned_value);
            else if (argument == "--workers") config.workers = static_cast<std::size_t>(unsigned_value);
            else if (argument == "--operations") config.operations = unsigned_value;
            else if (argument == "--duration-ms") config.duration = std::chrono::milliseconds{unsigned_value};
            else if (argument == "--warmup-ms") config.warmup = std::chrono::milliseconds{unsigned_value};
            else if (argument == "--cooldown-ms") config.cooldown = std::chrono::milliseconds{unsigned_value};
            else if (argument == "--keys") config.key_space = static_cast<std::size_t>(unsigned_value);
            else if (argument == "--key-size") config.key_size = static_cast<std::size_t>(unsigned_value);
            else if (argument == "--value-size") config.value_size = static_cast<std::size_t>(unsigned_value);
            else if (argument == "--get-percent") config.mix.get_percent = static_cast<std::uint32_t>(unsigned_value);
            else if (argument == "--set-percent") config.mix.set_percent = static_cast<std::uint32_t>(unsigned_value);
            else if (argument == "--delete-percent") config.mix.delete_percent = static_cast<std::uint32_t>(unsigned_value);
            else if (argument == "--ttl-percent") config.mix.ttl_percent = static_cast<std::uint32_t>(unsigned_value);
            else if (argument == "--hot-set-percent") config.hot_set_percent = static_cast<std::uint32_t>(unsigned_value);
            else if (argument == "--hot-set-access-percent") config.hot_set_access_percent = static_cast<std::uint32_t>(unsigned_value);
            else if (argument == "--hot-set-rotation-ms") config.hot_set_rotation = std::chrono::milliseconds{unsigned_value};
            else if (argument == "--pipeline-depth") config.pipeline_depth = static_cast<std::size_t>(unsigned_value);
            else if (argument == "--timeout-ms") config.request_timeout = std::chrono::milliseconds{unsigned_value};
            else if (argument == "--seed") config.seed = unsigned_value;
            else if (argument == "--repetitions") config.repetitions = static_cast<std::size_t>(unsigned_value);
            else if (argument == "--memory-limit") config.memory_limit_bytes = unsigned_value;
            else config.maximum_lateness_queue = static_cast<std::size_t>(unsigned_value);
        } else if (argument == "--distribution") {
            if (value == "uniform") config.distribution = Distribution::uniform;
            else if (value == "zipfian") config.distribution = Distribution::zipfian;
            else if (value == "sequential") config.distribution = Distribution::sequential;
            else if (value == "hot-set" || value == "hot_set") config.distribution = Distribution::hot_set;
            else if (value == "changing-hot-set" || value == "changing_hot_set") config.distribution = Distribution::changing_hot_set;
            else return invalid("benchmark: invalid workload distribution");
        } else if (argument == "--zipfian-skew") {
            if (!parse_double(value, config.zipfian_skew)) return invalid("benchmark: invalid Zipfian skew");
        } else if (argument == "--arrival") {
            if (value == "closed-loop" || value == "closed_loop") config.arrival_model = ArrivalModel::closed_loop;
            else if (value == "open-loop" || value == "open_loop") config.arrival_model = ArrivalModel::open_loop;
            else return invalid("benchmark: invalid arrival model");
        } else if (argument == "--rate-limit") {
            if (!parse_double(value, config.rate_limit)) return invalid("benchmark: invalid rate limit");
        } else if (argument == "--connection-reuse" || argument == "--verify" ||
                   argument == "--lock-instrumentation" ||
                   argument == "--snapshot-enabled" || argument == "--overwrite") {
            const auto parsed = parse_bool(value);
            if (!parsed) return invalid("benchmark: invalid boolean for " + std::string{argument});
            if (argument == "--connection-reuse") config.connection_reuse = *parsed;
            else if (argument == "--verify") config.verify = *parsed;
            else if (argument == "--lock-instrumentation") config.lock_instrumentation = *parsed;
            else if (argument == "--snapshot-enabled") config.snapshot_enabled = *parsed;
            else config.overwrite = *parsed;
        } else if (argument == "--persistence") config.persistence_mode = value;
        else if (argument == "--wal-flush") config.wal_flush_policy = value;
        else if (argument == "--data-directory") config.data_directory = value;
        else if (argument == "--eviction") config.eviction_policy = value;
        else if (argument == "--output") config.output_path = value;
        else if (argument == "--report") config.report_path = value;
        else if (argument == "--format") {
            if (value == "json") config.output_format = OutputFormat::json;
            else if (value == "csv") config.output_format = OutputFormat::csv;
            else return invalid("benchmark: output format must be json or csv");
        } else if (argument == "--server-pid") {
            std::int64_t pid = 0;
            if (!parse_integer(value, pid) || pid <= 0) return invalid("benchmark: server PID must be positive");
            config.server_pid = pid;
        } else {
            return invalid("benchmark: unknown option '" + std::string{argument} + "'");
        }
    }
    const Status status = validate_config(config);
    if (!status.ok()) return Result<Config>::failure(*status.error_code(), std::string{status.message()});
    return Result<Config>::success(std::move(config));
}

Status validate_config(const Config& config) {
    const std::array<std::string_view, 10U> names{
        "storage_mixed", "storage_get", "storage_set", "storage_delete", "ttl",
        "eviction", "wal_append", "wal_replay", "snapshot_create", "snapshot_restore"};
    if (std::find(names.begin(), names.end(), config.benchmark) == names.end()) {
        return Status::error(ErrorCode::invalid_argument, "benchmark: unknown benchmark name");
    }
    if (config.clients == 0U || config.clients > 100'000U ||
        config.workers == 0U || config.workers > 100'000U) {
        return Status::error(ErrorCode::invalid_argument, "benchmark: clients and workers must be in 1..100000");
    }
    if (config.duration <= std::chrono::milliseconds::zero() && config.operations == 0U) {
        return Status::error(ErrorCode::invalid_argument, "benchmark: operations must be positive in fixed-operation mode");
    }
    if (config.duration < std::chrono::milliseconds::zero() ||
        config.warmup < std::chrono::milliseconds::zero() ||
        config.cooldown < std::chrono::milliseconds::zero() ||
        config.request_timeout <= std::chrono::milliseconds::zero()) {
        return Status::error(ErrorCode::invalid_argument, "benchmark: durations and timeout are invalid");
    }
    if (config.key_space == 0U || config.key_size == 0U || config.value_size == 0U ||
        config.key_size > 1024U * 1024U || config.value_size > 64U * 1024U * 1024U) {
        return Status::error(ErrorCode::invalid_argument, "benchmark: key space and key/value sizes are out of range");
    }
    if (config.key_size < std::to_string(config.key_space - 1U).size() + 1U) {
        return Status::error(ErrorCode::invalid_argument,
                             "benchmark: key size is too small for a unique key space");
    }
    const std::uint64_t mix_total = static_cast<std::uint64_t>(config.mix.get_percent) +
        config.mix.set_percent + config.mix.delete_percent + config.mix.ttl_percent;
    if (mix_total != 100U) {
        return Status::error(ErrorCode::invalid_argument, "benchmark: operation percentages must sum to 100");
    }
    if (config.zipfian_skew <= 0.0 || config.zipfian_skew >= 1.0 ||
        config.hot_set_percent == 0U || config.hot_set_percent > 100U ||
        config.hot_set_access_percent > 100U ||
        config.hot_set_rotation <= std::chrono::milliseconds::zero()) {
        return Status::error(ErrorCode::invalid_argument, "benchmark: workload distribution parameters are invalid");
    }
    if (config.seed == 0U || config.repetitions == 0U || config.pipeline_depth == 0U ||
        config.maximum_lateness_queue == 0U || config.rate_limit < 0.0) {
        return Status::error(ErrorCode::invalid_argument, "benchmark: seed, repetitions, pipeline, queue, or rate is invalid");
    }
    if (config.arrival_model == ArrivalModel::open_loop && config.rate_limit <= 0.0) {
        return Status::error(ErrorCode::invalid_argument, "benchmark: open-loop mode requires a positive rate limit");
    }
    if (config.pipeline_depth != 1U) {
        return Status::error(ErrorCode::invalid_argument, "benchmark: this protocol path currently supports pipeline depth 1 only");
    }
    if (config.persistence_mode != "memory-only" && config.persistence_mode != "memory_only" &&
        config.persistence_mode != "wal") {
        return Status::error(ErrorCode::invalid_argument, "benchmark: persistence must be memory-only or wal");
    }
    if (config.wal_flush_policy != "always" && config.wal_flush_policy != "every-n" &&
        config.wal_flush_policy != "every-ms") {
        return Status::error(ErrorCode::invalid_argument, "benchmark: invalid WAL flush policy");
    }
    if (config.eviction_policy != "none" && config.eviction_policy != "lru" &&
        config.eviction_policy != "lfu") {
        return Status::error(ErrorCode::invalid_argument, "benchmark: invalid eviction policy");
    }
    const auto validate_output_path = [](const std::filesystem::path& path,
                                         const std::string_view name) -> Status {
        if (path.empty()) return Status::success();
        std::error_code error;
        const std::filesystem::path parent = path.has_parent_path()
            ? path.parent_path() : std::filesystem::path{"."};
        const bool path_exists = std::filesystem::exists(path, error);
        if (error) return Status::error(ErrorCode::invalid_argument,
            "benchmark: cannot inspect " + std::string{name} + " path");
        const bool path_is_directory = path_exists && std::filesystem::is_directory(path, error);
        if (error) return Status::error(ErrorCode::invalid_argument,
            "benchmark: cannot inspect " + std::string{name} + " path");
        const bool parent_is_directory = std::filesystem::is_directory(parent, error);
        if (path.filename().empty() || path.filename() == "." || path.filename() == ".." ||
            path_is_directory || !parent_is_directory || error) {
            return Status::error(ErrorCode::invalid_argument,
                "benchmark: " + std::string{name} +
                    " path must name a file in an existing directory");
        }
        return Status::success();
    };
    const Status output_status = validate_output_path(config.output_path, "output");
    if (!output_status.ok()) return output_status;
    const Status report_status = validate_output_path(config.report_path, "report");
    if (!report_status.ok()) return report_status;
    return Status::success();
}

std::string resolved_config(const Config& config) {
    std::ostringstream output;
    output.imbue(std::locale::classic());
    output << "mode=" << to_string(config.mode)
           << " benchmark=" << config.benchmark
           << " limit=" << (config.duration.count() > 0 ? "duration" : "operations")
           << " host=" << config.host << " port=" << config.port
           << " clients=" << config.clients << " workers=" << config.workers
           << " operations=" << config.operations << " duration_ms=" << config.duration.count()
           << " warmup_ms=" << config.warmup.count()
           << " cooldown_ms=" << config.cooldown.count()
           << " keys=" << config.key_space << " key_size=" << config.key_size
           << " value_size=" << config.value_size
           << " get_percent=" << config.mix.get_percent
           << " set_percent=" << config.mix.set_percent
           << " delete_percent=" << config.mix.delete_percent
           << " ttl_percent=" << config.mix.ttl_percent
           << " distribution=" << to_string(config.distribution)
           << " zipfian_skew=" << config.zipfian_skew
           << " hot_set_percent=" << config.hot_set_percent
           << " hot_set_access_percent=" << config.hot_set_access_percent
           << " hot_set_rotation_ms=" << config.hot_set_rotation.count()
           << " arrival=" << to_string(config.arrival_model)
           << " rate_limit=" << config.rate_limit
           << " maximum_lateness_queue=" << config.maximum_lateness_queue
           << " pipeline_depth=" << config.pipeline_depth
           << " connection_reuse=" << std::boolalpha << config.connection_reuse
           << " timeout_ms=" << config.request_timeout.count()
           << " seed=" << config.seed << " repetitions=" << config.repetitions
           << " verify=" << config.verify
           << " lock_instrumentation=" << config.lock_instrumentation
           << " persistence=" << config.persistence_mode
           << " wal_flush=" << config.wal_flush_policy
           << " snapshot_enabled=" << config.snapshot_enabled
           << " memory_limit=" << config.memory_limit_bytes
           << " eviction=" << config.eviction_policy
           << " output_format=" << to_string(config.output_format)
           << " output=" << config.output_path.string()
           << " report=" << config.report_path.string()
           << " overwrite=" << config.overwrite;
    return output.str();
}

std::size_t LatencyHistogram::index_for(const std::uint64_t value) noexcept {
    if (value < exact_buckets) return static_cast<std::size_t>(value);
    const unsigned exponent = std::bit_width(value) - 1U;
    const std::uint64_t base = std::uint64_t{1U} << exponent;
    const std::uint64_t sub = (value - base) / (base / sub_buckets);
    const std::size_t index = exact_buckets +
        static_cast<std::size_t>(exponent - 6U) * sub_buckets +
        static_cast<std::size_t>(std::min<std::uint64_t>(sub, sub_buckets - 1U));
    return std::min(index, bucket_count - 1U);
}

std::uint64_t LatencyHistogram::upper_bound_for(const std::size_t index) noexcept {
    if (index < exact_buckets) return static_cast<std::uint64_t>(index);
    const std::size_t relative = index - exact_buckets;
    const unsigned exponent = 6U + static_cast<unsigned>(relative / sub_buckets);
    const std::uint64_t sub = static_cast<std::uint64_t>(relative % sub_buckets);
    const std::uint64_t base = std::uint64_t{1U} << exponent;
    const std::uint64_t step = base / sub_buckets;
    if (exponent == 63U && sub == sub_buckets - 1U) {
        return std::numeric_limits<std::uint64_t>::max();
    }
    return base + (sub + 1U) * step - 1U;
}

void LatencyHistogram::record(const std::uint64_t nanoseconds) noexcept {
    ++buckets_[index_for(nanoseconds)];
    if (count_ == 0U || nanoseconds < minimum_) minimum_ = nanoseconds;
    if (count_ == 0U || nanoseconds > maximum_) maximum_ = nanoseconds;
    ++count_;
    const long double sample = static_cast<long double>(nanoseconds);
    sum_ += sample;
    sum_squares_ += sample * sample;
}

void LatencyHistogram::merge(const LatencyHistogram& other) noexcept {
    for (std::size_t index = 0U; index < buckets_.size(); ++index) {
        buckets_[index] += other.buckets_[index];
    }
    if (other.count_ != 0U) {
        if (count_ == 0U || other.minimum_ < minimum_) minimum_ = other.minimum_;
        if (count_ == 0U || other.maximum_ > maximum_) maximum_ = other.maximum_;
    }
    count_ += other.count_;
    sum_ += other.sum_;
    sum_squares_ += other.sum_squares_;
}

std::optional<std::uint64_t> LatencyHistogram::minimum() const noexcept {
    return count_ == 0U ? std::nullopt : std::optional<std::uint64_t>{minimum_};
}

std::optional<std::uint64_t> LatencyHistogram::maximum() const noexcept {
    return count_ == 0U ? std::nullopt : std::optional<std::uint64_t>{maximum_};
}

std::optional<double> LatencyHistogram::mean() const noexcept {
    if (count_ == 0U) return std::nullopt;
    return static_cast<double>(sum_ / static_cast<long double>(count_));
}

std::optional<double> LatencyHistogram::standard_deviation() const noexcept {
    if (count_ == 0U) return std::nullopt;
    const long double mean_value = sum_ / static_cast<long double>(count_);
    const long double variance = std::max(0.0L,
        sum_squares_ / static_cast<long double>(count_) - mean_value * mean_value);
    return static_cast<double>(std::sqrt(variance));
}

std::optional<std::uint64_t> LatencyHistogram::percentile(const double quantile) const noexcept {
    if (count_ == 0U || !std::isfinite(quantile) || quantile < 0.0 || quantile > 1.0) {
        return std::nullopt;
    }
    if (quantile == 0.0) return minimum_;
    if (quantile == 1.0) return maximum_;
    const long double exact_rank = std::ceil(static_cast<long double>(quantile) *
                                             static_cast<long double>(count_));
    const std::uint64_t rank = static_cast<std::uint64_t>(exact_rank);
    std::uint64_t cumulative = 0U;
    for (std::size_t index = 0U; index < buckets_.size(); ++index) {
        cumulative += buckets_[index];
        if (cumulative >= rank) return std::min(upper_bound_for(index), maximum_);
    }
    return maximum_;
}

WorkloadGenerator::WorkloadGenerator(const Config& config, const std::size_t client_index)
    : config_(&config),
      state_(config.seed ^ (0x9E3779B97F4A7C15ULL * (client_index + 1U))),
      client_index_(client_index) {
    if (state_ == 0U) state_ = 1U;
    key_buffer_.reserve(config.key_size);
    value_buffer_.reserve(config.value_size);
}

std::uint64_t WorkloadGenerator::next_random() noexcept {
    state_ ^= state_ << 13U;
    state_ ^= state_ >> 7U;
    state_ ^= state_ << 17U;
    return state_;
}

double WorkloadGenerator::next_unit() noexcept {
    constexpr double scale = 1.0 / static_cast<double>(std::uint64_t{1U} << 53U);
    return static_cast<double>(next_random() >> 11U) * scale;
}

Operation WorkloadGenerator::next_operation() noexcept {
    const std::uint32_t choice = static_cast<std::uint32_t>(next_random() % 100U);
    if (choice < config_->mix.get_percent) return Operation::get;
    if (choice < config_->mix.get_percent + config_->mix.set_percent) return Operation::set;
    if (choice < config_->mix.get_percent + config_->mix.set_percent +
                     config_->mix.delete_percent) {
        return Operation::delete_key;
    }
    return Operation::ttl;
}

std::size_t WorkloadGenerator::next_key(const std::uint64_t operation_index,
                                        const std::chrono::nanoseconds phase_elapsed) noexcept {
    const std::size_t key_count = config_->key_space;
    if (config_->distribution == Distribution::sequential) {
        return static_cast<std::size_t>((operation_index + client_index_) % key_count);
    }
    if (config_->distribution == Distribution::zipfian) {
        const double exponent = 1.0 / (1.0 - config_->zipfian_skew);
        const double rank = std::pow(next_unit(), exponent);
        return std::min(key_count - 1U, static_cast<std::size_t>(rank * static_cast<double>(key_count)));
    }
    if (config_->distribution == Distribution::hot_set ||
        config_->distribution == Distribution::changing_hot_set) {
        const std::size_t hot_size = std::max<std::size_t>(
            1U, key_count * config_->hot_set_percent / 100U);
        std::size_t hot_begin = 0U;
        if (config_->distribution == Distribution::changing_hot_set) {
            const auto rotations = phase_elapsed / config_->hot_set_rotation;
            hot_begin = static_cast<std::size_t>(rotations) * hot_size % key_count;
        }
        if (next_random() % 100U < config_->hot_set_access_percent) {
            return (hot_begin + static_cast<std::size_t>(next_random() % hot_size)) % key_count;
        }
    }
    return static_cast<std::size_t>(next_random() % key_count);
}

std::string_view WorkloadGenerator::key(const std::size_t index) const {
    key_buffer_ = padded("k" + std::to_string(index), config_->key_size,
                         static_cast<char>('a' + index % 26U));
    return key_buffer_;
}

std::string_view WorkloadGenerator::value(const std::size_t index) const {
    value_buffer_ = padded("v" + std::to_string(index), config_->value_size,
                           static_cast<char>('A' + index % 26U));
    return value_buffer_;
}
std::uint64_t ErrorCounts::total() const noexcept {
    return connection + timeout + protocol + validation + server + internal;
}

void ErrorCounts::merge(const ErrorCounts& other) noexcept {
    connection += other.connection;
    timeout += other.timeout;
    protocol += other.protocol;
    validation += other.validation;
    server += other.server;
    internal += other.internal;
}

}  // namespace memkv::benchmark

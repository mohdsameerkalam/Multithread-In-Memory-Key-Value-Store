#include "memkv/config/config.hpp"

#include <charconv>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>

namespace memkv {
namespace {

constexpr std::uint16_t default_listen_port = 6379U;
constexpr std::size_t default_max_connections = 1024U;
constexpr std::size_t maximum_connections_limit = 1'000'000U;

[[nodiscard]] std::string_view trim(const std::string_view input) noexcept {
    constexpr std::string_view whitespace{" \t\r\n"};
    const auto first = input.find_first_not_of(whitespace);
    if (first == std::string_view::npos) {
        return {};
    }
    const auto last = input.find_last_not_of(whitespace);
    return input.substr(first, last - first + 1U);
}

[[nodiscard]] Result<Config> config_error(const std::filesystem::path& path,
                                          const std::size_t line_number,
                                          const std::string_view message) {
    std::ostringstream detail;
    detail << "config: " << path.string();
    if (line_number != 0U) {
        detail << ':' << line_number;
    }
    detail << ": " << message;
    return Result<Config>::failure(ErrorCode::config_error, detail.str());
}

[[nodiscard]] bool parse_unsigned(const std::string_view text,
                                  std::uint64_t& value) noexcept {
    const char* const begin = text.data();
    const char* const end = begin + text.size();
    const auto parsed = std::from_chars(begin, end, value);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}
[[nodiscard]] bool parse_boolean(const std::string_view text,
                                 bool& value) noexcept {
    if (text == "true") { value = true; return true; }
    if (text == "false") { value = false; return true; }
    return false;
}


}  // namespace

Config Config::defaults() noexcept {
    return Config{LogLevel::info, default_listen_port, default_max_connections};
}

Result<Config> Config::load(const std::filesystem::path& path) {
    std::ifstream input{path};
    if (!input.is_open()) {
        return config_error(path, 0U, "unable to open file");
    }

    Config parsed = defaults();
    bool saw_log_level = false;
    bool saw_listen_port = false;
    bool saw_max_connections = false;
    std::unordered_set<std::string> seen_keys;
    std::string line;
    std::size_t line_number = 0U;

    while (std::getline(input, line)) {
        ++line_number;
        const std::string_view content = trim(line);
        if (content.empty() || content.front() == '#') {
            continue;
        }
        const auto separator = content.find('=');
        if (separator == std::string_view::npos) {
            return config_error(path, line_number, "expected key=value");
        }
        const std::string_view key = trim(content.substr(0U, separator));
        const std::string_view value = trim(content.substr(separator + 1U));
        if (key.empty() || value.empty()) {
            return config_error(path, line_number, "key and value must be non-empty");
        }
        if (!seen_keys.insert(std::string{key}).second) {
            return config_error(path, line_number,
                                "duplicate key '" + std::string{key} + "'");
        }

        if (key == "log_level") {
            if (saw_log_level) {
                return config_error(path, line_number, "duplicate key 'log_level'");
            }
            const auto level = parse_log_level(value);
            if (!level) {
                return config_error(
                    path, line_number,
                    "log_level must be trace, debug, info, warning, or error");
            }
            parsed.log_level_ = *level;
            saw_log_level = true;
        } else if (key == "listen_port") {
            if (saw_listen_port) {
                return config_error(path, line_number, "duplicate key 'listen_port'");
            }
            std::uint64_t numeric = 0U;
            if (!parse_unsigned(value, numeric) ||
                numeric > std::numeric_limits<std::uint16_t>::max()) {
                return config_error(path, line_number,
                                    "listen_port must be an integer from 0 to 65535");
            }
            parsed.listen_port_ = static_cast<std::uint16_t>(numeric);
            saw_listen_port = true;
        } else if (key == "max_connections") {
            if (saw_max_connections) {
                return config_error(path, line_number, "duplicate key 'max_connections'");
            }
            std::uint64_t numeric = 0U;
            if (!parse_unsigned(value, numeric) || numeric == 0U ||
                numeric > maximum_connections_limit) {
                return config_error(path, line_number,
                                    "max_connections must be an integer from 1 to 1000000");
            }
            parsed.max_connections_ = static_cast<std::size_t>(numeric);
            saw_max_connections = true;
        } else if (key == "snapshot_enabled") {
            if (!parse_boolean(value, parsed.snapshot_enabled_)) {
                return config_error(path, line_number,
                                    "snapshot_enabled must be true or false");
            }
        } else if (key == "snapshot_file_path") {
            parsed.snapshot_file_path_ = std::filesystem::path{value};
        } else if (key == "snapshot_temporary_path") {
            parsed.snapshot_temporary_path_ = std::filesystem::path{value};
        } else if (key == "snapshot_interval_ms") {
            std::uint64_t numeric = 0U;
            if (!parse_unsigned(value, numeric) ||
                numeric > static_cast<std::uint64_t>(
                              std::numeric_limits<std::int64_t>::max())) {
                return config_error(path, line_number,
                                    "snapshot_interval_ms must be a non-negative integer");
            }
            parsed.snapshot_interval_ = std::chrono::milliseconds{
                static_cast<std::int64_t>(numeric)};
        } else if (key == "snapshot_on_shutdown") {
            if (!parse_boolean(value, parsed.snapshot_on_shutdown_)) {
                return config_error(path, line_number,
                                    "snapshot_on_shutdown must be true or false");
            }
        } else if (key == "maximum_snapshot_bytes") {
            std::uint64_t numeric = 0U;
            if (!parse_unsigned(value, numeric) || numeric < 64U) {
                return config_error(path, line_number,
                                    "maximum_snapshot_bytes must be at least 64");
            }
            parsed.maximum_snapshot_bytes_ = numeric;
        } else if (key == "maximum_snapshot_key_bytes") {
            std::uint64_t numeric = 0U;
            if (!parse_unsigned(value, numeric) || numeric == 0U ||
                numeric > std::numeric_limits<std::uint32_t>::max()) {
                return config_error(path, line_number,
                                    "maximum_snapshot_key_bytes is invalid");
            }
            parsed.maximum_snapshot_key_bytes_ = static_cast<std::uint32_t>(numeric);
        } else if (key == "maximum_snapshot_value_bytes") {
            std::uint64_t numeric = 0U;
            if (!parse_unsigned(value, numeric) || numeric == 0U ||
                numeric > std::numeric_limits<std::uint32_t>::max()) {
                return config_error(path, line_number,
                                    "maximum_snapshot_value_bytes is invalid");
            }
            parsed.maximum_snapshot_value_bytes_ = static_cast<std::uint32_t>(numeric);
        } else if (key == "snapshot_validation_mode") {
            if (value != "checksum" && value != "strict") {
                return config_error(path, line_number,
                                    "snapshot_validation_mode must be checksum or strict");
            }
            parsed.snapshot_validation_mode_ = value;
        } else if (key == "retained_snapshot_count") {
            std::uint64_t numeric = 0U;
            if (!parse_unsigned(value, numeric) || numeric != 1U) {
                return config_error(path, line_number,
                                    "retained_snapshot_count must be 1");
            }
            parsed.retained_snapshot_count_ = 1U;
        } else if (key == "memory_limit_enabled") {
            if (!parse_boolean(value, parsed.memory_options_.limit_enabled)) {
                return config_error(path, line_number,
                                    "memory_limit_enabled must be true or false");
            }
        } else if (key == "maximum_memory_bytes") {
            std::uint64_t numeric = 0U;
            if (!parse_unsigned(value, numeric)) {
                return config_error(path, line_number,
                                    "maximum_memory_bytes must be an unsigned integer");
            }
            parsed.memory_options_.maximum_bytes = numeric;
        } else if (key == "eviction_policy") {
            const auto policy = memory::parse_eviction_policy(value);
            if (!policy) {
                return config_error(path, line_number,
                                    "eviction_policy must be none, lru, or lfu");
            }
            parsed.memory_options_.eviction_policy = *policy;
        } else if (key == "eviction_batch_size" ||
                   key == "maximum_candidate_retries") {
            std::uint64_t numeric = 0U;
            if (!parse_unsigned(value, numeric) || numeric == 0U ||
                numeric > std::numeric_limits<std::size_t>::max()) {
                return config_error(path, line_number,
                                    std::string{key} + " must be a positive integer");
            }
            if (key == "eviction_batch_size") {
                parsed.memory_options_.eviction_batch_size =
                    static_cast<std::size_t>(numeric);
            } else {
                parsed.memory_options_.maximum_candidate_retries =
                    static_cast<std::size_t>(numeric);
            }
        } else if (key == "lfu_decay_interval") {
            std::uint64_t numeric = 0U;
            if (!parse_unsigned(value, numeric) || numeric == 0U) {
                return config_error(path, line_number,
                                    "lfu_decay_interval must be positive");
            }
            parsed.memory_options_.lfu_decay_interval = numeric;
        } else if (key == "low_watermark_percent") {
            std::uint64_t numeric = 0U;
            if (!parse_unsigned(value, numeric) || numeric == 0U || numeric > 100U) {
                return config_error(path, line_number,
                                    "low_watermark_percent must be from 1 to 100");
            }
            parsed.memory_options_.low_watermark_percent =
                static_cast<std::uint8_t>(numeric);
        } else if (key == "oversized_entry_behavior") {
            if (value != "reject") {
                return config_error(path, line_number,
                                    "oversized_entry_behavior must be reject");
            }
        } else if (key == "recovery_memory_behavior") {
            if (value == "fail_startup") {
                parsed.memory_options_.recovery_behavior =
                    memory::RecoveryMemoryBehavior::fail_startup;
            } else if (value == "allow_over_limit") {
                parsed.memory_options_.recovery_behavior =
                    memory::RecoveryMemoryBehavior::allow_over_limit;
            } else {
                return config_error(path, line_number,
                                    "recovery_memory_behavior must be fail_startup or allow_over_limit");
            }
        } else if (key == "memory_accounting_validation") {
            if (!parse_boolean(value, parsed.memory_options_.validation_enabled)) {
                return config_error(path, line_number,
                                    "memory_accounting_validation must be true or false");
            }
        } else {
            return config_error(path, line_number, "unknown key '" + std::string{key} + "'");
        }
    }

    if (input.bad()) {
        return Result<Config>::failure(
            ErrorCode::io_error, "config: " + path.string() + ": failed while reading file");
    }
    std::error_code active_path_error;
    std::error_code temporary_path_error;
    const auto active_path = std::filesystem::absolute(
        parsed.snapshot_file_path_, active_path_error).lexically_normal();
    const auto temporary_path = std::filesystem::absolute(
        parsed.snapshot_temporary_path_, temporary_path_error).lexically_normal();
    if (active_path_error || temporary_path_error ||
        parsed.snapshot_file_path_.filename().empty() ||
        parsed.snapshot_temporary_path_.filename().empty() ||
        active_path == temporary_path ||
        active_path.parent_path() != temporary_path.parent_path()) {
        return config_error(
            path, 0U,
            "snapshot file and temporary paths must be distinct files in one directory");
    }
    if (parsed.maximum_snapshot_key_bytes_ > parsed.maximum_snapshot_bytes_ ||
        parsed.maximum_snapshot_value_bytes_ > parsed.maximum_snapshot_bytes_) {
        return config_error(
            path, 0U,
            "snapshot key and value limits must not exceed maximum_snapshot_bytes");
    }
    const Status memory_configuration =
        memory::validate_memory_options(parsed.memory_options_);
    if (!memory_configuration.ok()) {
        return config_error(path, 0U, memory_configuration.message());
    }
    return Result<Config>::success(std::move(parsed));
}

}  // namespace memkv

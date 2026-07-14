#include "memkv/config/config.hpp"

#include <charconv>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>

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
        } else {
            return config_error(path, line_number, "unknown key '" + std::string{key} + "'");
        }
    }

    if (input.bad()) {
        return Result<Config>::failure(
            ErrorCode::io_error, "config: " + path.string() + ": failed while reading file");
    }
    return Result<Config>::success(std::move(parsed));
}

}  // namespace memkv

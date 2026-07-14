#pragma once

#include <optional>
#include <string_view>

namespace memkv {

/** Severity threshold and record level for structured logging. */
enum class LogLevel {
    trace,
    debug,
    info,
    warning,
    error,
};

/** Returns the uppercase structured representation of a log level. */
[[nodiscard]] constexpr std::string_view to_string(const LogLevel level) noexcept {
    switch (level) {
        case LogLevel::trace:
            return "TRACE";
        case LogLevel::debug:
            return "DEBUG";
        case LogLevel::info:
            return "INFO";
        case LogLevel::warning:
            return "WARNING";
        case LogLevel::error:
            return "ERROR";
    }
    return "ERROR";
}

/** Parses a case-insensitive log level name. */
[[nodiscard]] std::optional<LogLevel> parse_log_level(std::string_view text) noexcept;

}  // namespace memkv


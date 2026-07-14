#include "memkv/logging/log_level.hpp"

#include <cctype>
#include <string_view>

namespace memkv {
namespace {

[[nodiscard]] bool equals_ignore_case(const std::string_view left,
                                      const std::string_view right) noexcept {
    if (left.size() != right.size()) {
        return false;
    }
    for (std::size_t index = 0U; index < left.size(); ++index) {
        const auto left_character = static_cast<unsigned char>(left[index]);
        const auto right_character = static_cast<unsigned char>(right[index]);
        if (std::tolower(left_character) != std::tolower(right_character)) {
            return false;
        }
    }
    return true;
}

}  // namespace

std::optional<LogLevel> parse_log_level(const std::string_view text) noexcept {
    if (equals_ignore_case(text, "trace")) {
        return LogLevel::trace;
    }
    if (equals_ignore_case(text, "debug")) {
        return LogLevel::debug;
    }
    if (equals_ignore_case(text, "info")) {
        return LogLevel::info;
    }
    if (equals_ignore_case(text, "warning")) {
        return LogLevel::warning;
    }
    if (equals_ignore_case(text, "error")) {
        return LogLevel::error;
    }
    return std::nullopt;
}

}  // namespace memkv


#include "memkv/logging/logger.hpp"

#include <chrono>
#include <cstdint>
#include <ostream>

namespace memkv {
namespace {

void write_json_string(std::ostream& output, const std::string_view text) {
    constexpr char hexadecimal[] = "0123456789abcdef";
    output.put('"');
    for (const unsigned char character : text) {
        switch (character) {
            case '"':
                output << "\\\"";
                break;
            case '\\':
                output << "\\\\";
                break;
            case '\b':
                output << "\\b";
                break;
            case '\f':
                output << "\\f";
                break;
            case '\n':
                output << "\\n";
                break;
            case '\r':
                output << "\\r";
                break;
            case '\t':
                output << "\\t";
                break;
            default:
                if (character < 0x20U) {
                    output << "\\u00" << hexadecimal[character >> 4U]
                           << hexadecimal[character & 0x0FU];
                } else {
                    output.put(static_cast<char>(character));
                }
        }
    }
    output.put('"');
}

[[nodiscard]] bool is_enabled(const LogLevel record_level,
                              const LogLevel minimum_level) noexcept {
    return static_cast<int>(record_level) >= static_cast<int>(minimum_level);
}

}  // namespace

Logger::Logger(std::ostream& output, const LogLevel minimum_level) noexcept
    : output_(&output), minimum_level_(minimum_level) {}

void Logger::log(const LogLevel level,
                 const std::string_view module,
                 const std::string_view message,
                 const std::initializer_list<LogField> fields) const {
    if (!is_enabled(level, minimum_level_)) {
        return;
    }

    const auto timestamp_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::system_clock::now().time_since_epoch())
                                  .count();

    const std::lock_guard lock{mutex_};
    *output_ << "{\"timestamp_ms\":" << timestamp_ms << ",\"severity\":";
    write_json_string(*output_, to_string(level));
    *output_ << ",\"module\":";
    write_json_string(*output_, module);
    *output_ << ",\"message\":";
    write_json_string(*output_, message);
    for (const auto& field : fields) {
        output_->put(',');
        write_json_string(*output_, field.key);
        output_->put(':');
        write_json_string(*output_, field.value);
    }
    *output_ << "}\n";
}

void Logger::info(const std::string_view module,
                  const std::string_view message,
                  const std::initializer_list<LogField> fields) const {
    log(LogLevel::info, module, message, fields);
}

void Logger::error(const std::string_view module,
                   const std::string_view message,
                   const std::initializer_list<LogField> fields) const {
    log(LogLevel::error, module, message, fields);
}

}  // namespace memkv


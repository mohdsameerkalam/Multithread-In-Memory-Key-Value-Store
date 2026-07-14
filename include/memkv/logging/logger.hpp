#pragma once

#include "memkv/logging/log_level.hpp"

#include <initializer_list>
#include <mutex>
#include <ostream>
#include <string_view>

namespace memkv {

/** A non-owning key/value field consumed synchronously by `Logger::log`. */
struct LogField final {
    std::string_view key;
    std::string_view value;
};

/**
 * Emits one JSON object per line to a caller-owned stream.
 *
 * Calls are safe from multiple threads. A mutex serializes complete records so
 * fields from different threads cannot interleave. The stream must outlive the
 * logger and must not be written independently without external coordination.
 */
class Logger final {
public:
    /** Creates a logger that writes records at or above `minimum_level`. */
    explicit Logger(std::ostream& output, LogLevel minimum_level = LogLevel::info) noexcept;

    Logger(const Logger&) = delete;
    Logger& operator=(const Logger&) = delete;
    Logger(Logger&&) = delete;
    Logger& operator=(Logger&&) = delete;

    /** Returns the immutable severity threshold. */
    [[nodiscard]] LogLevel minimum_level() const noexcept { return minimum_level_; }

    /** Emits a structured record when `level` meets the configured threshold. */
    void log(LogLevel level,
             std::string_view module,
             std::string_view message,
             std::initializer_list<LogField> fields = {}) const;

    /** Emits an informational record. */
    void info(std::string_view module,
              std::string_view message,
              std::initializer_list<LogField> fields = {}) const;

    /** Emits an error record. */
    void error(std::string_view module,
               std::string_view message,
               std::initializer_list<LogField> fields = {}) const;

private:
    std::ostream* output_;
    LogLevel minimum_level_;
    mutable std::mutex mutex_;
};

}  // namespace memkv


#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace memkv {

/** Stable categories for recoverable process and module failures. */
enum class ErrorCode {
    invalid_argument,
    invalid_value,
    overflow,
    memory_limit_exceeded,
    io_error,
    config_error,
    internal_error,
};

/** Returns the stable machine-readable name of an error code. */
[[nodiscard]] constexpr std::string_view to_string(const ErrorCode code) noexcept {
    switch (code) {
        case ErrorCode::invalid_argument:
            return "invalid_argument";
        case ErrorCode::invalid_value:
            return "invalid_value";
        case ErrorCode::overflow:
            return "overflow";
        case ErrorCode::memory_limit_exceeded:
            return "memory_limit_exceeded";
        case ErrorCode::io_error:
            return "io_error";
        case ErrorCode::config_error:
            return "config_error";
        case ErrorCode::internal_error:
            return "internal_error";
    }
    return "internal_error";
}

/** A success value or a recoverable error with owned diagnostic context. */
class Status final {
public:
    /** Creates a successful status without allocating. */
    [[nodiscard]] static Status success() noexcept { return Status{}; }

    /** Creates an error status with a stable code and human-readable message. */
    [[nodiscard]] static Status error(ErrorCode code, std::string message) {
        return Status{Detail{code, std::move(message)}};
    }

    /** Returns true only for a successful status. */
    [[nodiscard]] bool ok() const noexcept { return !detail_.has_value(); }

    /** Returns the error code, or no value for success. */
    [[nodiscard]] std::optional<ErrorCode> error_code() const noexcept {
        if (!detail_) {
            return std::nullopt;
        }
        return detail_->code;
    }

    /** Returns the diagnostic message, or an empty view for success. */
    [[nodiscard]] std::string_view message() const noexcept {
        return detail_ ? std::string_view{detail_->message} : std::string_view{};
    }

    friend bool operator==(const Status&, const Status&) = default;

private:
    struct Detail final {
        ErrorCode code;
        std::string message;

        friend bool operator==(const Detail&, const Detail&) = default;
    };

    Status() = default;
    explicit Status(Detail detail) : detail_(std::move(detail)) {}

    std::optional<Detail> detail_;
};

}  // namespace memkv


#include "memkv/protocol/parser.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace memkv::protocol {
namespace {

[[nodiscard]] std::uint8_t read_u8(const std::span<const std::byte> bytes,
                                   const std::size_t position) noexcept {
    return std::to_integer<std::uint8_t>(bytes[position]);
}

[[nodiscard]] std::uint16_t read_u16(const std::span<const std::byte> bytes,
                                     const std::size_t position) noexcept {
    return static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(read_u8(bytes, position)) << 8U) |
        static_cast<std::uint16_t>(read_u8(bytes, position + 1U)));
}

[[nodiscard]] std::uint32_t read_u32(const std::span<const std::byte> bytes,
                                     const std::size_t position) noexcept {
    std::uint32_t value = 0U;
    for (std::size_t index = 0U; index < 4U; ++index) {
        value = (value << 8U) | read_u8(bytes, position + index);
    }
    return value;
}

[[nodiscard]] std::uint64_t read_u64(const std::span<const std::byte> bytes,
                                     const std::size_t position) noexcept {
    std::uint64_t value = 0U;
    for (std::size_t index = 0U; index < 8U; ++index) {
        value = (value << 8U) | read_u8(bytes, position + index);
    }
    return value;
}

}  // namespace

ProtocolParser::ProtocolParser(const ParserLimits limits) : limits_(limits) {}

ParseBatch ProtocolParser::feed(const std::span<const std::byte> bytes) {
    ParseBatch batch;
    if (failed_) {
        batch.error = ProtocolError{
            ResponseStatus::invalid_request, 0U, "protocol parser is already in a failed state"};
        return batch;
    }

    compact();
    const std::size_t bounded_size = std::min(buffer_.size(), limits_.maximum_buffered_bytes);
    if (bytes.size() > limits_.maximum_buffered_bytes - bounded_size) {
        batch.error = fail(ResponseStatus::frame_too_large, 0U,
                           "protocol input buffer limit exceeded");
        return batch;
    }
    buffer_.insert(buffer_.end(), bytes.begin(), bytes.end());

    while (!failed_) {
        SingleParse parsed = parse_one();
        if (parsed.error) {
            batch.error = std::move(parsed.error);
            break;
        }
        if (!parsed.request) {
            break;
        }
        batch.requests.push_back(std::move(*parsed.request));
    }
    compact();
    return batch;
}

std::optional<ProtocolError> ProtocolParser::finish() {
    if (failed_ || buffered_bytes() == 0U) {
        return std::nullopt;
    }
    const auto available = std::span<const std::byte>{buffer_}.subspan(offset_);
    const std::uint64_t request_id = available.size() >= 14U ? read_u64(available, 6U) : 0U;
    return fail(ResponseStatus::malformed_request, request_id,
                "truncated request frame at end of stream");
}

std::size_t ProtocolParser::buffered_bytes() const noexcept {
    return buffer_.size() - offset_;
}

ProtocolParser::SingleParse ProtocolParser::parse_one() {
    const auto error_result = [this](const ResponseStatus status,
                                     const std::uint64_t request_id,
                                     std::string message) {
        SingleParse result;
        result.error = fail(status, request_id, std::move(message));
        return result;
    };

    const auto bytes = std::span<const std::byte>{buffer_}.subspan(offset_);
    if (bytes.size() < frame_header_size) {
        return {};
    }

    const std::uint64_t request_id = read_u64(bytes, 6U);
    if (read_u16(bytes, 0U) != frame_magic) {
        return error_result(ResponseStatus::malformed_request, request_id,
                            "invalid request magic");
    }
    if (read_u8(bytes, 2U) != protocol_version) {
        return error_result(ResponseStatus::unsupported_version, request_id,
                            "unsupported protocol version");
    }
    const auto command = command_from_opcode(read_u8(bytes, 3U));
    if (!command) {
        return error_result(ResponseStatus::unknown_command, request_id,
                            "unknown command opcode");
    }

    const std::uint16_t flags = read_u16(bytes, 4U);
    if (flags != 0U) {
        return error_result(ResponseStatus::invalid_request, request_id,
                            "request flags must be zero for protocol version 1");
    }

    const std::size_t body_length = read_u32(bytes, 14U);
    if (body_length > limits_.maximum_frame_body_bytes ||
        body_length > std::numeric_limits<std::size_t>::max() - frame_header_size) {
        return error_result(ResponseStatus::frame_too_large, request_id,
                            "request body exceeds configured frame limit");
    }
    const std::size_t frame_size = frame_header_size + body_length;
    if (bytes.size() < frame_size) {
        return {};
    }
    if (body_length < 2U) {
        return error_result(ResponseStatus::malformed_request, request_id,
                            "request body is missing argument count");
    }

    const std::size_t argument_count = read_u16(bytes, frame_header_size);
    if (argument_count > limits_.maximum_arguments) {
        return error_result(ResponseStatus::invalid_request, request_id,
                            "request argument count exceeds configured limit");
    }

    std::vector<ByteString> arguments;
    arguments.reserve(argument_count);
    std::size_t position = frame_header_size + 2U;
    for (std::size_t index = 0U; index < argument_count; ++index) {
        if (position > frame_size || frame_size - position < 4U) {
            return error_result(ResponseStatus::malformed_request, request_id,
                                "truncated argument length");
        }
        const std::size_t argument_length = read_u32(bytes, position);
        position += 4U;
        if (argument_length > frame_size - position) {
            return error_result(ResponseStatus::malformed_request, request_id,
                                "argument length exceeds request body");
        }
        arguments.emplace_back(bytes.begin() + static_cast<std::ptrdiff_t>(position),
                               bytes.begin() +
                                   static_cast<std::ptrdiff_t>(position + argument_length));
        position += argument_length;
    }
    if (position != frame_size) {
        return error_result(ResponseStatus::malformed_request, request_id,
                            "request body contains trailing bytes");
    }

    CommandRequest request{*command, request_id, flags, std::move(arguments)};
    if (const auto invalid = validator_.validate(request)) {
        return error_result(ResponseStatus::invalid_request, request_id, invalid->message);
    }
    offset_ += frame_size;
    SingleParse result;
    result.request = std::move(request);
    return result;
}

ProtocolError ProtocolParser::fail(const ResponseStatus status,
                                   const std::uint64_t request_id,
                                   std::string message) {
    failed_ = true;
    return ProtocolError{status, request_id, std::move(message)};
}

void ProtocolParser::compact() {
    if (offset_ == 0U) {
        return;
    }
    if (offset_ == buffer_.size()) {
        buffer_.clear();
    } else {
        buffer_.erase(buffer_.begin(),
                      buffer_.begin() + static_cast<std::ptrdiff_t>(offset_));
    }
    offset_ = 0U;
}

}  // namespace memkv::protocol

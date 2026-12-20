#include "memkv/protocol/dispatcher.hpp"

#include "memkv/storage/kv_store.hpp"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace memkv::protocol {
namespace {

[[nodiscard]] ByteString bytes_from_text(const std::string_view text) {
    const auto characters = std::span{text.data(), text.size()};
    const auto bytes = std::as_bytes(characters);
    return ByteString{bytes.begin(), bytes.end()};
}

[[nodiscard]] std::string string_from_bytes(const ByteString& bytes) {
    return std::string{reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

void append_u32(ByteString& output, const std::uint32_t value) {
    for (int shift = 24; shift >= 0; shift -= 8) {
        output.push_back(static_cast<std::byte>(
            (value >> static_cast<unsigned>(shift)) & 0xFFU));
    }
}

void append_u64(ByteString& output, const std::uint64_t value) {
    for (int shift = 56; shift >= 0; shift -= 8) {
        output.push_back(static_cast<std::byte>(
            (value >> static_cast<unsigned>(shift)) & 0xFFU));
    }
}

void append_i64(ByteString& output, const std::int64_t value) {
    append_u64(output, static_cast<std::uint64_t>(value));
}

[[nodiscard]] CommandResponse response(const CommandRequest& request,
                                       const ResponseStatus status,
                                       ByteString payload = {}) {
    return CommandResponse{request.request_id(), status, 0U, std::move(payload)};
}

[[nodiscard]] ResponseStatus response_status(const ErrorCode code) noexcept {
    switch (code) {
        case ErrorCode::invalid_argument:
        case ErrorCode::invalid_value:
        case ErrorCode::overflow:
            return ResponseStatus::invalid_request;
        case ErrorCode::memory_limit_exceeded:
            return ResponseStatus::memory_limit_exceeded;
        case ErrorCode::io_error:
        case ErrorCode::config_error:
        case ErrorCode::internal_error:
            return ResponseStatus::internal_error;
    }
    return ResponseStatus::internal_error;
}

template <typename T>
[[nodiscard]] CommandResponse storage_error(const CommandRequest& request,
                                            const Result<T>& result) {
    const Status& error = result.error();
    return response(request, response_status(*error.error_code()),
                    bytes_from_text(error.message()));
}

[[nodiscard]] std::optional<std::int64_t> parse_integer(const ByteString& bytes) noexcept {
    if (bytes.empty()) return std::nullopt;
    const char* const begin = reinterpret_cast<const char*>(bytes.data());
    const char* const end = begin + bytes.size();
    std::int64_t value = 0;
    const auto parsed = std::from_chars(begin, end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != end) return std::nullopt;
    return value;
}

}  // namespace

CommandResponse CommandDispatcher::dispatch(const CommandRequest& request) const {
    if (const auto invalid = validator_.validate(request)) {
        return CommandResponse{
            .request_id = request.request_id(),
            .status = ResponseStatus::invalid_request,
            .payload = bytes_from_text(invalid->message),
        };
    }

    if (request.command() == CommandType::ping) {
        ByteString payload = request.arguments().empty()
                                 ? bytes_from_text("PONG")
                                 : request.arguments().front();
        return CommandResponse{
            .request_id = request.request_id(),
            .status = ResponseStatus::ok,
            .payload = std::move(payload),
        };
    }

    return CommandResponse{
        .request_id = request.request_id(),
        .status = ResponseStatus::not_implemented,
        .payload = bytes_from_text("Not Implemented"),
    };
}

CommandResponse StorageCommandDispatcher::dispatch(const CommandRequest& request) const {
    if (const auto invalid = validator_.validate(request)) {
        return response(request, ResponseStatus::invalid_request,
                        bytes_from_text(invalid->message));
    }
    const auto arguments = request.arguments();
    if (request.command() == CommandType::ping) {
        return response(request, ResponseStatus::ok,
                        arguments.empty() ? bytes_from_text("PONG") : arguments.front());
    }

    switch (request.command()) {
        case CommandType::get: {
            const auto result = store_->get(string_from_bytes(arguments[0U]));
            if (!result.has_value()) return storage_error(request, result);
            if (!result.value()) return response(request, ResponseStatus::not_found);
            return response(request, ResponseStatus::ok,
                            bytes_from_text(result.value()->value));
        }
        case CommandType::set: {
            const auto result = store_->set(string_from_bytes(arguments[0U]),
                                            string_from_bytes(arguments[1U]));
            if (!result.has_value()) return storage_error(request, result);
            ByteString payload;
            payload.reserve(9U);
            append_u64(payload, result.value().version);
            payload.push_back(result.value().inserted ? std::byte{1U} : std::byte{0U});
            return response(request, ResponseStatus::ok, std::move(payload));
        }
        case CommandType::delete_key: {
            const auto result = store_->erase(string_from_bytes(arguments[0U]));
            if (!result.has_value()) return storage_error(request, result);
            return response(request, ResponseStatus::ok,
                            ByteString{result.value() ? std::byte{1U} : std::byte{0U}});
        }
        case CommandType::exists: {
            const auto result = store_->exists(string_from_bytes(arguments[0U]));
            if (!result.has_value()) return storage_error(request, result);
            return response(request, ResponseStatus::ok,
                            ByteString{result.value() ? std::byte{1U} : std::byte{0U}});
        }
        case CommandType::expire: {
            const auto ttl = parse_integer(arguments[1U]);
            if (!ttl || *ttl <= 0) {
                return response(request, ResponseStatus::invalid_request,
                                bytes_from_text("EXPIRE TTL must be a positive integer"));
            }
            const auto result = store_->expire(
                string_from_bytes(arguments[0U]), std::chrono::milliseconds{*ttl});
            if (!result.has_value()) return storage_error(request, result);
            return response(request, ResponseStatus::ok,
                            ByteString{result.value() ? std::byte{1U} : std::byte{0U}});
        }
        case CommandType::ttl: {
            const auto result = store_->ttl(string_from_bytes(arguments[0U]));
            if (!result.has_value()) return storage_error(request, result);
            if (result.value().status == storage::TtlStatus::missing) {
                return response(request, ResponseStatus::not_found);
            }
            ByteString payload;
            payload.reserve(8U);
            append_i64(payload, result.value().status == storage::TtlStatus::persistent
                                    ? -1
                                    : result.value().remaining.count());
            return response(request, ResponseStatus::ok, std::move(payload));
        }
        case CommandType::mget: {
            std::vector<storage::Key> keys;
            keys.reserve(arguments.size());
            for (const auto& argument : arguments) keys.push_back(string_from_bytes(argument));
            const auto result = store_->mget(keys);
            if (!result.has_value()) return storage_error(request, result);
            if (result.value().size() > std::numeric_limits<std::uint32_t>::max()) {
                return response(request, ResponseStatus::internal_error,
                                bytes_from_text("MGET result is too large"));
            }
            ByteString payload;
            append_u32(payload, static_cast<std::uint32_t>(result.value().size()));
            for (const auto& item : result.value()) {
                payload.push_back(item ? std::byte{1U} : std::byte{0U});
                if (!item) continue;
                if (item->value.size() > std::numeric_limits<std::uint32_t>::max()) {
                    return response(request, ResponseStatus::internal_error,
                                    bytes_from_text("MGET value is too large"));
                }
                append_u32(payload, static_cast<std::uint32_t>(item->value.size()));
                const ByteString value = bytes_from_text(item->value);
                payload.insert(payload.end(), value.begin(), value.end());
            }
            return response(request, ResponseStatus::ok, std::move(payload));
        }
        case CommandType::mset: {
            std::vector<storage::KeyValue> items;
            items.reserve(arguments.size() / 2U);
            for (std::size_t index = 0U; index < arguments.size(); index += 2U) {
                items.push_back(storage::KeyValue{string_from_bytes(arguments[index]),
                                                   string_from_bytes(arguments[index + 1U])});
            }
            const auto result = store_->mset(std::move(items));
            if (!result.has_value()) return storage_error(request, result);
            if (result.value().inserted > std::numeric_limits<std::uint32_t>::max() ||
                result.value().updated > std::numeric_limits<std::uint32_t>::max() ||
                result.value().versions.size() > std::numeric_limits<std::uint32_t>::max()) {
                return response(request, ResponseStatus::internal_error,
                                bytes_from_text("MSET result is too large"));
            }
            ByteString payload;
            payload.reserve(12U + result.value().versions.size() * 8U);
            append_u32(payload, static_cast<std::uint32_t>(result.value().inserted));
            append_u32(payload, static_cast<std::uint32_t>(result.value().updated));
            append_u32(payload, static_cast<std::uint32_t>(result.value().versions.size()));
            for (const auto version : result.value().versions) append_u64(payload, version);
            return response(request, ResponseStatus::ok, std::move(payload));
        }
        case CommandType::incr:
        case CommandType::decr: {
            std::int64_t delta = 1;
            if (arguments.size() == 2U) {
                const auto parsed = parse_integer(arguments[1U]);
                if (!parsed) {
                    return response(request, ResponseStatus::invalid_request,
                                    bytes_from_text("numeric delta must be an integer"));
                }
                delta = *parsed;
            }
            const auto result = request.command() == CommandType::incr
                                    ? store_->incr(string_from_bytes(arguments[0U]), delta)
                                    : store_->decr(string_from_bytes(arguments[0U]), delta);
            if (!result.has_value()) return storage_error(request, result);
            ByteString payload;
            payload.reserve(17U);
            append_i64(payload, result.value().value);
            append_u64(payload, result.value().version);
            payload.push_back(result.value().inserted ? std::byte{1U} : std::byte{0U});
            return response(request, ResponseStatus::ok, std::move(payload));
        }
        case CommandType::ping:
            break;
    }
    return response(request, ResponseStatus::internal_error,
                    bytes_from_text("unreachable command"));
}

}  // namespace memkv::protocol

#include "memkv/protocol/command.hpp"

#include <cstddef>
#include <string>
#include <utility>

namespace memkv::protocol {
namespace {

[[nodiscard]] ValidationError arity_error(const CommandRequest& request,
                                          const std::string_view expectation) {
    return ValidationError{std::string{to_string(request.command())} + " expects " +
                           std::string{expectation}};
}

[[nodiscard]] bool has_empty_key(const CommandRequest& request) noexcept {
    const auto arguments = request.arguments();
    switch (request.command()) {
        case CommandType::ping:
            return false;
        case CommandType::get:
        case CommandType::set:
        case CommandType::delete_key:
        case CommandType::exists:
        case CommandType::ttl:
        case CommandType::expire:
        case CommandType::incr:
        case CommandType::decr:
            return !arguments.empty() && arguments.front().empty();
        case CommandType::mget:
            for (const auto& key : arguments) {
                if (key.empty()) {
                    return true;
                }
            }
            return false;
        case CommandType::mset:
            for (std::size_t index = 0U; index < arguments.size(); index += 2U) {
                if (arguments[index].empty()) {
                    return true;
                }
            }
            return false;
    }
    return true;
}

}  // namespace

std::optional<CommandType> command_from_opcode(const std::uint8_t opcode) noexcept {
    switch (opcode) {
        case static_cast<std::uint8_t>(CommandType::ping): return CommandType::ping;
        case static_cast<std::uint8_t>(CommandType::get): return CommandType::get;
        case static_cast<std::uint8_t>(CommandType::set): return CommandType::set;
        case static_cast<std::uint8_t>(CommandType::delete_key): return CommandType::delete_key;
        case static_cast<std::uint8_t>(CommandType::exists): return CommandType::exists;
        case static_cast<std::uint8_t>(CommandType::ttl): return CommandType::ttl;
        case static_cast<std::uint8_t>(CommandType::expire): return CommandType::expire;
        case static_cast<std::uint8_t>(CommandType::mget): return CommandType::mget;
        case static_cast<std::uint8_t>(CommandType::mset): return CommandType::mset;
        case static_cast<std::uint8_t>(CommandType::incr): return CommandType::incr;
        case static_cast<std::uint8_t>(CommandType::decr): return CommandType::decr;
        default: return std::nullopt;
    }
}

CommandRequest::CommandRequest(const CommandType command,
                               const std::uint64_t request_id,
                               const std::uint16_t flags,
                               std::vector<ByteString> arguments) noexcept
    : command_(command),
      request_id_(request_id),
      flags_(flags),
      arguments_(std::move(arguments)) {}

std::optional<ValidationError> CommandValidator::validate(
    const CommandRequest& request) const {
    if (request.flags() != 0U) {
        return ValidationError{"request flags must be zero for protocol version 1"};
    }

    const std::size_t count = request.arguments().size();
    switch (request.command()) {
        case CommandType::ping:
            if (count > 1U) return arity_error(request, "zero or one argument");
            break;
        case CommandType::get:
        case CommandType::delete_key:
        case CommandType::exists:
        case CommandType::ttl:
            if (count != 1U) return arity_error(request, "exactly one argument");
            break;
        case CommandType::expire:
            if (count != 2U) return arity_error(request, "a key and TTL in milliseconds");
            break;
        case CommandType::set:
            if (count != 2U) return arity_error(request, "exactly two arguments");
            break;
        case CommandType::mget:
            if (count == 0U) return arity_error(request, "at least one argument");
            break;
        case CommandType::mset:
            if (count < 2U || (count % 2U) != 0U) {
                return arity_error(request, "one or more key/value pairs");
            }
            break;
        case CommandType::incr:
        case CommandType::decr:
            if (count < 1U || count > 2U) {
                return arity_error(request, "a key and optional delta");
            }
            break;
        default:
            return ValidationError{"unknown command type"};
    }

    if (has_empty_key(request)) {
        return ValidationError{"keys must not be empty"};
    }
    return std::nullopt;
}

}  // namespace memkv::protocol

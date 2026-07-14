#pragma once

#include "memkv/protocol/protocol_types.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace memkv::protocol {

enum class CommandType : std::uint8_t {
    ping = 0x01U,
    get = 0x10U,
    set = 0x11U,
    delete_key = 0x12U,
    exists = 0x13U,
    ttl = 0x14U,
    expire = 0x19U,
    mget = 0x15U,
    mset = 0x16U,
    incr = 0x17U,
    decr = 0x18U,
};

[[nodiscard]] std::optional<CommandType> command_from_opcode(std::uint8_t opcode) noexcept;
[[nodiscard]] constexpr std::string_view to_string(const CommandType command) noexcept {
    switch (command) {
        case CommandType::ping: return "PING";
        case CommandType::get: return "GET";
        case CommandType::set: return "SET";
        case CommandType::delete_key: return "DELETE";
        case CommandType::exists: return "EXISTS";
        case CommandType::ttl: return "TTL";
        case CommandType::expire: return "EXPIRE";
        case CommandType::mget: return "MGET";
        case CommandType::mset: return "MSET";
        case CommandType::incr: return "INCR";
        case CommandType::decr: return "DECR";
    }
    return "UNKNOWN";
}

/** Socket-independent, binary-safe command request value. */
class CommandRequest final {
public:
    CommandRequest(CommandType command,
                   std::uint64_t request_id,
                   std::uint16_t flags,
                   std::vector<ByteString> arguments) noexcept;

    [[nodiscard]] CommandType command() const noexcept { return command_; }
    [[nodiscard]] std::uint64_t request_id() const noexcept { return request_id_; }
    [[nodiscard]] std::uint16_t flags() const noexcept { return flags_; }
    [[nodiscard]] std::span<const ByteString> arguments() const noexcept { return arguments_; }

private:
    CommandType command_;
    std::uint64_t request_id_;
    std::uint16_t flags_;
    std::vector<ByteString> arguments_;
};

struct CommandResponse final {
    std::uint64_t request_id{0U};
    ResponseStatus status{ResponseStatus::ok};
    std::uint16_t flags{0U};
    ByteString payload;
};

struct ValidationError final {
    std::string message;
};

/** Stateless command-shape and key validation. */
class CommandValidator final {
public:
    [[nodiscard]] std::optional<ValidationError> validate(
        const CommandRequest& request) const;
};

}  // namespace memkv::protocol

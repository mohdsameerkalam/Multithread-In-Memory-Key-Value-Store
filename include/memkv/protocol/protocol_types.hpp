#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace memkv::protocol {

inline constexpr std::uint16_t frame_magic = 0x4D4BU;
inline constexpr std::uint8_t protocol_version = 1U;
inline constexpr std::size_t frame_header_size = 18U;

using ByteString = std::vector<std::byte>;

enum class ResponseStatus : std::uint8_t {
    ok = 0U,
    malformed_request = 1U,
    unsupported_version = 2U,
    unknown_command = 3U,
    invalid_request = 4U,
    frame_too_large = 5U,
    not_implemented = 6U,
    internal_error = 7U,
    not_found = 8U,
    memory_limit_exceeded = 9U,
};

struct ProtocolError final {
    ResponseStatus status{ResponseStatus::malformed_request};
    std::uint64_t request_id{0U};
    std::string message;
};

}  // namespace memkv::protocol

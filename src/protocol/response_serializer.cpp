#include "memkv/protocol/response_serializer.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <stdexcept>
#include <string_view>

namespace memkv::protocol {
namespace {

void append_u16(ByteString& output, const std::uint16_t value) {
    output.push_back(static_cast<std::byte>((value >> 8U) & 0xFFU));
    output.push_back(static_cast<std::byte>(value & 0xFFU));
}

void append_u32(ByteString& output, const std::uint32_t value) {
    for (int shift = 24; shift >= 0; shift -= 8) {
        output.push_back(static_cast<std::byte>((value >> static_cast<unsigned>(shift)) & 0xFFU));
    }
}

void append_u64(ByteString& output, const std::uint64_t value) {
    for (int shift = 56; shift >= 0; shift -= 8) {
        output.push_back(static_cast<std::byte>((value >> static_cast<unsigned>(shift)) & 0xFFU));
    }
}

[[nodiscard]] ByteString error_payload(const std::string_view message) {
    const auto characters = std::span{message.data(), message.size()};
    const auto bytes = std::as_bytes(characters);
    return ByteString{bytes.begin(), bytes.end()};
}

}  // namespace

ByteString ResponseSerializer::serialize(const CommandResponse& response) const {
    if (response.payload.size() > std::numeric_limits<std::uint32_t>::max()) {
        throw std::length_error{"protocol: response payload exceeds uint32 wire length"};
    }

    ByteString output;
    output.reserve(frame_header_size + response.payload.size());
    append_u16(output, frame_magic);
    output.push_back(static_cast<std::byte>(protocol_version));
    output.push_back(static_cast<std::byte>(response.status));
    append_u16(output, response.flags);
    append_u64(output, response.request_id);
    append_u32(output, static_cast<std::uint32_t>(response.payload.size()));
    output.insert(output.end(), response.payload.begin(), response.payload.end());
    return output;
}

ByteString ResponseSerializer::serialize_error(const ProtocolError& error) const {
    return serialize(CommandResponse{
        .request_id = error.request_id,
        .status = error.status,
        .payload = error_payload(error.message),
    });
}

}  // namespace memkv::protocol

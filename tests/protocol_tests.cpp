#include "memkv/protocol/dispatcher.hpp"
#include "memkv/protocol/parser.hpp"
#include "memkv/protocol/response_serializer.hpp"
#include "memkv/protocol/session.hpp"
#include "memkv/storage/kv_store.hpp"
#include "test_support.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using memkv::protocol::ByteString;
using memkv::protocol::CommandType;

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

[[nodiscard]] ByteString bytes(const std::string_view text) {
    const auto characters = std::span{text.data(), text.size()};
    const auto raw = std::as_bytes(characters);
    return ByteString{raw.begin(), raw.end()};
}

[[nodiscard]] ByteString request_frame(const std::uint8_t opcode,
                                       const std::uint64_t request_id,
                                       const std::vector<ByteString>& arguments,
                                       const std::uint16_t flags = 0U) {
    ByteString body;
    append_u16(body, static_cast<std::uint16_t>(arguments.size()));
    for (const auto& argument : arguments) {
        append_u32(body, static_cast<std::uint32_t>(argument.size()));
        body.insert(body.end(), argument.begin(), argument.end());
    }

    ByteString frame;
    append_u16(frame, memkv::protocol::frame_magic);
    frame.push_back(static_cast<std::byte>(memkv::protocol::protocol_version));
    frame.push_back(static_cast<std::byte>(opcode));
    append_u16(frame, flags);
    append_u64(frame, request_id);
    append_u32(frame, static_cast<std::uint32_t>(body.size()));
    frame.insert(frame.end(), body.begin(), body.end());
    return frame;
}

[[nodiscard]] ByteString request_frame(const CommandType command,
                                       const std::uint64_t request_id,
                                       const std::vector<ByteString>& arguments) {
    return request_frame(static_cast<std::uint8_t>(command), request_id, arguments);
}

[[nodiscard]] std::uint32_t read_u32(const ByteString& bytes_value,
                                     const std::size_t position) {
    std::uint32_t value = 0U;
    for (std::size_t index = 0U; index < 4U; ++index) {
        value = (value << 8U) |
                std::to_integer<std::uint8_t>(bytes_value[position + index]);
    }
    return value;
}

[[nodiscard]] std::uint64_t read_u64(const ByteString& bytes_value,
                                     const std::size_t position) {
    std::uint64_t value = 0U;
    for (std::size_t index = 0U; index < 8U; ++index) {
        value = (value << 8U) |
                std::to_integer<std::uint8_t>(bytes_value[position + index]);
    }
    return value;
}

[[nodiscard]] std::string response_payload(const ByteString& frame) {
    const std::size_t length = read_u32(frame, 14U);
    std::string text;
    text.reserve(length);
    for (std::size_t index = 0U; index < length; ++index) {
        text.push_back(static_cast<char>(std::to_integer<unsigned char>(
            frame[memkv::protocol::frame_header_size + index])));
    }
    return text;
}

void verify_valid_requests() {
    const std::pair<CommandType, std::vector<ByteString>> cases[] = {
        {CommandType::ping, {}},
        {CommandType::get, {bytes("key")}},
        {CommandType::set, {bytes("key"), bytes("value")}},
        {CommandType::delete_key, {bytes("key")}},
        {CommandType::exists, {bytes("key")}},
        {CommandType::ttl, {bytes("key")}},
        {CommandType::expire, {bytes("key"), bytes("1000")}},
        {CommandType::mget, {bytes("a"), bytes("b")}},
        {CommandType::mset, {bytes("a"), bytes("1"), bytes("b"), bytes("2")}},
        {CommandType::incr, {bytes("counter")}},
        {CommandType::decr, {bytes("counter"), bytes("2")}},
    };

    std::uint64_t request_id = 1U;
    for (const auto& [command, arguments] : cases) {
        memkv::protocol::ProtocolParser parser;
        const auto parsed = parser.feed(request_frame(command, request_id, arguments));
        memkv::test::require(!parsed.error && parsed.requests.size() == 1U,
                             "valid command frame must parse");
        memkv::test::require(parsed.requests.front().command() == command &&
                                 parsed.requests.front().request_id() == request_id,
                             "parsed command metadata must be preserved");
        ++request_id;
    }

    ByteString binary_key{std::byte{'a'}, std::byte{0}, std::byte{'b'}};
    memkv::protocol::ProtocolParser parser;
    const auto parsed = parser.feed(request_frame(CommandType::get, 99U, {binary_key}));
    memkv::test::require(!parsed.error &&
                             parsed.requests.front().arguments().front() == binary_key,
                         "arguments must remain binary-safe");
}

void verify_dispatch_and_serialization() {
    const memkv::protocol::CommandDispatcher dispatcher;
    const auto pong = dispatcher.dispatch(
        memkv::protocol::CommandRequest{CommandType::ping, 7U, 0U, {}});
    memkv::test::require(pong.status == memkv::protocol::ResponseStatus::ok &&
                             std::string{reinterpret_cast<const char*>(pong.payload.data()),
                                         pong.payload.size()} == "PONG",
                         "PING must return PONG without storage");

    const auto unimplemented = dispatcher.dispatch(
        memkv::protocol::CommandRequest{CommandType::get, 8U, 0U, {bytes("key")}});
    memkv::test::require(
        unimplemented.status == memkv::protocol::ResponseStatus::not_implemented,
        "storage-dependent commands must be recognized but unimplemented");

    const auto invalid = dispatcher.dispatch(
        memkv::protocol::CommandRequest{CommandType::set, 9U, 0U, {bytes("key")}});
    memkv::test::require(invalid.status == memkv::protocol::ResponseStatus::invalid_request,
                         "dispatcher must reject invalid direct command objects");

    const memkv::protocol::ResponseSerializer serializer;
    const ByteString frame = serializer.serialize(unimplemented);
    memkv::test::require(frame.size() == memkv::protocol::frame_header_size + 15U,
                         "response frame length must include the payload");
    memkv::test::require(read_u64(frame, 6U) == 8U &&
                             std::to_integer<std::uint8_t>(frame[3U]) ==
                                 static_cast<std::uint8_t>(
                                     memkv::protocol::ResponseStatus::not_implemented),
                         "serialized response must retain ID and status");
    memkv::test::require(response_payload(frame) == "Not Implemented",
                         "serialized response payload must be exact");
}

void verify_storage_dispatch() {
    memkv::storage::StoreOptions options;
    options.shard_count = 1U;
    options.initial_capacity_per_shard = 8U;
    options.expiration_worker_count = 1U;
    memkv::storage::KVStore store{options};
    const memkv::protocol::StorageCommandDispatcher dispatcher{store};

    const auto set = dispatcher.dispatch(memkv::protocol::CommandRequest{
        CommandType::set, 100U, 0U, {bytes("binary-key"), bytes("value")}});
    memkv::test::require(set.status == memkv::protocol::ResponseStatus::ok &&
                             set.payload.size() == 9U &&
                             std::to_integer<std::uint8_t>(set.payload.back()) == 1U,
                         "SET must publish version and insertion status");
    const auto get = dispatcher.dispatch(memkv::protocol::CommandRequest{
        CommandType::get, 101U, 0U, {bytes("binary-key")}});
    memkv::test::require(get.status == memkv::protocol::ResponseStatus::ok &&
                             get.payload == bytes("value"),
                         "GET must return the stored binary value");
    const auto exists = dispatcher.dispatch(memkv::protocol::CommandRequest{
        CommandType::exists, 102U, 0U, {bytes("binary-key")}});
    memkv::test::require(exists.status == memkv::protocol::ResponseStatus::ok &&
                             exists.payload == ByteString{std::byte{1U}},
                         "EXISTS must return a boolean byte");

    const auto increment = dispatcher.dispatch(memkv::protocol::CommandRequest{
        CommandType::incr, 103U, 0U, {bytes("counter"), bytes("3")}});
    memkv::test::require(increment.status == memkv::protocol::ResponseStatus::ok &&
                             increment.payload.size() == 17U &&
                             read_u64(increment.payload, 0U) == 3U,
                         "INCR must return the signed value, version, and insertion flag");
    const auto invalid_increment = dispatcher.dispatch(memkv::protocol::CommandRequest{
        CommandType::incr, 104U, 0U, {bytes("counter"), bytes("not-a-number")}});
    memkv::test::require(
        invalid_increment.status == memkv::protocol::ResponseStatus::invalid_request,
        "invalid numeric input must be a typed client error");

    const auto multiple = dispatcher.dispatch(memkv::protocol::CommandRequest{
        CommandType::mset, 105U, 0U,
        {bytes("a"), bytes("1"), bytes("b"), bytes("2")}});
    memkv::test::require(multiple.status == memkv::protocol::ResponseStatus::ok &&
                             multiple.payload.size() == 28U,
                         "MSET must return counts and one version per item");
    const auto fetched = dispatcher.dispatch(memkv::protocol::CommandRequest{
        CommandType::mget, 106U, 0U, {bytes("a"), bytes("missing"), bytes("b")}});
    memkv::test::require(fetched.status == memkv::protocol::ResponseStatus::ok &&
                             read_u32(fetched.payload, 0U) == 3U,
                         "MGET must preserve result cardinality and missing entries");

    const auto erased = dispatcher.dispatch(memkv::protocol::CommandRequest{
        CommandType::delete_key, 107U, 0U, {bytes("binary-key")}});
    const auto missing = dispatcher.dispatch(memkv::protocol::CommandRequest{
        CommandType::get, 108U, 0U, {bytes("binary-key")}});
    memkv::test::require(erased.payload == ByteString{std::byte{1U}} &&
                             missing.status == memkv::protocol::ResponseStatus::not_found,
                         "DELETE must remove the key and GET must report not-found");
}

void verify_invalid_and_malformed_requests() {
    memkv::protocol::ProtocolParser empty_parser;
    const auto empty = empty_parser.feed({});
    memkv::test::require(empty.requests.empty() && !empty.error && !empty_parser.finish(),
                         "empty stream must not invent a request");

    auto empty_body = request_frame(CommandType::ping, 1U, {});
    empty_body.resize(memkv::protocol::frame_header_size);
    std::fill(empty_body.begin() + 14, empty_body.end(), std::byte{0});
    memkv::protocol::ProtocolParser empty_body_parser;
    memkv::test::require(empty_body_parser.feed(empty_body).error.has_value(),
                         "frame with a missing argument count must fail");

    auto bad_magic = request_frame(CommandType::ping, 2U, {});
    bad_magic[0U] = std::byte{0};
    memkv::protocol::ProtocolParser magic_parser;
    memkv::test::require(magic_parser.feed(bad_magic).error->status ==
                             memkv::protocol::ResponseStatus::malformed_request,
                         "bad magic must be classified as malformed");

    auto bad_version = request_frame(CommandType::ping, 3U, {});
    bad_version[2U] = std::byte{2};
    memkv::protocol::ProtocolParser version_parser;
    memkv::test::require(version_parser.feed(bad_version).error->status ==
                             memkv::protocol::ResponseStatus::unsupported_version,
                         "unsupported version must be classified explicitly");

    memkv::protocol::ProtocolParser opcode_parser;
    const auto unknown = opcode_parser.feed(request_frame(0xFFU, 4U, {}));
    memkv::test::require(unknown.error->status ==
                             memkv::protocol::ResponseStatus::unknown_command,
                         "unknown opcode must be rejected");

    memkv::protocol::ProtocolParser arity_parser;
    const auto invalid_arity = arity_parser.feed(request_frame(CommandType::get, 5U, {}));
    memkv::test::require(invalid_arity.error->status ==
                             memkv::protocol::ResponseStatus::invalid_request,
                         "invalid command arity must be rejected");

    const auto complete = request_frame(CommandType::set, 6U, {bytes("key"), bytes("value")});
    memkv::protocol::ProtocolParser truncated_parser;
    memkv::test::require(!truncated_parser.feed(
                              std::span<const std::byte>{complete}.first(10U)).error,
                         "partial frames must wait for more bytes");
    memkv::test::require(truncated_parser.finish()->status ==
                             memkv::protocol::ResponseStatus::malformed_request,
                         "truncated final frame must fail at end of stream");
}

void verify_large_request_limits() {
    constexpr std::size_t maximum_body = 128U;
    memkv::protocol::ParserLimits limits{
        .maximum_frame_body_bytes = maximum_body,
        .maximum_buffered_bytes = 512U,
        .maximum_arguments = 8U,
    };
    ByteString large_argument(maximum_body - 6U, std::byte{0x5A});
    memkv::protocol::ProtocolParser accepted_parser{limits};
    const auto accepted = accepted_parser.feed(
        request_frame(CommandType::ping, 10U, {large_argument}));
    memkv::test::require(!accepted.error && accepted.requests.size() == 1U,
                         "request exactly at the frame limit must parse");

    auto oversized = request_frame(CommandType::ping, 11U, {});
    oversized[14U] = std::byte{0};
    oversized[15U] = std::byte{0};
    oversized[16U] = std::byte{0};
    oversized[17U] = static_cast<std::byte>(maximum_body + 1U);
    memkv::protocol::ProtocolParser rejected_parser{limits};
    const auto rejected = rejected_parser.feed(oversized);
    memkv::test::require(rejected.error->status ==
                             memkv::protocol::ResponseStatus::frame_too_large,
                         "oversized request must fail from its header alone");
}

void verify_pipelining_and_partial_packets() {
    ByteString packet = request_frame(CommandType::ping, 20U, {});
    const auto get = request_frame(CommandType::get, 21U, {bytes("key")});
    const auto echo = request_frame(CommandType::ping, 22U, {bytes("hello")});
    packet.insert(packet.end(), get.begin(), get.end());
    packet.insert(packet.end(), echo.begin(), echo.end());

    const memkv::protocol::CommandDispatcher dispatcher;
    memkv::protocol::ProtocolSession session{dispatcher};
    const auto pipelined = session.process(packet);
    memkv::test::require(!pipelined.close_connection && pipelined.responses.size() == 3U,
                         "all pipelined commands must produce ordered responses");
    memkv::test::require(read_u64(pipelined.responses[0U], 6U) == 20U &&
                             read_u64(pipelined.responses[1U], 6U) == 21U &&
                             read_u64(pipelined.responses[2U], 6U) == 22U,
                         "pipeline response order must match request order");
    memkv::test::require(response_payload(pipelined.responses[0U]) == "PONG" &&
                             response_payload(pipelined.responses[2U]) == "hello",
                         "pipeline responses must retain command results");

    const auto split = request_frame(CommandType::ping, 23U, {});
    memkv::protocol::ProtocolSession partial_session{dispatcher};
    const auto first = partial_session.process(
        std::span<const std::byte>{split}.first(7U));
    const auto second = partial_session.process(
        std::span<const std::byte>{split}.subspan(7U));
    memkv::test::require(first.responses.empty() && second.responses.size() == 1U,
                         "a command split across packets must parse once complete");

    auto malformed = request_frame(CommandType::ping, 24U, {});
    malformed[0U] = std::byte{0};
    const auto failed = partial_session.process(malformed);
    memkv::test::require(failed.close_connection && failed.responses.size() == 1U,
                         "malformed input must emit an error and close decision");
}

}  // namespace

int main() {
    try {
        verify_valid_requests();
        verify_dispatch_and_serialization();
        verify_storage_dispatch();
        verify_invalid_and_malformed_requests();
        verify_large_request_limits();
        verify_pipelining_and_partial_packets();
        std::cout << "[PASS] protocol\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "[FAIL] protocol: " << exception.what() << '\n';
        return 1;
    }
}

#pragma once

#include "memkv/protocol/dispatcher.hpp"
#include "memkv/protocol/parser.hpp"
#include "memkv/protocol/response_serializer.hpp"

#include <span>
#include <vector>

namespace memkv::protocol {

struct SessionResult final {
    std::vector<ByteString> responses;
    bool close_connection{false};
};

/** Per-client, socket-independent parser/dispatch/serialization pipeline. */
class ProtocolSession final {
public:
    explicit ProtocolSession(const ICommandDispatcher& dispatcher,
                             ParserLimits limits = {});

    ProtocolSession(const ProtocolSession&) = delete;
    ProtocolSession& operator=(const ProtocolSession&) = delete;
    ProtocolSession(ProtocolSession&&) noexcept = default;
    ProtocolSession& operator=(ProtocolSession&&) noexcept = default;

    [[nodiscard]] SessionResult process(std::span<const std::byte> bytes);
    [[nodiscard]] SessionResult finish();

private:
    const ICommandDispatcher* dispatcher_;
    ProtocolParser parser_;
    ResponseSerializer serializer_;
};

}  // namespace memkv::protocol

#pragma once

#include "memkv/protocol/command.hpp"

namespace memkv::protocol {

/** Stateless encoder for binary response frames. */
class ResponseSerializer final {
public:
    [[nodiscard]] ByteString serialize(const CommandResponse& response) const;
    [[nodiscard]] ByteString serialize_error(const ProtocolError& error) const;
};

}  // namespace memkv::protocol

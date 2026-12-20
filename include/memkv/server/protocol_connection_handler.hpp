#pragma once

#include "memkv/network/tcp_server.hpp"
#include "memkv/protocol/dispatcher.hpp"
#include "memkv/protocol/parser.hpp"
#include "memkv/protocol/session.hpp"

#include <cstddef>
#include <unordered_map>

namespace memkv::server {

/** Reactor-thread adapter that owns exactly one incremental protocol session per client. */
class ProtocolConnectionHandler final : public network::ConnectionHandler {
public:
    explicit ProtocolConnectionHandler(
        const protocol::ICommandDispatcher& dispatcher,
        protocol::ParserLimits parser_limits = {},
        std::size_t maximum_response_batch_bytes = 2U * 1024U * 1024U) noexcept;

    void on_connected(network::ConnectionId id,
                      std::string_view peer_address) noexcept override;
    [[nodiscard]] network::DataResult on_data(
        network::ConnectionId id, std::span<const std::byte> data) noexcept override;
    void on_disconnected(network::ConnectionId id,
                         network::ConnectionCloseReason reason) noexcept override;

    [[nodiscard]] std::size_t session_count() const noexcept { return sessions_.size(); }

private:
    const protocol::ICommandDispatcher* dispatcher_;
    protocol::ParserLimits parser_limits_;
    std::size_t maximum_response_batch_bytes_;
    std::unordered_map<std::uint64_t, protocol::ProtocolSession> sessions_;
};

}  // namespace memkv::server

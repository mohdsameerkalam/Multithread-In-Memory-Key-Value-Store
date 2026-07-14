#pragma once

#include "memkv/common/result.hpp"
#include "memkv/network/unique_fd.hpp"

#include <cstdint>
#include <optional>
#include <string>

namespace memkv::network {

struct AcceptedConnection final {
    UniqueFd socket;
    std::string peer_address;
};

/** Non-blocking IPv4 TCP listener. */
class TcpListener final {
public:
    [[nodiscard]] static Result<TcpListener> create(std::uint16_t port, int backlog);

    TcpListener(const TcpListener&) = delete;
    TcpListener& operator=(const TcpListener&) = delete;
    TcpListener(TcpListener&&) noexcept = default;
    TcpListener& operator=(TcpListener&&) noexcept = default;

    [[nodiscard]] int descriptor() const noexcept { return socket_.get(); }
    [[nodiscard]] std::uint16_t port() const noexcept { return port_; }

    /** Accepts one client, or returns an empty value when the queue is drained. */
    [[nodiscard]] Result<std::optional<AcceptedConnection>> accept_one() const;

private:
    TcpListener(UniqueFd socket, std::uint16_t port) noexcept
        : socket_(std::move(socket)), port_(port) {}

    UniqueFd socket_;
    std::uint16_t port_;
};

}  // namespace memkv::network

#include "memkv/network/tcp_listener.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

#include <array>
#include <cerrno>
#include <cstdint>
#include <optional>
#include <string>
#include <system_error>

namespace memkv::network {
namespace {

[[nodiscard]] Result<TcpListener> listener_error(const std::string& operation,
                                                 const int error_number) {
    return Result<TcpListener>::failure(
        ErrorCode::io_error,
        "network: " + operation + ": " + std::system_category().message(error_number));
}

[[nodiscard]] std::string peer_name(const sockaddr_in& address) {
    std::array<char, INET_ADDRSTRLEN> buffer{};
    const char* converted = ::inet_ntop(AF_INET, &address.sin_addr, buffer.data(), buffer.size());
    const std::string host = converted == nullptr ? "unknown" : std::string{converted};
    return host + ':' + std::to_string(ntohs(address.sin_port));
}

}  // namespace

Result<TcpListener> TcpListener::create(const std::uint16_t port, const int backlog) {
    if (backlog <= 0) {
        return Result<TcpListener>::failure(ErrorCode::invalid_argument,
                                            "network: listen backlog must be positive");
    }

    UniqueFd socket{::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)};
    if (!socket.valid()) {
        return listener_error("socket", errno);
    }

    constexpr int enabled = 1;
    if (::setsockopt(socket.get(), SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled)) != 0) {
        return listener_error("setsockopt SO_REUSEADDR", errno);
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons(port);
    if (::bind(socket.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
        return listener_error("bind port " + std::to_string(port), errno);
    }
    if (::listen(socket.get(), backlog) != 0) {
        return listener_error("listen", errno);
    }

    sockaddr_in bound_address{};
    socklen_t bound_size = sizeof(bound_address);
    if (::getsockname(socket.get(), reinterpret_cast<sockaddr*>(&bound_address), &bound_size) != 0) {
        return listener_error("getsockname", errno);
    }

    return Result<TcpListener>::success(
        TcpListener{std::move(socket), ntohs(bound_address.sin_port)});
}

Result<std::optional<AcceptedConnection>> TcpListener::accept_one() const {
    sockaddr_in address{};
    socklen_t address_size = sizeof(address);
    UniqueFd client{::accept4(socket_.get(), reinterpret_cast<sockaddr*>(&address),
                              &address_size, SOCK_NONBLOCK | SOCK_CLOEXEC)};
    if (!client.valid()) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return Result<std::optional<AcceptedConnection>>::success(std::nullopt);
        }
        if (errno == EINTR || errno == ECONNABORTED) {
            return Result<std::optional<AcceptedConnection>>::success(std::nullopt);
        }
        return Result<std::optional<AcceptedConnection>>::failure(
            ErrorCode::io_error,
            "network: accept4: " + std::system_category().message(errno));
    }

    constexpr int enabled = 1;
    if (::setsockopt(client.get(), IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof(enabled)) != 0) {
        return Result<std::optional<AcceptedConnection>>::failure(
            ErrorCode::io_error,
            "network: setsockopt TCP_NODELAY: " + std::system_category().message(errno));
    }

    return Result<std::optional<AcceptedConnection>>::success(
        AcceptedConnection{std::move(client), peer_name(address)});
}

}  // namespace memkv::network

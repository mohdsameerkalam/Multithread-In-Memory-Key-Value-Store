#pragma once

#include "memkv/common/result.hpp"
#include "memkv/network/connection.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>

namespace memkv::network {

/** Single-reactor owner of all accepted connections. */
class ConnectionManager final {
public:
    explicit ConnectionManager(std::size_t maximum_connections);

    ConnectionManager(const ConnectionManager&) = delete;
    ConnectionManager& operator=(const ConnectionManager&) = delete;
    ConnectionManager(ConnectionManager&&) = delete;
    ConnectionManager& operator=(ConnectionManager&&) = delete;

    [[nodiscard]] Result<ConnectionId> add(UniqueFd socket, std::string peer_address);
    [[nodiscard]] Connection* find(int descriptor) noexcept;
    [[nodiscard]] const Connection* find(int descriptor) const noexcept;
    [[nodiscard]] Connection* first() noexcept;

    /** Closes and removes a connection. Missing descriptors are harmless. */
    [[nodiscard]] bool remove(int descriptor) noexcept;

    [[nodiscard]] std::size_t size() const noexcept { return connections_.size(); }
    [[nodiscard]] std::size_t capacity() const noexcept { return maximum_connections_; }

private:
    std::size_t maximum_connections_;
    std::uint64_t next_id_{1U};
    std::unordered_map<int, Connection> connections_;
};

}  // namespace memkv::network

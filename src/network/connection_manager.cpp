#include "memkv/network/connection_manager.hpp"

#include <limits>
#include <utility>

namespace memkv::network {

ConnectionManager::ConnectionManager(const std::size_t maximum_connections)
    : maximum_connections_(maximum_connections) {
    connections_.reserve(maximum_connections_);
}

Result<ConnectionId> ConnectionManager::add(UniqueFd socket, std::string peer_address) {
    if (!socket.valid()) {
        return Result<ConnectionId>::failure(ErrorCode::invalid_argument,
                                             "network: cannot add an invalid client socket");
    }
    if (maximum_connections_ == 0U || connections_.size() >= maximum_connections_) {
        return Result<ConnectionId>::failure(ErrorCode::io_error,
                                             "network: maximum connections reached");
    }
    if (next_id_ == std::numeric_limits<std::uint64_t>::max()) {
        return Result<ConnectionId>::failure(ErrorCode::internal_error,
                                             "network: connection ID space exhausted");
    }

    const int descriptor = socket.get();
    if (connections_.contains(descriptor)) {
        return Result<ConnectionId>::failure(ErrorCode::invalid_argument,
                                             "network: duplicate client descriptor");
    }

    const ConnectionId id{next_id_++};
    const auto [iterator, inserted] = connections_.emplace(
        descriptor, Connection{std::move(socket), id, std::move(peer_address)});
    static_cast<void>(iterator);
    if (!inserted) {
        return Result<ConnectionId>::failure(ErrorCode::internal_error,
                                             "network: failed to register client descriptor");
    }
    return Result<ConnectionId>::success(id);
}

Connection* ConnectionManager::find(const int descriptor) noexcept {
    const auto iterator = connections_.find(descriptor);
    return iterator == connections_.end() ? nullptr : &iterator->second;
}

const Connection* ConnectionManager::find(const int descriptor) const noexcept {
    const auto iterator = connections_.find(descriptor);
    return iterator == connections_.end() ? nullptr : &iterator->second;
}

Connection* ConnectionManager::first() noexcept {
    return connections_.empty() ? nullptr : &connections_.begin()->second;
}

bool ConnectionManager::remove(const int descriptor) noexcept {
    return connections_.erase(descriptor) != 0U;
}

}  // namespace memkv::network

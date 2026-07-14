#include "memkv/network/connection.hpp"

#include <sys/socket.h>

#include <cerrno>
#include <system_error>

namespace memkv::network {

Connection::Connection(UniqueFd socket,
                       const ConnectionId id,
                       std::string peer_address) noexcept
    : socket_(std::move(socket)), id_(id), peer_address_(std::move(peer_address)) {}

Connection::~Connection() {
    close();
}

Result<ReadOutcome> Connection::read_available(
    const std::span<std::byte> destination) const {
    if (!socket_.valid() || destination.empty()) {
        return Result<ReadOutcome>::failure(
            ErrorCode::invalid_argument,
            "network: connection read requires an open socket and non-empty destination");
    }

    const auto bytes_read = ::recv(socket_.get(), destination.data(), destination.size(), 0);
    if (bytes_read > 0) {
        return Result<ReadOutcome>::success(
            ReadOutcome{ReadState::data, static_cast<std::size_t>(bytes_read)});
    }
    if (bytes_read == 0) {
        return Result<ReadOutcome>::success(ReadOutcome{ReadState::peer_closed, 0U});
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
        return Result<ReadOutcome>::success(ReadOutcome{ReadState::would_block, 0U});
    }
    if (errno == EINTR) {
        return Result<ReadOutcome>::success(ReadOutcome{ReadState::would_block, 0U});
    }
    return Result<ReadOutcome>::failure(
        ErrorCode::io_error,
        "network: recv: " + std::system_category().message(errno));
}

void Connection::close() noexcept {
    if (socket_.valid()) {
        static_cast<void>(::shutdown(socket_.get(), SHUT_RDWR));
        socket_.reset();
    }
}

}  // namespace memkv::network

#include "memkv/network/connection.hpp"

#include <sys/socket.h>

#include <cerrno>
#include <limits>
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

Status Connection::enqueue_output(const std::span<const std::byte> bytes,
                                  const std::size_t maximum_pending_bytes) {
    const std::size_t pending = pending_output_bytes();
    if (bytes.size() > maximum_pending_bytes || pending > maximum_pending_bytes - bytes.size()) {
        return Status::error(ErrorCode::memory_limit_exceeded,
                             "network: per-connection output limit exceeded");
    }
    if (bytes.empty()) return Status::success();
    if (output_offset_ != 0U) {
        output_.erase(output_.begin(),
                      output_.begin() + static_cast<std::ptrdiff_t>(output_offset_));
        output_offset_ = 0U;
    }
    output_.insert(output_.end(), bytes.begin(), bytes.end());
    return Status::success();
}

Result<WriteOutcome> Connection::write_available() {
    if (!socket_.valid()) {
        return Result<WriteOutcome>::failure(ErrorCode::invalid_argument,
                                              "network: write requires an open socket");
    }
    const std::size_t pending = pending_output_bytes();
    if (pending == 0U) {
        return Result<WriteOutcome>::success(WriteOutcome{WriteState::drained, 0U});
    }
    const auto written = ::send(socket_.get(), output_.data() + output_offset_, pending,
                                MSG_NOSIGNAL);
    if (written > 0) {
        const std::size_t count = static_cast<std::size_t>(written);
        output_offset_ += count;
        if (output_offset_ == output_.size()) {
            output_.clear();
            output_offset_ = 0U;
            return Result<WriteOutcome>::success(
                WriteOutcome{WriteState::drained, count});
        }
        return Result<WriteOutcome>::success(
            WriteOutcome{WriteState::would_block, count});
    }
    if (written < 0 && errno == EINTR) {
        return Result<WriteOutcome>::success(
            WriteOutcome{WriteState::would_block, 0U});
    }
    if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        return Result<WriteOutcome>::success(
            WriteOutcome{WriteState::would_block, 0U});
    }
    return Result<WriteOutcome>::failure(
        ErrorCode::io_error,
        "network: send: " + std::system_category().message(errno));
}

void Connection::close() noexcept {
    if (socket_.valid()) {
        static_cast<void>(::shutdown(socket_.get(), SHUT_RDWR));
        socket_.reset();
    }
    output_.clear();
    output_offset_ = 0U;
}

}  // namespace memkv::network

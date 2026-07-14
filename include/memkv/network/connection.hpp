#pragma once

#include "memkv/common/result.hpp"
#include "memkv/network/unique_fd.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace memkv::network {

struct ConnectionId final {
    std::uint64_t value{0U};

    friend bool operator==(const ConnectionId&, const ConnectionId&) = default;
};

enum class ReadState {
    data,
    would_block,
    peer_closed,
};

struct ReadOutcome final {
    ReadState state{ReadState::would_block};
    std::size_t bytes{0U};
};

/** Owns one accepted client socket and its process-unique identity. */
class Connection final {
public:
    Connection(UniqueFd socket, ConnectionId id, std::string peer_address) noexcept;
    ~Connection();

    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;
    Connection(Connection&&) noexcept = default;
    Connection& operator=(Connection&&) noexcept = default;

    [[nodiscard]] int descriptor() const noexcept { return socket_.get(); }
    [[nodiscard]] ConnectionId id() const noexcept { return id_; }
    [[nodiscard]] std::string_view peer_address() const noexcept { return peer_address_; }
    [[nodiscard]] bool open() const noexcept { return socket_.valid(); }

    [[nodiscard]] Result<ReadOutcome> read_available(std::span<std::byte> destination) const;

    /** Performs an idempotent full-duplex shutdown followed by close. */
    void close() noexcept;

private:
    UniqueFd socket_;
    ConnectionId id_;
    std::string peer_address_;
};

}  // namespace memkv::network

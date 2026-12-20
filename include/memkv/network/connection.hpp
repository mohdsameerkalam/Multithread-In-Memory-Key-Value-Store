#pragma once

#include "memkv/common/result.hpp"
#include "memkv/network/unique_fd.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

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

enum class WriteState {
    drained,
    would_block,
};

struct WriteOutcome final {
    WriteState state{WriteState::drained};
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
    [[nodiscard]] Status enqueue_output(std::span<const std::byte> bytes,
                                        std::size_t maximum_pending_bytes);
    [[nodiscard]] Result<WriteOutcome> write_available();
    [[nodiscard]] std::size_t pending_output_bytes() const noexcept {
        return output_.size() - output_offset_;
    }
    void request_close_after_write() noexcept { close_after_write_ = true; }
    [[nodiscard]] bool close_after_write() const noexcept { return close_after_write_; }

    /** Performs an idempotent full-duplex shutdown followed by close. */
    void close() noexcept;

private:
    UniqueFd socket_;
    ConnectionId id_;
    std::string peer_address_;
    std::vector<std::byte> output_;
    std::size_t output_offset_{0U};
    bool close_after_write_{false};
};

}  // namespace memkv::network

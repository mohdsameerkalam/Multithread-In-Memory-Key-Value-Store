#pragma once

#include "memkv/common/status.hpp"
#include "memkv/network/connection_manager.hpp"
#include "memkv/network/event_loop.hpp"
#include "memkv/network/tcp_listener.hpp"
#include "memkv/network/unique_fd.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <mutex>
#include <span>
#include <string_view>
#include <vector>

namespace memkv::network {

struct TcpServerOptions final {
    std::uint16_t port{6379U};
    std::size_t maximum_connections{1024U};
    int listen_backlog{128};
    std::size_t events_per_wait{256U};
    std::size_t read_buffer_bytes{16U * 1024U};
    std::size_t maximum_pending_write_bytes{2U * 1024U * 1024U};
};

enum class ConnectionCloseReason {
    peer_closed,
    handler_requested,
    network_error,
    server_shutdown,
};

enum class DataAction {
    keep_open,
    close,
};

struct DataResult final {
    DataAction action{DataAction::keep_open};
    std::vector<std::byte> response;
};

/**
 * Receives connection lifecycle and raw byte events on the reactor thread.
 * Implementations must not retain the byte span beyond `on_data`.
 */
class ConnectionHandler {
public:
    virtual ~ConnectionHandler() = default;

    virtual void on_connected(ConnectionId id, std::string_view peer_address) noexcept;
    [[nodiscard]] virtual DataResult on_data(ConnectionId id,
                                             std::span<const std::byte> data) noexcept = 0;
    virtual void on_disconnected(ConnectionId id, ConnectionCloseReason reason) noexcept;
};

/** Single-threaded, epoll-based TCP server with a thread-safe stop operation. */
class TcpServer final {
public:
    TcpServer(TcpServerOptions options, ConnectionHandler& handler);
    ~TcpServer();

    TcpServer(const TcpServer&) = delete;
    TcpServer& operator=(const TcpServer&) = delete;
    TcpServer(TcpServer&&) = delete;
    TcpServer& operator=(TcpServer&&) = delete;

    /** Creates and registers all sockets without starting the blocking loop. */
    [[nodiscard]] Status start();

    /** Runs on the caller's thread until `stop()` or a fatal reactor error. */
    [[nodiscard]] Status run();

    /** Requests shutdown from any thread and wakes a blocked `epoll_wait`. */
    void stop() noexcept;

    [[nodiscard]] std::uint16_t bound_port() const noexcept { return bound_port_; }
    [[nodiscard]] bool running() const noexcept {
        return running_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::size_t active_connections() const noexcept {
        return active_connections_.load(std::memory_order_acquire);
    }

private:
    [[nodiscard]] Status accept_ready();
    void client_ready(const ReadyEvent& event);
    [[nodiscard]] bool read_client(Connection& connection);
    [[nodiscard]] bool write_client(Connection& connection);
    [[nodiscard]] Status update_interest(const Connection& connection) const;
    void close_client(int descriptor, ConnectionCloseReason reason) noexcept;
    void close_all(ConnectionCloseReason reason) noexcept;
    void release_resources() noexcept;

    TcpServerOptions options_;
    ConnectionHandler* handler_;
    ConnectionManager connections_;
    std::optional<EventLoop> event_loop_;
    std::optional<TcpListener> listener_;
    UniqueFd wake_descriptor_;
    /** Serializes cross-thread stop writes with reactor-owned descriptor cleanup. */
    mutable std::mutex wake_descriptor_mutex_;
    std::vector<ReadyEvent> ready_events_;
    std::vector<std::byte> read_buffer_;
    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> running_{false};
    std::atomic<std::size_t> active_connections_{0U};
    std::uint16_t bound_port_{0U};
    bool started_{false};
};

}  // namespace memkv::network

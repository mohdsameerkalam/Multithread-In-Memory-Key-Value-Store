#include "memkv/network/tcp_server.hpp"
#include "memkv/network/unique_fd.hpp"
#include "test_support.hpp"

#include <arpa/inet.h>
#include <sys/socket.h>

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <mutex>
#include <span>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;

class RecordingHandler final : public memkv::network::ConnectionHandler {
public:
    void on_connected(const memkv::network::ConnectionId,
                      const std::string_view) noexcept override {
        const std::lock_guard lock{mutex_};
        ++accepted_;
        ++active_;
        changed_.notify_all();
    }

    [[nodiscard]] memkv::network::DataAction on_data(
        const memkv::network::ConnectionId,
        const std::span<const std::byte> data) noexcept override {
        const std::lock_guard lock{mutex_};
        bytes_ += data.size();
        changed_.notify_all();
        return memkv::network::DataAction::keep_open;
    }

    void on_disconnected(const memkv::network::ConnectionId,
                         const memkv::network::ConnectionCloseReason reason) noexcept override {
        const std::lock_guard lock{mutex_};
        --active_;
        ++closed_;
        if (reason == memkv::network::ConnectionCloseReason::server_shutdown) {
            ++shutdown_closes_;
        }
        changed_.notify_all();
    }

    [[nodiscard]] bool wait_for(const std::size_t accepted,
                                const std::size_t bytes,
                                const std::size_t active) {
        std::unique_lock lock{mutex_};
        return changed_.wait_for(lock, 5s, [&] {
            return accepted_ >= accepted && bytes_ >= bytes && active_ == active;
        });
    }

    [[nodiscard]] std::size_t shutdown_closes() const {
        const std::lock_guard lock{mutex_};
        return shutdown_closes_;
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::size_t accepted_{0U};
    std::size_t active_{0U};
    std::size_t closed_{0U};
    std::size_t bytes_{0U};
    std::size_t shutdown_closes_{0U};
};

[[nodiscard]] memkv::network::UniqueFd connect_client(const std::uint16_t port) {
    memkv::network::UniqueFd socket{::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)};
    memkv::test::require(socket.valid(), "client socket must open");
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    memkv::test::require(::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr) == 1,
                         "loopback address must parse");
    memkv::test::require(::connect(socket.get(), reinterpret_cast<sockaddr*>(&address),
                                  sizeof(address)) == 0,
                         "client must connect");
    return socket;
}

void send_bytes(const memkv::network::UniqueFd& socket, const std::string_view data) {
    std::size_t offset = 0U;
    while (offset < data.size()) {
        const auto sent = ::send(socket.get(), data.data() + offset, data.size() - offset, 0);
        memkv::test::require(sent > 0, "client send must succeed");
        offset += static_cast<std::size_t>(sent);
    }
}

void run_network_scenarios() {
    RecordingHandler handler;
    memkv::network::TcpServer server{
        memkv::network::TcpServerOptions{.port = 0U, .maximum_connections = 64U}, handler};
    memkv::test::require(server.start().ok(), "server must bind an ephemeral port");
    const std::uint16_t port = server.bound_port();
    memkv::Status run_status = memkv::Status::success();
    std::thread reactor{[&] { run_status = server.run(); }};

    constexpr std::size_t simultaneous_clients = 16U;
    std::vector<memkv::network::UniqueFd> clients;
    clients.reserve(simultaneous_clients);
    for (std::size_t index = 0U; index < simultaneous_clients; ++index) {
        clients.push_back(connect_client(port));
        send_bytes(clients.back(), "raw-request");
    }
    memkv::test::require(handler.wait_for(simultaneous_clients,
                                          simultaneous_clients * 11U,
                                          simultaneous_clients),
                         "multiple clients must remain connected and deliver raw bytes");

    clients.front().reset();
    memkv::test::require(handler.wait_for(simultaneous_clients,
                                          simultaneous_clients * 11U,
                                          simultaneous_clients - 1U),
                         "abrupt disconnect must be cleaned up");
    clients.erase(clients.begin());
    for (auto& client : clients) {
        client.reset();
    }
    clients.clear();
    memkv::test::require(handler.wait_for(simultaneous_clients,
                                          simultaneous_clients * 11U, 0U),
                         "all initial connections must be released");

    constexpr std::size_t repeated_connections = 50U;
    for (std::size_t index = 0U; index < repeated_connections; ++index) {
        auto client = connect_client(port);
        send_bytes(client, "x");
    }
    memkv::test::require(handler.wait_for(simultaneous_clients + repeated_connections,
                                          simultaneous_clients * 11U + repeated_connections,
                                          0U),
                         "repeated connections must not leak active resources");

    auto active_one = connect_client(port);
    auto active_two = connect_client(port);
    memkv::test::require(handler.wait_for(simultaneous_clients + repeated_connections + 2U,
                                          simultaneous_clients * 11U + repeated_connections,
                                          2U),
                         "active clients must be accepted before shutdown");
    server.stop();
    reactor.join();
    memkv::test::require(run_status.ok(), "reactor must stop cleanly");
    memkv::test::require(server.active_connections() == 0U,
                         "shutdown must release every managed socket");
    memkv::test::require(handler.shutdown_closes() >= 2U,
                         "active sockets must receive graceful shutdown lifecycle events");
}

}  // namespace

int main() {
    try {
        run_network_scenarios();
        return 0;
    } catch (const std::exception&) {
        return 1;
    }
}

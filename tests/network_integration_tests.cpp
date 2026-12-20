#include "memkv/network/tcp_server.hpp"
#include "memkv/network/unique_fd.hpp"
#include "memkv/protocol/command.hpp"
#include "memkv/protocol/dispatcher.hpp"
#include "memkv/protocol/protocol_types.hpp"
#include "memkv/server/protocol_connection_handler.hpp"
#include "memkv/storage/kv_store.hpp"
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

using Bytes = std::vector<std::byte>;

void append_u16(Bytes& output, const std::uint16_t value) {
    output.push_back(static_cast<std::byte>((value >> 8U) & 0xFFU));
    output.push_back(static_cast<std::byte>(value & 0xFFU));
}

void append_u32(Bytes& output, const std::uint32_t value) {
    for (int shift = 24; shift >= 0; shift -= 8) {
        output.push_back(static_cast<std::byte>(
            (value >> static_cast<unsigned>(shift)) & 0xFFU));
    }
}

void append_u64(Bytes& output, const std::uint64_t value) {
    for (int shift = 56; shift >= 0; shift -= 8) {
        output.push_back(static_cast<std::byte>(
            (value >> static_cast<unsigned>(shift)) & 0xFFU));
    }
}

[[nodiscard]] Bytes bytes(const std::string_view text) {
    const auto raw = std::as_bytes(std::span{text.data(), text.size()});
    return Bytes{raw.begin(), raw.end()};
}

[[nodiscard]] Bytes request_frame(const memkv::protocol::CommandType command,
                                  const std::uint64_t request_id,
                                  const std::vector<Bytes>& arguments) {
    Bytes body;
    append_u16(body, static_cast<std::uint16_t>(arguments.size()));
    for (const auto& argument : arguments) {
        append_u32(body, static_cast<std::uint32_t>(argument.size()));
        body.insert(body.end(), argument.begin(), argument.end());
    }
    Bytes frame;
    append_u16(frame, memkv::protocol::frame_magic);
    frame.push_back(static_cast<std::byte>(memkv::protocol::protocol_version));
    frame.push_back(static_cast<std::byte>(command));
    append_u16(frame, 0U);
    append_u64(frame, request_id);
    append_u32(frame, static_cast<std::uint32_t>(body.size()));
    frame.insert(frame.end(), body.begin(), body.end());
    return frame;
}

[[nodiscard]] std::uint32_t read_u32(const Bytes& input, const std::size_t offset) {
    std::uint32_t value = 0U;
    for (std::size_t index = 0U; index < 4U; ++index) {
        value = (value << 8U) |
                std::to_integer<std::uint8_t>(input[offset + index]);
    }
    return value;
}

[[nodiscard]] std::uint64_t read_u64(const Bytes& input, const std::size_t offset) {
    std::uint64_t value = 0U;
    for (std::size_t index = 0U; index < 8U; ++index) {
        value = (value << 8U) |
                std::to_integer<std::uint8_t>(input[offset + index]);
    }
    return value;
}

void send_bytes(const memkv::network::UniqueFd& socket,
                const std::span<const std::byte> data) {
    std::size_t offset = 0U;
    while (offset < data.size()) {
        const auto sent = ::send(socket.get(), data.data() + offset,
                                 data.size() - offset, MSG_NOSIGNAL);
        memkv::test::require(sent > 0, "client binary send must succeed");
        offset += static_cast<std::size_t>(sent);
    }
}

[[nodiscard]] Bytes receive_exact(const memkv::network::UniqueFd& socket,
                                  const std::size_t count) {
    Bytes output(count);
    std::size_t offset = 0U;
    while (offset < count) {
        const auto received = ::recv(socket.get(), output.data() + offset,
                                     count - offset, 0);
        memkv::test::require(received > 0, "client must receive complete response");
        offset += static_cast<std::size_t>(received);
    }
    return output;
}

[[nodiscard]] Bytes receive_frame(const memkv::network::UniqueFd& socket) {
    Bytes header = receive_exact(socket, memkv::protocol::frame_header_size);
    const std::size_t payload_size = read_u32(header, 14U);
    Bytes payload = receive_exact(socket, payload_size);
    header.insert(header.end(), payload.begin(), payload.end());
    return header;
}

class RecordingHandler final : public memkv::network::ConnectionHandler {
public:
    void on_connected(const memkv::network::ConnectionId,
                      const std::string_view) noexcept override {
        const std::lock_guard lock{mutex_};
        ++accepted_;
        ++active_;
        changed_.notify_all();
    }

    [[nodiscard]] memkv::network::DataResult on_data(
        const memkv::network::ConnectionId,
        const std::span<const std::byte> data) noexcept override {
        const std::lock_guard lock{mutex_};
        bytes_ += data.size();
        changed_.notify_all();
        return {};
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

void run_protocol_storage_scenario() {
    memkv::storage::StoreOptions store_options;
    store_options.shard_count = 1U;
    store_options.initial_capacity_per_shard = 8U;
    store_options.expiration_worker_count = 1U;
    memkv::storage::KVStore store{store_options};
    memkv::protocol::StorageCommandDispatcher dispatcher{store};
    memkv::server::ProtocolConnectionHandler handler{dispatcher};
    memkv::network::TcpServer server{
        memkv::network::TcpServerOptions{.port = 0U, .maximum_connections = 8U},
        handler};
    memkv::test::require(server.start().ok(), "protocol server must bind");
    memkv::Status run_status = memkv::Status::success();
    std::thread reactor{[&] { run_status = server.run(); }};
    auto client = connect_client(server.bound_port());
    const timeval timeout{.tv_sec = 5, .tv_usec = 0};
    memkv::test::require(::setsockopt(client.get(), SOL_SOCKET, SO_RCVTIMEO,
                                     &timeout, sizeof(timeout)) == 0,
                         "client receive timeout must configure");

    Bytes pipeline = request_frame(memkv::protocol::CommandType::set, 1000U,
                                   {bytes("network-key"), bytes("network-value")});
    const Bytes get = request_frame(memkv::protocol::CommandType::get, 1001U,
                                    {bytes("network-key")});
    pipeline.insert(pipeline.end(), get.begin(), get.end());
    send_bytes(client, pipeline);
    const Bytes set_response = receive_frame(client);
    const Bytes get_response = receive_frame(client);
    memkv::test::require(
        std::to_integer<std::uint8_t>(set_response[3U]) ==
                static_cast<std::uint8_t>(memkv::protocol::ResponseStatus::ok) &&
            std::to_integer<std::uint8_t>(get_response[3U]) ==
                static_cast<std::uint8_t>(memkv::protocol::ResponseStatus::ok),
        "pipelined storage responses must succeed in order");
    const std::string value{
        reinterpret_cast<const char*>(get_response.data() +
                                      memkv::protocol::frame_header_size),
        get_response.size() - memkv::protocol::frame_header_size};
    memkv::test::require(value == "network-value" &&
                             store.exists("network-key").value(),
                         "TCP SET followed by GET must reach authoritative storage");

    const Bytes fragmented = request_frame(memkv::protocol::CommandType::ping, 1100U,
                                           {bytes("fragmented")});
    for (const std::byte byte : fragmented) {
        send_bytes(client, std::span<const std::byte>{&byte, 1U});
    }
    const Bytes fragmented_response = receive_frame(client);
    memkv::test::require(read_u64(fragmented_response, 6U) == 1100U,
                         "one-byte TCP fragments must produce one complete response");

    Bytes many_requests;
    constexpr std::size_t pipeline_depth = 256U;
    for (std::size_t index = 0U; index < pipeline_depth; ++index) {
        Bytes frame = request_frame(memkv::protocol::CommandType::ping,
                                    2000U + index, {bytes("pipeline")});
        many_requests.insert(many_requests.end(), frame.begin(), frame.end());
    }
    send_bytes(client, many_requests);
    for (std::size_t index = 0U; index < pipeline_depth; ++index) {
        const Bytes response = receive_frame(client);
        memkv::test::require(read_u64(response, 6U) == 2000U + index,
                             "deep pipeline response ordering must be preserved");
    }

    const std::string large_value(256U * 1024U, 'z');
    const Bytes large_set = request_frame(memkv::protocol::CommandType::set, 3000U,
                                          {bytes("large-network-key"), bytes(large_value)});
    send_bytes(client, large_set);
    memkv::test::require(read_u64(receive_frame(client), 6U) == 3000U,
                         "large TCP SET must complete");
    const int small_receive_buffer = 4096;
    memkv::test::require(::setsockopt(client.get(), SOL_SOCKET, SO_RCVBUF,
                                     &small_receive_buffer,
                                     sizeof(small_receive_buffer)) == 0,
                         "slow-reader receive buffer must configure");
    Bytes large_pipeline;
    constexpr std::size_t large_pipeline_depth = 6U;
    for (std::size_t index = 0U; index < large_pipeline_depth; ++index) {
        Bytes frame = request_frame(memkv::protocol::CommandType::get, 3100U + index,
                                    {bytes("large-network-key")});
        large_pipeline.insert(large_pipeline.end(), frame.begin(), frame.end());
    }
    send_bytes(client, large_pipeline);
    for (std::size_t index = 0U; index < large_pipeline_depth; ++index) {
        const Bytes response = receive_frame(client);
        memkv::test::require(read_u64(response, 6U) == 3100U + index &&
                                 response.size() == memkv::protocol::frame_header_size +
                                                        large_value.size(),
                             "partial writes to a slow reader must remain ordered and complete");
    }

    client.reset();
    auto malformed_client = connect_client(server.bound_port());
    memkv::test::require(::setsockopt(malformed_client.get(), SOL_SOCKET, SO_RCVTIMEO,
                                     &timeout, sizeof(timeout)) == 0,
                         "malformed client timeout must configure");
    Bytes malformed = request_frame(memkv::protocol::CommandType::ping, 1002U, {});
    malformed[0U] = std::byte{0U};
    send_bytes(malformed_client, malformed);
    const Bytes error_response = receive_frame(malformed_client);
    memkv::test::require(
        std::to_integer<std::uint8_t>(error_response[3U]) ==
            static_cast<std::uint8_t>(
                memkv::protocol::ResponseStatus::malformed_request),
        "protocol errors must be flushed before the server closes the connection");
    std::byte trailing{};
    memkv::test::require(::recv(malformed_client.get(), &trailing, 1U, 0) == 0,
                         "malformed protocol stream must close after its error response");
    malformed_client.reset();
    server.stop();
    reactor.join();
    memkv::test::require(run_status.ok() && handler.session_count() == 0U,
                         "protocol sessions must be released during shutdown");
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
        run_protocol_storage_scenario();
        return 0;
    } catch (const std::exception&) {
        return 1;
    }
}

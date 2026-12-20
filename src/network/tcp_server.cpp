#include "memkv/network/tcp_server.hpp"

#include <sys/eventfd.h>

#include <cerrno>
#include <cstdint>
#include <optional>
#include <utility>

namespace memkv::network {
namespace {

constexpr std::size_t maximum_events_per_wait = 1024U;
constexpr std::size_t maximum_read_buffer_bytes = 1024U * 1024U;
constexpr std::size_t maximum_pending_write_bytes = 64U * 1024U * 1024U;
constexpr std::size_t accept_budget_per_event = 64U;
constexpr std::size_t read_budget_per_event = 64U;

[[nodiscard]] Status validate_options(const TcpServerOptions& options) {
    if (options.maximum_connections == 0U) {
        return Status::error(ErrorCode::invalid_argument,
                             "network: maximum_connections must be positive");
    }
    if (options.listen_backlog <= 0) {
        return Status::error(ErrorCode::invalid_argument,
                             "network: listen_backlog must be positive");
    }
    if (options.events_per_wait == 0U || options.events_per_wait > maximum_events_per_wait) {
        return Status::error(ErrorCode::invalid_argument,
                             "network: events_per_wait must be between 1 and 1024");
    }
    if (options.read_buffer_bytes == 0U ||
        options.read_buffer_bytes > maximum_read_buffer_bytes) {
        return Status::error(ErrorCode::invalid_argument,
                             "network: read_buffer_bytes must be between 1 and 1048576");
    }
    if (options.maximum_pending_write_bytes == 0U ||
        options.maximum_pending_write_bytes > maximum_pending_write_bytes) {
        return Status::error(
            ErrorCode::invalid_argument,
            "network: maximum_pending_write_bytes must be between 1 and 67108864");
    }
    return Status::success();
}

void drain_event_descriptor(const int descriptor) noexcept {
    std::uint64_t value = 0U;
    while (::read(descriptor, &value, sizeof(value)) < 0 && errno == EINTR) {
    }
}

}  // namespace

void ConnectionHandler::on_connected(const ConnectionId,
                                     const std::string_view) noexcept {}

void ConnectionHandler::on_disconnected(const ConnectionId,
                                        const ConnectionCloseReason) noexcept {}

TcpServer::TcpServer(TcpServerOptions options, ConnectionHandler& handler)
    : options_(options), handler_(&handler), connections_(options.maximum_connections) {}

TcpServer::~TcpServer() {
    stop();
    if (!running()) {
        release_resources();
    }
}

Status TcpServer::start() {
    if (started_ || running()) {
        return Status::error(ErrorCode::invalid_argument, "network: server is already started");
    }
    const Status options_status = validate_options(options_);
    if (!options_status.ok()) {
        return options_status;
    }

    auto event_loop_result = EventLoop::create();
    if (!event_loop_result.has_value()) {
        return event_loop_result.error();
    }
    EventLoop event_loop = std::move(event_loop_result).value();

    UniqueFd wake_descriptor{::eventfd(0U, EFD_NONBLOCK | EFD_CLOEXEC)};
    if (!wake_descriptor.valid()) {
        return Status::error(ErrorCode::io_error, "network: eventfd creation failed");
    }
    auto listener_result = TcpListener::create(options_.port, options_.listen_backlog);
    if (!listener_result.has_value()) {
        return listener_result.error();
    }
    TcpListener listener = std::move(listener_result).value();

    Status registration = event_loop.add(wake_descriptor.get(), EventInterest::read);
    if (!registration.ok()) {
        return registration;
    }
    registration = event_loop.add(listener.descriptor(), EventInterest::read);
    if (!registration.ok()) {
        return registration;
    }

    ready_events_.assign(options_.events_per_wait, ReadyEvent{});
    read_buffer_.assign(options_.read_buffer_bytes, std::byte{});
    bound_port_ = listener.port();
    event_loop_.emplace(std::move(event_loop));
    listener_.emplace(std::move(listener));
    wake_descriptor_ = std::move(wake_descriptor);
    stop_requested_.store(false, std::memory_order_release);
    started_ = true;
    return Status::success();
}

Status TcpServer::run() {
    if (!started_ || !event_loop_ || !listener_) {
        return Status::error(ErrorCode::invalid_argument,
                             "network: server must be started before run");
    }
    bool expected = false;
    if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return Status::error(ErrorCode::invalid_argument,
                             "network: event loop is already running");
    }

    Status result = Status::success();
    while (!stop_requested_.load(std::memory_order_acquire)) {
        auto waited = event_loop_->wait(ready_events_, -1);
        if (!waited.has_value()) {
            result = waited.error();
            break;
        }
        for (std::size_t index = 0U; index < waited.value(); ++index) {
            const ReadyEvent event = ready_events_[index];
            if (event.descriptor == wake_descriptor_.get()) {
                drain_event_descriptor(wake_descriptor_.get());
            } else if (listener_ && event.descriptor == listener_->descriptor()) {
                if (event.error) {
                    result = Status::error(ErrorCode::io_error,
                                           "network: listener reported an epoll error");
                    break;
                }
                const Status accepted = accept_ready();
                if (!accepted.ok()) {
                    result = accepted;
                    break;
                }
            } else {
                client_ready(event);
            }
        }
        if (!result.ok()) {
            break;
        }
    }

    close_all(ConnectionCloseReason::server_shutdown);
    release_resources();
    running_.store(false, std::memory_order_release);
    return result;
}

void TcpServer::stop() noexcept {
    stop_requested_.store(true, std::memory_order_release);
    const std::lock_guard lock{wake_descriptor_mutex_};
    if (!wake_descriptor_.valid()) {
        return;
    }
    constexpr std::uint64_t wake_value = 1U;
    while (::write(wake_descriptor_.get(), &wake_value, sizeof(wake_value)) < 0) {
        if (errno != EINTR) {
            break;
        }
    }
}

Status TcpServer::accept_ready() {
    for (std::size_t count = 0U; count < accept_budget_per_event; ++count) {
        auto accepted_result = listener_->accept_one();
        if (!accepted_result.has_value()) {
            return accepted_result.error();
        }
        std::optional<AcceptedConnection> accepted = std::move(accepted_result).value();
        if (!accepted) {
            return Status::success();
        }

        const int descriptor = accepted->socket.get();
        auto added = connections_.add(std::move(accepted->socket),
                                      std::move(accepted->peer_address));
        if (!added.has_value()) {
            continue;
        }
        const Status registration = event_loop_->add(
            descriptor, EventInterest::read | EventInterest::peer_close);
        if (!registration.ok()) {
            static_cast<void>(connections_.remove(descriptor));
            continue;
        }
        Connection* connection = connections_.find(descriptor);
        if (connection == nullptr) {
            static_cast<void>(event_loop_->remove(descriptor));
            continue;
        }
        active_connections_.store(connections_.size(), std::memory_order_release);
        handler_->on_connected(added.value(), connection->peer_address());
    }
    return Status::success();
}

void TcpServer::client_ready(const ReadyEvent& event) {
    Connection* connection = connections_.find(event.descriptor);
    if (connection == nullptr) {
        return;
    }
    if (event.error) {
        close_client(event.descriptor, ConnectionCloseReason::network_error);
        return;
    }
    if (event.readable && !connection->close_after_write() && !read_client(*connection)) {
        return;
    }
    connection = connections_.find(event.descriptor);
    if (connection == nullptr) {
        return;
    }
    if ((event.writable || connection->pending_output_bytes() != 0U) &&
        !write_client(*connection)) {
        return;
    }
    connection = connections_.find(event.descriptor);
    if (connection == nullptr) return;
    if (event.peer_closed && !connection->close_after_write()) {
        if (connection->pending_output_bytes() == 0U) {
            close_client(event.descriptor, ConnectionCloseReason::peer_closed);
            return;
        }
        connection->request_close_after_write();
        if (!update_interest(*connection).ok()) {
            close_client(event.descriptor, ConnectionCloseReason::network_error);
            return;
        }
    }
    if (connection->close_after_write() && connection->pending_output_bytes() == 0U) {
        close_client(event.descriptor, ConnectionCloseReason::handler_requested);
    }
}

bool TcpServer::read_client(Connection& connection) {
    const int descriptor = connection.descriptor();
    const ConnectionId id = connection.id();
    for (std::size_t count = 0U; count < read_budget_per_event; ++count) {
        auto read_result = connection.read_available(read_buffer_);
        if (!read_result.has_value()) {
            close_client(descriptor, ConnectionCloseReason::network_error);
            return false;
        }
        const ReadOutcome outcome = read_result.value();
        if (outcome.state == ReadState::would_block) {
            return true;
        }
        if (outcome.state == ReadState::peer_closed) {
            close_client(descriptor, ConnectionCloseReason::peer_closed);
            return false;
        }
        const auto bytes = std::span<const std::byte>{read_buffer_.data(), outcome.bytes};
        DataResult handled = handler_->on_data(id, bytes);
        if (!handled.response.empty()) {
            const Status queued = connection.enqueue_output(
                handled.response, options_.maximum_pending_write_bytes);
            if (!queued.ok()) {
                close_client(descriptor, ConnectionCloseReason::network_error);
                return false;
            }
        }
        if (handled.action == DataAction::close) {
            if (connection.pending_output_bytes() == 0U) {
                close_client(descriptor, ConnectionCloseReason::handler_requested);
                return false;
            }
            connection.request_close_after_write();
        }
        const Status interest = update_interest(connection);
        if (!interest.ok()) {
            close_client(descriptor, ConnectionCloseReason::network_error);
            return false;
        }
        if (connection.close_after_write()) return true;
    }
    return true;
}

bool TcpServer::write_client(Connection& connection) {
    const int descriptor = connection.descriptor();
    for (std::size_t count = 0U; count < read_budget_per_event; ++count) {
        auto result = connection.write_available();
        if (!result.has_value()) {
            close_client(descriptor, ConnectionCloseReason::network_error);
            return false;
        }
        if (result.value().state == WriteState::would_block) break;
        if (connection.pending_output_bytes() == 0U) break;
    }
    if (connections_.find(descriptor) == nullptr) return false;
    const Status interest = update_interest(connection);
    if (!interest.ok()) {
        close_client(descriptor, ConnectionCloseReason::network_error);
        return false;
    }
    return true;
}

Status TcpServer::update_interest(const Connection& connection) const {
    EventInterest interests = EventInterest::peer_close;
    if (!connection.close_after_write()) interests = interests | EventInterest::read;
    if (connection.pending_output_bytes() != 0U) interests = interests | EventInterest::write;
    return event_loop_->modify(connection.descriptor(), interests);
}

void TcpServer::close_client(const int descriptor,
                             const ConnectionCloseReason reason) noexcept {
    Connection* connection = connections_.find(descriptor);
    if (connection == nullptr) {
        return;
    }
    const ConnectionId id = connection->id();
    if (event_loop_) {
        static_cast<void>(event_loop_->remove(descriptor));
    }
    static_cast<void>(connections_.remove(descriptor));
    active_connections_.store(connections_.size(), std::memory_order_release);
    handler_->on_disconnected(id, reason);
}

void TcpServer::close_all(const ConnectionCloseReason reason) noexcept {
    while (Connection* connection = connections_.first()) {
        close_client(connection->descriptor(), reason);
    }
}

void TcpServer::release_resources() noexcept {
    listener_.reset();
    close_all(ConnectionCloseReason::server_shutdown);
    {
        const std::lock_guard lock{wake_descriptor_mutex_};
        wake_descriptor_.reset();
    }
    event_loop_.reset();
    ready_events_.clear();
    read_buffer_.clear();
    bound_port_ = 0U;
    started_ = false;
}

}  // namespace memkv::network

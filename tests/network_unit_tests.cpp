#include "memkv/network/connection_manager.hpp"
#include "memkv/network/event_loop.hpp"
#include "memkv/network/unique_fd.hpp"
#include "test_support.hpp"

#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <vector>
#include <cstddef>
#include <string>

namespace {

void verify_descriptor_ownership() {
    int descriptors[2]{};
    memkv::test::require(::pipe(descriptors) == 0, "pipe must open");
    const int owned_descriptor = descriptors[0];
    {
        memkv::network::UniqueFd first{owned_descriptor};
        memkv::network::UniqueFd second{std::move(first)};
        memkv::test::require(!first.valid() && second.get() == owned_descriptor,
                             "descriptor ownership must move exactly once");
    }
    errno = 0;
    memkv::test::require(::fcntl(owned_descriptor, F_GETFD) == -1 && errno == EBADF,
                         "owned descriptor must close at scope exit");
    static_cast<void>(::close(descriptors[1]));

    memkv::network::UniqueFd invalid;
    invalid.reset();
    memkv::test::require(!invalid.valid(), "invalid descriptor cleanup must be idempotent");
}

void verify_event_loop_and_invalid_socket() {
    auto created = memkv::network::EventLoop::create();
    memkv::test::require(created.has_value(), "epoll instance must be created");
    auto event_loop = std::move(created).value();
    memkv::test::require(!event_loop.add(-1, memkv::network::EventInterest::read).ok(),
                         "invalid descriptors must be rejected");

    int descriptors[2]{};
    memkv::test::require(::pipe2(descriptors, O_NONBLOCK | O_CLOEXEC) == 0,
                         "non-blocking pipe must open");
    memkv::network::UniqueFd reader{descriptors[0]};
    memkv::network::UniqueFd writer{descriptors[1]};
    memkv::test::require(event_loop.add(reader.get(), memkv::network::EventInterest::read).ok(),
                         "valid descriptor must register");
    constexpr std::byte value{0x2A};
    memkv::test::require(::write(writer.get(), &value, sizeof(value)) == 1,
                         "pipe write must succeed");
    std::array<memkv::network::ReadyEvent, 2> events{};
    const auto waited = event_loop.wait(events, 1000);
    memkv::test::require(waited.has_value() && waited.value() == 1U,
                         "registered readable descriptor must wake epoll");
    memkv::test::require(events[0].descriptor == reader.get() && events[0].readable,
                         "ready event must identify the descriptor");
    memkv::test::require(event_loop.remove(reader.get()).ok(),
                         "registered descriptor must be removable");
}

void verify_connection_manager_cleanup_and_limit() {
    memkv::network::ConnectionManager manager{1U};
    const auto invalid = manager.add(memkv::network::UniqueFd{}, "invalid");
    memkv::test::require(!invalid.has_value(), "manager must reject invalid sockets");

    int first_pair[2]{};
    int second_pair[2]{};
    memkv::test::require(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC,
                                     0, first_pair) == 0,
                         "first socket pair must open");
    memkv::test::require(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC,
                                     0, second_pair) == 0,
                         "second socket pair must open");
    memkv::network::UniqueFd first_peer{first_pair[1]};
    memkv::network::UniqueFd second_peer{second_pair[1]};
    const auto first = manager.add(memkv::network::UniqueFd{first_pair[0]}, "local");
    memkv::test::require(first.has_value() && manager.size() == 1U,
                         "valid connection must be owned");
    const auto over_limit = manager.add(memkv::network::UniqueFd{second_pair[0]}, "local");
    memkv::test::require(!over_limit.has_value() && manager.size() == 1U,
                         "connection limit must be enforced");
    memkv::test::require(manager.remove(manager.first()->descriptor()),
                         "owned connection must be removed");
    memkv::test::require(!manager.remove(-1) && manager.size() == 0U,
                         "repeated or invalid cleanup must be harmless");
}

void verify_bounded_connection_output() {
    int descriptors[2]{};
    memkv::test::require(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC,
                                     0, descriptors) == 0,
                         "output socket pair must open");
    memkv::network::Connection connection{
        memkv::network::UniqueFd{descriptors[0]},
        memkv::network::ConnectionId{1U}, "local"};
    memkv::network::UniqueFd peer{descriptors[1]};
    const std::vector<std::byte> payload(4096U, std::byte{0x5A});
    memkv::test::require(!connection.enqueue_output(payload, payload.size() - 1U).ok() &&
                             connection.pending_output_bytes() == 0U,
                         "output larger than the per-client limit must be rejected atomically");
    memkv::test::require(connection.enqueue_output(payload, payload.size()).ok() &&
                             connection.pending_output_bytes() == payload.size(),
                         "bounded output must queue exactly once");
    const auto written = connection.write_available();
    memkv::test::require(written.has_value() &&
                             written.value().state == memkv::network::WriteState::drained &&
                             connection.pending_output_bytes() == 0U,
                         "small queued output must drain without losing bytes");
    std::array<std::byte, 4096U> received{};
    std::size_t offset = 0U;
    while (offset < received.size()) {
        const auto count = ::recv(peer.get(), received.data() + offset,
                                  received.size() - offset, 0);
        memkv::test::require(count > 0, "peer must receive the queued output");
        offset += static_cast<std::size_t>(count);
    }
    memkv::test::require(std::equal(received.begin(), received.end(), payload.begin()),
                         "non-blocking writes must preserve every output byte");
}

}  // namespace

int main() {
    try {
        verify_descriptor_ownership();
        verify_event_loop_and_invalid_socket();
        verify_connection_manager_cleanup_and_limit();
        verify_bounded_connection_output();
        return 0;
    } catch (const std::exception& exception) {
        return exception.what()[0] == '\0' ? 2 : 1;
    }
}

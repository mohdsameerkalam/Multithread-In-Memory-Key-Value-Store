#include "memkv/network/event_loop.hpp"

#include <sys/epoll.h>

#include <array>
#include <cerrno>
#include <cstdint>
#include <string>
#include <system_error>

namespace memkv::network {
namespace {

constexpr std::size_t maximum_events_per_wait = 1024U;

[[nodiscard]] Status network_status(const std::string& operation,
                                    const int error_number) {
    return Status::error(ErrorCode::io_error,
                         "network: " + operation + ": " +
                             std::system_category().message(error_number));
}

[[nodiscard]] std::uint32_t native_events(const EventInterest interests) noexcept {
    const auto value = static_cast<std::uint32_t>(interests);
    std::uint32_t events = 0U;
    if ((value & static_cast<std::uint32_t>(EventInterest::read)) != 0U) {
        events |= EPOLLIN;
    }
    if ((value & static_cast<std::uint32_t>(EventInterest::write)) != 0U) {
        events |= EPOLLOUT;
    }
    if ((value & static_cast<std::uint32_t>(EventInterest::peer_close)) != 0U) {
        events |= EPOLLRDHUP;
    }
    return events;
}

}  // namespace

Result<EventLoop> EventLoop::create() {
    const int descriptor = ::epoll_create1(EPOLL_CLOEXEC);
    if (descriptor < 0) {
        return Result<EventLoop>::failure(
            ErrorCode::io_error,
            "network: epoll_create1: " + std::system_category().message(errno));
    }
    return Result<EventLoop>::success(EventLoop{UniqueFd{descriptor}});
}

Status EventLoop::add(const int descriptor, const EventInterest interests) const {
    return control(EPOLL_CTL_ADD, descriptor, interests);
}

Status EventLoop::modify(const int descriptor, const EventInterest interests) const {
    return control(EPOLL_CTL_MOD, descriptor, interests);
}

Status EventLoop::remove(const int descriptor) const {
    if (descriptor < 0) {
        return Status::error(ErrorCode::invalid_argument,
                             "network: epoll remove: invalid descriptor");
    }
    if (::epoll_ctl(descriptor_.get(), EPOLL_CTL_DEL, descriptor, nullptr) != 0) {
        return network_status("epoll remove descriptor " + std::to_string(descriptor), errno);
    }
    return Status::success();
}

Status EventLoop::control(const int operation,
                          const int descriptor,
                          const EventInterest interests) const {
    if (descriptor < 0 || native_events(interests) == 0U) {
        return Status::error(ErrorCode::invalid_argument,
                             "network: epoll control: invalid descriptor or interests");
    }

    epoll_event event{};
    event.events = native_events(interests);
    event.data.fd = descriptor;
    if (::epoll_ctl(descriptor_.get(), operation, descriptor, &event) != 0) {
        return network_status("epoll control descriptor " + std::to_string(descriptor), errno);
    }
    return Status::success();
}

Result<std::size_t> EventLoop::wait(const std::span<ReadyEvent> events,
                                    const int timeout_ms) const {
    if (events.empty() || events.size() > maximum_events_per_wait || timeout_ms < -1) {
        return Result<std::size_t>::failure(
            ErrorCode::invalid_argument,
            "network: epoll wait: invalid event capacity or timeout");
    }

    std::array<epoll_event, maximum_events_per_wait> native{};
    const int event_count = ::epoll_wait(descriptor_.get(), native.data(),
                                         static_cast<int>(events.size()), timeout_ms);
    if (event_count < 0) {
        if (errno == EINTR) {
            return Result<std::size_t>::success(0U);
        }
        return Result<std::size_t>::failure(
            ErrorCode::io_error,
            "network: epoll_wait: " + std::system_category().message(errno));
    }

    for (int index = 0; index < event_count; ++index) {
        const auto flags = native[static_cast<std::size_t>(index)].events;
        events[static_cast<std::size_t>(index)] = ReadyEvent{
            .descriptor = native[static_cast<std::size_t>(index)].data.fd,
            .readable = (flags & EPOLLIN) != 0U,
            .writable = (flags & EPOLLOUT) != 0U,
            .peer_closed = (flags & (EPOLLRDHUP | EPOLLHUP)) != 0U,
            .error = (flags & EPOLLERR) != 0U,
        };
    }
    return Result<std::size_t>::success(static_cast<std::size_t>(event_count));
}

}  // namespace memkv::network

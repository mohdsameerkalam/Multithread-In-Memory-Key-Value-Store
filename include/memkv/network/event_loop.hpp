#pragma once

#include "memkv/common/result.hpp"
#include "memkv/network/unique_fd.hpp"

#include <cstddef>
#include <cstdint>
#include <span>

namespace memkv::network {

enum class EventInterest : std::uint32_t {
    read = 1U << 0U,
    write = 1U << 1U,
    peer_close = 1U << 2U,
};

[[nodiscard]] constexpr EventInterest operator|(const EventInterest left,
                                                 const EventInterest right) noexcept {
    return static_cast<EventInterest>(static_cast<std::uint32_t>(left) |
                                      static_cast<std::uint32_t>(right));
}

struct ReadyEvent final {
    int descriptor{-1};
    bool readable{false};
    bool writable{false};
    bool peer_closed{false};
    bool error{false};
};

/** RAII wrapper over one Linux epoll instance. */
class EventLoop final {
public:
    [[nodiscard]] static Result<EventLoop> create();

    EventLoop(const EventLoop&) = delete;
    EventLoop& operator=(const EventLoop&) = delete;
    EventLoop(EventLoop&&) noexcept = default;
    EventLoop& operator=(EventLoop&&) noexcept = default;

    [[nodiscard]] Status add(int descriptor, EventInterest interests) const;
    [[nodiscard]] Status modify(int descriptor, EventInterest interests) const;
    [[nodiscard]] Status remove(int descriptor) const;

    /** Waits for at most `events.size()` events. EINTR is reported as zero events. */
    [[nodiscard]] Result<std::size_t> wait(std::span<ReadyEvent> events,
                                           int timeout_ms) const;

private:
    explicit EventLoop(UniqueFd descriptor) noexcept : descriptor_(std::move(descriptor)) {}

    [[nodiscard]] Status control(int operation,
                                 int descriptor,
                                 EventInterest interests) const;

    UniqueFd descriptor_;
};

}  // namespace memkv::network

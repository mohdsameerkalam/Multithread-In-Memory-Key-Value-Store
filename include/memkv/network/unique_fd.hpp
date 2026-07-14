#pragma once

#include <unistd.h>

#include <utility>

namespace memkv::network {

/** Move-only ownership of one Linux file descriptor. */
class UniqueFd final {
public:
    UniqueFd() noexcept = default;
    explicit UniqueFd(const int descriptor) noexcept : descriptor_(descriptor) {}

    ~UniqueFd() { reset(); }

    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;

    UniqueFd(UniqueFd&& other) noexcept
        : descriptor_(std::exchange(other.descriptor_, -1)) {}

    UniqueFd& operator=(UniqueFd&& other) noexcept {
        if (this != &other) {
            reset(std::exchange(other.descriptor_, -1));
        }
        return *this;
    }

    [[nodiscard]] bool valid() const noexcept { return descriptor_ >= 0; }
    [[nodiscard]] int get() const noexcept { return descriptor_; }

    [[nodiscard]] int release() noexcept { return std::exchange(descriptor_, -1); }

    void reset(const int descriptor = -1) noexcept {
        const int previous = std::exchange(descriptor_, descriptor);
        if (previous >= 0) {
            static_cast<void>(::close(previous));
        }
    }

private:
    int descriptor_{-1};
};

}  // namespace memkv::network

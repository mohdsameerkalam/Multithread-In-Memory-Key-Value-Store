#pragma once

#include <stdexcept>
#include <string>
#include <string_view>

namespace memkv::test {

/** Exception used to report a deterministic test assertion failure. */
class Failure final : public std::runtime_error {
public:
    explicit Failure(std::string message) : std::runtime_error(std::move(message)) {}
};

/** Fails the current test suite when `condition` is false. */
inline void require(const bool condition, const std::string_view message) {
    if (!condition) {
        throw Failure{std::string{message}};
    }
}

}  // namespace memkv::test


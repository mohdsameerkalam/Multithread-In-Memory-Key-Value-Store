#pragma once

#include "memkv/common/status.hpp"

#include <cstddef>
#include <string>
#include <utility>
#include <variant>

namespace memkv {

/**
 * Holds either a value of `T` or an explicit recoverable error.
 *
 * Accessing `value()` or `error()` requires first checking `has_value()`;
 * violating that precondition raises `std::bad_variant_access`.
 */
template <typename T>
class Result final {
public:
    /** Creates a successful result and moves the supplied value into it. */
    [[nodiscard]] static Result success(T value) {
        return Result{std::in_place_index<0>, std::move(value)};
    }

    /** Creates a failed result. */
    [[nodiscard]] static Result failure(ErrorCode code, std::string message) {
        return Result{std::in_place_index<1>, Status::error(code, std::move(message))};
    }

    /** Returns true when this result contains a value. */
    [[nodiscard]] bool has_value() const noexcept { return state_.index() == 0U; }

    /** Returns the contained mutable value; requires `has_value()`. */
    [[nodiscard]] T& value() & { return std::get<0>(state_); }

    /** Returns the contained immutable value; requires `has_value()`. */
    [[nodiscard]] const T& value() const& { return std::get<0>(state_); }

    /** Moves out the contained value; requires `has_value()`. */
    [[nodiscard]] T&& value() && { return std::get<0>(std::move(state_)); }

    /** Returns the contained error; requires `!has_value()`. */
    [[nodiscard]] const Status& error() const& { return std::get<1>(state_); }

private:
    template <std::size_t Index, typename... Args>
    explicit Result(std::in_place_index_t<Index> index, Args&&... args)
        : state_(index, std::forward<Args>(args)...) {}

    std::variant<T, Status> state_;
};

}  // namespace memkv


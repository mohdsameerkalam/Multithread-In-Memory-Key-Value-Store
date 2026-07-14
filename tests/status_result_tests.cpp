#include "memkv/common/result.hpp"
#include "memkv/common/status.hpp"
#include "test_support.hpp"

#include <memory>
#include <string>
#include <variant>

namespace {

void verify_status_behavior() {
    const auto success = memkv::Status::success();
    memkv::test::require(success.ok(), "success status must be OK");
    memkv::test::require(!success.error_code(), "success status must not have an error code");
    memkv::test::require(success.message().empty(), "success status must not have a message");

    const auto error = memkv::Status::error(memkv::ErrorCode::io_error, "read failed");
    memkv::test::require(!error.ok(), "error status must not be OK");
    memkv::test::require(error.error_code() == memkv::ErrorCode::io_error,
                         "error status must retain its code");
    memkv::test::require(error.message() == "read failed",
                         "error status must retain its message");
    memkv::test::require(memkv::to_string(memkv::ErrorCode::config_error) == "config_error",
                         "error code must have a stable name");
}

void verify_result_behavior() {
    auto value = memkv::Result<std::string>::success("stored");
    memkv::test::require(value.has_value(), "successful result must contain a value");
    memkv::test::require(value.value() == "stored", "result must retain its value");

    const auto error = memkv::Result<int>::failure(memkv::ErrorCode::invalid_argument,
                                                   "bad number");
    memkv::test::require(!error.has_value(), "failed result must not contain a value");
    memkv::test::require(error.error().error_code() == memkv::ErrorCode::invalid_argument,
                         "failed result must retain its code");
    memkv::test::require(error.error().message() == "bad number",
                         "failed result must retain its message");
}

void verify_move_only_value_and_invalid_access() {
    auto result = memkv::Result<std::unique_ptr<int>>::success(std::make_unique<int>(42));
    auto pointer = std::move(result).value();
    memkv::test::require(pointer && *pointer == 42, "result must support move-only values");

    const auto error = memkv::Result<int>::failure(memkv::ErrorCode::internal_error, "failure");
    bool threw = false;
    try {
        static_cast<void>(error.value());
    } catch (const std::bad_variant_access&) {
        threw = true;
    }
    memkv::test::require(threw, "invalid result access must fail deterministically");
}

}  // namespace

void run_status_result_tests() {
    verify_status_behavior();
    verify_result_behavior();
    verify_move_only_value_and_invalid_access();
}


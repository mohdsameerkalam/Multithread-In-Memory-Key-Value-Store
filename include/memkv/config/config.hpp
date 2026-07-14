#pragma once

#include "memkv/common/result.hpp"
#include "memkv/logging/log_level.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>

namespace memkv {

/** Immutable, validated process configuration. */
class Config final {
public:
    [[nodiscard]] static Config defaults() noexcept;
    [[nodiscard]] static Result<Config> load(const std::filesystem::path& path);

    [[nodiscard]] LogLevel log_level() const noexcept { return log_level_; }
    [[nodiscard]] std::uint16_t listen_port() const noexcept { return listen_port_; }
    [[nodiscard]] std::size_t max_connections() const noexcept { return max_connections_; }

private:
    Config(LogLevel log_level,
           std::uint16_t listen_port,
           std::size_t max_connections) noexcept
        : log_level_(log_level),
          listen_port_(listen_port),
          max_connections_(max_connections) {}

    LogLevel log_level_;
    std::uint16_t listen_port_;
    std::size_t max_connections_;
};

}  // namespace memkv

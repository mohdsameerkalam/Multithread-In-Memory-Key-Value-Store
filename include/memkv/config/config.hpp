#pragma once

#include "memkv/common/result.hpp"
#include "memkv/logging/log_level.hpp"
#include "memkv/memory/memory.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace memkv {

/** Immutable, validated process configuration. */
class Config final {
public:
    [[nodiscard]] static Config defaults() noexcept;
    [[nodiscard]] static Result<Config> load(const std::filesystem::path& path);

    [[nodiscard]] LogLevel log_level() const noexcept { return log_level_; }
    [[nodiscard]] std::uint16_t listen_port() const noexcept { return listen_port_; }
    [[nodiscard]] std::size_t max_connections() const noexcept { return max_connections_; }
    [[nodiscard]] bool snapshot_enabled() const noexcept { return snapshot_enabled_; }
    [[nodiscard]] const std::filesystem::path& snapshot_file_path() const noexcept {
        return snapshot_file_path_;
    }
    [[nodiscard]] const std::filesystem::path& snapshot_temporary_path() const noexcept {
        return snapshot_temporary_path_;
    }
    [[nodiscard]] std::chrono::milliseconds snapshot_interval() const noexcept {
        return snapshot_interval_;
    }
    [[nodiscard]] bool snapshot_on_shutdown() const noexcept {
        return snapshot_on_shutdown_;
    }
    [[nodiscard]] std::uint64_t maximum_snapshot_bytes() const noexcept {
        return maximum_snapshot_bytes_;
    }
    [[nodiscard]] std::uint32_t maximum_snapshot_key_bytes() const noexcept {
        return maximum_snapshot_key_bytes_;
    }
    [[nodiscard]] std::uint32_t maximum_snapshot_value_bytes() const noexcept {
        return maximum_snapshot_value_bytes_;
    }
    [[nodiscard]] std::string_view snapshot_validation_mode() const noexcept {
        return snapshot_validation_mode_;
    }
    [[nodiscard]] std::size_t retained_snapshot_count() const noexcept {
        return retained_snapshot_count_;
    }
    [[nodiscard]] const memory::MemoryOptions& memory_options() const noexcept {
        return memory_options_;
    }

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
    bool snapshot_enabled_{false};
    std::filesystem::path snapshot_file_path_{"snapshot.bin"};
    std::filesystem::path snapshot_temporary_path_{"snapshot.tmp"};
    std::chrono::milliseconds snapshot_interval_{std::chrono::minutes{5}};
    bool snapshot_on_shutdown_{true};
    std::uint64_t maximum_snapshot_bytes_{1024ULL * 1024ULL * 1024ULL};
    std::uint32_t maximum_snapshot_key_bytes_{1024U * 1024U};
    std::uint32_t maximum_snapshot_value_bytes_{16U * 1024U * 1024U};
    std::string snapshot_validation_mode_{"strict"};
    std::size_t retained_snapshot_count_{1U};
    memory::MemoryOptions memory_options_;
};

}  // namespace memkv

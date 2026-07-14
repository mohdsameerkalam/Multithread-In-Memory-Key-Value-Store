#pragma once

#include "memkv/common/result.hpp"
#include "memkv/storage/mutation.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>

namespace memkv::persistence {

enum class FlushPolicyKind {
    always,
    every_operations,
    every_interval,
};

struct FlushPolicy final {
    FlushPolicyKind kind{FlushPolicyKind::always};
    std::size_t operation_count{1U};
    std::chrono::milliseconds interval{100};

    [[nodiscard]] static FlushPolicy always() noexcept;
    [[nodiscard]] static FlushPolicy every_n_operations(std::size_t count);
    [[nodiscard]] static FlushPolicy every(std::chrono::milliseconds interval);
};

struct WALOptions final {
    std::filesystem::path directory{"wal"};
    FlushPolicy flush_policy{};
    std::size_t maximum_segment_bytes{64U * 1024U * 1024U};
    std::size_t maximum_record_bytes{16U * 1024U * 1024U};
    std::size_t maximum_batch_bytes{1024U * 1024U};
    std::size_t maximum_pending_bytes{16U * 1024U * 1024U};
};

struct WALStats final {
    std::uint64_t records_appended{0U};
    std::uint64_t bytes_written{0U};
    std::uint64_t write_batches{0U};
    std::uint64_t sync_count{0U};
    std::uint64_t rotations{0U};
    std::uint64_t partial_tails_repaired{0U};
    std::uint64_t corrupted_tails_repaired{0U};
    std::uint64_t last_sequence{0U};
    std::uint64_t last_flushed_sequence{0U};
    std::uint64_t total_append_latency_ns{0U};
    std::uint64_t total_sync_latency_ns{0U};
    std::size_t pending_bytes{0U};
};

/** Single-writer, bounded, segmented binary write-ahead log. */
class WALManager final : public storage::MutationSink {
public:
    [[nodiscard]] static Result<std::shared_ptr<WALManager>> open(WALOptions options);
    ~WALManager() override;

    WALManager(const WALManager&) = delete;
    WALManager& operator=(const WALManager&) = delete;

    [[nodiscard]] Status append(storage::MutationRecord record) override;
    [[nodiscard]] Status flush();
    [[nodiscard]] Status rotate();
    [[nodiscard]] Status close();
    [[nodiscard]] WALStats stats() const noexcept;

private:
    class Impl;
    explicit WALManager(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

}  // namespace memkv::persistence

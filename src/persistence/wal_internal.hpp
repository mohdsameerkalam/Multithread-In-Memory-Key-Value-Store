#pragma once

#include "memkv/common/result.hpp"
#include "memkv/storage/mutation.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <span>
#include <vector>

namespace memkv::persistence::detail {

inline constexpr std::size_t segment_header_size = 32U;
inline constexpr std::size_t record_header_size = 48U;
inline constexpr std::size_t record_trailer_size = 4U;

struct DecodedRecord final {
    std::uint64_t sequence{0U};
    std::int64_t timestamp_unix_ms{0};
    storage::MutationRecord mutation;
    std::size_t encoded_bytes{0U};
};

struct ScanSummary final {
    std::uint64_t last_sequence{0U};
    std::uint64_t last_segment_id{0U};
    std::uint64_t records{0U};
    std::uint64_t bytes{0U};
    bool partial_tail{false};
    bool corrupted_tail{false};
    std::filesystem::path tail_path;
    std::uint64_t last_valid_tail_offset{0U};
};

using RecordVisitor = std::function<Status(const DecodedRecord&)>;

[[nodiscard]] std::uint32_t checksum(std::span<const std::byte> bytes) noexcept;
[[nodiscard]] std::vector<std::byte> encode_segment_header(
    std::uint64_t segment_id, std::uint64_t first_sequence);
[[nodiscard]] Result<std::vector<std::byte>> encode_record(
    const storage::MutationRecord& mutation,
    std::uint64_t sequence,
    std::int64_t timestamp_unix_ms,
    std::size_t maximum_record_bytes);
[[nodiscard]] Result<ScanSummary> scan_segments(
    const std::filesystem::path& directory,
    std::size_t maximum_record_bytes,
    std::size_t maximum_segment_bytes,
    const RecordVisitor& visitor = {});
[[nodiscard]] std::filesystem::path segment_path(
    const std::filesystem::path& directory, std::uint64_t segment_id);

}  // namespace memkv::persistence::detail

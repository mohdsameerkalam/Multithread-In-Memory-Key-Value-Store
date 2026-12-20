#pragma once

#include "memkv/common/result.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>

namespace memkv::storage { class KVStore; }

namespace memkv::persistence {

struct RecoveryOptions final {
    std::filesystem::path directory{"wal"};
    std::size_t maximum_record_bytes{16U * 1024U * 1024U};
    std::size_t maximum_segment_bytes{64U * 1024U * 1024U};
    std::uint64_t minimum_sequence_exclusive{0U};
};

struct RecoveryReport final {
    std::uint64_t records_replayed{0U};
    std::uint64_t bytes_replayed{0U};
    std::uint64_t last_sequence{0U};
    std::uint64_t duration_ns{0U};
    bool partial_tail_detected{false};
    bool corrupted_tail_detected{false};
    bool snapshot_loaded{false};
    std::uint64_t snapshot_records_restored{0U};
    std::uint64_t snapshot_expired_records_skipped{0U};
    std::uint64_t snapshot_wal_sequence{0U};
};

class RecoveryEngine final {
public:
    [[nodiscard]] static Result<RecoveryReport> recover(
        const RecoveryOptions& options, storage::KVStore& store);
};

}  // namespace memkv::persistence

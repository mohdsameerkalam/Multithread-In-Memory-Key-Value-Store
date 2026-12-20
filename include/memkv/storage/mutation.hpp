#pragma once

#include "memkv/common/status.hpp"

#include <cstdint>
#include <optional>
#include <limits>
#include <string>
#include <vector>

namespace memkv::storage {

/** Durable final-state operation; command intent is never replayed. */
enum class MutationKind : std::uint8_t { put = 1U, erase = 2U };

/** Exact state required to reconstruct one key and its version allocator. */
/** Record purpose; encoded in a backwards-compatible reserved WAL header byte. */
enum class MutationRecordKind : std::uint8_t {
    user = 0U,
    eviction_transaction = 1U,
};

inline constexpr std::uint32_t multi_shard_mutation =
    std::numeric_limits<std::uint32_t>::max();

struct Mutation final {
    MutationKind kind{MutationKind::put};
    std::string key;
    std::string value;
    std::uint64_t version{0U};
    std::optional<std::int64_t> expire_at_unix_ms;
};

/** One atomic, single-shard mutation batch. */
struct MutationRecord final {
    std::uint32_t worker_id{0U};
    std::uint32_t shard_id{0U};
    std::vector<Mutation> mutations;
    MutationRecordKind kind{MutationRecordKind::user};
};

/** Synchronously consumes a record before KVStore publishes the mutation. */
class MutationSink {
public:
    virtual ~MutationSink() = default;
    [[nodiscard]] virtual Status append(MutationRecord record) = 0;
};

}  // namespace memkv::storage

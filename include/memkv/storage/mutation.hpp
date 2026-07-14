#pragma once

#include "memkv/common/status.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace memkv::storage {

/** Durable final-state operation; command intent is never replayed. */
enum class MutationKind : std::uint8_t { put = 1U, erase = 2U };

/** Exact state required to reconstruct one key and its version allocator. */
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
};

/** Synchronously consumes a record before KVStore publishes the mutation. */
class MutationSink {
public:
    virtual ~MutationSink() = default;
    [[nodiscard]] virtual Status append(MutationRecord record) = 0;
};

}  // namespace memkv::storage

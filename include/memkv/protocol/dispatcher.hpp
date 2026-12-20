#pragma once

#include "memkv/protocol/command.hpp"

namespace memkv::storage {
class KVStore;
}

namespace memkv::protocol {

/** Execution boundary implemented by the current and future dispatchers. */
class ICommandDispatcher {
public:
    virtual ~ICommandDispatcher() = default;
    [[nodiscard]] virtual CommandResponse dispatch(const CommandRequest& request) const = 0;
};

/** Validates commands and returns PING or explicit unimplemented responses. */
class CommandDispatcher final : public ICommandDispatcher {
public:
    [[nodiscard]] CommandResponse dispatch(const CommandRequest& request) const override;

private:
    CommandValidator validator_;
};

/** Executes validated protocol commands against the authoritative storage engine. */
class StorageCommandDispatcher final : public ICommandDispatcher {
public:
    explicit StorageCommandDispatcher(storage::KVStore& store) noexcept : store_(&store) {}

    [[nodiscard]] CommandResponse dispatch(const CommandRequest& request) const override;

private:
    storage::KVStore* store_;
    CommandValidator validator_;
};

}  // namespace memkv::protocol

#pragma once

#include "memkv/protocol/command.hpp"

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

}  // namespace memkv::protocol

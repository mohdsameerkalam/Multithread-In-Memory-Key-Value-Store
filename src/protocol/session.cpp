#include "memkv/protocol/session.hpp"

#include <utility>

namespace memkv::protocol {

ProtocolSession::ProtocolSession(const ICommandDispatcher& dispatcher,
                                 const ParserLimits limits)
    : dispatcher_(&dispatcher), parser_(limits) {}

SessionResult ProtocolSession::process(const std::span<const std::byte> bytes) {
    SessionResult result;
    ParseBatch parsed = parser_.feed(bytes);
    result.responses.reserve(parsed.requests.size() + (parsed.error ? 1U : 0U));
    for (const auto& request : parsed.requests) {
        result.responses.push_back(serializer_.serialize(dispatcher_->dispatch(request)));
    }
    if (parsed.error) {
        result.responses.push_back(serializer_.serialize_error(*parsed.error));
        result.close_connection = true;
    }
    return result;
}

SessionResult ProtocolSession::finish() {
    SessionResult result;
    if (auto error = parser_.finish()) {
        result.responses.push_back(serializer_.serialize_error(*error));
        result.close_connection = true;
    }
    return result;
}

}  // namespace memkv::protocol

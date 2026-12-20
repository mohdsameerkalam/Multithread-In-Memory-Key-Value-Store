#include "memkv/server/protocol_connection_handler.hpp"

#include <limits>
#include <utility>

namespace memkv::server {

ProtocolConnectionHandler::ProtocolConnectionHandler(
    const protocol::ICommandDispatcher& dispatcher,
    const protocol::ParserLimits parser_limits,
    const std::size_t maximum_response_batch_bytes) noexcept
    : dispatcher_(&dispatcher), parser_limits_(parser_limits),
      maximum_response_batch_bytes_(maximum_response_batch_bytes) {}

void ProtocolConnectionHandler::on_connected(const network::ConnectionId id,
                                              const std::string_view) noexcept {
    try {
        sessions_.try_emplace(id.value, *dispatcher_, parser_limits_);
    } catch (...) {
        // on_data observes the missing session and closes the connection.
    }
}

network::DataResult ProtocolConnectionHandler::on_data(
    const network::ConnectionId id, const std::span<const std::byte> data) noexcept {
    try {
        const auto found = sessions_.find(id.value);
        if (found == sessions_.end() || maximum_response_batch_bytes_ == 0U) {
            return network::DataResult{network::DataAction::close, {}};
        }
        protocol::SessionResult processed = found->second.process(data);
        std::size_t total = 0U;
        for (const auto& frame : processed.responses) {
            if (frame.size() > maximum_response_batch_bytes_ - total) {
                sessions_.erase(found);
                return network::DataResult{network::DataAction::close, {}};
            }
            total += frame.size();
        }
        std::vector<std::byte> output;
        output.reserve(total);
        for (auto& frame : processed.responses) {
            output.insert(output.end(), frame.begin(), frame.end());
        }
        return network::DataResult{
            processed.close_connection ? network::DataAction::close
                                       : network::DataAction::keep_open,
            std::move(output)};
    } catch (...) {
        sessions_.erase(id.value);
        return network::DataResult{network::DataAction::close, {}};
    }
}

void ProtocolConnectionHandler::on_disconnected(
    const network::ConnectionId id, const network::ConnectionCloseReason) noexcept {
    sessions_.erase(id.value);
}

}  // namespace memkv::server

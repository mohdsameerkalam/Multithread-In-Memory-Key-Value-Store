#include "memkv/protocol/dispatcher.hpp"

#include <cstddef>
#include <span>
#include <string_view>

namespace memkv::protocol {
namespace {

[[nodiscard]] ByteString bytes_from_text(const std::string_view text) {
    const auto characters = std::span{text.data(), text.size()};
    const auto bytes = std::as_bytes(characters);
    return ByteString{bytes.begin(), bytes.end()};
}

}  // namespace

CommandResponse CommandDispatcher::dispatch(const CommandRequest& request) const {
    if (const auto invalid = validator_.validate(request)) {
        return CommandResponse{
            .request_id = request.request_id(),
            .status = ResponseStatus::invalid_request,
            .payload = bytes_from_text(invalid->message),
        };
    }

    if (request.command() == CommandType::ping) {
        ByteString payload = request.arguments().empty()
                                 ? bytes_from_text("PONG")
                                 : request.arguments().front();
        return CommandResponse{
            .request_id = request.request_id(),
            .status = ResponseStatus::ok,
            .payload = std::move(payload),
        };
    }

    return CommandResponse{
        .request_id = request.request_id(),
        .status = ResponseStatus::not_implemented,
        .payload = bytes_from_text("Not Implemented"),
    };
}

}  // namespace memkv::protocol

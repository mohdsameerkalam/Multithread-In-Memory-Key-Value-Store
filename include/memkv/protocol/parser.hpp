#pragma once

#include "memkv/protocol/command.hpp"

#include <cstddef>
#include <optional>
#include <span>
#include <vector>

namespace memkv::protocol {

struct ParserLimits final {
    std::size_t maximum_frame_body_bytes{1024U * 1024U};
    std::size_t maximum_buffered_bytes{2U * 1024U * 1024U};
    std::size_t maximum_arguments{1024U};
};

struct ParseBatch final {
    std::vector<CommandRequest> requests;
    std::optional<ProtocolError> error;
};

/** Incremental decoder for partial and pipelined binary request frames. */
class ProtocolParser final {
public:
    explicit ProtocolParser(ParserLimits limits = {});

    ProtocolParser(const ProtocolParser&) = delete;
    ProtocolParser& operator=(const ProtocolParser&) = delete;
    ProtocolParser(ProtocolParser&&) noexcept = default;
    ProtocolParser& operator=(ProtocolParser&&) noexcept = default;

    [[nodiscard]] ParseBatch feed(std::span<const std::byte> bytes);
    [[nodiscard]] std::optional<ProtocolError> finish();

    [[nodiscard]] std::size_t buffered_bytes() const noexcept;
    [[nodiscard]] bool failed() const noexcept { return failed_; }

private:
    struct SingleParse final {
        std::optional<CommandRequest> request;
        std::optional<ProtocolError> error;
    };

    [[nodiscard]] SingleParse parse_one();
    [[nodiscard]] ProtocolError fail(ResponseStatus status,
                                     std::uint64_t request_id,
                                     std::string message);
    void compact();

    ParserLimits limits_;
    CommandValidator validator_;
    std::vector<std::byte> buffer_;
    std::size_t offset_{0U};
    bool failed_{false};
};

}  // namespace memkv::protocol

#include "memkv/benchmark/framework.hpp"

#include "memkv/concurrency/thread_pool.hpp"
#include "memkv/memory/memory.hpp"
#include "memkv/persistence/persistent_store.hpp"
#include "memkv/protocol/dispatcher.hpp"
#include "memkv/protocol/session.hpp"
#include "memkv/storage/kv_store.hpp"

#ifndef _WIN32
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <barrier>
#include <cerrno>
#include <chrono>
#include <charconv>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <utility>

namespace memkv::benchmark {
namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

[[nodiscard]] std::size_t operation_index(const Operation operation) noexcept {
    return static_cast<std::size_t>(operation);
}

[[nodiscard]] std::string key_for(const Config& config, const std::size_t index) {
    std::string key = "k" + std::to_string(index);
    if (key.size() < config.key_size) {
        key.append(config.key_size - key.size(), static_cast<char>('a' + index % 26U));
    }
    return key;
}

[[nodiscard]] std::string value_for(const Config& config, const std::size_t index) {
    std::string value = "v" + std::to_string(index);
    if (value.size() < config.value_size) {
        value.append(config.value_size - value.size(), static_cast<char>('A' + index % 26U));
    }
    return value;
}

#ifndef _WIN32
[[nodiscard]] std::uint64_t timeval_microseconds(const timeval value) noexcept {
    return static_cast<std::uint64_t>(value.tv_sec) * 1'000'000U +
           static_cast<std::uint64_t>(value.tv_usec);
}
#endif

struct ProcStatus final {
    std::optional<std::uint64_t> rss_bytes;
    std::optional<std::uint64_t> peak_rss_bytes;
    std::optional<std::uint64_t> virtual_bytes;
    std::optional<std::uint64_t> threads;
    std::optional<std::uint64_t> voluntary_context_switches;
    std::optional<std::uint64_t> involuntary_context_switches;
};

[[nodiscard]] ProcStatus read_proc_status(const std::int64_t pid = 0) {
    ProcStatus result;
    const std::filesystem::path path = pid > 0
        ? std::filesystem::path{"/proc"} / std::to_string(pid) / "status"
        : std::filesystem::path{"/proc/self/status"};
    std::ifstream input{path};
    std::string name;
    while (input >> name) {
        if (name == "VmRSS:" || name == "VmHWM:" || name == "VmSize:") {
            std::uint64_t kilobytes = 0U;
            std::string unit;
            input >> kilobytes >> unit;
            const std::uint64_t bytes = kilobytes <=
                    std::numeric_limits<std::uint64_t>::max() / 1024U
                ? kilobytes * 1024U
                : std::numeric_limits<std::uint64_t>::max();
            if (name == "VmRSS:") result.rss_bytes = bytes;
            else if (name == "VmHWM:") result.peak_rss_bytes = bytes;
            else result.virtual_bytes = bytes;
        } else if (name == "Threads:") {
            std::uint64_t threads = 0U;
            input >> threads;
            result.threads = threads;
        } else if (name == "voluntary_ctxt_switches:") {
            std::uint64_t switches = 0U;
            input >> switches;
            result.voluntary_context_switches = switches;
        } else if (name == "nonvoluntary_ctxt_switches:") {
            std::uint64_t switches = 0U;
            input >> switches;
            result.involuntary_context_switches = switches;
        } else {
            std::string ignored;
            std::getline(input, ignored);
        }
    }
    return result;
}

#ifndef _WIN32
struct ProcCpu final {
    std::optional<std::uint64_t> user_ticks;
    std::optional<std::uint64_t> system_ticks;
};

[[nodiscard]] ProcCpu read_proc_cpu(const std::int64_t pid) {
    ProcCpu result;
    if (pid <= 0) return result;
    std::ifstream input{std::filesystem::path{"/proc"} /
                        std::to_string(pid) / "stat"};
    std::string line;
    if (!std::getline(input, line)) return result;
    const std::size_t command_end = line.rfind(')');
    if (command_end == std::string::npos || command_end + 2U >= line.size()) return result;
    std::istringstream fields{line.substr(command_end + 2U)};
    std::string field;
    for (std::size_t index = 0U; index <= 12U; ++index) {
        if (!(fields >> field)) return ProcCpu{};
        if (index == 11U || index == 12U) {
            std::uint64_t ticks = 0U;
            const auto parsed = std::from_chars(
                field.data(), field.data() + field.size(), ticks);
            if (parsed.ec != std::errc{} || parsed.ptr != field.data() + field.size()) {
                return ProcCpu{};
            }
            if (index == 11U) result.user_ticks = ticks;
            else result.system_ticks = ticks;
        }
    }
    return result;
}
#endif

class ProcessMonitor final {
public:
    explicit ProcessMonitor(const std::optional<std::int64_t> pid) : pid_(pid.value_or(0)) {}

    void start() {
        const ProcStatus initial = read_proc_status(pid_);
        peak_rss_ = initial.peak_rss_bytes.value_or(initial.rss_bytes.value_or(0U));
        peak_threads_ = initial.threads.value_or(0U);
        thread_ = std::jthread{[this](const std::stop_token token) {
            while (!token.stop_requested()) {
                sample();
                std::unique_lock lock{mutex_};
                wake_.wait_for(lock, token, 100ms, [] { return false; });
            }
            sample();
        }};
    }

    void stop(ProcessMetrics& metrics) {
        if (thread_.joinable()) {
            thread_.request_stop();
            wake_.notify_all();
            thread_.join();
        }
        const ProcStatus final = read_proc_status(pid_);
        metrics.rss_steady_bytes = final.rss_bytes;
        metrics.virtual_memory_bytes = final.virtual_bytes;
        const std::uint64_t peak_rss = std::max(peak_rss_, final.peak_rss_bytes.value_or(0U));
        const std::uint64_t peak_threads = std::max(peak_threads_, final.threads.value_or(0U));
        if (peak_rss > 0U) metrics.peak_rss_bytes = peak_rss;
        if (peak_threads > 0U) metrics.peak_thread_count = peak_threads;
    }

private:
    void sample() noexcept {
        try {
            const ProcStatus status = read_proc_status(pid_);
            if (status.rss_bytes) peak_rss_ = std::max(peak_rss_, *status.rss_bytes);
            if (status.peak_rss_bytes) peak_rss_ = std::max(peak_rss_, *status.peak_rss_bytes);
            if (status.threads) peak_threads_ = std::max(peak_threads_, *status.threads);
        } catch (...) {
            unavailable_.store(true, std::memory_order_relaxed);
        }
    }

    std::int64_t pid_{0};
    std::jthread thread_;
    std::mutex mutex_;
    std::condition_variable_any wake_;
    std::uint64_t peak_rss_{0U};
    std::uint64_t peak_threads_{0U};
    std::atomic<bool> unavailable_{false};
};

[[nodiscard]] protocol::ByteString bytes(const std::string_view text) {
    const auto source = std::as_bytes(std::span{text.data(), text.size()});
    return protocol::ByteString{source.begin(), source.end()};
}

[[nodiscard]] std::string text(const protocol::ByteString& value) {
    return std::string{reinterpret_cast<const char*>(value.data()), value.size()};
}

class StorageDispatcher final : public protocol::ICommandDispatcher {
public:
    StorageDispatcher(storage::KVStore& store, concurrency::ThreadPool& pool)
        : store_(&store), pool_(&pool) {}

    [[nodiscard]] protocol::CommandResponse dispatch(
        const protocol::CommandRequest& request) const override {
        auto promise = std::make_shared<std::promise<protocol::CommandResponse>>();
        auto future = promise->get_future();
        const protocol::CommandRequest copied = request;
        if (!pool_->submit([this, copied, promise] {
                try {
                    promise->set_value(execute(copied));
                } catch (...) {
                    promise->set_exception(std::current_exception());
                }
            })) {
            return protocol::CommandResponse{
                .request_id = request.request_id(),
                .status = protocol::ResponseStatus::internal_error,
                .payload = bytes("worker queue rejected request"),
            };
        }
        return future.get();
    }

private:
    [[nodiscard]] protocol::CommandResponse execute(
        const protocol::CommandRequest& request) const {
        protocol::CommandResponse response{.request_id = request.request_id(),
                                                   .status = protocol::ResponseStatus::ok,
                                                   .flags = 0U,
                                                   .payload = {}};
        const auto arguments = request.arguments();
        const std::string key = arguments.empty() ? std::string{} : text(arguments[0]);
        switch (request.command()) {
            case protocol::CommandType::ping:
                response.payload = arguments.empty() ? bytes("PONG") : arguments.front();
                break;
            case protocol::CommandType::get: {
                const auto result = store_->get(key);
                if (!result.has_value()) return failed(request, result.error().message());
                if (result.value()) response.payload = bytes(result.value()->value);
                break;
            }
            case protocol::CommandType::set: {
                const auto result = store_->set(key, text(arguments[1]));
                if (!result.has_value()) return failed(request, result.error().message());
                response.payload = bytes(std::to_string(result.value().version));
                break;
            }
            case protocol::CommandType::delete_key: {
                const auto result = store_->erase(key);
                if (!result.has_value()) return failed(request, result.error().message());
                response.payload = bytes(result.value() ? "1" : "0");
                break;
            }
            case protocol::CommandType::ttl: {
                const auto result = store_->ttl(key);
                if (!result.has_value()) return failed(request, result.error().message());
                response.payload = bytes(std::to_string(result.value().remaining.count()));
                break;
            }
            case protocol::CommandType::expire: {
                std::int64_t duration = 0;
                const std::string duration_text = text(arguments[1]);
                const auto parsed = std::from_chars(duration_text.data(),
                                                    duration_text.data() + duration_text.size(),
                                                    duration);
                if (parsed.ec != std::errc{} || parsed.ptr != duration_text.data() + duration_text.size()) {
                    return failed(request, "invalid TTL duration");
                }
                const auto result = store_->expire(key, std::chrono::milliseconds{duration});
                if (!result.has_value()) return failed(request, result.error().message());
                response.payload = bytes(result.value() ? "1" : "0");
                break;
            }
            default:
                response.status = protocol::ResponseStatus::not_implemented;
                response.payload = bytes("benchmark dispatcher does not implement command");
                break;
        }
        return response;
    }

    [[nodiscard]] static protocol::CommandResponse failed(
        const protocol::CommandRequest& request, const std::string_view message) {
        return protocol::CommandResponse{
            .request_id = request.request_id(),
            .status = protocol::ResponseStatus::internal_error,
            .payload = bytes(message),
        };
    }

    storage::KVStore* store_;
    concurrency::ThreadPool* pool_;
};

void append_u16(protocol::ByteString& output, const std::uint16_t value) {
    output.push_back(static_cast<std::byte>((value >> 8U) & 0xFFU));
    output.push_back(static_cast<std::byte>(value & 0xFFU));
}

void append_u32(protocol::ByteString& output, const std::uint32_t value) {
    for (int shift = 24; shift >= 0; shift -= 8) {
        output.push_back(static_cast<std::byte>(
            (value >> static_cast<unsigned>(shift)) & 0xFFU));
    }
}

void append_u64(protocol::ByteString& output, const std::uint64_t value) {
    for (int shift = 56; shift >= 0; shift -= 8) {
        output.push_back(static_cast<std::byte>(
            (value >> static_cast<unsigned>(shift)) & 0xFFU));
    }
}

[[nodiscard]] protocol::CommandType command_for(const Operation operation) noexcept {
    switch (operation) {
        case Operation::get: return protocol::CommandType::get;
        case Operation::set: return protocol::CommandType::set;
        case Operation::delete_key: return protocol::CommandType::delete_key;
        case Operation::ttl: return protocol::CommandType::expire;
    }
    return protocol::CommandType::get;
}

[[nodiscard]] protocol::ByteString encode_request(const Operation operation,
                                                  const std::uint64_t request_id,
                                                  const std::string_view key,
                                                  const std::string_view value) {
    const bool has_second_argument = operation == Operation::set ||
                                     operation == Operation::ttl;
    const std::string_view second_argument = operation == Operation::ttl
        ? std::string_view{"10000"} : value;
    const std::uint16_t argument_count = has_second_argument ? 2U : 1U;
    const std::size_t body_size = 2U + 4U + key.size() +
        (has_second_argument ? 4U + second_argument.size() : 0U);
    if (body_size > std::numeric_limits<std::uint32_t>::max()) {
        throw std::length_error{"benchmark: encoded request is too large"};
    }
    protocol::ByteString output;
    output.reserve(protocol::frame_header_size + body_size);
    append_u16(output, protocol::frame_magic);
    output.push_back(static_cast<std::byte>(protocol::protocol_version));
    output.push_back(static_cast<std::byte>(command_for(operation)));
    append_u16(output, 0U);
    append_u64(output, request_id);
    append_u32(output, static_cast<std::uint32_t>(body_size));
    append_u16(output, argument_count);
    append_u32(output, static_cast<std::uint32_t>(key.size()));
    const auto key_bytes = std::as_bytes(std::span{key.data(), key.size()});
    output.insert(output.end(), key_bytes.begin(), key_bytes.end());
    if (has_second_argument) {
        append_u32(output, static_cast<std::uint32_t>(second_argument.size()));
        const auto argument_bytes = std::as_bytes(
            std::span{second_argument.data(), second_argument.size()});
        output.insert(output.end(), argument_bytes.begin(), argument_bytes.end());
    }
    return output;
}

[[nodiscard]] std::uint32_t read_u32(const std::span<const std::byte> input,
                                     const std::size_t offset) noexcept {
    std::uint32_t result = 0U;
    for (std::size_t index = 0U; index < 4U; ++index) {
        result = (result << 8U) |
                 std::to_integer<std::uint8_t>(input[offset + index]);
    }
    return result;
}

[[nodiscard]] std::uint64_t read_u64(const std::span<const std::byte> input,
                                     const std::size_t offset) noexcept {
    std::uint64_t result = 0U;
    for (std::size_t index = 0U; index < 8U; ++index) {
        result = (result << 8U) |
                 std::to_integer<std::uint8_t>(input[offset + index]);
    }
    return result;
}

struct ExecutionResult final {
    bool success{false};
    std::uint64_t bytes_sent{0U};
    std::uint64_t bytes_received{0U};
    enum class Failure : std::uint8_t {
        none, connection, timeout, protocol, validation, server, internal
    } failure{Failure::none};
    std::optional<std::string> value;
};

[[nodiscard]] ExecutionResult decode_response(
    const protocol::ByteString& frame, const std::uint64_t request_id) {
    ExecutionResult result;
    result.bytes_received = frame.size();
    if (frame.size() < protocol::frame_header_size) {
        result.failure = ExecutionResult::Failure::protocol;
        return result;
    }
    const auto view = std::span<const std::byte>{frame};
    const std::uint16_t magic = static_cast<std::uint16_t>(
        (std::to_integer<std::uint16_t>(frame[0]) << 8U) |
         std::to_integer<std::uint16_t>(frame[1]));
    const std::uint32_t body_size = read_u32(view, 14U);
    const bool size_valid = body_size <=
        std::numeric_limits<std::size_t>::max() - protocol::frame_header_size &&
        frame.size() == protocol::frame_header_size + body_size;
    if (magic != protocol::frame_magic ||
        std::to_integer<std::uint8_t>(frame[2]) != protocol::protocol_version ||
        read_u64(view, 6U) != request_id || !size_valid) {
        result.failure = ExecutionResult::Failure::protocol;
        return result;
    }
    const auto status = static_cast<protocol::ResponseStatus>(
        std::to_integer<std::uint8_t>(frame[3]));
    if (status != protocol::ResponseStatus::ok) {
        result.failure = ExecutionResult::Failure::server;
        return result;
    }
    result.success = true;
    if (body_size > 0U) {
        result.value = std::string{
            reinterpret_cast<const char*>(frame.data() + protocol::frame_header_size),
            body_size};
    }
    return result;
}

#ifndef _WIN32
class ExternalClient final {
public:
    ExternalClient(const Config& config) : config_(&config) {}
    ~ExternalClient() { close_socket(); }

    [[nodiscard]] ExecutionResult execute(const protocol::ByteString& request,
                                          const std::uint64_t request_id) {
        if (descriptor_ < 0 && !connect_socket()) {
            ExecutionResult result;
        result.failure = ExecutionResult::Failure::connection;
        return result;
        }
        ExecutionResult result;
        result.bytes_sent = request.size();
        if (!send_all(request)) {
            result.failure = errno == EAGAIN || errno == EWOULDBLOCK
                ? ExecutionResult::Failure::timeout
                : ExecutionResult::Failure::connection;
            close_socket();
            return result;
        }
        std::array<std::byte, protocol::frame_header_size> header{};
        if (!receive_all(header)) {
            result.failure = errno == EAGAIN || errno == EWOULDBLOCK
                ? ExecutionResult::Failure::timeout
                : ExecutionResult::Failure::connection;
            close_socket();
            return result;
        }
        result.bytes_received = header.size();
        const auto view = std::span<const std::byte>{header};
        const std::uint16_t magic = static_cast<std::uint16_t>(
            (std::to_integer<std::uint16_t>(header[0]) << 8U) |
             std::to_integer<std::uint16_t>(header[1]));
        const std::uint32_t body_size = read_u32(view, 14U);
        if (magic != protocol::frame_magic ||
            std::to_integer<std::uint8_t>(header[2]) != protocol::protocol_version ||
            read_u64(view, 6U) != request_id || body_size > 64U * 1024U * 1024U) {
            result.failure = ExecutionResult::Failure::protocol;
            close_socket();
            return result;
        }
        protocol::ByteString body(body_size);
        if (!body.empty() && !receive_all(body)) {
            result.failure = ExecutionResult::Failure::protocol;
            close_socket();
            return result;
        }
        result.bytes_received += body.size();
        const auto status = static_cast<protocol::ResponseStatus>(
            std::to_integer<std::uint8_t>(header[3]));
        const bool get_miss = status == protocol::ResponseStatus::not_found &&
                              request.size() >= 4U &&
                              std::to_integer<std::uint8_t>(request[3U]) ==
                                  static_cast<std::uint8_t>(protocol::CommandType::get);
        if (status != protocol::ResponseStatus::ok && !get_miss) {
            result.failure = ExecutionResult::Failure::server;
        } else {
            result.success = true;
            if (!get_miss) result.value = text(body);
        }
        if (!config_->connection_reuse) close_socket();
        return result;
    }

private:
    [[nodiscard]] bool connect_socket() {
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        addrinfo* addresses = nullptr;
        const std::string port = std::to_string(config_->port);
        if (::getaddrinfo(config_->host.c_str(), port.c_str(), &hints, &addresses) != 0) {
            return false;
        }
        for (addrinfo* address = addresses; address != nullptr; address = address->ai_next) {
            const int candidate = ::socket(address->ai_family,
                                           address->ai_socktype | SOCK_CLOEXEC,
                                           address->ai_protocol);
            if (candidate < 0) continue;
            const auto microseconds = std::chrono::duration_cast<std::chrono::microseconds>(
                config_->request_timeout);
            timeval timeout{
                .tv_sec = static_cast<time_t>(microseconds.count() / 1'000'000),
                .tv_usec = static_cast<suseconds_t>(microseconds.count() % 1'000'000),
            };
            static_cast<void>(::setsockopt(candidate, SOL_SOCKET, SO_RCVTIMEO,
                                           &timeout, sizeof(timeout)));
            static_cast<void>(::setsockopt(candidate, SOL_SOCKET, SO_SNDTIMEO,
                                           &timeout, sizeof(timeout)));
            if (::connect(candidate, address->ai_addr, address->ai_addrlen) == 0) {
                descriptor_ = candidate;
                break;
            }
            static_cast<void>(::close(candidate));
        }
        ::freeaddrinfo(addresses);
        return descriptor_ >= 0;
    }

    [[nodiscard]] bool send_all(const std::span<const std::byte> data) const {
        std::size_t offset = 0U;
        while (offset < data.size()) {
            const ssize_t sent = ::send(descriptor_, data.data() + offset,
                                        data.size() - offset, MSG_NOSIGNAL);
            if (sent > 0) offset += static_cast<std::size_t>(sent);
            else if (sent < 0 && errno == EINTR) continue;
            else return false;
        }
        return true;
    }

    [[nodiscard]] bool receive_all(const std::span<std::byte> data) const {
        std::size_t offset = 0U;
        while (offset < data.size()) {
            const ssize_t received = ::recv(descriptor_, data.data() + offset,
                                            data.size() - offset, 0);
            if (received > 0) offset += static_cast<std::size_t>(received);
            else if (received < 0 && errno == EINTR) continue;
            else return false;
        }
        return true;
    }

    void close_socket() noexcept {
        if (descriptor_ >= 0) {
            static_cast<void>(::shutdown(descriptor_, SHUT_RDWR));
            static_cast<void>(::close(descriptor_));
            descriptor_ = -1;
        }
    }

    const Config* config_;
    int descriptor_{-1};
};

#else
class ExternalClient final {
public:
    explicit ExternalClient(const Config&) {}
    [[nodiscard]] ExecutionResult execute(const protocol::ByteString&,
                                          std::uint64_t) const noexcept {
        ExecutionResult result;
        result.failure = ExecutionResult::Failure::connection;
        return result;
    }
};
#endif
void account_failure(const ExecutionResult::Failure failure, ErrorCounts& errors) noexcept {
    switch (failure) {
        case ExecutionResult::Failure::none: break;
        case ExecutionResult::Failure::connection: ++errors.connection; break;
        case ExecutionResult::Failure::timeout: ++errors.timeout; break;
        case ExecutionResult::Failure::protocol: ++errors.protocol; break;
        case ExecutionResult::Failure::validation: ++errors.validation; break;
        case ExecutionResult::Failure::server: ++errors.server; break;
        case ExecutionResult::Failure::internal: ++errors.internal; break;
    }
}

struct ClientResult final {
    std::array<OperationMetrics, 4U> operations;
    ErrorCounts errors;
    std::uint64_t late{0U};
    std::uint64_t dropped{0U};
};

[[nodiscard]] Operation selected_operation(const Config& config,
                                           WorkloadGenerator& generator) noexcept {
    if (config.benchmark == "storage_get") return Operation::get;
    if (config.benchmark == "storage_set") return Operation::set;
    if (config.benchmark == "storage_delete") return Operation::delete_key;
    if (config.benchmark == "ttl") return Operation::ttl;
    return generator.next_operation();
}

[[nodiscard]] ExecutionResult execute_direct(storage::KVStore& store,
                                             const Operation operation,
                                             const std::string_view key,
                                             const std::string_view value) {
    ExecutionResult result;
    switch (operation) {
        case Operation::get: {
            const auto response = store.get(key);
            if (!response.has_value()) result.failure = ExecutionResult::Failure::server;
            else {
                result.success = true;
                if (response.value()) result.value = response.value()->value;
            }
            break;
        }
        case Operation::set: {
            const auto response = store.set(std::string{key}, std::string{value});
            result.success = response.has_value();
            if (!result.success) result.failure = ExecutionResult::Failure::server;
            break;
        }
        case Operation::delete_key: {
            const auto response = store.erase(key);
            result.success = response.has_value();
            if (!result.success) result.failure = ExecutionResult::Failure::server;
            break;
        }
        case Operation::ttl: {
            const auto response = store.expire(key, 10s);
            result.success = response.has_value();
            if (!result.success) result.failure = ExecutionResult::Failure::server;
            break;
        }
    }
    return result;
}

[[nodiscard]] ExecutionResult execute_configured(
    const Config& config, storage::KVStore& store,
    protocol::ProtocolSession* session, ExternalClient& external,
    const Operation operation, const protocol::ByteString& request,
    const std::uint64_t request_id, const std::string_view key,
    const std::string_view value) {
    if (config.mode == Mode::microbenchmark) {
        return execute_direct(store, operation, key, value);
    }
    if (config.mode == Mode::external) {
        return external.execute(request, request_id);
    }
    if (session == nullptr) {
        ExecutionResult result;
        result.failure = ExecutionResult::Failure::internal;
        return result;
    }
    const protocol::SessionResult response = session->process(request);
    if (response.responses.size() != 1U || response.close_connection) {
        ExecutionResult result;
        result.bytes_sent = request.size();
        result.failure = ExecutionResult::Failure::protocol;
        return result;
    }
    ExecutionResult result = decode_response(response.responses.front(), request_id);
    result.bytes_sent = request.size();
    return result;
}

struct ReferenceModel final {
    std::mutex mutex;
    std::unordered_map<std::string, std::string> values;
};

[[nodiscard]] bool verify_operation(ReferenceModel& model,
                                    storage::KVStore& store,
                                    const Operation operation,
                                    const std::string& key,
                                    const std::string& value,
                                    const ExecutionResult& execution,
                                    const bool inspect_store) {
    if (!execution.success) return false;
    if (operation == Operation::set) {
        model.values[key] = value;
        if (!inspect_store) return true;
        const auto read = store.get(key);
        return read.has_value() && read.value() && read.value()->value == value;
    }
    if (operation == Operation::delete_key) {
        model.values.erase(key);
        if (!inspect_store) return true;
        const auto read = store.get(key);
        return read.has_value() && !read.value();
    }
    if (operation == Operation::get) {
        const auto expected = model.values.find(key);
        if (expected == model.values.end()) {
            return !execution.value.has_value() || execution.value->empty();
        }
        return execution.value && *execution.value == expected->second;
    }
    if (!inspect_store) return true;
    const auto ttl = store.ttl(key);
    return ttl.has_value() && ttl.value().status == storage::TtlStatus::expiring;
}

[[nodiscard]] storage::StoreOptions make_store_options(const Config& config) {
    storage::StoreOptions options;
    options.shard_count = std::min<std::size_t>(64U, std::max<std::size_t>(1U, config.workers * 4U));
    options.initial_capacity_per_shard =
        std::max<std::size_t>(8U, config.key_space / options.shard_count);
    options.expiration_worker_count = config.workers;
    options.lock_contention_instrumentation = config.lock_instrumentation;
    if (config.memory_limit_bytes > 0U) {
        options.memory.limit_enabled = true;
        options.memory.maximum_bytes = config.memory_limit_bytes;
        options.memory.eviction_policy =
            *memory::parse_eviction_policy(config.eviction_policy);
    }
    return options;
}

[[nodiscard]] persistence::FlushPolicy flush_policy(const Config& config) {
    if (config.wal_flush_policy == "every-n") {
        return persistence::FlushPolicy::every_n_operations(64U);
    }
    if (config.wal_flush_policy == "every-ms") {
        return persistence::FlushPolicy::every(100ms);
    }
    return persistence::FlushPolicy::always();
}

[[nodiscard]] std::filesystem::path repetition_directory(const Config& config,
                                                         const std::string_view run_id,
                                                         const std::size_t repetition) {
    if (!config.data_directory.empty()) {
        return config.data_directory / (std::string{run_id} + "-" + std::to_string(repetition));
    }
    return std::filesystem::temp_directory_path() /
           ("memkv-benchmark-" + std::string{run_id} + "-" + std::to_string(repetition));
}

[[nodiscard]] Result<std::unique_ptr<persistence::PersistentStore>> open_persistent(
    const Config& config, const std::filesystem::path& directory) {
    persistence::PersistentStoreOptions options;
    options.storage = make_store_options(config);
    options.wal.directory = directory / "wal";
    options.wal.flush_policy = flush_policy(config);
    options.snapshot.enabled = config.snapshot_enabled ||
        config.benchmark == "snapshot_create" || config.benchmark == "snapshot_restore";
    options.snapshot.file_path = directory / "state.snap";
    options.snapshot.temporary_path = directory / "state.tmp";
    options.snapshot.snapshot_on_shutdown = false;
    options.snapshot.automatic_interval = 0ms;
    return persistence::PersistentStore::open(std::move(options));
}

void prepopulate(storage::KVStore& store, const Config& config,
                 ReferenceModel* model) {
    for (std::size_t index = 0U; index < config.key_space; ++index) {
        const std::string key = key_for(config, index);
        const std::string value = value_for(config, index);
        const auto result = store.set(key, value);
        if (!result.has_value()) {
            if (result.error().error_code() == ErrorCode::memory_limit_exceeded &&
                config.eviction_policy != "none") {
                continue;
            }
            throw std::runtime_error{"benchmark: dataset population failed: " +
                                     std::string{result.error().message()}};
        }
        if (model != nullptr) model->values[key] = value;
    }
}

void prepopulate_external(const Config& config) {
    if (config.mode != Mode::external) return;
    ExternalClient client{config};
    std::uint64_t request_id = 0U;
    for (std::size_t index = 0U; index < config.key_space; ++index) {
        const std::string key = key_for(config, index);
        const std::string value = value_for(config, index);
        const protocol::ByteString request = encode_request(
            Operation::set, ++request_id, key, value);
        const ExecutionResult execution = client.execute(request, request_id);
        if (!execution.success) {
            throw std::runtime_error{
                "benchmark: external-server dataset population failed"};
        }
    }
}

void warm_up(const Config& config, storage::KVStore& store,
             StorageDispatcher& dispatcher) {
    if (config.warmup <= 0ms) return;
    Clock::time_point phase_anchor{};
    Clock::time_point deadline{};
    std::barrier start_line{static_cast<std::ptrdiff_t>(config.clients + 1U),
        [&]() noexcept {
            phase_anchor = Clock::now();
            deadline = phase_anchor + config.warmup;
        }};
    std::vector<ErrorCounts> errors(config.clients);
    std::vector<std::jthread> threads;
    threads.reserve(config.clients);
    for (std::size_t client = 0U; client < config.clients; ++client) {
        threads.emplace_back([&, client](const std::stop_token token) {
            try {
                WorkloadGenerator generator{config, client};
                std::optional<protocol::ProtocolSession> session;
                if (config.mode == Mode::embedded) session.emplace(dispatcher);
                ExternalClient external{config};
                std::uint64_t operation_number = 0U;
                std::uint64_t request_id =
                    (static_cast<std::uint64_t>(client) << 48U) | (1ULL << 47U);
                start_line.arrive_and_wait();
                while (!token.stop_requested() && Clock::now() < deadline) {
                    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        Clock::now() - phase_anchor);
                    const Operation operation = selected_operation(config, generator);
                    const std::size_t key_index = generator.next_key(operation_number, elapsed);
                    const std::string key{generator.key(key_index)};
                    const std::string value{generator.value(key_index)};
                    protocol::ByteString request;
                    if (config.mode != Mode::microbenchmark) {
                        request = encode_request(operation, ++request_id, key, value);
                    }
                    const ExecutionResult execution = execute_configured(
                        config, store, session ? &*session : nullptr, external,
                        operation, request, request_id, key, value);
                    if (!execution.success) account_failure(execution.failure, errors[client]);
                    ++operation_number;
                }
            } catch (...) {
                ++errors[client].internal;
            }
        });
    }
    start_line.arrive_and_wait();
    for (std::jthread& thread : threads) thread.join();
    ErrorCounts total;
    for (const ErrorCounts& client_errors : errors) total.merge(client_errors);
    if (total.total() != 0U) {
        throw std::runtime_error{"benchmark: warm-up failed"};
    }
}

[[nodiscard]] RepetitionResult run_clients(const Config& config,
                                           storage::KVStore& store,
                                           const std::size_t repetition) {
    RepetitionResult result;
    result.repetition = repetition;
    result.verified = config.verify;
    result.process.rss_before_bytes = read_proc_status().rss_bytes;
    ReferenceModel reference;
    prepopulate(store, config, config.verify ? &reference : nullptr);

    concurrency::ThreadPool pool{concurrency::ThreadPoolOptions{
        .worker_count = config.workers,
        .queue_capacity = std::max<std::size_t>(1024U, config.clients * 4U),
        .exception_handler = {},
    }};
    StorageDispatcher dispatcher{store, pool};

    prepopulate_external(config);
    warm_up(config, store, dispatcher);
    if (config.warmup > 0ms) {
        // Restore a deterministic initial dataset after a mutating warm-up.
        prepopulate(store, config, nullptr);
        prepopulate_external(config);
    }
    if (config.verify) {
        reference.values.clear();
        for (std::size_t index = 0U; index < config.key_space; ++index) {
            const std::string key = key_for(config, index);
            const auto current = store.get(key);
            if (current.has_value() && current.value()) {
                reference.values[key] = current.value()->value;
            }
        }
    }
    result.process.rss_after_warmup_bytes = read_proc_status().rss_bytes;
    const storage::StoreStats before_stats = store.stats();

#ifndef _WIN32
    rusage usage_before{};
    static_cast<void>(::getrusage(RUSAGE_SELF, &usage_before));
    const ProcCpu server_cpu_before = config.mode == Mode::external && config.server_pid
        ? read_proc_cpu(*config.server_pid) : ProcCpu{};
    const ProcStatus server_status_before = config.mode == Mode::external && config.server_pid
        ? read_proc_status(*config.server_pid) : ProcStatus{};
#endif

    ProcessMonitor monitor{std::nullopt};
    monitor.start();
    std::optional<ProcessMonitor> server_monitor;
    if (config.mode == Mode::external && config.server_pid) {
        server_monitor.emplace(config.server_pid);
        server_monitor->start();
    }

    Clock::time_point phase_anchor{};
    Clock::time_point duration_deadline{};
    std::barrier start_line{static_cast<std::ptrdiff_t>(config.clients + 1U),
        [&]() noexcept {
            phase_anchor = Clock::now();
            duration_deadline = phase_anchor + config.duration;
        }};
    std::vector<ClientResult> clients(config.clients);
    std::vector<std::jthread> threads;
    threads.reserve(config.clients);

    for (std::size_t client = 0U; client < config.clients; ++client) {
        threads.emplace_back([&, client](const std::stop_token token) {
            try {
                WorkloadGenerator generator{config, client};
                std::optional<protocol::ProtocolSession> session;
                if (config.mode == Mode::embedded) session.emplace(dispatcher);
                ExternalClient external{config};
                ClientResult& local = clients[client];
                const std::uint64_t begin = config.operations * client / config.clients;
                const std::uint64_t end = config.operations * (client + 1U) / config.clients;
                std::uint64_t operation_number = begin;
                std::uint64_t request_id = static_cast<std::uint64_t>(client) << 48U;
                const double per_client_rate = config.rate_limit /
                                               static_cast<double>(config.clients);
                const std::chrono::duration<double> interval = per_client_rate > 0.0
                    ? std::chrono::duration<double>{1.0 / per_client_rate}
                    : std::chrono::duration<double>::zero();
                Clock::time_point intended{};
                start_line.arrive_and_wait();
                intended = phase_anchor;
                while (!token.stop_requested()) {
                    const Clock::time_point now = Clock::now();
                    if (config.duration > 0ms) {
                        if (now >= duration_deadline) break;
                    } else if (operation_number >= end) {
                        break;
                    }
                    if (config.arrival_model == ArrivalModel::open_loop) {
                        if (now < intended) std::this_thread::sleep_until(intended);
                        const Clock::time_point actual = Clock::now();
                        if (actual > intended) {
                            ++local.late;
                            const auto lateness = actual - intended;
                            const auto interval_ns = std::chrono::duration_cast<Clock::duration>(interval);
                            if (interval_ns > Clock::duration::zero() &&
                                lateness / interval_ns >
                                    static_cast<std::ptrdiff_t>(config.maximum_lateness_queue)) {
                                const auto skipped = static_cast<std::uint64_t>(lateness / interval_ns) -
                                                     config.maximum_lateness_queue;
                                local.dropped += skipped;
                                intended += interval_ns * static_cast<Clock::duration::rep>(skipped);
                            }
                        }
                        intended += std::chrono::duration_cast<Clock::duration>(interval);
                    } else if (config.rate_limit > 0.0) {
                        if (Clock::now() < intended) std::this_thread::sleep_until(intended);
                        intended = Clock::now() +
                            std::chrono::duration_cast<Clock::duration>(interval);
                    }

                    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        Clock::now() - phase_anchor);
                    const Operation operation = selected_operation(config, generator);
                    const std::size_t key_index = generator.next_key(operation_number, elapsed);
                    const std::string key{generator.key(key_index)};
                    const std::string value{generator.value(key_index)};
                    protocol::ByteString request;
                    if (config.mode != Mode::microbenchmark) {
                        request = encode_request(operation, ++request_id, key, value);
                    }
                    OperationMetrics& metrics = local.operations[operation_index(operation)];
                    ++metrics.attempted;
                    ExecutionResult execution;
                    const Clock::time_point started = config.arrival_model == ArrivalModel::open_loop
                        ? intended - std::chrono::duration_cast<Clock::duration>(interval)
                        : Clock::now();
                    std::unique_lock verification_lock{reference.mutex, std::defer_lock};
                    if (config.verify) verification_lock.lock();
                    execution = execute_configured(
                        config, store, session ? &*session : nullptr, external,
                        operation, request, request_id, key, value);
                    const Clock::time_point finished = Clock::now();
                    if (execution.success && config.verify &&
                        !verify_operation(reference, store, operation, key, value, execution,
                                          config.mode != Mode::external)) {
                        execution.success = false;
                        execution.failure = ExecutionResult::Failure::validation;
                    }
                    const auto latency = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        finished - started).count();
                    metrics.bytes_sent += execution.bytes_sent;
                    metrics.bytes_received += execution.bytes_received;
                    if (execution.success) {
                        ++metrics.successful;
                        metrics.latency.record(
                            latency < 0 ? 0U : static_cast<std::uint64_t>(latency));
                    } else {
                        account_failure(execution.failure, local.errors);
                    }
                    ++operation_number;
                    if (local.errors.total() > 100U &&
                        local.errors.total() * 2U > operation_number - begin) {
                        break;
                    }
                }
            } catch (...) {
                ++clients[client].errors.internal;
            }
        });
    }

    start_line.arrive_and_wait();
    const Clock::time_point measured_start = phase_anchor;
    for (std::jthread& thread : threads) thread.join();
    const Clock::time_point measured_finish = Clock::now();
    const concurrency::ThreadPoolStats pool_stats = pool.stats();
    result.thread_pool.worker_count = pool_stats.worker_count;
    result.thread_pool.queue_capacity = pool_stats.queue_capacity;
    result.thread_pool.peak_queue_depth = pool_stats.peak_queue_depth;
    result.thread_pool.submitted = pool_stats.submitted;
    result.thread_pool.completed = pool_stats.completed;
    result.thread_pool.failed = pool_stats.failed;
    result.thread_pool.rejected = pool_stats.rejected;
    result.thread_pool.total_queue_latency_ns = pool_stats.total_queue_latency_ns;
    result.thread_pool.worker_utilization = pool_stats.worker_utilization;
    pool.shutdown();
    result.measurement_seconds = std::chrono::duration<double>(
        measured_finish - measured_start).count();

#ifndef _WIN32
    rusage usage_after{};
    static_cast<void>(::getrusage(RUSAGE_SELF, &usage_after));
    monitor.stop(result.process);
    const std::uint64_t user_us = timeval_microseconds(usage_after.ru_utime) -
                                  timeval_microseconds(usage_before.ru_utime);
    const std::uint64_t system_us = timeval_microseconds(usage_after.ru_stime) -
                                    timeval_microseconds(usage_before.ru_stime);
    result.process.user_cpu_seconds = static_cast<double>(user_us) / 1'000'000.0;
    result.process.system_cpu_seconds = static_cast<double>(system_us) / 1'000'000.0;
    if (result.measurement_seconds > 0.0) {
        const double cpu = 100.0 *
            (*result.process.user_cpu_seconds + *result.process.system_cpu_seconds) /
            result.measurement_seconds;
        result.process.cpu_percent_one_core = cpu;
        const unsigned cores = std::max(1U, std::thread::hardware_concurrency());
        result.process.cpu_percent_all_cores = cpu / static_cast<double>(cores);
    }
    result.process.voluntary_context_switches = static_cast<std::uint64_t>(
        usage_after.ru_nvcsw - usage_before.ru_nvcsw);
    result.process.involuntary_context_switches = static_cast<std::uint64_t>(
        usage_after.ru_nivcsw - usage_before.ru_nivcsw);
    if (server_monitor) {
        server_monitor->stop(result.server_process);
        const ProcCpu server_cpu_after = read_proc_cpu(*config.server_pid);
        const ProcStatus server_status_after = read_proc_status(*config.server_pid);
        const long clock_ticks = ::sysconf(_SC_CLK_TCK);
        if (clock_ticks > 0 && server_cpu_before.user_ticks &&
            server_cpu_before.system_ticks && server_cpu_after.user_ticks &&
            server_cpu_after.system_ticks &&
            *server_cpu_after.user_ticks >= *server_cpu_before.user_ticks &&
            *server_cpu_after.system_ticks >= *server_cpu_before.system_ticks) {
            result.server_process.user_cpu_seconds =
                static_cast<double>(*server_cpu_after.user_ticks -
                                    *server_cpu_before.user_ticks) /
                static_cast<double>(clock_ticks);
            result.server_process.system_cpu_seconds =
                static_cast<double>(*server_cpu_after.system_ticks -
                                    *server_cpu_before.system_ticks) /
                static_cast<double>(clock_ticks);
            if (result.measurement_seconds > 0.0) {
                const double cpu = 100.0 *
                    (*result.server_process.user_cpu_seconds +
                     *result.server_process.system_cpu_seconds) /
                    result.measurement_seconds;
                result.server_process.cpu_percent_one_core = cpu;
                const unsigned cores = std::max(1U, std::thread::hardware_concurrency());
                result.server_process.cpu_percent_all_cores =
                    cpu / static_cast<double>(cores);
            }
        }
        if (server_status_before.voluntary_context_switches &&
            server_status_after.voluntary_context_switches &&
            *server_status_after.voluntary_context_switches >=
                *server_status_before.voluntary_context_switches) {
            result.server_process.voluntary_context_switches =
                *server_status_after.voluntary_context_switches -
                *server_status_before.voluntary_context_switches;
        }
        if (server_status_before.involuntary_context_switches &&
            server_status_after.involuntary_context_switches &&
            *server_status_after.involuntary_context_switches >=
                *server_status_before.involuntary_context_switches) {
            result.server_process.involuntary_context_switches =
                *server_status_after.involuntary_context_switches -
                *server_status_before.involuntary_context_switches;
        }
    }

#else
    monitor.stop(result.process);
    if (server_monitor) server_monitor->stop(result.server_process);
#endif
    for (ClientResult& client : clients) {
        result.errors.merge(client.errors);
        result.late_requests += client.late;
        result.dropped_requests += client.dropped;
        for (std::size_t index = 0U; index < result.operations.size(); ++index) {
            result.operations[index].attempted += client.operations[index].attempted;
            result.operations[index].successful += client.operations[index].successful;
            result.operations[index].bytes_sent += client.operations[index].bytes_sent;
            result.operations[index].bytes_received += client.operations[index].bytes_received;
            result.operations[index].latency.merge(client.operations[index].latency);
            result.aggregate_latency.merge(client.operations[index].latency);
        }
    }
    for (const OperationMetrics& operation : result.operations) {
        result.attempted += operation.attempted;
        result.successful += operation.successful;
    }
    result.failed = result.attempted - result.successful;
    const storage::StoreStats after_stats = store.stats();
    result.logical_database_bytes = after_stats.memory.logical_bytes;
    result.eviction_metadata_bytes = after_stats.memory.components.policy_metadata_bytes;
    result.contention.enabled = config.lock_instrumentation;
    if (config.lock_instrumentation) {
        result.contention.storage_shared_acquisitions_contended =
            after_stats.shared_lock_contentions - before_stats.shared_lock_contentions;
        result.contention.storage_exclusive_acquisitions_contended =
            after_stats.exclusive_lock_contentions - before_stats.exclusive_lock_contentions;
    }
    if (result.aggregate_latency.count() < 1000U) {
        result.warnings.push_back("P99.9 is unavailable: fewer than 1000 latency samples");
    }
    if (config.arrival_model == ArrivalModel::closed_loop) {
        result.warnings.push_back(
            "closed-loop latency is uncorrected for coordinated omission");
    }
    if (config.mode == Mode::external && config.server_pid &&
        !result.server_process.cpu_percent_one_core &&
        !result.server_process.rss_steady_bytes) {
        result.warnings.push_back(
            "server PID monitoring was unavailable; use external profiling");
    }
    if (config.mode == Mode::embedded) {
        result.warnings.push_back(
            "embedded mode includes codec, worker scheduling, and storage but not the epoll TCP reactor");
    }
    result.complete = result.failed == 0U && result.dropped_requests == 0U &&
                      result.measurement_seconds > 0.0;
    return result;
}

[[nodiscard]] RepetitionResult run_persistence_scenario(
    const Config& config, const std::filesystem::path& directory,
    const std::size_t repetition) {
    RepetitionResult result;
    result.repetition = repetition;
    result.verified = config.verify;
    std::filesystem::create_directories(directory);
    auto opened = open_persistent(config, directory);
    if (!opened.has_value()) {
        ++result.errors.internal;
        result.failed = 1U;
        result.warnings.push_back(std::string{opened.error().message()});
        return result;
    }
    std::unique_ptr<persistence::PersistentStore> store = std::move(opened).value();
    const std::size_t count = static_cast<std::size_t>(std::min<std::uint64_t>(
        config.operations, std::numeric_limits<std::size_t>::max()));
    const std::string value(config.value_size, 'p');
    for (std::size_t index = 0U; index < config.key_space; ++index) {
        const auto set = store->storage().set(key_for(config, index), value);
        if (!set.has_value()) throw std::runtime_error{"persistence dataset setup failed"};
    }
    if (config.benchmark == "snapshot_create" || config.benchmark == "snapshot_restore") {
        const Clock::time_point started = Clock::now();
        const Status snapshot = store->trigger_snapshot();
        result.measurement_seconds = std::chrono::duration<double>(Clock::now() - started).count();
        result.attempted = 1U;
        result.successful = snapshot.ok() ? 1U : 0U;
        result.failed = 1U - result.successful;
        result.aggregate_latency.record(static_cast<std::uint64_t>(
            result.measurement_seconds * 1'000'000'000.0));
        if (config.benchmark == "snapshot_restore" && snapshot.ok()) {
            static_cast<void>(store->close());
            store.reset();
            const Clock::time_point restore_started = Clock::now();
            auto restored = open_persistent(config, directory);
            result.measurement_seconds = std::chrono::duration<double>(
                Clock::now() - restore_started).count();
            result.aggregate_latency = LatencyHistogram{};
            result.aggregate_latency.record(static_cast<std::uint64_t>(
                result.measurement_seconds * 1'000'000'000.0));
            if (!restored.has_value()) {
                ++result.errors.validation;
                result.successful = 0U;
                result.failed = 1U;
            } else {
                store = std::move(restored).value();
                if (config.verify && store->storage().size() != config.key_space) {
                    ++result.errors.validation;
                    result.successful = 0U;
                    result.failed = 1U;
                }
            }
        }
    } else if (config.benchmark == "wal_replay") {
        for (std::size_t index = 0U; index < count; ++index) {
            const auto set = store->storage().set("wal-" + std::to_string(index), value);
            if (!set.has_value()) ++result.errors.server;
        }
        static_cast<void>(store->close());
        store.reset();
        const Clock::time_point started = Clock::now();
        auto replayed = open_persistent(config, directory);
        result.measurement_seconds = std::chrono::duration<double>(Clock::now() - started).count();
        if (!replayed.has_value()) {
            ++result.errors.internal;
        } else {
            result.successful = replayed.value()->recovery_report().records_replayed;
            result.attempted = result.successful;
            store = std::move(replayed).value();
        }
        result.failed = result.errors.total();
    } else {
        const Clock::time_point started = Clock::now();
        for (std::size_t index = 0U; index < count; ++index) {
            const Clock::time_point operation_started = Clock::now();
            const auto set = store->storage().set("wal-" + std::to_string(index), value);
            result.aggregate_latency.record(static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    Clock::now() - operation_started).count()));
            ++result.attempted;
            if (set.has_value()) ++result.successful;
            else ++result.errors.server;
        }
        result.measurement_seconds = std::chrono::duration<double>(Clock::now() - started).count();
        result.failed = result.attempted - result.successful;
    }
    if (store) {
        const auto stats = store->storage().stats();
        result.logical_database_bytes = stats.memory.logical_bytes;
        result.eviction_metadata_bytes = stats.memory.components.policy_metadata_bytes;
        result.wal_buffer_bytes = store->wal_stats().pending_bytes;
        static_cast<void>(store->close());
    }
    result.complete = result.failed == 0U && result.measurement_seconds > 0.0;
    return result;
}

}  // namespace

Result<BenchmarkResult> run(const Config& config, std::string reproduction_command) {
    const Status validation = validate_config(config);
    if (!validation.ok()) {
        return Result<BenchmarkResult>::failure(*validation.error_code(),
                                                std::string{validation.message()});
    }
    BenchmarkResult benchmark;
    benchmark.config = config;
    benchmark.environment = capture_environment();
    benchmark.reproduction_command = std::move(reproduction_command);
    benchmark.run_id = std::to_string(static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count()));
    benchmark.repetitions.reserve(config.repetitions);
    const bool persistence_scenario = config.benchmark == "wal_append" ||
        config.benchmark == "wal_replay" || config.benchmark == "snapshot_create" ||
        config.benchmark == "snapshot_restore";
    for (std::size_t repetition = 0U; repetition < config.repetitions; ++repetition) {
        try {
            if (persistence_scenario) {
                const std::filesystem::path directory = repetition_directory(
                    config, benchmark.run_id, repetition);
                benchmark.repetitions.push_back(
                    run_persistence_scenario(config, directory, repetition));
                if (config.data_directory.empty()) {
                    std::error_code ignored;
                    std::filesystem::remove_all(directory, ignored);
                    if (ignored) benchmark.warnings.push_back(
                        "temporary benchmark directory cleanup failed: " + ignored.message());
                }
            } else {
                if (config.persistence_mode == "wal") {
                    const std::filesystem::path directory = repetition_directory(
                        config, benchmark.run_id, repetition);
                    std::filesystem::create_directories(directory);
                    auto opened = open_persistent(config, directory);
                    if (!opened.has_value()) throw std::runtime_error{
                        std::string{opened.error().message()}};
                    auto persistent = std::move(opened).value();
                    benchmark.repetitions.push_back(
                        run_clients(config, persistent->storage(), repetition));
                    benchmark.repetitions.back().wal_buffer_bytes =
                        persistent->wal_stats().pending_bytes;
                    static_cast<void>(persistent->close());
                    if (config.data_directory.empty()) {
                        std::error_code ignored;
                        std::filesystem::remove_all(directory, ignored);
                    }
                } else {
                    storage::KVStore store{make_store_options(config)};
                    benchmark.repetitions.push_back(run_clients(config, store, repetition));
                }
            }
        } catch (const std::exception& exception) {
            benchmark.errors.push_back("repetition " + std::to_string(repetition) +
                                       " failed: " + exception.what());
            RepetitionResult failed;
            failed.repetition = repetition;
            ++failed.errors.internal;
            failed.failed = 1U;
            benchmark.repetitions.push_back(std::move(failed));
        }
        if (config.cooldown > 0ms && repetition + 1U < config.repetitions) {
            std::this_thread::sleep_for(config.cooldown);
        }
    }
    benchmark.valid = benchmark.errors.empty() &&
        std::all_of(benchmark.repetitions.begin(), benchmark.repetitions.end(),
                    [](const RepetitionResult& repetition) { return repetition.complete; });
    return Result<BenchmarkResult>::success(std::move(benchmark));
}

}  // namespace memkv::benchmark

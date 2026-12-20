#include "wal_internal.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <fstream>
#include <iomanip>
#include <limits>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>

namespace memkv::persistence::detail {
namespace {

constexpr std::array<std::byte, 8U> segment_magic{
    std::byte{'M'}, std::byte{'K'}, std::byte{'W'}, std::byte{'A'},
    std::byte{'L'}, std::byte{'S'}, std::byte{'E'}, std::byte{'G'}};
constexpr std::uint32_t record_magic = 0x4C574B4DU;
constexpr std::uint16_t format_version = 1U;
constexpr std::size_t mutation_header_size = 28U;

template <typename T>
void append_unsigned(std::vector<std::byte>& output, T value) {
    for (std::size_t index = 0U; index < sizeof(T); ++index) {
        output.push_back(static_cast<std::byte>(value & static_cast<T>(0xFFU)));
        value >>= 8U;
    }
}

template <typename T>
[[nodiscard]] T read_unsigned(const std::span<const std::byte> bytes,
                              const std::size_t offset) noexcept {
    std::uint64_t value = 0U;
    for (std::size_t index = 0U; index < sizeof(T); ++index) {
        value |= static_cast<std::uint64_t>(
                     std::to_integer<unsigned char>(bytes[offset + index]))
                 << (index * 8U);
    }
    return static_cast<T>(value);
}

void append_signed64(std::vector<std::byte>& output, const std::int64_t value) {
    append_unsigned(output, static_cast<std::uint64_t>(value));
}

[[nodiscard]] std::int64_t read_signed64(const std::span<const std::byte> bytes,
                                         const std::size_t offset) noexcept {
    return static_cast<std::int64_t>(read_unsigned<std::uint64_t>(bytes, offset));
}

[[nodiscard]] Result<std::vector<std::byte>> read_file(
    const std::filesystem::path& path) {
    std::error_code error;
    const auto raw_size = std::filesystem::file_size(path, error);
    if (error || raw_size > std::numeric_limits<std::size_t>::max() ||
        raw_size > static_cast<std::uintmax_t>(
                       std::numeric_limits<std::streamsize>::max())) {
        return Result<std::vector<std::byte>>::failure(
            ErrorCode::io_error, "wal: cannot determine segment size: " + path.string());
    }
    std::vector<std::byte> data(static_cast<std::size_t>(raw_size));
    std::ifstream input{path, std::ios::binary};
    if (!input || (!data.empty() &&
        !input.read(reinterpret_cast<char*>(data.data()),
                    static_cast<std::streamsize>(data.size())))) {
        return Result<std::vector<std::byte>>::failure(
            ErrorCode::io_error, "wal: cannot read segment: " + path.string());
    }
    return Result<std::vector<std::byte>>::success(std::move(data));
}

struct SegmentFile final {
    std::uint64_t id{0U};
    std::filesystem::path path;
};

[[nodiscard]] Result<std::vector<SegmentFile>> list_segments(
    const std::filesystem::path& directory) {
    std::vector<SegmentFile> files;
    std::error_code error;
    if (!std::filesystem::exists(directory, error)) {
        if (error) {
            return Result<std::vector<SegmentFile>>::failure(
                ErrorCode::io_error, "wal: cannot inspect directory: " + error.message());
        }
        return Result<std::vector<SegmentFile>>::success({});
    }
    for (std::filesystem::directory_iterator iterator{directory, error}, end;
         !error && iterator != end; iterator.increment(error)) {
        if (!iterator->is_regular_file()) continue;
        const std::string name = iterator->path().filename().string();
        if (name.size() < 8U || name.substr(0U, 4U) != "wal_" ||
            iterator->path().extension() != ".log") continue;
        if (name.size() != 28U || name.substr(24U) != ".log") {
            return Result<std::vector<SegmentFile>>::failure(
                ErrorCode::io_error, "wal: malformed segment filename: " + name);
        }
        std::uint64_t id = 0U;
        const char* begin = name.data() + 4;
        const char* finish = name.data() + 24;
        const auto parsed = std::from_chars(begin, finish, id);
        if (parsed.ec != std::errc{} || parsed.ptr != finish || id == 0U) {
            return Result<std::vector<SegmentFile>>::failure(
                ErrorCode::io_error, "wal: malformed segment filename: " + name);
        }
        files.push_back(SegmentFile{id, iterator->path()});
    }
    if (error) {
        return Result<std::vector<SegmentFile>>::failure(
            ErrorCode::io_error, "wal: cannot list directory: " + error.message());
    }
    std::sort(files.begin(), files.end(),
              [](const SegmentFile& left, const SegmentFile& right) {
                  return left.id < right.id;
              });
    if (!files.empty() && files.front().id != 1U) {
        return Result<std::vector<SegmentFile>>::failure(
            ErrorCode::io_error, "wal: first segment ID must be one");
    }
    for (std::size_t index = 1U; index < files.size(); ++index) {
        if (files[index].id != files[index - 1U].id + 1U) {
            return Result<std::vector<SegmentFile>>::failure(
                ErrorCode::io_error, "wal: missing segment between " +
                    std::to_string(files[index - 1U].id) + " and " +
                    std::to_string(files[index].id));
        }
    }
    return Result<std::vector<SegmentFile>>::success(std::move(files));
}

[[nodiscard]] bool contains_later_record_magic(
    const std::span<const std::byte> bytes, const std::size_t start) noexcept {
    if (bytes.size() < sizeof(std::uint32_t) || start > bytes.size() - sizeof(std::uint32_t)) {
        return false;
    }
    for (std::size_t offset = start;
         offset <= bytes.size() - sizeof(std::uint32_t); ++offset) {
        if (read_unsigned<std::uint32_t>(bytes, offset) == record_magic) return true;
    }
    return false;
}

[[nodiscard]] Result<DecodedRecord> decode_record(
    const std::span<const std::byte> bytes) {
    DecodedRecord result;
    result.encoded_bytes = bytes.size();
    const auto record_kind = std::to_integer<std::uint8_t>(bytes[13U]);
    if (std::to_integer<std::uint8_t>(bytes[12U]) != 1U ||
        record_kind > static_cast<std::uint8_t>(
                          storage::MutationRecordKind::eviction_transaction) ||
        read_unsigned<std::uint16_t>(bytes, 14U) != 0U) {
        return Result<DecodedRecord>::failure(ErrorCode::io_error,
                                               "wal: invalid record metadata");
    }
    result.sequence = read_unsigned<std::uint64_t>(bytes, 16U);
    result.timestamp_unix_ms = read_signed64(bytes, 24U);
    result.mutation.worker_id = read_unsigned<std::uint32_t>(bytes, 32U);
    result.mutation.shard_id = read_unsigned<std::uint32_t>(bytes, 36U);
    result.mutation.kind =
        static_cast<storage::MutationRecordKind>(record_kind);
    const std::size_t item_count = read_unsigned<std::uint32_t>(bytes, 40U);
    const std::size_t payload_size = read_unsigned<std::uint32_t>(bytes, 44U);
    if (bytes.size() < record_header_size + record_trailer_size ||
        payload_size != bytes.size() - record_header_size - record_trailer_size ||
        item_count == 0U || item_count > payload_size / mutation_header_size) {
        return Result<DecodedRecord>::failure(ErrorCode::io_error,
                                               "wal: inconsistent payload length");
    }
    result.mutation.mutations.reserve(item_count);
    std::size_t position = record_header_size;
    const std::size_t payload_end = record_header_size + payload_size;
    for (std::size_t index = 0U; index < item_count; ++index) {
        if (payload_end - position < mutation_header_size) {
            return Result<DecodedRecord>::failure(ErrorCode::io_error,
                                                   "wal: truncated mutation payload");
        }
        const auto kind_value = std::to_integer<std::uint8_t>(bytes[position]);
        const auto flags = std::to_integer<std::uint8_t>(bytes[position + 1U]);
        if ((kind_value != static_cast<std::uint8_t>(storage::MutationKind::put) &&
             kind_value != static_cast<std::uint8_t>(storage::MutationKind::erase)) ||
            (flags & ~1U) != 0U ||
            read_unsigned<std::uint16_t>(bytes, position + 2U) != 0U) {
            return Result<DecodedRecord>::failure(ErrorCode::io_error,
                                                   "wal: invalid mutation metadata");
        }
        const std::size_t key_size = read_unsigned<std::uint32_t>(bytes, position + 4U);
        const std::size_t value_size = read_unsigned<std::uint32_t>(bytes, position + 8U);
        const std::uint64_t version =
            read_unsigned<std::uint64_t>(bytes, position + 12U);
        if (version == 0U) {
            return Result<DecodedRecord>::failure(ErrorCode::io_error,
                                                   "wal: invalid object version");
        }
        const std::int64_t expires = read_signed64(bytes, position + 20U);
        position += mutation_header_size;
        if (key_size == 0U || key_size > payload_end - position ||
            value_size > payload_end - position - key_size) {
            return Result<DecodedRecord>::failure(ErrorCode::io_error,
                                                   "wal: invalid mutation lengths");
        }
        storage::Mutation mutation;
        mutation.kind = static_cast<storage::MutationKind>(kind_value);
        mutation.version = version;
        mutation.key.assign(reinterpret_cast<const char*>(bytes.data() + position), key_size);
        position += key_size;
        mutation.value.assign(reinterpret_cast<const char*>(bytes.data() + position), value_size);
        position += value_size;
        if ((flags & 1U) != 0U) {
            mutation.expire_at_unix_ms = expires;
        } else if (expires != -1) {
            return Result<DecodedRecord>::failure(ErrorCode::io_error,
                                                   "wal: unexpected expiration value");
        }
        if (mutation.kind == storage::MutationKind::erase &&
            (!mutation.value.empty() || mutation.expire_at_unix_ms)) {
            return Result<DecodedRecord>::failure(ErrorCode::io_error,
                                                   "wal: erase contains value metadata");
        }
        result.mutation.mutations.push_back(std::move(mutation));
    }
    if (position != payload_end || result.mutation.mutations.empty()) {
        return Result<DecodedRecord>::failure(ErrorCode::io_error,
                                               "wal: invalid mutation count");
    }
    return Result<DecodedRecord>::success(std::move(result));
}

}  // namespace

std::uint32_t checksum(const std::span<const std::byte> bytes) noexcept {
    std::uint32_t crc = 0xFFFFFFFFU;
    for (const std::byte byte : bytes) {
        crc ^= std::to_integer<std::uint8_t>(byte);
        for (unsigned bit = 0U; bit < 8U; ++bit) {
            const std::uint32_t mask = 0U - (crc & 1U);
            crc = (crc >> 1U) ^ (0xEDB88320U & mask);
        }
    }
    return ~crc;
}

std::vector<std::byte> encode_segment_header(const std::uint64_t segment_id,
                                             const std::uint64_t first_sequence) {
    std::vector<std::byte> output;
    output.reserve(segment_header_size);
    output.insert(output.end(), segment_magic.begin(), segment_magic.end());
    append_unsigned(output, format_version);
    append_unsigned(output, static_cast<std::uint16_t>(segment_header_size));
    append_unsigned(output, segment_id);
    append_unsigned(output, first_sequence);
    append_unsigned(output, checksum(output));
    return output;
}

Result<std::vector<std::byte>> encode_record(
    const storage::MutationRecord& mutation,
    const std::uint64_t sequence,
    const std::int64_t timestamp_unix_ms,
    const std::size_t maximum_record_bytes) {
    if (mutation.mutations.empty() ||
        mutation.mutations.size() > std::numeric_limits<std::uint32_t>::max() ||
        (mutation.kind != storage::MutationRecordKind::user &&
         mutation.kind != storage::MutationRecordKind::eviction_transaction)) {
        return Result<std::vector<std::byte>>::failure(
            ErrorCode::invalid_argument, "wal: a record requires one or more mutations");
    }
    std::size_t payload_size = 0U;
    for (const storage::Mutation& item : mutation.mutations) {
        if (item.key.empty() || item.key.size() > std::numeric_limits<std::uint32_t>::max() ||
            item.value.size() > std::numeric_limits<std::uint32_t>::max() ||
            item.version == 0U ||
            (item.kind != storage::MutationKind::put &&
             item.kind != storage::MutationKind::erase) ||
            (item.kind == storage::MutationKind::erase &&
             (!item.value.empty() || item.expire_at_unix_ms))) {
            return Result<std::vector<std::byte>>::failure(
                ErrorCode::invalid_argument, "wal: invalid mutation record");
        }
        if (item.key.size() > std::numeric_limits<std::size_t>::max() - payload_size -
                                  mutation_header_size ||
            item.value.size() > std::numeric_limits<std::size_t>::max() - payload_size -
                                    mutation_header_size - item.key.size()) {
            return Result<std::vector<std::byte>>::failure(
                ErrorCode::invalid_argument, "wal: mutation record is too large");
        }
        payload_size += mutation_header_size + item.key.size() + item.value.size();
    }
    const std::size_t total_size = record_header_size + payload_size + record_trailer_size;
    if (total_size > maximum_record_bytes ||
        total_size > std::numeric_limits<std::uint32_t>::max() ||
        payload_size > std::numeric_limits<std::uint32_t>::max()) {
        return Result<std::vector<std::byte>>::failure(
            ErrorCode::invalid_argument, "wal: mutation record exceeds configured limit");
    }

    std::vector<std::byte> output;
    output.reserve(total_size);
    append_unsigned(output, record_magic);
    append_unsigned(output, format_version);
    append_unsigned(output, static_cast<std::uint16_t>(record_header_size));
    append_unsigned(output, static_cast<std::uint32_t>(total_size));
    output.push_back(std::byte{1U});
    output.push_back(static_cast<std::byte>(mutation.kind));
    append_unsigned(output, std::uint16_t{0U});
    append_unsigned(output, sequence);
    append_signed64(output, timestamp_unix_ms);
    append_unsigned(output, mutation.worker_id);
    append_unsigned(output, mutation.shard_id);
    append_unsigned(output, static_cast<std::uint32_t>(mutation.mutations.size()));
    append_unsigned(output, static_cast<std::uint32_t>(payload_size));
    for (const storage::Mutation& item : mutation.mutations) {
        output.push_back(static_cast<std::byte>(item.kind));
        output.push_back(item.expire_at_unix_ms ? std::byte{1U} : std::byte{0U});
        append_unsigned(output, std::uint16_t{0U});
        append_unsigned(output, static_cast<std::uint32_t>(item.key.size()));
        append_unsigned(output, static_cast<std::uint32_t>(item.value.size()));
        append_unsigned(output, item.version);
        append_signed64(output, item.expire_at_unix_ms.value_or(-1));
        const auto* key = reinterpret_cast<const std::byte*>(item.key.data());
        output.insert(output.end(), key, key + item.key.size());
        const auto* value = reinterpret_cast<const std::byte*>(item.value.data());
        output.insert(output.end(), value, value + item.value.size());
    }
    append_unsigned(output, checksum(output));
    return Result<std::vector<std::byte>>::success(std::move(output));
}

std::filesystem::path segment_path(const std::filesystem::path& directory,
                                   const std::uint64_t segment_id) {
    std::ostringstream name;
    name << "wal_" << std::setw(20) << std::setfill('0') << segment_id << ".log";
    return directory / name.str();
}

Result<ScanSummary> scan_segments(const std::filesystem::path& directory,
                                  const std::size_t maximum_record_bytes,
                                  const std::size_t maximum_segment_bytes,
                                  const RecordVisitor& visitor) {
    auto listed = list_segments(directory);
    if (!listed.has_value()) {
        return Result<ScanSummary>::failure(*listed.error().error_code(),
                                            std::string{listed.error().message()});
    }
    const auto& files = listed.value();
    ScanSummary summary;
    std::uint64_t expected_sequence = 1U;
    for (std::size_t file_index = 0U; file_index < files.size(); ++file_index) {
        const bool final_segment = file_index + 1U == files.size();
        std::error_code size_error;
        const auto segment_size = std::filesystem::file_size(
            files[file_index].path, size_error);
        if (size_error || segment_size > maximum_segment_bytes) {
            return Result<ScanSummary>::failure(
                ErrorCode::io_error, "wal: segment exceeds configured size: " +
                                         files[file_index].path.string());
        }
        auto loaded = read_file(files[file_index].path);
        if (!loaded.has_value()) {
            return Result<ScanSummary>::failure(*loaded.error().error_code(),
                                                std::string{loaded.error().message()});
        }
        const auto bytes = std::span<const std::byte>{loaded.value()};
        if (bytes.size() < segment_header_size ||
            !std::equal(segment_magic.begin(), segment_magic.end(), bytes.begin()) ||
            read_unsigned<std::uint16_t>(bytes, 8U) != format_version ||
            read_unsigned<std::uint16_t>(bytes, 10U) != segment_header_size ||
            read_unsigned<std::uint64_t>(bytes, 12U) != files[file_index].id ||
            read_unsigned<std::uint32_t>(bytes, 28U) != checksum(bytes.first(28U))) {
            return Result<ScanSummary>::failure(
                ErrorCode::io_error, "wal: invalid segment header: " +
                                         files[file_index].path.string());
        }
        const std::uint64_t first_sequence = read_unsigned<std::uint64_t>(bytes, 20U);
        if (first_sequence != expected_sequence) {
            return Result<ScanSummary>::failure(
                ErrorCode::io_error, "wal: non-contiguous segment sequence at " +
                                         files[file_index].path.string());
        }
        std::size_t position = segment_header_size;
        while (position < bytes.size()) {
            const std::size_t remaining = bytes.size() - position;
            if (remaining < record_header_size) {
                if (!final_segment) {
                    return Result<ScanSummary>::failure(
                        ErrorCode::io_error, "wal: partial record before final segment");
                }
                summary.partial_tail = true;
                break;
            }
            const auto record_bytes = bytes.subspan(position);
            const std::uint32_t magic = read_unsigned<std::uint32_t>(record_bytes, 0U);
            const std::uint16_t version = read_unsigned<std::uint16_t>(record_bytes, 4U);
            const std::uint16_t header = read_unsigned<std::uint16_t>(record_bytes, 6U);
            const std::size_t length = read_unsigned<std::uint32_t>(record_bytes, 8U);
            if (magic != record_magic || version != format_version ||
                header != record_header_size ||
                length < record_header_size + record_trailer_size ||
                length > maximum_record_bytes) {
                if (!final_segment ||
                    contains_later_record_magic(bytes, position + 1U)) {
                    return Result<ScanSummary>::failure(
                        ErrorCode::io_error, "wal: corrupt record before log tail");
                }
                summary.corrupted_tail = true;
                break;
            }
            if (length > remaining) {
                if (!final_segment ||
                    contains_later_record_magic(bytes, position + 1U)) {
                    return Result<ScanSummary>::failure(
                        ErrorCode::io_error, "wal: partial record before log tail");
                }
                summary.partial_tail = true;
                break;
            }
            const auto complete = bytes.subspan(position, length);
            const std::uint32_t stored_checksum =
                read_unsigned<std::uint32_t>(complete, length - record_trailer_size);
            if (stored_checksum != checksum(complete.first(length - record_trailer_size))) {
                if (!final_segment || position + length != bytes.size()) {
                    return Result<ScanSummary>::failure(
                        ErrorCode::io_error, "wal: checksum failure before log tail");
                }
                summary.corrupted_tail = true;
                break;
            }
            auto decoded = decode_record(complete);
            if (!decoded.has_value()) {
                if (!final_segment || position + length != bytes.size()) {
                    return Result<ScanSummary>::failure(
                        ErrorCode::io_error, "wal: malformed record before log tail");
                }
                summary.corrupted_tail = true;
                break;
            }
            if (decoded.value().sequence != expected_sequence) {
                return Result<ScanSummary>::failure(
                    ErrorCode::io_error, "wal: non-contiguous record sequence");
            }
            if (visitor) {
                const Status status = visitor(decoded.value());
                if (!status.ok()) {
                    return Result<ScanSummary>::failure(
                        *status.error_code(), std::string{status.message()});
                }
            }
            summary.last_sequence = expected_sequence;
            if (expected_sequence == std::numeric_limits<std::uint64_t>::max()) {
                if (!final_segment || position + length != bytes.size()) {
                    return Result<ScanSummary>::failure(
                        ErrorCode::overflow, "wal: sequence number space exhausted");
                }
            } else {
                ++expected_sequence;
            }
            ++summary.records;
            summary.bytes += length;
            position += length;
        }
        summary.last_segment_id = files[file_index].id;
        summary.tail_path = files[file_index].path;
        summary.last_valid_tail_offset = position;
        if ((summary.partial_tail || summary.corrupted_tail) && !final_segment) {
            return Result<ScanSummary>::failure(ErrorCode::io_error,
                                                 "wal: invalid non-final segment tail");
        }
    }
    return Result<ScanSummary>::success(std::move(summary));
}

}  // namespace memkv::persistence::detail

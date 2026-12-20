#include "memkv/persistence/snapshot.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <exception>
#include <cerrno>
#include <limits>
#include <span>
#include <string>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

namespace memkv::persistence {
namespace {

constexpr std::array<std::byte, 8U> magic{
    std::byte{'M'}, std::byte{'K'}, std::byte{'V'}, std::byte{'S'},
    std::byte{'N'}, std::byte{'A'}, std::byte{'P'}, std::byte{0U}};
constexpr std::uint16_t expiration_flag = 1U;

class File final {
public:
    explicit File(const int fd = -1) noexcept : fd_(fd) {}
    ~File() { reset(); }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    [[nodiscard]] int get() const noexcept { return fd_; }
    [[nodiscard]] bool valid() const noexcept { return fd_ >= 0; }
    void reset() noexcept {
        if (fd_ >= 0) static_cast<void>(::close(std::exchange(fd_, -1)));
    }
private:
    int fd_{-1};
};

class TemporaryFile final {
public:
    explicit TemporaryFile(std::filesystem::path path) : path_(std::move(path)) {}
    ~TemporaryFile() {
        if (armed_) {
            std::error_code ignored;
            std::filesystem::remove(path_, ignored);
        }
    }
    void release() noexcept { armed_ = false; }
private:
    std::filesystem::path path_;
    bool armed_{true};
};

class Crc32 final {
public:
    void update(const std::span<const std::byte> bytes) noexcept {
        for (const std::byte byte : bytes) {
            state_ ^= std::to_integer<std::uint8_t>(byte);
            for (unsigned bit = 0U; bit < 8U; ++bit) {
                const std::uint32_t mask = 0U - (state_ & 1U);
                state_ = (state_ >> 1U) ^ (0xEDB88320U & mask);
            }
        }
    }
    [[nodiscard]] std::uint32_t finish() const noexcept { return ~state_; }
private:
    std::uint32_t state_{0xFFFFFFFFU};
};

[[nodiscard]] std::uint32_t checksum(const std::span<const std::byte> bytes) noexcept {
    Crc32 crc;
    crc.update(bytes);
    return crc.finish();
}

template <typename T>
void append(std::vector<std::byte>& output, T value) {
    for (std::size_t index = 0U; index < sizeof(T); ++index) {
        output.push_back(static_cast<std::byte>(value & static_cast<T>(0xFFU)));
        value >>= 8U;
    }
}

template <typename T>
[[nodiscard]] T read_number(const std::span<const std::byte> bytes,
                            const std::size_t offset) noexcept {
    std::uint64_t value = 0U;
    for (std::size_t index = 0U; index < sizeof(T); ++index) {
        value |= static_cast<std::uint64_t>(
                     std::to_integer<std::uint8_t>(bytes[offset + index]))
                 << (index * 8U);
    }
    return static_cast<T>(value);
}

[[nodiscard]] std::int64_t read_signed_64(
    const std::span<const std::byte> bytes, const std::size_t offset) noexcept {
    const std::uint64_t value = read_number<std::uint64_t>(bytes, offset);
    if (value <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return static_cast<std::int64_t>(value);
    }
    return -1 - static_cast<std::int64_t>(std::numeric_limits<std::uint64_t>::max() - value);
}
[[nodiscard]] Status system_error(const std::string& operation,
                                  const int number = errno) {
    return Status::error(ErrorCode::io_error, "snapshot: " + operation + ": " +
                             std::system_category().message(number));
}

[[nodiscard]] Status fault(const SnapshotOptions& options,
                           const SnapshotFaultPoint point) noexcept {
    if (!options.fault_injector) return Status::success();
    try {
        return options.fault_injector(point);
    } catch (const std::exception& exception) {
        return Status::error(ErrorCode::internal_error,
                             "snapshot: fault injector threw: " +
                                 std::string{exception.what()});
    } catch (...) {
        return Status::error(ErrorCode::internal_error,
                             "snapshot: fault injector threw");
    }
}

[[nodiscard]] Status write_bytes(const int fd,
                                 const std::span<const std::byte> bytes) {
    std::size_t position = 0U;
    while (position < bytes.size()) {
        const auto requested = static_cast<unsigned int>(std::min<std::size_t>(
            bytes.size() - position,
            static_cast<std::size_t>(std::numeric_limits<int>::max())));
        const ssize_t count = ::write(fd, bytes.data() + position, requested);
        if (count > 0) position += static_cast<std::size_t>(count);
        else if (count < 0 && errno == EINTR) continue;
        else return system_error("write file");
    }
    return Status::success();
}

[[nodiscard]] Status read_bytes(const int fd, const std::span<std::byte> bytes) {
    std::size_t position = 0U;
    while (position < bytes.size()) {
        const auto requested = static_cast<unsigned int>(std::min<std::size_t>(
            bytes.size() - position,
            static_cast<std::size_t>(std::numeric_limits<int>::max())));
        const ssize_t count = ::read(fd, bytes.data() + position, requested);
        if (count > 0) position += static_cast<std::size_t>(count);
        else if (count < 0 && errno == EINTR) continue;
        else if (count == 0) {
            return Status::error(ErrorCode::io_error, "snapshot: truncated file");
        } else return system_error("read file");
    }
    return Status::success();
}

[[nodiscard]] std::span<const std::byte> bytes(const std::string& value) noexcept {
    return std::as_bytes(std::span{value.data(), value.size()});
}

[[nodiscard]] std::span<std::byte> writable_bytes(std::string& value) noexcept {
    return std::as_writable_bytes(std::span{value.data(), value.size()});
}

[[nodiscard]] Result<SnapshotImage> fail_image(const Status& status) {
    return Result<SnapshotImage>::failure(*status.error_code(),
                                          std::string{status.message()});
}

[[nodiscard]] Result<SnapshotMetadata> fail_metadata(const Status& status) {
    return Result<SnapshotMetadata>::failure(*status.error_code(),
                                             std::string{status.message()});
}

[[nodiscard]] std::vector<std::byte> header_bytes(const SnapshotMetadata& metadata) {
    std::vector<std::byte> output;
    output.reserve(snapshot_header_size);
    output.insert(output.end(), magic.begin(), magic.end());
    append(output, metadata.format_version);
    append(output, static_cast<std::uint16_t>(snapshot_header_size));
    append(output, std::uint32_t{0U});
    append(output, static_cast<std::uint64_t>(metadata.created_at_unix_ms));
    append(output, metadata.record_count);
    append(output, metadata.wal_sequence);
    append(output, metadata.payload_bytes);
    append(output, metadata.payload_checksum);
    append(output, checksum(output));
    append(output, std::uint64_t{0U});
    return output;
}

[[nodiscard]] std::vector<std::byte> record_header_bytes(
    const storage::SnapshotRecord& record, const std::uint32_t size) {
    std::vector<std::byte> output;
    output.reserve(snapshot_record_header_size);
    append(output, static_cast<std::uint32_t>(record.key.size()));
    append(output, static_cast<std::uint32_t>(record.value.size()));
    append(output, static_cast<std::uint64_t>(
                       record.expire_at_unix_ms.value_or(-1)));
    append(output, record.version);
    append(output, static_cast<std::uint16_t>(
                       record.expire_at_unix_ms ? expiration_flag : 0U));
    append(output, std::uint16_t{0U});
    append(output, size);
    return output;
}

[[nodiscard]] Result<SnapshotImage> read_image(
    const std::filesystem::path& path, const SnapshotOptions& options,
    const bool materialize) {
    const Status configured = validate_snapshot_options(options);
    if (!configured.ok()) return fail_image(configured);
    const std::string path_text = path.string();
    File file{::open(path_text.c_str(), O_RDONLY | O_CLOEXEC)};
    if (!file.valid()) return fail_image(system_error("open " + path.string()));
    struct stat status {};
    if (::fstat(file.get(), &status) != 0) {
        return fail_image(system_error("inspect " + path.string()));
    }
    if (status.st_size < 0 ||
        static_cast<std::uint64_t>(status.st_size) > options.maximum_snapshot_bytes) {
        return Result<SnapshotImage>::failure(
            ErrorCode::io_error, "snapshot: file exceeds configured size");
    }
    const std::uint64_t file_size = static_cast<std::uint64_t>(status.st_size);
    if (file_size < snapshot_header_size) {
        return Result<SnapshotImage>::failure(ErrorCode::io_error,
                                              "snapshot: truncated header");
    }
    std::array<std::byte, snapshot_header_size> raw_header{};
    Status transferred = read_bytes(file.get(), raw_header);
    if (!transferred.ok()) return fail_image(transferred);
    const std::span<const std::byte> header{raw_header};
    if (!std::equal(magic.begin(), magic.end(), header.begin())) {
        return Result<SnapshotImage>::failure(ErrorCode::io_error,
                                              "snapshot: invalid magic number");
    }
    const auto version = read_number<std::uint16_t>(header, 8U);
    if (version != snapshot_format_version) {
        return Result<SnapshotImage>::failure(
            ErrorCode::io_error, "snapshot: unsupported format version " +
                                     std::to_string(version));
    }
    if (read_number<std::uint16_t>(header, 10U) != snapshot_header_size ||
        read_number<std::uint32_t>(header, 12U) != 0U ||
        read_number<std::uint64_t>(header, 56U) != 0U ||
        read_number<std::uint32_t>(header, 52U) != checksum(header.first(52U))) {
        return Result<SnapshotImage>::failure(ErrorCode::io_error,
                                              "snapshot: corrupted header");
    }
    SnapshotImage image;
    image.metadata.format_version = version;
    image.metadata.created_at_unix_ms = read_signed_64(header, 16U);
    image.metadata.record_count = read_number<std::uint64_t>(header, 24U);
    image.metadata.wal_sequence = read_number<std::uint64_t>(header, 32U);
    image.metadata.payload_bytes = read_number<std::uint64_t>(header, 40U);
    image.metadata.payload_checksum = read_number<std::uint32_t>(header, 48U);
    if (image.metadata.created_at_unix_ms <= 0 ||
        (image.metadata.record_count != 0U && image.metadata.wal_sequence == 0U) ||
        image.metadata.payload_bytes > options.maximum_snapshot_bytes -
                                           snapshot_header_size ||
        image.metadata.payload_bytes != file_size - snapshot_header_size ||
        image.metadata.record_count >
            image.metadata.payload_bytes / snapshot_record_header_size ||
        image.metadata.record_count > std::numeric_limits<std::size_t>::max()) {
        return Result<SnapshotImage>::failure(
            ErrorCode::io_error, "snapshot: inconsistent header lengths or counts");
    }
    if (materialize) {
        image.records.reserve(static_cast<std::size_t>(image.metadata.record_count));
    }
    std::unordered_set<std::string> keys;
    keys.reserve(static_cast<std::size_t>(image.metadata.record_count));
    Crc32 crc;
    std::uint64_t consumed = 0U;
    for (std::uint64_t index = 0U; index < image.metadata.record_count; ++index) {
        if (image.metadata.payload_bytes - consumed < snapshot_record_header_size) {
            return Result<SnapshotImage>::failure(
                ErrorCode::io_error, "snapshot: truncated record header");
        }
        std::array<std::byte, snapshot_record_header_size> raw_record{};
        transferred = read_bytes(file.get(), raw_record);
        if (!transferred.ok()) return fail_image(transferred);
        crc.update(raw_record);
        const std::span<const std::byte> record_header{raw_record};
        const auto key_size = read_number<std::uint32_t>(record_header, 0U);
        const auto value_size = read_number<std::uint32_t>(record_header, 4U);
        const auto expiration = read_signed_64(record_header, 8U);
        const auto object_version = read_number<std::uint64_t>(record_header, 16U);
        const auto flags = read_number<std::uint16_t>(record_header, 24U);
        const auto reserved = read_number<std::uint16_t>(record_header, 26U);
        const auto encoded_size = read_number<std::uint32_t>(record_header, 28U);
        const std::uint64_t expected_size = snapshot_record_header_size +
            static_cast<std::uint64_t>(key_size) + value_size;
        if (key_size == 0U || key_size > options.maximum_key_bytes ||
            value_size > options.maximum_value_bytes || object_version == 0U ||
            reserved != 0U || (flags & ~expiration_flag) != 0U ||
            encoded_size != expected_size ||
            expected_size > image.metadata.payload_bytes - consumed ||
            (((flags & expiration_flag) != 0U) != (expiration > 0)) ||
            ((flags & expiration_flag) == 0U && expiration != -1)) {
            return Result<SnapshotImage>::failure(
                ErrorCode::io_error, "snapshot: invalid record metadata or lengths");
        }
        std::string key(key_size, '\0');
        transferred = read_bytes(file.get(), writable_bytes(key));
        if (!transferred.ok()) return fail_image(transferred);
        crc.update(bytes(key));
        if (!keys.insert(key).second) {
            return Result<SnapshotImage>::failure(ErrorCode::io_error,
                                                  "snapshot: duplicate key");
        }
        std::string value;
        if (materialize) {
            value.resize(value_size);
            transferred = read_bytes(file.get(), writable_bytes(value));
            if (!transferred.ok()) return fail_image(transferred);
            crc.update(bytes(value));
        } else {
            std::array<std::byte, 64U * 1024U> buffer{};
            std::uint64_t remaining = value_size;
            while (remaining > 0U) {
                const std::size_t count = static_cast<std::size_t>(std::min<std::uint64_t>(
                    remaining, buffer.size()));
                transferred = read_bytes(file.get(), std::span{buffer}.first(count));
                if (!transferred.ok()) return fail_image(transferred);
                crc.update(std::span{buffer}.first(count));
                remaining -= count;
            }
        }
        consumed += expected_size;
        if (materialize) {
            storage::SnapshotRecord record;
            record.key = std::move(key);
            record.value = std::move(value);
            record.version = object_version;
            if ((flags & expiration_flag) != 0U) {
                record.expire_at_unix_ms = expiration;
            }
            image.records.push_back(std::move(record));
        }
    }
    if (consumed != image.metadata.payload_bytes ||
        crc.finish() != image.metadata.payload_checksum) {
        return Result<SnapshotImage>::failure(
            ErrorCode::io_error, "snapshot: payload checksum or size mismatch");
    }
    std::byte trailing{};
    ssize_t trailing_count = 0;
    do {
        trailing_count = ::read(file.get(), &trailing, 1U);
    } while (trailing_count < 0 && errno == EINTR);
    if (trailing_count != 0) {
        return Result<SnapshotImage>::failure(
            ErrorCode::io_error, "snapshot: trailing data or read failure");
    }
    return Result<SnapshotImage>::success(std::move(image));
}

}  // namespace

Status validate_snapshot_options(const SnapshotOptions& options) {
    if (options.file_path.empty() || options.temporary_path.empty() ||
        options.file_path.filename().empty() ||
        options.temporary_path.filename().empty() ||
        options.file_path == options.temporary_path ||
        options.automatic_interval < std::chrono::milliseconds::zero() ||
        options.maximum_snapshot_bytes < snapshot_header_size ||
        options.maximum_key_bytes == 0U || options.maximum_value_bytes == 0U ||
        options.maximum_key_bytes > options.maximum_snapshot_bytes ||
        options.maximum_value_bytes > options.maximum_snapshot_bytes ||
        options.retained_snapshot_count != 1U ||
        (options.validation_mode != SnapshotValidationMode::checksum &&
         options.validation_mode != SnapshotValidationMode::strict)) {
        return Status::error(ErrorCode::invalid_argument,
                             "snapshot: invalid configuration");
    }
    std::error_code active_error;
    std::error_code temporary_error;
    const auto active_path = std::filesystem::absolute(
        options.file_path, active_error).lexically_normal();
    const auto temporary_path = std::filesystem::absolute(
        options.temporary_path, temporary_error).lexically_normal();
    if (active_error || temporary_error || active_path == temporary_path ||
        active_path.parent_path() != temporary_path.parent_path()) {
        return Status::error(
            ErrorCode::invalid_argument,
            "snapshot: active and temporary files must share one parent directory");
    }
    return Status::success();
}

Result<SnapshotImage> SnapshotReader::read(
    const std::filesystem::path& path, const SnapshotOptions& options) {
    try {
        return read_image(path, options, true);
    } catch (const std::exception& exception) {
        return Result<SnapshotImage>::failure(
            ErrorCode::internal_error,
            "snapshot: read failed: " + std::string{exception.what()});
    } catch (...) {
        return Result<SnapshotImage>::failure(
            ErrorCode::internal_error, "snapshot: unknown read failure");
    }
}

Result<SnapshotMetadata> SnapshotReader::validate(
    const std::filesystem::path& path, const SnapshotOptions& options) {
    try {
        auto image = read_image(path, options, false);
        if (!image.has_value()) {
            return Result<SnapshotMetadata>::failure(
                *image.error().error_code(), std::string{image.error().message()});
        }
        return Result<SnapshotMetadata>::success(image.value().metadata);
    } catch (const std::exception& exception) {
        return Result<SnapshotMetadata>::failure(
            ErrorCode::internal_error,
            "snapshot: validation failed: " + std::string{exception.what()});
    } catch (...) {
        return Result<SnapshotMetadata>::failure(
            ErrorCode::internal_error, "snapshot: unknown validation failure");
    }
}

Result<SnapshotMetadata> SnapshotWriter::publish(
    const storage::CapturedSnapshot& snapshot, const SnapshotOptions& options) {
    const Status configured = validate_snapshot_options(options);
    if (!configured.ok()) return fail_metadata(configured);
    if (snapshot.created_at_unix_ms <= 0 ||
        (!snapshot.records.empty() && snapshot.recovery_position == 0U) ||
        snapshot.records.size() > std::numeric_limits<std::uint64_t>::max()) {
        return Result<SnapshotMetadata>::failure(
            ErrorCode::invalid_argument, "snapshot: invalid captured view");
    }
    std::uint64_t payload_size = 0U;
    for (const storage::SnapshotRecord& record : snapshot.records) {
        if (record.key.empty() || record.key.size() > options.maximum_key_bytes ||
            record.value.size() > options.maximum_value_bytes ||
            record.version == 0U ||
            (record.expire_at_unix_ms && *record.expire_at_unix_ms <= 0)) {
            return Result<SnapshotMetadata>::failure(
                ErrorCode::invalid_argument, "snapshot: captured record exceeds limits");
        }
        const std::uint64_t size = snapshot_record_header_size +
            static_cast<std::uint64_t>(record.key.size()) + record.value.size();
        if (size > std::numeric_limits<std::uint32_t>::max() ||
            payload_size > std::numeric_limits<std::uint64_t>::max() - size ||
            payload_size + size > options.maximum_snapshot_bytes -
                                      snapshot_header_size) {
            return Result<SnapshotMetadata>::failure(
                ErrorCode::overflow, "snapshot: captured view exceeds configured size");
        }
        payload_size += size;
    }
    try {
        const auto parent = options.file_path.parent_path().empty()
            ? std::filesystem::path{"."} : options.file_path.parent_path();
        std::error_code error;
        std::filesystem::create_directories(parent, error);
        if (error) {
            return Result<SnapshotMetadata>::failure(
                ErrorCode::io_error, "snapshot: cannot create directory: " +
                                         error.message());
        }
        Status injected = fault(options, SnapshotFaultPoint::temporary_cleanup);
        if (!injected.ok()) return fail_metadata(injected);
        std::filesystem::remove(options.temporary_path, error);
        if (error) {
            return Result<SnapshotMetadata>::failure(
                ErrorCode::io_error, "snapshot: cannot remove temporary file: " +
                                         error.message());
        }
        injected = fault(options, SnapshotFaultPoint::temporary_file_create);
        if (!injected.ok()) return fail_metadata(injected);
        const std::string temporary_text = options.temporary_path.string();
        File file{::open(temporary_text.c_str(),
                         O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0640)};
        if (!file.valid()) {
            return fail_metadata(system_error("create " + temporary_text));
        }
        TemporaryFile temporary{options.temporary_path};
        injected = fault(options, SnapshotFaultPoint::header_write);
        if (!injected.ok()) return fail_metadata(injected);
        std::array<std::byte, snapshot_header_size> placeholder{};
        Status written = write_bytes(file.get(), placeholder);
        if (!written.ok()) return fail_metadata(written);
        Crc32 crc;
        for (const storage::SnapshotRecord& record : snapshot.records) {
            injected = fault(options, SnapshotFaultPoint::record_write);
            if (!injected.ok()) return fail_metadata(injected);
            const auto encoded_size = static_cast<std::uint32_t>(
                snapshot_record_header_size + record.key.size() + record.value.size());
            const auto record_header = record_header_bytes(record, encoded_size);
            written = write_bytes(file.get(), record_header);
            if (!written.ok()) return fail_metadata(written);
            written = write_bytes(file.get(), bytes(record.key));
            if (!written.ok()) return fail_metadata(written);
            written = write_bytes(file.get(), bytes(record.value));
            if (!written.ok()) return fail_metadata(written);
            crc.update(record_header);
            crc.update(bytes(record.key));
            crc.update(bytes(record.value));
        }
        SnapshotMetadata metadata{
            snapshot_format_version, snapshot.created_at_unix_ms,
            static_cast<std::uint64_t>(snapshot.records.size()),
            snapshot.recovery_position, payload_size, crc.finish()};
        const auto encoded_header = header_bytes(metadata);
        if (::lseek(file.get(), 0, SEEK_SET) != 0) {
            return fail_metadata(system_error("seek to snapshot header"));
        }
        written = write_bytes(file.get(), encoded_header);
        if (!written.ok()) return fail_metadata(written);
        injected = fault(options, SnapshotFaultPoint::userspace_flush);
        if (!injected.ok()) return fail_metadata(injected);
        injected = fault(options, SnapshotFaultPoint::file_synchronization);
        if (!injected.ok()) return fail_metadata(injected);
        int sync_result = 0;
        do {
            sync_result = ::fdatasync(file.get());
        } while (sync_result != 0 && errno == EINTR);
        if (sync_result != 0) {
            return fail_metadata(system_error("synchronize file"));
        }
        file.reset();
        injected = fault(options, SnapshotFaultPoint::validation);
        if (!injected.ok()) return fail_metadata(injected);
        auto validated = SnapshotReader::validate(options.temporary_path, options);
        if (!validated.has_value()) {
            return Result<SnapshotMetadata>::failure(
                *validated.error().error_code(),
                "snapshot: temporary validation failed: " +
                    std::string{validated.error().message()});
        }
        if (validated.value().record_count != metadata.record_count ||
            validated.value().wal_sequence != metadata.wal_sequence ||
            validated.value().payload_checksum != metadata.payload_checksum) {
            return Result<SnapshotMetadata>::failure(
                ErrorCode::io_error, "snapshot: validated metadata mismatch");
        }
        injected = fault(options, SnapshotFaultPoint::rename);
        if (!injected.ok()) return fail_metadata(injected);
        const std::string active_text = options.file_path.string();
        if (::rename(temporary_text.c_str(), active_text.c_str()) != 0) {
            return fail_metadata(system_error("atomic rename"));
        }
        temporary.release();
        injected = fault(options, SnapshotFaultPoint::directory_synchronization);
        if (!injected.ok()) return fail_metadata(injected);
        const std::string parent_text = parent.string();
        File directory{::open(parent_text.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)};
        if (!directory.valid()) return fail_metadata(system_error("open parent directory"));
        do {
            sync_result = ::fsync(directory.get());
        } while (sync_result != 0 && errno == EINTR);
        if (sync_result != 0) {
            return fail_metadata(system_error("synchronize parent directory"));
        }
        return Result<SnapshotMetadata>::success(metadata);
    } catch (const std::exception& exception) {
        return Result<SnapshotMetadata>::failure(
            ErrorCode::internal_error,
            "snapshot: publication failed: " + std::string{exception.what()});
    }
}

}  // namespace memkv::persistence

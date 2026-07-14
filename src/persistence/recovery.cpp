#include "memkv/persistence/recovery.hpp"

#include "memkv/storage/kv_store.hpp"
#include "wal_internal.hpp"

#include <chrono>
#include <exception>
#include <string>

namespace memkv::persistence {

Result<RecoveryReport> RecoveryEngine::recover(const RecoveryOptions& options,
                                               storage::KVStore& store) {
    if (options.directory.empty() ||
        options.maximum_record_bytes <=
            detail::record_header_size + detail::record_trailer_size ||
        options.maximum_segment_bytes <= detail::segment_header_size ||
        options.maximum_record_bytes > options.maximum_segment_bytes -
                                           detail::segment_header_size) {
        return Result<RecoveryReport>::failure(
            ErrorCode::invalid_argument, "recovery: invalid options");
    }
    const auto started = std::chrono::steady_clock::now();
    try {
        auto scanned = detail::scan_segments(
            options.directory, options.maximum_record_bytes,
            options.maximum_segment_bytes,
            [&store](const detail::DecodedRecord& record) {
                return store.restore(record.mutation);
            });
        if (!scanned.has_value()) {
            return Result<RecoveryReport>::failure(
                *scanned.error().error_code(), std::string{scanned.error().message()});
        }
        const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::steady_clock::now() - started).count();
        const detail::ScanSummary& summary = scanned.value();
        return Result<RecoveryReport>::success(RecoveryReport{
            .records_replayed = summary.records,
            .bytes_replayed = summary.bytes,
            .last_sequence = summary.last_sequence,
            .duration_ns = static_cast<std::uint64_t>(elapsed),
            .partial_tail_detected = summary.partial_tail,
            .corrupted_tail_detected = summary.corrupted_tail,
        });
    } catch (const std::exception& exception) {
        return Result<RecoveryReport>::failure(
            ErrorCode::internal_error,
            "recovery: unexpected failure: " + std::string{exception.what()});
    } catch (...) {
        return Result<RecoveryReport>::failure(
            ErrorCode::internal_error, "recovery: unknown failure");
    }
}

}  // namespace memkv::persistence
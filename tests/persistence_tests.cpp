#include "memkv/persistence/persistent_store.hpp"
#include "memkv/persistence/recovery.hpp"
#include "memkv/persistence/wal.hpp"
#include "memkv/storage/kv_store.hpp"
#include "test_support.hpp"

#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using memkv::persistence::FlushPolicy;
using memkv::persistence::PersistentStore;
using memkv::persistence::PersistentStoreOptions;
using memkv::persistence::RecoveryEngine;
using memkv::persistence::RecoveryOptions;
using memkv::persistence::WALManager;
using memkv::persistence::WALOptions;

[[nodiscard]] long process_id() noexcept {
#ifndef _WIN32
    return static_cast<long>(::getpid());
#else
    return 0L;
#endif
}
class TemporaryDirectory final {
public:
    explicit TemporaryDirectory(const std::string& label) {
        static std::atomic<std::uint64_t> next{0U};
        path_ = std::filesystem::temp_directory_path() /
                ("memkv-wal-" + label + '-' + std::to_string(process_id()) + '-' +
                 std::to_string(next.fetch_add(1U)));
        std::filesystem::create_directories(path_);
    }
    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
private:
    std::filesystem::path path_;
};

[[nodiscard]] PersistentStoreOptions options_for(
    const std::filesystem::path& path,
    FlushPolicy policy = FlushPolicy::always()) {
    PersistentStoreOptions options;
    options.storage.shard_count = 8U;
    options.storage.initial_capacity_per_shard = 8U;
    options.wal.directory = path;
    options.wal.flush_policy = policy;
    return options;
}

[[nodiscard]] std::vector<std::filesystem::path> segments(
    const std::filesystem::path& directory) {
    std::vector<std::filesystem::path> result;
    for (const auto& entry : std::filesystem::directory_iterator{directory}) {
        if (entry.path().extension() == ".log") result.push_back(entry.path());
    }
    std::sort(result.begin(), result.end());
    return result;
}

void flip_byte(const std::filesystem::path& path, const std::uint64_t offset) {
    std::fstream file{path, std::ios::binary | std::ios::in | std::ios::out};
    file.seekg(static_cast<std::streamoff>(offset));
    char value = 0;
    file.read(&value, 1);
    memkv::test::require(file.good(), "test must read corruption target");
    value ^= 0x5A;
    file.seekp(static_cast<std::streamoff>(offset));
    file.write(&value, 1);
    file.flush();
}

[[nodiscard]] std::uint32_t read_u32(const std::filesystem::path& path,
                                     const std::uint64_t offset) {
    std::ifstream file{path, std::ios::binary};
    file.seekg(static_cast<std::streamoff>(offset));
    unsigned char bytes[4]{};
    file.read(reinterpret_cast<char*>(bytes), 4);
    memkv::test::require(file.good(), "test must read record length");
    return static_cast<std::uint32_t>(bytes[0]) |
           (static_cast<std::uint32_t>(bytes[1]) << 8U) |
           (static_cast<std::uint32_t>(bytes[2]) << 16U) |
           (static_cast<std::uint32_t>(bytes[3]) << 24U);
}

void verify_write_recovery_and_versions() {
    TemporaryDirectory directory{"recovery"};
    std::uint64_t version = 0U;
    {
        auto opened = PersistentStore::open(options_for(directory.path()));
        memkv::test::require(opened.has_value(), "persistent store must open");
        auto store = std::move(opened).value();
        version = store->storage().set("alpha", "one").value().version;
        memkv::test::require(store->storage().incr("counter", 4).has_value(),
                             "numeric mutation must be logged");
        memkv::test::require(store->storage().set("ttl", "short", 10s).has_value(),
                             "TTL mutation must be logged");
        memkv::test::require(store->storage().erase("counter").value(),
                             "delete must be logged");
        memkv::test::require(store->close().ok(), "graceful close must flush WAL");
    }
    auto reopened = PersistentStore::open(options_for(directory.path()));
    memkv::test::require(reopened.has_value(), "store must recover after restart");
    auto store = std::move(reopened).value();
    const auto value = store->storage().get("alpha");
    memkv::test::require(value.has_value() && value.value() &&
                             value.value()->value == "one" &&
                             value.value()->version == version,
                         "recovery must preserve value and exact version");
    memkv::test::require(!store->storage().exists("counter").value(),
                         "recovery must replay deletes");
    memkv::test::require(store->storage().ttl("ttl").value().status ==
                             memkv::storage::TtlStatus::expiring,
                         "recovery must rebuild absolute TTL state");
    memkv::test::require(store->recovery_report().records_replayed == 4U,
                         "recovery report must count replayed records");
}

void verify_direct_wal_write_and_manual_rotation() {
    TemporaryDirectory directory{"direct"};
    WALOptions options;
    options.directory = directory.path();
    auto opened = WALManager::open(options);
    memkv::test::require(opened.has_value(), "direct WAL manager must open");
    auto wal = std::move(opened).value();
    memkv::storage::MutationRecord first;
    first.shard_id = 0U;
    first.mutations.push_back(memkv::storage::Mutation{
        memkv::storage::MutationKind::put, "direct", "one", 1U, std::nullopt});
    memkv::test::require(wal->append(std::move(first)).ok(),
                         "direct WAL append must succeed");
    memkv::test::require(wal->rotate().ok(), "manual rotation must succeed");
    memkv::storage::MutationRecord second;
    second.shard_id = 0U;
    second.mutations.push_back(memkv::storage::Mutation{
        memkv::storage::MutationKind::put, "direct", "two", 2U, std::nullopt});
    memkv::test::require(wal->append(std::move(second)).ok(),
                         "WAL must append after manual rotation");
    memkv::test::require(wal->stats().sync_count == 2U,
                         "Always policy must sync each appended operation");
    memkv::test::require(wal->close().ok(), "direct WAL close must succeed");
    memkv::storage::KVStore recovered{
        memkv::storage::StoreOptions{.shard_count = 1U, .memory = {}}};
    auto report = RecoveryEngine::recover(RecoveryOptions{directory.path()}, recovered);
    memkv::test::require(report.has_value() && report.value().records_replayed == 2U &&
                             recovered.get("direct").value()->value == "two",
                         "manual rotation must retain ordered replay");
}
void verify_flush_policies_and_rotation() {
    TemporaryDirectory directory{"policies"};
    auto policy_options = options_for(directory.path(),
                                      FlushPolicy::every_n_operations(3U));
    policy_options.wal.maximum_record_bytes = 512U;
    policy_options.wal.maximum_segment_bytes = 1024U;
    auto opened = PersistentStore::open(policy_options);
    memkv::test::require(opened.has_value(), "count-policy WAL must open");
    auto store = std::move(opened).value();
    for (std::size_t index = 0U; index < 30U; ++index) {
        memkv::test::require(store->storage().set(
                                 "key-" + std::to_string(index),
                                 std::string(64U, 'v')).has_value(),
                             "rotating WAL write must succeed");
    }
    memkv::test::require(store->wal_stats().sync_count >= 10U,
                         "count policy must sync at configured operation boundaries");
    memkv::test::require(store->close().ok(), "count policy close must flush");
    memkv::test::require(segments(directory.path()).size() > 1U,
                         "small segments must rotate");

    TemporaryDirectory interval_directory{"interval"};
    auto interval_options = options_for(interval_directory.path(),
                                        FlushPolicy::every(10ms));
    auto interval_store = PersistentStore::open(interval_options);
    memkv::test::require(interval_store.has_value(), "interval WAL must open");
    auto interval = std::move(interval_store).value();
    static_cast<void>(interval->storage().set("key", "value"));
    std::this_thread::sleep_for(40ms);
    memkv::test::require(interval->wal_stats().sync_count >= 1U,
                         "interval policy must sync without another operation");
}

void verify_partial_and_corrupt_tails() {
    TemporaryDirectory partial{"partial"};
    {
        auto opened = PersistentStore::open(options_for(partial.path()));
        auto store = std::move(opened).value();
        static_cast<void>(store->storage().set("key", "value"));
        static_cast<void>(store->close());
    }
    const auto partial_segments = segments(partial.path());
    {
        std::ofstream tail{partial_segments.back(), std::ios::binary | std::ios::app};
        tail.write("PARTIAL", 7);
    }
    memkv::storage::KVStore partial_store{options_for(partial.path()).storage};
    auto partial_recovery = RecoveryEngine::recover(
        RecoveryOptions{partial.path()}, partial_store);
    if (!partial_recovery.has_value()) {
        throw memkv::test::Failure{
            "partial final record must remain recoverable: " +
            std::string{partial_recovery.error().message()}};
    }
    memkv::test::require(partial_recovery.value().partial_tail_detected,
                         "partial final record must be detected");
    const auto partial_value = partial_store.get("key");
    memkv::test::require(partial_value.has_value() && partial_value.value() &&
                             partial_value.value()->value == "value",
                         "partial final record must preserve the valid prefix");
    auto repaired = PersistentStore::open(options_for(partial.path()));
    memkv::test::require(repaired.has_value() &&
                             repaired.value()->recovery_report().partial_tail_detected &&
                             repaired.value()->wal_stats().partial_tails_repaired == 1U,
                         "startup must report and repair a partial tail");
    memkv::test::require(repaired.value()->storage().set("after-tail", "safe").has_value(),
                         "writes must continue in a new segment after tail repair");
    static_cast<void>(repaired.value()->close());
    auto repaired_again = PersistentStore::open(options_for(partial.path()));
    memkv::test::require(repaired_again.has_value() &&
                             repaired_again.value()->storage().exists("after-tail").value(),
                         "repaired logs must remain restartable");

    TemporaryDirectory corrupt{"corrupt-tail"};
    {
        auto opened = PersistentStore::open(options_for(corrupt.path()));
        auto store = std::move(opened).value();
        static_cast<void>(store->storage().set("first", "one"));
        static_cast<void>(store->storage().set("last", "two"));
        static_cast<void>(store->close());
    }
    const auto corrupt_path = segments(corrupt.path()).back();
    flip_byte(corrupt_path, std::filesystem::file_size(corrupt_path) - 1U);
    memkv::storage::KVStore corrupt_store{options_for(corrupt.path()).storage};
    auto corrupt_recovery = RecoveryEngine::recover(
        RecoveryOptions{corrupt.path()}, corrupt_store);
    memkv::test::require(corrupt_recovery.has_value() &&
                             corrupt_recovery.value().corrupted_tail_detected &&
                             corrupt_store.exists("first").value() &&
                             !corrupt_store.exists("last").value(),
                         "corrupt final record must be detected and excluded");
}

void verify_middle_corruption_is_fatal() {
    TemporaryDirectory directory{"middle-corrupt"};
    {
        auto opened = PersistentStore::open(options_for(directory.path()));
        auto store = std::move(opened).value();
        static_cast<void>(store->storage().set("first", "one"));
        static_cast<void>(store->storage().set("second", "two"));
        static_cast<void>(store->close());
    }
    const auto path = segments(directory.path()).back();
    const std::uint32_t first_length = read_u32(path, 32U + 8U);
    memkv::test::require(32U + first_length < std::filesystem::file_size(path),
                         "test requires two records in one segment");
    flip_byte(path, 32U + first_length - 1U);
    memkv::storage::KVStore recovered{options_for(directory.path()).storage};
    const auto result = RecoveryEngine::recover(RecoveryOptions{directory.path()}, recovered);
    memkv::test::require(!result.has_value(),
                         "checksum corruption before the tail must fail recovery");
}

#ifndef _WIN32
void verify_unexpected_process_termination() {
    TemporaryDirectory directory{"crash"};
    const pid_t child = ::fork();
    memkv::test::require(child >= 0, "fork must succeed for crash simulation");
    if (child == 0) {
        auto opened = PersistentStore::open(options_for(
            directory.path(), FlushPolicy::every(1s)));
        if (!opened.has_value()) ::_exit(2);
        auto store = std::move(opened).value();
        if (!store->storage().set("before-crash", "committed").has_value()) ::_exit(3);
        ::_exit(0);
    }
    int status = 0;
    static_cast<void>(::waitpid(child, &status, 0));
    memkv::test::require(WIFEXITED(status) && WEXITSTATUS(status) == 0,
                         "crash child must complete its committed append");
    auto opened = PersistentStore::open(options_for(directory.path()));
    memkv::test::require(opened.has_value() &&
                             opened.value()->storage().get("before-crash").value()->value ==
                                 "committed",
                         "process death must not lose an appended committed operation");
}

#endif

void verify_large_and_concurrent_replay() {
    TemporaryDirectory directory{"large-concurrent"};
    constexpr std::size_t thread_count = 4U;
    constexpr std::size_t writes_per_thread = 500U;
    {
        auto opened = PersistentStore::open(options_for(
            directory.path(), FlushPolicy::every_n_operations(64U)));
        auto store = std::move(opened).value();
        std::vector<std::thread> writers;
        for (std::size_t thread = 0U; thread < thread_count; ++thread) {
            writers.emplace_back([&, thread] {
                for (std::size_t index = 0U; index < writes_per_thread; ++index) {
                    const auto result = store->storage().set(
                        "thread-" + std::to_string(thread) + '-' + std::to_string(index),
                        "value");
                    if (!result.has_value()) std::terminate();
                }
            });
        }
        for (auto& writer : writers) writer.join();
        for (std::size_t index = 0U; index < 3000U; ++index) {
            static_cast<void>(store->storage().set(
                "large-" + std::to_string(index), "payload"));
        }
        static_cast<void>(store->close());
    }
    auto reopened = PersistentStore::open(options_for(directory.path()));
    memkv::test::require(reopened.has_value(), "large log must replay");
    auto store = std::move(reopened).value();
    memkv::test::require(store->storage().size() ==
                             thread_count * writes_per_thread + 3000U,
                         "concurrent and large replay must restore every key");
    memkv::test::require(store->recovery_report().records_replayed ==
                             thread_count * writes_per_thread + 3000U,
                         "large replay report must be complete");
}

}  // namespace

int main() {
    try {
        verify_write_recovery_and_versions();
        verify_direct_wal_write_and_manual_rotation();
        verify_flush_policies_and_rotation();
        verify_partial_and_corrupt_tails();
        verify_middle_corruption_is_fatal();
#ifndef _WIN32
        verify_unexpected_process_termination();
#endif
        verify_large_and_concurrent_replay();
        std::cout << "[PASS] WAL and crash recovery\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "[FAIL] WAL and crash recovery: " << exception.what() << '\n';
        return 1;
    }
}

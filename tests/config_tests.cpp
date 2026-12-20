#include "memkv/config/config.hpp"
#include "test_support.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>

namespace {

class TemporaryConfig final {
public:
    explicit TemporaryConfig(const std::string_view contents) {
        const auto unique_value = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() /
                ("memkv-config-test-" + std::to_string(unique_value) + ".conf");
        std::ofstream output{path_, std::ios::binary | std::ios::trunc};
        memkv::test::require(output.is_open(), "temporary config file must open");
        output << contents;
        memkv::test::require(output.good(), "temporary config file must be written");
    }

    ~TemporaryConfig() {
        std::error_code ignored;
        std::filesystem::remove(path_, ignored);
    }

    TemporaryConfig(const TemporaryConfig&) = delete;
    TemporaryConfig& operator=(const TemporaryConfig&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

void verify_defaults() {
    const auto config = memkv::Config::defaults();
    memkv::test::require(config.log_level() == memkv::LogLevel::info,
                         "default log level must be info");
    memkv::test::require(!config.snapshot_enabled() &&
                             config.snapshot_file_path() == "snapshot.bin" &&
                             config.snapshot_temporary_path() == "snapshot.tmp" &&
                             config.snapshot_interval() == std::chrono::minutes{5} &&
                             config.snapshot_on_shutdown(),
                         "snapshot defaults must be safe and documented");
    memkv::test::require(!config.memory_options().limit_enabled &&
                             config.memory_options().eviction_policy ==
                                 memkv::memory::EvictionPolicyKind::none,
                         "memory defaults must be opt-in and no-eviction");
}

void verify_valid_file() {
    const TemporaryConfig file{
        "# comment\n\n  log_level = DeBuG  \n"
        "snapshot_enabled=true\n"
        "snapshot_file_path=data/state.snap\n"
        "snapshot_temporary_path=data/state.tmp\n"
        "snapshot_interval_ms=1500\n"
        "snapshot_on_shutdown=false\n"
        "maximum_snapshot_bytes=1048576\n"
        "maximum_snapshot_key_bytes=4096\n"
        "maximum_snapshot_value_bytes=65536\n"
        "snapshot_validation_mode=checksum\n"
        "retained_snapshot_count=1\n"
        "memory_limit_enabled=true\n"
        "maximum_memory_bytes=1048576\n"
        "eviction_policy=lfu\n"
        "eviction_batch_size=8\n"
        "maximum_candidate_retries=32\n"
        "lfu_decay_interval=500\n"
        "low_watermark_percent=95\n"
        "oversized_entry_behavior=reject\n"
        "recovery_memory_behavior=allow_over_limit\n"
        "memory_accounting_validation=true\n"};
    const auto loaded = memkv::Config::load(file.path());
    memkv::test::require(loaded.has_value(), "valid config must load");
    memkv::test::require(loaded.value().log_level() == memkv::LogLevel::debug,
                         "log level must be parsed case-insensitively");
    memkv::test::require(loaded.value().snapshot_enabled() &&
                             loaded.value().snapshot_interval() ==
                                 std::chrono::milliseconds{1500} &&
                             !loaded.value().snapshot_on_shutdown() &&
                             loaded.value().snapshot_validation_mode() == "checksum" &&
                             loaded.value().maximum_snapshot_value_bytes() == 65536U,
                         "snapshot configuration must be parsed and typed");
    memkv::test::require(loaded.value().memory_options().limit_enabled &&
                             loaded.value().memory_options().maximum_bytes == 1048576U &&
                             loaded.value().memory_options().eviction_policy ==
                                 memkv::memory::EvictionPolicyKind::lfu &&
                             loaded.value().memory_options().low_watermark_percent == 95U,
                         "memory configuration must be parsed and typed");
}

void verify_invalid_files() {
    const std::string_view invalid_contents[] = {
        "log_level\n",
        "=info\n",
        "log_level=\n",
        "unknown=value\n",
        "log_level=verbose\n",
        "log_level=info\nlog_level=error\n",
        "snapshot_enabled=yes\n",
        "snapshot_file_path=same\nsnapshot_temporary_path=same\n",
        "retained_snapshot_count=2\n",
        "snapshot_file_path=data/state.snap\nsnapshot_temporary_path=data/./state.snap\n",
        "memory_limit_enabled=true\nmaximum_memory_bytes=0\n",
        "eviction_policy=random\n",
        "eviction_batch_size=0\n",
        "maximum_candidate_retries=0\n",
        "lfu_decay_interval=0\n",
        "low_watermark_percent=101\n",
    };
    for (const auto contents : invalid_contents) {
        const TemporaryConfig file{contents};
        const auto loaded = memkv::Config::load(file.path());
        memkv::test::require(!loaded.has_value(), "invalid config must be rejected");
        memkv::test::require(loaded.error().error_code() == memkv::ErrorCode::config_error,
                             "invalid config must report config_error");
        memkv::test::require(!loaded.error().message().empty(),
                             "invalid config must provide context");
    }
}

void verify_missing_file() {
    const auto path = std::filesystem::temp_directory_path() /
                      "memkv-config-test-file-that-does-not-exist.conf";
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
    const auto loaded = memkv::Config::load(path);
    memkv::test::require(!loaded.has_value(), "missing config must be rejected");
    memkv::test::require(loaded.error().error_code() == memkv::ErrorCode::config_error,
                         "missing config must report config_error");
}

}  // namespace

void run_config_tests() {
    verify_defaults();
    verify_valid_file();
    verify_invalid_files();
    verify_missing_file();
}


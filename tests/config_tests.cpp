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
}

void verify_valid_file() {
    const TemporaryConfig file{"# comment\n\n  log_level = DeBuG  \n"};
    const auto loaded = memkv::Config::load(file.path());
    memkv::test::require(loaded.has_value(), "valid config must load");
    memkv::test::require(loaded.value().log_level() == memkv::LogLevel::debug,
                         "log level must be parsed case-insensitively");
}

void verify_invalid_files() {
    const std::string_view invalid_contents[] = {
        "log_level\n",
        "=info\n",
        "log_level=\n",
        "unknown=value\n",
        "log_level=verbose\n",
        "log_level=info\nlog_level=error\n",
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


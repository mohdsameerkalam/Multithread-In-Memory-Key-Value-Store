#include "memkv/logging/logger.hpp"
#include "test_support.hpp"

#include <algorithm>
#include <cstddef>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

void verify_initialization_and_filtering() {
    std::ostringstream output;
    const memkv::Logger logger{output, memkv::LogLevel::warning};
    memkv::test::require(logger.minimum_level() == memkv::LogLevel::warning,
                         "logger must retain its configured threshold");

    logger.info("test", "filtered");
    logger.error("test", "visible");
    const std::string records = output.str();
    memkv::test::require(records.find("filtered") == std::string::npos,
                         "records below threshold must be filtered");
    memkv::test::require(records.find("\"severity\":\"ERROR\"") != std::string::npos,
                         "enabled record must contain structured severity");
}

void verify_json_escaping_and_fields() {
    std::ostringstream output;
    const memkv::Logger logger{output, memkv::LogLevel::trace};
    logger.log(memkv::LogLevel::debug, "module\"name", "line1\nline2",
               {{"field", "slash\\tab\t"}});

    const std::string record = output.str();
    memkv::test::require(record.find("module\\\"name") != std::string::npos,
                         "module quotes must be escaped");
    memkv::test::require(record.find("line1\\nline2") != std::string::npos,
                         "message newlines must be escaped");
    memkv::test::require(record.find("slash\\\\tab\\t") != std::string::npos,
                         "field control characters must be escaped");
    memkv::test::require(std::count(record.begin(), record.end(), '\n') == 1,
                         "one log call must emit exactly one physical line");
}

void verify_concurrent_records_do_not_interleave() {
    constexpr int thread_count = 8;
    constexpr int records_per_thread = 100;
    std::ostringstream output;
    const memkv::Logger logger{output, memkv::LogLevel::info};
    std::vector<std::thread> threads;
    threads.reserve(thread_count);

    for (int thread_index = 0; thread_index < thread_count; ++thread_index) {
        threads.emplace_back([&logger, thread_index] {
            const std::string worker = std::to_string(thread_index);
            for (int record_index = 0; record_index < records_per_thread; ++record_index) {
                logger.info("concurrency", "record", {{"worker", worker}});
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }

    const std::string records = output.str();
    const auto newline_count = std::count(records.begin(), records.end(), '\n');
    memkv::test::require(newline_count == thread_count * records_per_thread,
                         "concurrent writes must preserve every complete record");

    std::istringstream lines{records};
    std::string line;
    while (std::getline(lines, line)) {
        memkv::test::require(line.starts_with("{\"timestamp_ms\":"),
                             "each concurrent record must start with a JSON object");
        memkv::test::require(line.ends_with('}'),
                             "each concurrent record must end with a JSON object");
        memkv::test::require(line.find("\"message\":\"record\"") != std::string::npos,
                             "each concurrent record must remain intact");
    }
}

}  // namespace

void run_logger_tests() {
    verify_initialization_and_filtering();
    verify_json_escaping_and_fields();
    verify_concurrent_records_do_not_interleave();
}


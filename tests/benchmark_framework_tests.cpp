#include "memkv/benchmark/framework.hpp"
#include "test_support.hpp"

#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <iostream>
#include <string>
#include <vector>

namespace {

using memkv::test::require;

[[nodiscard]] memkv::Result<memkv::benchmark::Config> parse(
    std::vector<std::string> arguments) {
    std::vector<char*> pointers;
    pointers.reserve(arguments.size());
    for (std::string& argument : arguments) pointers.push_back(argument.data());
    return memkv::benchmark::parse_config(static_cast<int>(pointers.size()),
                                          pointers.data());
}

void configuration_tests() {
    auto valid = parse({"benchmark", "--clients", "4", "--operations", "1000",
                        "--get-percent", "95", "--set-percent", "4",
                        "--delete-percent", "1", "--ttl-percent", "0",
                        "--distribution", "zipfian", "--seed", "42"});
    require(valid.has_value(), "valid benchmark configuration must parse");
    require(valid.value().clients == 4U, "client count must be retained");
    require(valid.value().seed == 42U, "seed must be retained");

    require(!parse({"benchmark", "--clients", "0"}).has_value(),
            "zero clients must be rejected");
    require(!parse({"benchmark", "--duration-ms", "0", "--operations", "0"}).has_value(),
            "empty run limit must be rejected");
    require(!parse({"benchmark", "--get-percent", "99"}).has_value(),
            "operation ratios not totaling 100 must be rejected");
    require(!parse({"benchmark", "--keys", "0"}).has_value(),
            "empty key space must be rejected");
    require(!parse({"benchmark", "--value-size", "0"}).has_value(),
            "empty values must be rejected");
    require(!parse({"benchmark", "--distribution", "unknown"}).has_value(),
            "unknown distribution must be rejected");
    require(!parse({"benchmark", "--seed", "0"}).has_value(),
            "zero seed must be rejected");
    require(!parse({"benchmark", "--rate-limit", "-1"}).has_value(),
            "negative rate must be rejected");
    require(!parse({"benchmark", "--arrival", "open-loop"}).has_value(),
            "open loop without a rate must be rejected");
    require(!parse({"benchmark", "--output", "."}).has_value(),
            "directory-only output must be rejected");
}

void histogram_tests() {
    memkv::benchmark::LatencyHistogram empty;
    require(!empty.minimum(), "empty histogram minimum must be unavailable");
    require(!empty.percentile(0.50), "empty histogram percentile must be unavailable");

    memkv::benchmark::LatencyHistogram histogram;
    for (std::uint64_t value = 1U; value <= 100U; ++value) histogram.record(value);
    require(histogram.count() == 100U, "histogram sample count must be exact");
    require(histogram.minimum() == 1U, "histogram minimum must be exact");
    require(histogram.maximum() == 100U, "histogram maximum must be exact");
    require(histogram.percentile(0.50).value() >= 50U &&
            histogram.percentile(0.50).value() <= 51U,
            "P50 must use nearest rank within histogram precision");
    require(histogram.percentile(0.95).value() >= 95U &&
            histogram.percentile(0.95).value() <= 96U,
            "P95 must be correct within histogram precision");
    require(std::abs(histogram.mean().value() - 50.5) < 0.0001,
            "histogram mean must be exact");
    require(histogram.standard_deviation().value() > 28.0 &&
            histogram.standard_deviation().value() < 30.0,
            "histogram standard deviation must be population standard deviation");

    memkv::benchmark::LatencyHistogram merged;
    merged.record(0U);
    merged.merge(histogram);
    require(merged.count() == 101U && merged.minimum() == 0U && merged.maximum() == 100U,
            "histogram merge must preserve count and extrema");

    memkv::benchmark::LatencyHistogram large;
    for (std::uint64_t value = 0U; value < 1'000'000U; ++value) large.record(value);
    require(large.count() == 1'000'000U, "large histogram must remain fixed-space and count all samples");
    require(large.percentile(0.99).has_value(), "large histogram P99 must be available");
    large.record(std::numeric_limits<std::uint64_t>::max());
    require(large.maximum() == std::numeric_limits<std::uint64_t>::max(),
            "histogram must support maximum-width samples");
}

void workload_tests() {
    memkv::benchmark::Config config;
    config.key_space = 100U;
    config.key_size = 8U;
    config.value_size = 16U;
    config.seed = 1234U;
    config.mix = {.get_percent = 50U, .set_percent = 40U,
                  .delete_percent = 10U, .ttl_percent = 0U};
    memkv::benchmark::WorkloadGenerator first{config, 2U};
    memkv::benchmark::WorkloadGenerator second{config, 2U};
    for (std::uint64_t index = 0U; index < 1000U; ++index) {
        require(first.next_operation() == second.next_operation(),
                "operation generation must be deterministic per client");
        require(first.next_key(index, std::chrono::nanoseconds{0}) ==
                second.next_key(index, std::chrono::nanoseconds{0}),
                "key generation must be deterministic per client");
    }
    require(first.key(7U) == second.key(7U) && first.value(7U) == second.value(7U),
            "pre-generated keys and values must be deterministic");

    config.distribution = memkv::benchmark::Distribution::sequential;
    memkv::benchmark::WorkloadGenerator sequential{config, 0U};
    require(sequential.next_key(0U, std::chrono::nanoseconds{0}) == 0U &&
            sequential.next_key(101U, std::chrono::nanoseconds{0}) == 1U,
            "sequential distribution must cycle");

    config.distribution = memkv::benchmark::Distribution::hot_set;
    config.hot_set_percent = 10U;
    config.hot_set_access_percent = 100U;
    memkv::benchmark::WorkloadGenerator hot{config, 0U};
    for (std::uint64_t index = 0U; index < 1000U; ++index) {
        require(hot.next_key(index, std::chrono::nanoseconds{0}) < 10U,
                "100% hot-set traffic must remain inside the hot set");
    }

    config.distribution = memkv::benchmark::Distribution::changing_hot_set;
    config.hot_set_rotation = std::chrono::milliseconds{10};
    memkv::benchmark::WorkloadGenerator changing{config, 0U};
    const std::size_t changed = changing.next_key(0U, std::chrono::milliseconds{15});
    require(changed >= 10U && changed < 20U,
            "changing hot set must rotate with phase elapsed time");
}

void reporting_tests() {
    memkv::benchmark::BenchmarkResult result;
    result.run_id = "test-run";
    result.valid = true;
    result.environment = memkv::benchmark::capture_environment();
    result.config.operations = 1U;
    result.config.warmup = std::chrono::milliseconds{0};
    memkv::benchmark::RepetitionResult repetition;
    repetition.complete = true;
    repetition.measurement_seconds = 1.0;
    repetition.attempted = 1U;
    repetition.successful = 1U;
    repetition.aggregate_latency.record(1000U);
    repetition.operations[0].attempted = 1U;
    repetition.operations[0].successful = 1U;
    repetition.operations[0].latency.record(1000U);
    result.repetitions.push_back(repetition);
    const std::string json = memkv::benchmark::to_json(result);
    require(json.find("\"schema_version\":2") != std::string::npos,
            "JSON must include schema version");
    require(json.find("\"unit\":\"microseconds\"") != std::string::npos,
            "JSON must include metric units");
    require(json.find("\"p99_9\":null") != std::string::npos,
            "insufficient P99.9 samples must serialize as null");
    require(json.find("\"server_process\"") != std::string::npos,
            "JSON must distinguish an external server process");
    require(json.find("\"compiler_flags\"") != std::string::npos,
            "JSON must capture build flags");
    const std::string csv = memkv::benchmark::to_csv(result);
    require(csv.find("schema_version,run_id") == 0U,
            "CSV must include a stable header");
    const std::string markdown = memkv::benchmark::to_markdown(result, "raw.json");
    require(markdown.find("raw.json") != std::string::npos,
            "report must reference raw results");

    const auto directory = std::filesystem::temp_directory_path() /
                           "memkv-benchmark-framework-test";
    std::filesystem::create_directories(directory);
    const auto path = directory / "result.json";
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
    require(memkv::benchmark::write_atomic(path, json, false).ok(),
            "atomic writer must publish a new result");
    require(!memkv::benchmark::write_atomic(path, json, false).ok(),
            "atomic writer must refuse overwrite by default");
    require(memkv::benchmark::write_atomic(path, json, true).ok(),
            "atomic writer must overwrite only when explicitly requested");
    std::ifstream input{path};
    std::string stored{std::istreambuf_iterator<char>{input},
                       std::istreambuf_iterator<char>{}};
    require(stored == json, "atomic writer must preserve exact contents");
    std::filesystem::remove_all(directory, ignored);
}

void runner_tests() {
    memkv::benchmark::Config config;
    config.mode = memkv::benchmark::Mode::embedded;
    config.benchmark = "ttl";
    config.clients = 2U;
    config.workers = 2U;
    config.operations = 40U;
    config.warmup = std::chrono::milliseconds{10};
    config.key_space = 8U;
    config.key_size = 8U;
    config.value_size = 16U;
    config.seed = 99U;
    config.verify = true;
    auto completed = memkv::benchmark::run(config, "benchmark test");
    require(completed.has_value(), "embedded TTL benchmark must execute");
    require(completed.value().valid, "embedded TTL benchmark must verify successfully");
    require(completed.value().repetitions.size() == 1U,
            "one configured repetition must produce one result");
    const auto& repetition = completed.value().repetitions.front();
    require(repetition.successful == config.operations,
            "fixed-operation mode must complete its exact budget");
    require(repetition.aggregate_latency.count() == repetition.successful,
            "latency samples must contain successful completions only");
    require(repetition.thread_pool.submitted > repetition.successful,
            "configured warm-up must use the embedded worker path and remain excluded");

    memkv::benchmark::Config unavailable = config;
    unavailable.mode = memkv::benchmark::Mode::external;
    unavailable.benchmark = "storage_get";
    unavailable.clients = 1U;
    unavailable.workers = 1U;
    unavailable.operations = 1U;
    unavailable.warmup = std::chrono::milliseconds{0};
    unavailable.key_space = 1U;
    unavailable.port = 1U;
    unavailable.verify = false;
    auto failed = memkv::benchmark::run(unavailable, "unavailable external test");
    require(failed.has_value() && !failed.value().valid,
            "an unavailable server must yield an invalid result");
    require(failed.value().repetitions.front().aggregate_latency.count() == 0U,
            "setup failures must never fabricate latency samples");
}

}  // namespace

int main() {
    try {
        configuration_tests();
        histogram_tests();
        workload_tests();
        reporting_tests();
        runner_tests();
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << exception.what() << '\n';
        return 1;
    }
}

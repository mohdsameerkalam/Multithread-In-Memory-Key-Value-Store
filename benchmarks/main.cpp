#include "memkv/benchmark/framework.hpp"
#include "memkv/benchmark_schema.hpp"

#include <exception>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>

namespace {

[[nodiscard]] bool is_single_option(const int argc, char* argv[],
                                    const std::string_view option) {
    return argc == 2 && std::string_view{argv[1]} == option;
}

[[nodiscard]] std::string command_line(const int argc, char* argv[]) {
    std::ostringstream output;
    for (int index = 0; index < argc; ++index) {
        if (index != 0) output << ' ';
        const std::string_view argument{argv[index]};
        const bool quote = argument.find_first_of(" \t\"'") != std::string_view::npos;
        if (quote) output << '"';
        for (const char character : argument) {
            if (character == '"' || character == '\\') output << '\\';
            output << character;
        }
        if (quote) output << '"';
    }
    return output.str();
}

}  // namespace

int main(const int argc, char* argv[]) {
    try {
        if (is_single_option(argc, argv, "--help")) {
            std::cout << memkv::benchmark::help_text();
            return 0;
        }
        if (is_single_option(argc, argv, "--schema")) {
            std::cout << memkv::benchmark_result_schema << '\n';
            return 0;
        }
        if (is_single_option(argc, argv, "--list")) {
            std::cout
                << "{\"schema_version\":2,\"available_benchmarks\":["
                   "\"storage_mixed\",\"storage_get\",\"storage_set\","
                   "\"storage_delete\",\"ttl\",\"eviction\",\"wal_append\","
                   "\"wal_replay\",\"snapshot_create\",\"snapshot_restore\"]}\n";
            return 0;
        }
        for (int index = 1; index < argc; ++index) {
            const std::string_view argument{argv[index]};
            if (argument == "--help" || argument == "--list" || argument == "--schema") {
                std::cerr << "benchmark: help, list, and schema cannot be combined with options\n";
                return 2;
            }
        }

        auto parsed = memkv::benchmark::parse_config(argc, argv);
        if (!parsed.has_value()) {
            std::cerr << parsed.error().message() << "; use --help\n";
            return 2;
        }
        memkv::benchmark::Config config = std::move(parsed).value();
        std::cerr << "Resolved benchmark configuration: "
                  << memkv::benchmark::resolved_config(config) << '\n';
        auto completed = memkv::benchmark::run(config, command_line(argc, argv));
        if (!completed.has_value()) {
            std::cerr << completed.error().message() << '\n';
            return 1;
        }
        memkv::benchmark::BenchmarkResult result = std::move(completed).value();
        const std::string machine_output = config.output_format ==
                memkv::benchmark::OutputFormat::json
            ? memkv::benchmark::to_json(result)
            : memkv::benchmark::to_csv(result);
        if (!config.output_path.empty()) {
            const memkv::Status written = memkv::benchmark::write_atomic(
                config.output_path, machine_output + '\n', config.overwrite);
            if (!written.ok()) {
                std::cerr << written.message() << '\n';
                return 1;
            }
        }
        if (!config.report_path.empty()) {
            const std::string raw_reference = config.output_path.empty()
                ? "standard output"
                : config.output_path.string();
            const std::string report = memkv::benchmark::to_markdown(result, raw_reference);
            const memkv::Status written = memkv::benchmark::write_atomic(
                config.report_path, report, config.overwrite);
            if (!written.ok()) {
                std::cerr << written.message() << '\n';
                return 1;
            }
        }
        std::cout << machine_output << '\n';
        memkv::benchmark::print_console_summary(result);
        return result.valid ? 0 : 1;
    } catch (const std::exception& exception) {
        std::cerr << "benchmark failed: " << exception.what() << '\n';
        return 1;
    } catch (...) {
        std::cerr << "benchmark failed: unknown exception\n";
        return 1;
    }
}

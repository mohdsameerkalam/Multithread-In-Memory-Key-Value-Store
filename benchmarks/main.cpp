#include "memkv/benchmark_schema.hpp"
#include "memkv/build/build_info.hpp"

#include <iostream>
#include <string_view>

namespace {

void print_help() {
    std::cout << "Usage: memkv_benchmark [--list|--schema|--help]\n";
}

void print_available_benchmarks() {
    std::cout << "{\"schema_version\":1,\"build\":{\"version\":\""
              << memkv::BuildInfo::version() << "\",\"git_commit\":\""
              << memkv::BuildInfo::git_commit() << "\",\"build_type\":\""
              << memkv::BuildInfo::build_type() << "\"},\"available_benchmarks\":[]}\n";
}

}  // namespace

int main(const int argc, char* argv[]) {
    if (argc == 1 || (argc == 2 && std::string_view{argv[1]} == "--list")) {
        print_available_benchmarks();
        return 0;
    }
    if (argc == 2 && std::string_view{argv[1]} == "--schema") {
        std::cout << memkv::benchmark_result_schema << '\n';
        return 0;
    }
    if (argc == 2 && std::string_view{argv[1]} == "--help") {
        print_help();
        return 0;
    }

    std::cerr << "invalid arguments; use --help\n";
    return 2;
}


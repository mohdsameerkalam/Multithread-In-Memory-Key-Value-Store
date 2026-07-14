#include <exception>
#include <iostream>
#include <string_view>

void run_config_tests();
void run_logger_tests();
void run_status_result_tests();

namespace {

struct Suite final {
    std::string_view name;
    void (*run)();
};

}  // namespace

int main() {
    const Suite suites[] = {
        {"config", run_config_tests},
        {"logger", run_logger_tests},
        {"status_result", run_status_result_tests},
    };

    int failed = 0;
    for (const auto& suite : suites) {
        try {
            suite.run();
            std::cout << "[PASS] " << suite.name << '\n';
        } catch (const std::exception& exception) {
            ++failed;
            std::cerr << "[FAIL] " << suite.name << ": " << exception.what() << '\n';
        } catch (...) {
            ++failed;
            std::cerr << "[FAIL] " << suite.name << ": unknown exception\n";
        }
    }

    if (failed != 0) {
        std::cerr << failed << " test suite(s) failed\n";
        return 1;
    }
    return 0;
}


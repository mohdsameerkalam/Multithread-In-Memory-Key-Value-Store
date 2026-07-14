#include "memkv/storage/kv_store.hpp"
#include "test_support.hpp"

#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

class Random final {
public:
    explicit Random(std::uint64_t seed) : state_(seed) {}

    [[nodiscard]] std::uint64_t next() noexcept {
        state_ ^= state_ << 13U;
        state_ ^= state_ >> 7U;
        state_ ^= state_ << 17U;
        return state_;
    }

private:
    std::uint64_t state_;
};

void verify_large_key_count() {
    constexpr std::size_t key_count = 50'000U;
    memkv::storage::KVStore store;
    const std::string value(128U, 'v');
    for (std::size_t index = 0U; index < key_count; ++index) {
        const auto result = store.set("large-key-" + std::to_string(index), value);
        memkv::test::require(result.has_value(), "large dataset SET must succeed");
    }
    memkv::test::require(store.size() == key_count,
                         "large dataset must retain every inserted key");
    for (std::size_t index = 0U; index < key_count; index += 97U) {
        const auto result = store.get("large-key-" + std::to_string(index));
        memkv::test::require(result.has_value() && result.value() &&
                                 result.value()->value == value,
                             "large dataset sampled GET must match");
    }
}

void verify_randomized_reference_model() {
    constexpr std::uint64_t seed = 0x4D454D4B560004ULL;
    constexpr std::size_t operations = 100'000U;
    std::cout << "storage_random_seed=" << seed << '\n';
    Random random{seed};
    memkv::storage::KVStore store;
    std::unordered_map<std::string, std::string> reference;
    for (std::size_t operation = 0U; operation < operations; ++operation) {
        const std::string key = "random-" + std::to_string(random.next() % 5000U);
        const std::uint64_t choice = random.next() % 100U;
        if (choice < 50U) {
            const std::string value = "value-" + std::to_string(random.next());
            static_cast<void>(store.set(key, value));
            reference[key] = value;
        } else if (choice < 70U) {
            const bool erased = store.erase(key).value();
            const bool reference_erased = reference.erase(key) != 0U;
            memkv::test::require(erased == reference_erased,
                                 "random DELETE must match the reference model");
        } else {
            const auto actual = store.get(key).value();
            const auto expected = reference.find(key);
            memkv::test::require((actual.has_value()) == (expected != reference.end()),
                                 "random GET presence must match the reference model");
            if (actual) {
                memkv::test::require(actual->value == expected->second,
                                     "random GET value must match the reference model");
            }
        }
    }
    memkv::test::require(store.size() == reference.size(),
                         "randomized workload final size must match the reference model");
}

void verify_concurrent_random_volume() {
    constexpr std::size_t thread_count = 8U;
    constexpr std::size_t operations_per_thread = 50'000U;
    constexpr std::size_t counter_count = 1024U;
    memkv::storage::KVStore store;
    std::vector<std::thread> threads;
    for (std::size_t thread = 0U; thread < thread_count; ++thread) {
        threads.emplace_back([&, thread] {
            Random random{0xC0FFEEU + thread};
            for (std::size_t operation = 0U; operation < operations_per_thread; ++operation) {
                const std::string key = "counter-" +
                    std::to_string(random.next() % counter_count);
                static_cast<void>(store.incr(key));
                if ((operation % 8U) == 0U) {
                    static_cast<void>(store.get(key));
                }
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }

    std::int64_t total = 0;
    for (std::size_t index = 0U; index < counter_count; ++index) {
        const auto value = store.get("counter-" + std::to_string(index)).value();
        if (value) {
            total += std::stoll(value->value);
        }
    }
    memkv::test::require(total == static_cast<std::int64_t>(
                                      thread_count * operations_per_thread),
                         "high-volume randomized increments must conserve every update");
}

}  // namespace

int main() {
    try {
        verify_large_key_count();
        verify_randomized_reference_model();
        verify_concurrent_random_volume();
        std::cout << "[PASS] storage stress\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "[FAIL] storage stress: " << exception.what() << '\n';
        return 1;
    }
}

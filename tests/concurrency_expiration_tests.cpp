#include "memkv/concurrency/thread_pool.hpp"
#include "memkv/concurrency/timer_wheel.hpp"
#include "memkv/storage/kv_store.hpp"
#include "test_support.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <exception>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using memkv::concurrency::BackgroundScheduler;
using memkv::concurrency::BoundedTaskQueue;
using memkv::concurrency::HashedTimerWheel;
using memkv::concurrency::ThreadPool;
using memkv::concurrency::ThreadPoolOptions;
using memkv::storage::KVStore;
using memkv::storage::StoreOptions;
using memkv::storage::TtlStatus;

template <typename Predicate>
[[nodiscard]] bool wait_until(Predicate predicate,
                              const std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) return true;
        std::this_thread::sleep_for(1ms);
    }
    return predicate();
}

void verify_timer_wheel_boundaries_and_rotations() {
    using Clock = HashedTimerWheel::Clock;
    const Clock::time_point origin{};
    HashedTimerWheel wheel{10ms, 8U, origin};
    std::vector<int> fired;

    wheel.schedule(origin + 1ms, [&] { fired.push_back(1); });
    wheel.schedule(origin + 80ms, [&] { fired.push_back(8); });
    wheel.schedule(origin + 95ms, [&] { fired.push_back(10); });
    memkv::test::require(wheel.pending() == 3U, "wheel must retain all timers");
    memkv::test::require(wheel.advance(origin + 9ms).empty(),
                         "sub-tick advance must not fire early");

    auto first = wheel.advance(origin + 10ms);
    memkv::test::require(first.size() == 1U, "first timer must fire on the next tick");
    first.front()();
    memkv::test::require(fired == std::vector<int>{1}, "first wheel callback mismatch");

    auto boundary = wheel.advance(origin + 80ms);
    memkv::test::require(boundary.size() == 1U,
                         "full-rotation boundary must fire exactly once");
    boundary.front()();
    memkv::test::require(fired.back() == 8, "rotation counter fired wrong timer");

    memkv::test::require(wheel.advance(origin + 99ms).empty(),
                         "deadline must round up instead of firing early");
    auto final = wheel.advance(origin + 100ms);
    memkv::test::require(final.size() == 1U, "rounded deadline must fire at tick 10");
    final.front()();
    memkv::test::require(fired.back() == 10 && wheel.pending() == 0U,
                         "wheel must drain fired timers");
}

void verify_bounded_queue_and_thread_pool() {
    BoundedTaskQueue queue{1U};
    memkv::test::require(queue.push([] {}), "open queue must accept work");
    memkv::test::require(!queue.push_for([] {}, 5ms),
                         "full queue must provide bounded back-pressure");
    memkv::test::require(queue.pop().has_value(), "queued task must be retrievable");
    queue.close();
    memkv::test::require(!queue.push([] {}), "closed queue must reject producers");
    memkv::test::require(!queue.pop().has_value(), "closed empty queue must drain");

    std::atomic<std::size_t> ran{0U};
    std::atomic<std::size_t> exceptions{0U};
    std::promise<void> first_started;
    std::promise<void> release_first;
    const std::shared_future<void> release = release_first.get_future().share();
    ThreadPool pool{ThreadPoolOptions{
        .worker_count = 1U,
        .queue_capacity = 1U,
        .exception_handler = [&](std::exception_ptr) { ++exceptions; },
    }};
    memkv::test::require(pool.submit([&] {
        first_started.set_value();
        release.wait();
        ++ran;
    }), "worker pool must accept its first task");
    first_started.get_future().wait();
    memkv::test::require(pool.submit([&] { ++ran; }),
                         "worker queue must accept one waiting task");
    memkv::test::require(!pool.submit_for([&] { ++ran; }, 5ms),
                         "pool submission must time out while its queue is full");
    release_first.set_value();
    memkv::test::require(wait_until([&] { return ran.load() == 2U; }, 1s),
                         "workers must execute accepted tasks");
    memkv::test::require(pool.submit([] { throw std::runtime_error{"expected"}; }),
                         "pool must accept an exception test task");
    pool.shutdown();
    const auto stats = pool.stats();
    memkv::test::require(stats.worker_count == 1U && stats.completed == 3U,
                         "graceful shutdown must drain accepted work");
    memkv::test::require(stats.failed == 1U && exceptions.load() == 1U,
                         "task exceptions must not kill workers");
    memkv::test::require(stats.rejected >= 1U && stats.queue_capacity == 1U,
                         "pool must expose rejection and capacity metrics");
}

[[nodiscard]] StoreOptions expiration_options(
    const std::chrono::milliseconds tick = 2ms) {
    return StoreOptions{
        .shard_count = 16U,
        .initial_capacity_per_shard = 16U,
        .expiration_worker_count = 4U,
        .expiration_queue_capacity = 2048U,
        .timer_tick = tick,
        .timer_wheel_slots = 256U,
        .memory = {},
    };
}

void verify_ttl_semantics_and_lazy_expiration() {
    KVStore store{expiration_options(1s)};
    memkv::test::require(store.set("persistent", "value").has_value(),
                         "persistent SET must succeed");
    const auto persistent = store.ttl("persistent");
    memkv::test::require(persistent.has_value() &&
                             persistent.value().status == TtlStatus::persistent,
                         "TTL must distinguish persistent keys");
    const auto missing = store.ttl("missing");
    memkv::test::require(missing.has_value() &&
                             missing.value().status == TtlStatus::missing,
                         "TTL must distinguish missing keys");
    memkv::test::require(store.expire("missing", 10ms).value() == false,
                         "EXPIRE on a missing key must report false");

    memkv::test::require(store.expire("persistent", 25ms).value(),
                         "EXPIRE must attach a deadline");
    const auto ticking = store.ttl("persistent");
    memkv::test::require(ticking.value().status == TtlStatus::expiring &&
                             ticking.value().remaining > 0ms &&
                             ticking.value().remaining <= 25ms,
                         "TTL must report a positive bounded remaining duration");
    std::this_thread::sleep_for(35ms);
    const auto expired = store.get("persistent");
    memkv::test::require(expired.has_value() && !expired.value().has_value(),
                         "GET must lazily hide and remove expired data");
    memkv::test::require(store.stats().lazy_expirations == 1U,
                         "lazy expiration must be observable");

    memkv::test::require(store.set("immediate", "value").has_value() &&
                             store.expire("immediate", 0ms).value(),
                         "non-positive EXPIRE must delete an existing key");
    memkv::test::require(!store.exists("immediate").value(),
                         "immediately expired key must be absent");
}

void verify_active_and_high_volume_expiration() {
    KVStore store{expiration_options()};
    constexpr std::size_t key_count = 10'000U;
    for (std::size_t index = 0U; index < key_count; ++index) {
        auto result = store.set(
            "ttl-key-" + std::to_string(index), "value", 5s);
        memkv::test::require(result.has_value(), "high-volume TTL SET failed");
    }
    memkv::test::require(store.stats().keys_with_ttl == key_count,
                         "all TTL keys must be indexed without a database scan");
    memkv::test::require(wait_until([&] {
        return store.stats().active_expirations == key_count;
    }, 15s), "background workers must actively expire the full volume");
    const auto stats = store.stats();
    memkv::test::require(store.size() == 0U && stats.active_expirations == key_count,
                         "active cleanup must delete every expired object");
    memkv::test::require(stats.expiration_tasks_scheduled == key_count &&
                             stats.worker_tasks_completed == key_count,
                         "scheduler and worker metrics must account for expiration work");
}

void verify_expiration_races_and_stale_timers() {
    KVStore store{expiration_options()};
    memkv::test::require(store.set("overwrite", "old", 15ms).has_value(),
                         "TTL SET must succeed");
    memkv::test::require(store.set("overwrite", "new").has_value(),
                         "persistent overwrite must succeed");
    std::this_thread::sleep_for(30ms);
    const auto overwritten = store.get("overwrite");
    memkv::test::require(overwritten.value().has_value() &&
                             overwritten.value()->value == "new",
                         "stale timer must not delete a persistent overwrite");

    memkv::test::require(store.set("extended", "value", 15ms).has_value(),
                         "initial TTL SET must succeed");
    memkv::test::require(store.expire("extended", 100ms).value(),
                         "updating a TTL must succeed");
    std::this_thread::sleep_for(30ms);
    memkv::test::require(store.exists("extended").value(),
                         "old deadline must not win an EXPIRE race");

    constexpr std::size_t racers = 6U;
    constexpr std::size_t rounds = 250U;
    std::vector<std::thread> threads;
    threads.reserve(racers);
    for (std::size_t thread = 0U; thread < racers; ++thread) {
        threads.emplace_back([&, thread] {
            for (std::size_t round = 0U; round < rounds; ++round) {
                if (((thread + round) & 1U) == 0U) {
                    static_cast<void>(store.expire("race", 5ms));
                } else {
                    static_cast<void>(store.set("race", std::to_string(round), 10ms));
                }
            }
        });
    }
    for (std::thread& thread : threads) thread.join();
    memkv::test::require(store.set("race", "final").has_value(),
                         "final persistent race value must be installed");
    std::this_thread::sleep_for(30ms);
    const auto final = store.get("race");
    memkv::test::require(final.value().has_value() &&
                             final.value()->value == "final",
                         "generation checks must defeat concurrent stale timers");
}

}  // namespace

int main() {
    try {
        verify_timer_wheel_boundaries_and_rotations();
        verify_bounded_queue_and_thread_pool();
        verify_ttl_semantics_and_lazy_expiration();
        verify_active_and_high_volume_expiration();
        verify_expiration_races_and_stale_timers();
        std::cout << "[PASS] concurrency_expiration\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "[FAIL] concurrency_expiration: " << exception.what() << '\n';
        return 1;
    }
}

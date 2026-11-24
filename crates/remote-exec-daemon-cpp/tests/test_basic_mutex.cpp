#include "test_assert.h"
#include <atomic>
#include <cstdint>
#include <thread>
#include <vector>

#include "platform/basic_mutex.h"
#include "platform/platform.h"
#include "platform/tick_clock.h"

static void test_tick_wrap_preserves_deadlines_and_elapsed_time() {
    platform::detail::TickCounter32 ticks;
    const auto start = ticks.extend(0xfffffff0U);
    const auto deadline = start + 100U;
    TEST_ASSERT_EQ((ticks.extend(0xfffffff0U)), (start));
    TEST_ASSERT_EQ((ticks.extend(0x00000020U) - start), (48U));
    const auto after = ticks.extend(0x00000054U);
    TEST_ASSERT_EQ((after), (deadline));
    TEST_ASSERT(after > 0xffffffffULL);
    // Observe a later complete wrap as well, with at least one sample between.
    TEST_ASSERT_EQ((ticks.extend(0xfffffff0U)), (0x1fffffff0ULL));
    TEST_ASSERT_EQ((ticks.extend(0x00000054U)), (0x200000054ULL));
}

static void test_tick_sampling_is_monotonic_across_threads() {
    platform::detail::TickClock32 clock;
    std::uint32_t native_tick = 0xffff0000U;
    auto source = [&]() { return native_tick++; };
    const auto start = clock.sample(source);
    const unsigned thread_count = 8U;
    const unsigned samples = 16384U;
    std::vector<std::thread> workers;
    for (unsigned i = 0U; i < thread_count; ++i) {
        workers.emplace_back([&]() {
            std::uint64_t previous = start;
            for (unsigned sample = 0U; sample < samples; ++sample) {
                const auto current = clock.sample(source);
                TEST_ASSERT(current > previous);
                previous = current;
            }
        });
    }
    for (auto& worker : workers)
        worker.join();
    TEST_ASSERT_EQ((clock.sample(source) - start), (thread_count * samples + 1U));
}

static void wait_until_count(const std::atomic<int>& count, int expected) {
    const std::uint64_t deadline = platform::monotonic_ms() + 1000UL;
    while (count.load() < expected && platform::monotonic_ms() < deadline) {
        platform::sleep_ms(10UL);
    }
    TEST_ASSERT_EQ((count.load()), (expected));
}

int main() {
    TEST_SUITE("basic-mutex");
    test_tick_wrap_preserves_deadlines_and_elapsed_time();
    test_tick_sampling_is_monotonic_across_threads();
    BasicMutex mutex;
    bool ready = false;
    std::atomic<int> waiting(0);

    {
        BasicCondVar cond;
        std::thread waiter([&]() {
            BasicLockGuard lock(mutex);
            ++waiting;
            while (!ready) {
                const bool woke = cond.timed_wait_ms(mutex, 500UL);
                TEST_ASSERT(woke);
            }
        });

        wait_until_count(waiting, 1);
        {
            BasicLockGuard lock(mutex);
            ready = true;
            cond.signal();
        }
        waiter.join();
    }

    {
        BasicCondVar cond;
        BasicLockGuard lock(mutex);
        const std::uint64_t start = platform::monotonic_ms();
        const bool woke = cond.timed_wait_ms(mutex, 75UL);
        const std::uint64_t elapsed = platform::monotonic_ms() - start;
        TEST_ASSERT(!woke);
        TEST_ASSERT(elapsed >= 50UL);
    }

    ready = false;
    waiting.store(0);
    int released = 0;
    {
        BasicCondVar cond;
        std::vector<std::thread> waiters;
        for (int i = 0; i < 2; ++i) {
            waiters.push_back(std::thread([&]() {
                BasicLockGuard lock(mutex);
                ++waiting;
                while (!ready) {
                    const bool woke = cond.timed_wait_ms(mutex, 500UL);
                    TEST_ASSERT(woke);
                }
                ++released;
            }));
        }
        wait_until_count(waiting, 2);
        {
            BasicLockGuard lock(mutex);
            ready = true;
            cond.broadcast();
        }
        for (std::size_t i = 0; i < waiters.size(); ++i) {
            waiters[i].join();
        }
    }
    TEST_ASSERT_EQ((released), (2));
}

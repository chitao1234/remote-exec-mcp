#include "test_assert.h"

#include <atomic>
#include <cstdint>
#include <thread>
#include <vector>

#include "platform/deadline.h"
#include "platform/platform.h"

static void test_monotonic_clock_is_nondecreasing_across_threads() {
    std::atomic<bool> monotonic(true);
    std::vector<std::thread> workers;
    for (unsigned i = 0U; i < 8U; ++i) {
        workers.emplace_back([&]() {
            std::uint64_t previous = platform::monotonic_ms();
            for (unsigned sample = 0U; sample < 16384U; ++sample) {
                const std::uint64_t current = platform::monotonic_ms();
                if (current < previous)
                    monotonic.store(false);
                previous = current;
            }
        });
    }
    for (auto& worker : workers)
        worker.join();
    TEST_ASSERT(monotonic.load());
}

static void test_sleep_advances_monotonic_deadline() {
    platform::MonotonicDeadline deadline(20UL);
    platform::sleep_ms(25UL);
    TEST_ASSERT(deadline.expired());
}

int main() {
    TEST_SUITE("platform-clock");
    test_monotonic_clock_is_nondecreasing_across_threads();
    test_sleep_advances_monotonic_deadline();
}

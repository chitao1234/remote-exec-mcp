#include "test_assert.h"

#include <cstdint>
#include <thread>
#include <vector>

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

int main() {
    TEST_SUITE("platform-clock");
    test_tick_wrap_preserves_deadlines_and_elapsed_time();
    test_tick_sampling_is_monotonic_across_threads();
}

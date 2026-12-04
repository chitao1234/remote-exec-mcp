#pragma once

#include <memory>

#include "core/event_loop.h"
#include "platform/platform.h"
#include "test_assert.h"

namespace event_loop_lifecycle_test {

inline void teardown_closes_admission_before_releasing_captures() {
    struct PostOnDrop {
        PostOnDrop(EventLoop* owner, unsigned remaining, unsigned* released, unsigned* invoked)
            : loop(owner), depth(remaining), drops(released), calls(invoked) {}
        ~PostOnDrop() {
            ++*drops;
            if (depth > 1U) {
                auto next = std::make_shared<PostOnDrop>(loop, depth - 1U, drops, calls);
                loop->post([next]() { ++*next->calls; });
            }
            // Cancellation of an outstanding handle must also remain safe
            // while the timer queue is releasing its own callbacks.
            timer.cancel();
        }
        EventLoop* loop;
        unsigned depth;
        unsigned* drops;
        unsigned* calls;
        EventLoop::Timer timer;
    };
    unsigned drops = 0U, calls = 0U;
    {
        EventLoop loop;
        auto capture = std::make_shared<PostOnDrop>(&loop, 8U, &drops, &calls);
        capture->timer =
            loop.add_timer(platform::monotonic_ms() + 60000U, [](const EventLoop::TimerKey&) {});
        loop.post([capture]() {});
        capture.reset();
    }
    TEST_ASSERT(drops == 8U && calls == 0U);
}

inline void stop_preserves_late_handoffs_for_final_teardown() {
    unsigned calls = 0U;
    std::weak_ptr<unsigned> retained;
    EventLoop::Timer timer;
    {
        EventLoop loop;
        loop.stop();
        loop.run();
        auto resource = std::make_shared<unsigned>(7U);
        retained = resource;
        loop.post([resource, &calls]() { ++calls; });
        timer = loop.add_timer(0U, [resource, &calls](const EventLoop::TimerKey&) { ++calls; });
        resource.reset();
        TEST_ASSERT(!retained.expired());
        loop.run(); // A stopped one-shot loop never resumes late business work.
        TEST_ASSERT_EQ((calls), (0U));
    }
    TEST_ASSERT(retained.expired() && calls == 0U);
    TEST_ASSERT(!timer.cancel());
}

inline void run() {
    teardown_closes_admission_before_releasing_captures();
    stop_preserves_late_handoffs_for_final_teardown();
}

} // namespace event_loop_lifecycle_test

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "core/event_loop.h"
#include "platform/platform.h"
#include "test_assert.h"
#include "test_socket.h"

namespace event_loop_wake_test {

// A missing internal wake must fail the test without hanging its join. This
// independent readiness path is used only after a test has already timed out.
class Runner {
public:
    explicit Runner(bool start_immediately = true) {
        test_net::connected_pair(rescue_);
        TEST_ASSERT(loop.valid());
        TEST_ASSERT(loop.add(rescue_[0], IO_READ, [&](const SocketReadyEvents&) {
            char byte;
            TEST_ASSERT(recv_bounded(rescue_[0], &byte, 1U, 0) == 1);
            loop.stop();
        }));
        if (start_immediately)
            start();
    }
    void start() {
        TEST_ASSERT(!worker_.joinable());
        worker_ = std::thread([&]() {
            loop.run();
            exited_.store(true);
        });
    }
    ~Runner() {
        TEST_ASSERT(!worker_.joinable());
        close_socket(rescue_[0]);
        close_socket(rescue_[1]);
    }
    void rescue() { TEST_ASSERT_EQ((send_bounded(rescue_[1], "x", 1U, 0)), (1)); }
    void stop() {
        loop.stop();
        const bool normal = test_assert::wait_until_true(exited_, 2000U);
        if (!normal)
            rescue();
        worker_.join();
        TEST_ASSERT(normal);
    }
    EventLoop loop;

private:
    SOCKET rescue_[2];
    std::atomic<bool> exited_{false};
    std::thread worker_;
};

inline void self_posts_yield_and_leave_external_wakes_working() {
    Runner runner;
    std::atomic<bool> completed(false);
    unsigned count = 0U;
    std::function<void()> next;
    next = [&]() {
        if (++count == 20000U) {
            completed.store(true);
            return;
        }
        runner.loop.post(next);
    };
    runner.loop.post(next);
    const bool finished = test_assert::wait_until_true(completed, 5000U);
    if (!finished)
        runner.rescue();
    runner.stop();
    TEST_ASSERT(finished && count == 20000U);
}

inline void producers_and_timer_changes_share_the_wake() {
    Runner runner;
    struct Producer {
        std::mutex mutex;
        std::condition_variable condition;
        unsigned completed = 0U;
    };
    Producer states[4];
    std::atomic<unsigned> failed(0U), executed(0U);
    std::vector<std::thread> producers;
    std::thread timer_changes([&]() {
        for (unsigned i = 0U; i < 2048U; ++i) {
            auto timer = runner.loop.add_timer(
                platform::monotonic_ms() + 60000U,
                [](const EventLoop::TimerKey&) {}
            );
            timer.cancel();
        }
    });
    for (unsigned n = 0U; n < 4U; ++n) {
        producers.emplace_back([&, n]() {
            auto& state = states[n];
            for (unsigned i = 1U; i <= 1024U; ++i) {
                runner.loop.post([&, i]() {
                    std::lock_guard<std::mutex> lock(state.mutex);
                    state.completed = i;
                    ++executed;
                    state.condition.notify_one();
                });
                std::unique_lock<std::mutex> lock(state.mutex);
                if (!state.condition.wait_for(lock, std::chrono::seconds(3), [&]() {
                        return state.completed == i;
                    })) {
                    ++failed;
                    break;
                }
            }
        });
    }
    for (auto& producer : producers)
        producer.join();
    timer_changes.join();
    runner.stop();
    TEST_ASSERT(failed.load() == 0U && executed.load() == 4096U);
}

inline void run() {
    self_posts_yield_and_leave_external_wakes_working();
    producers_and_timer_changes_share_the_wake();
}

} // namespace event_loop_wake_test

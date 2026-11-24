#pragma once

#include <atomic>
#include <memory>
#include <utility>

#include "test_event_loop_wake.h"

namespace event_loop_dispatch_test {

inline void removed_or_disabled_registrations_skip_the_current_ready_batch() {
    for (unsigned mode = 0U; mode < 3U; ++mode) {
        event_loop_wake_test::Runner runner(false);
        SOCKET first[2], second[2];
        test_net::connected_pair(first);
        test_net::connected_pair(second);
        if (first[0] > second[0]) {
            std::swap(first[0], second[0]);
            std::swap(first[1], second[1]);
        }
        unsigned stale_calls = 0U, replacement_calls = 0U;
        std::atomic<bool> finished(false);
        TEST_ASSERT(runner.loop.add(second[0], IO_READ, [&](const SocketReadyEvents&) {
            ++stale_calls;
        }));
        TEST_ASSERT(!runner.loop.add(second[0], IO_READ, [&](const SocketReadyEvents&) {
            TEST_FAIL_MESSAGE("duplicate add replaced the original callback");
        }));
        TEST_ASSERT(runner.loop.add(first[0], IO_READ, [&](const SocketReadyEvents&) {
            char byte;
            TEST_ASSERT(recv_bounded(first[0], &byte, 1U, 0) == 1);
            runner.loop.remove(first[0]);
            if (mode == 2U) {
                TEST_ASSERT(runner.loop.set_interest(second[0], 0));
            } else {
                runner.loop.remove(second[0]);
                if (mode == 1U) {
                    TEST_ASSERT(runner.loop.add(second[0], IO_READ, [&](const SocketReadyEvents&) {
                        char received;
                        TEST_ASSERT(recv_bounded(second[0], &received, 1U, 0) == 1);
                        ++replacement_calls;
                        runner.loop.remove(second[0]);
                        finished.store(true);
                    }));
                }
            }
            if (mode != 1U)
                runner.loop.post([&]() { finished.store(true); });
        }));
        TEST_ASSERT_EQ((send_bounded(first[1], "a", 1U, 0)), (1));
        TEST_ASSERT_EQ((send_bounded(second[1], "b", 1U, 0)), (1));
        TEST_ASSERT_SOCKET_READABLE((first[0]), (3000U));
        TEST_ASSERT_SOCKET_READABLE((second[0]), (3000U));
        runner.start();
        const bool done = test_assert::wait_until_true(finished, 2000U);
        runner.stop();
        TEST_ASSERT(done && stale_calls == 0U && replacement_calls == (mode == 1U ? 1U : 0U));
        close_socket(first[0]);
        close_socket(first[1]);
        close_socket(second[0]);
        close_socket(second[1]);
    }
}

inline void posted_bursts_yield_to_native_readiness() {
    event_loop_wake_test::Runner runner(false);
    SOCKET sockets[2];
    test_net::connected_pair(sockets);
    unsigned completed = 0U, observed = 256U;
    std::atomic<bool> finished(false);
    TEST_ASSERT(runner.loop.add(sockets[0], IO_READ, [&](const SocketReadyEvents&) {
        char byte;
        TEST_ASSERT(recv_bounded(sockets[0], &byte, 1U, 0) == 1);
        observed = completed;
        runner.loop.remove(sockets[0]);
    }));
    TEST_ASSERT_EQ((send_bounded(sockets[1], "x", 1U, 0)), (1));
    TEST_ASSERT_SOCKET_READABLE((sockets[0]), (3000U));
    for (unsigned i = 0U; i < 256U; ++i) {
        runner.loop.post([&, i]() {
            TEST_ASSERT_EQ((completed), (i));
            if (++completed == 256U)
                finished.store(true);
        });
    }
    runner.start();
    const bool done = test_assert::wait_until_true(finished, 2000U);
    runner.stop();
    TEST_ASSERT(done && completed == 256U && observed > 0U && observed < completed);
    close_socket(sockets[0]);
    close_socket(sockets[1]);
}

inline void removing_a_registration_releases_its_owner_after_catalog_mutation() {
    EventLoop loop;
    SOCKET sockets[2];
    test_net::connected_pair(sockets);
    struct Owner {
        EventLoop* loop;
        SOCKET fd;
        bool* released;
        ~Owner() {
            TEST_ASSERT_EQ((loop->watched_socket_count()), (0U));
            loop->remove(fd);
            *released = true;
        }
    };
    bool released = false;
    auto owner = std::make_shared<Owner>();
    owner->loop = &loop;
    owner->fd = sockets[0];
    owner->released = &released;
    TEST_ASSERT(loop.add(sockets[0], IO_READ, [owner](const SocketReadyEvents&) {}));
    owner.reset();
    loop.remove(sockets[0]);
    TEST_ASSERT(released);
    close_socket(sockets[0]);
    close_socket(sockets[1]);
}

inline void run() {
    removed_or_disabled_registrations_skip_the_current_ready_batch();
    posted_bursts_yield_to_native_readiness();
    removing_a_registration_releases_its_owner_after_catalog_mutation();
}

} // namespace event_loop_dispatch_test

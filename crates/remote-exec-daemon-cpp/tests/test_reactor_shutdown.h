#pragma once

#include <atomic>
#include <chrono>
#include <future>
#include <stdexcept>
#include <string>
#include <thread>

#include "core/exception_message.h"
#include "runtime/reactor_server.h"
#include "test_assert.h"

namespace reactor_shutdown_test {

inline void failure_preserves_owner_cleanup_during_external_stop() {
    DaemonConfig config;
    config.target = "concurrent-shutdown";
    config.default_workdir = ".";
    config.io_threads = 2U;
    config.blocking_workers = 1U;
    ReactorServer server(config);

    std::thread::id closed_by[2];
    unsigned closes[2] = {0U, 0U};
    std::atomic<bool> failed_shard_closed(false);
    std::promise<void> failed_shard_closed_promise;
    auto failed_shard_closed_result = failed_shard_closed_promise.get_future();
    server.shard_closed_for_testing([&](std::size_t shard) {
        const auto owner = std::this_thread::get_id();
        if (closes[shard]++)
            TEST_ASSERT_EQ((closed_by[shard]), (owner));
        closed_by[shard] = owner;
        if (shard == 1U && !failed_shard_closed.exchange(true))
            failed_shard_closed_promise.set_value();
    });

    std::promise<std::thread::id> entered;
    auto entered_result = entered.get_future();
    std::promise<void> release;
    const auto resume = release.get_future().share();
    server.loop_for_testing(1U)->post([&]() {
        entered.set_value(std::this_thread::get_id());
        resume.wait();
        throw std::runtime_error("concurrent shutdown callback failure");
    });

    std::atomic<bool> returned(false);
    std::promise<void> finished;
    auto finished_result = finished.get_future();
    std::string failure;
    std::thread running([&]() {
        try {
            server.run();
        } catch (...) {
            failure = exception_message(std::current_exception());
        }
        returned.store(true);
        finished.set_value();
    });
    TEST_ASSERT_EQ((entered_result.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
    const auto failing_owner = entered_result.get();

    std::promise<void> stop_submitted;
    auto stop_result = stop_submitted.get_future();
    std::thread stopping([&]() {
        server.request_stop();
        stop_submitted.set_value();
        // The failed shard publishes this only after its owner cleanup has
        // begun. A few paced external requests then overlap join/finalize
        // without making a continuous queue/lock load on legacy schedulers.
        failed_shard_closed_result.wait();
        for (unsigned attempt = 0U; attempt < 8U && !returned.load(); ++attempt) {
            server.request_stop();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });
    TEST_ASSERT_EQ((stop_result.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
    release.set_value();
    TEST_ASSERT_EQ(
        (finished_result.wait_for(std::chrono::seconds(5))),
        (std::future_status::ready)
    );
    running.join();
    stopping.join();

    TEST_ASSERT_NE((failure.find("concurrent shutdown callback failure")), (std::string::npos));
    TEST_ASSERT(closes[0] > 0U && closes[1] > 0U);
    TEST_ASSERT_EQ((closed_by[1]), (failing_owner));
    TEST_ASSERT_NE((closed_by[0]), (closed_by[1]));
    // The same entry point remains harmless after run() has finalized loops.
    server.request_stop();
}

inline void run() {
    for (unsigned attempt = 0U; attempt < 2U; ++attempt)
        failure_preserves_owner_cleanup_during_external_stop();
}

} // namespace reactor_shutdown_test

#pragma once

#include <chrono>
#include <future>
#include <stdexcept>
#include <thread>

#include <windows.h>

#include "runtime/shutdown_wait.h"
#include "test_assert.h"

namespace console_shutdown_testing {

BOOL dispatch(DWORD event);
DWORD wait_for_request(DWORD timeout_ms);

} // namespace console_shutdown_testing

inline void test_console_shutdown_waits_for_cleanup() {
    const DWORD events[] =
        {CTRL_C_EVENT, CTRL_BREAK_EVENT, CTRL_CLOSE_EVENT, CTRL_LOGOFF_EVENT, CTRL_SHUTDOWN_EVENT};
    for (const auto event : events) {
        std::promise<BOOL> result;
        auto completed = result.get_future();
        std::thread callback;
        bool cleaned_up = false;
        bool unwound = false;
        try {
            ShutdownWait shutdown;
            TEST_ASSERT_EQ((console_shutdown_testing::dispatch(0xffffffffUL)), (FALSE));
            TEST_ASSERT_EQ((console_shutdown_testing::wait_for_request(0U)), (WAIT_TIMEOUT));
            struct Resource {
                std::future<BOOL>& completed;
                bool& cleaned_up;
                ~Resource() {
                    TEST_ASSERT_EQ(
                        (completed.wait_for(std::chrono::milliseconds(0))),
                        (std::future_status::timeout)
                    );
                    cleaned_up = true;
                }
            } resource{completed, cleaned_up};
            // Calling the real callback tests every event without sending an
            // actual console-close/logoff signal that would terminate the test.
            callback = std::thread([&result, event]() {
                result.set_value(console_shutdown_testing::dispatch(event));
            });
            TEST_ASSERT_EQ((console_shutdown_testing::wait_for_request(3000U)), (WAIT_OBJECT_0));
            TEST_ASSERT_EQ(
                (completed.wait_for(std::chrono::milliseconds(25))),
                (std::future_status::timeout)
            );
            // The same completion boundary must hold during startup/run errors.
            if (event != CTRL_C_EVENT && event != CTRL_BREAK_EVENT)
                throw std::runtime_error("exercise cleanup during unwinding");
        } catch (const std::runtime_error&) {
            unwound = true;
        }
        TEST_ASSERT(cleaned_up);
        TEST_ASSERT_EQ((unwound), ((event != CTRL_C_EVENT && event != CTRL_BREAK_EVENT)));
        TEST_ASSERT_EQ((completed.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
        TEST_ASSERT_EQ((completed.get()), (TRUE));
        callback.join();
        // A callback already dispatched when unregister runs may still enter
        // afterward. Its event handles remain valid and completion stays set.
        TEST_ASSERT_EQ((console_shutdown_testing::dispatch(event)), (TRUE));
    }

    ShutdownWait shutdown;
    shutdown.wake();
    TEST_ASSERT_EQ((console_shutdown_testing::wait_for_request(0U)), (WAIT_OBJECT_0));
    shutdown.wait();
}

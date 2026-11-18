#pragma once

#include <chrono>
#include <future>
#include <stdexcept>
#include <thread>

#include "runtime/console_shutdown.h"
#include "test_assert.h"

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
            console_shutdown_detail::Registration registration;
            TEST_ASSERT(console_shutdown_detail::handle(0xffffffffUL) == FALSE);
            TEST_ASSERT(
                WaitForSingleObject(console_shutdown_detail::state().requested.get(), 0U)
                == WAIT_TIMEOUT
            );
            struct Resource {
                std::future<BOOL>& completed;
                bool& cleaned_up;
                ~Resource() {
                    TEST_ASSERT(
                        completed.wait_for(std::chrono::milliseconds(0))
                        == std::future_status::timeout
                    );
                    cleaned_up = true;
                }
            } resource{completed, cleaned_up};
            // Calling the real callback tests every event without sending an
            // actual console-close/logoff signal that would terminate the test.
            callback = std::thread([&result, event]() {
                result.set_value(console_shutdown_detail::handle(event));
            });
            TEST_ASSERT(
                WaitForSingleObject(console_shutdown_detail::state().requested.get(), 3000U)
                == WAIT_OBJECT_0
            );
            TEST_ASSERT(
                completed.wait_for(std::chrono::milliseconds(25)) == std::future_status::timeout
            );
            // The same completion boundary must hold during startup/run errors.
            if (event != CTRL_C_EVENT && event != CTRL_BREAK_EVENT)
                throw std::runtime_error("exercise cleanup during unwinding");
        } catch (const std::runtime_error&) {
            unwound = true;
        }
        TEST_ASSERT(cleaned_up);
        TEST_ASSERT(unwound == (event != CTRL_C_EVENT && event != CTRL_BREAK_EVENT));
        TEST_ASSERT(completed.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
        TEST_ASSERT(completed.get() == TRUE);
        callback.join();
        // A callback already dispatched when unregister runs may still enter
        // afterward. Its event handles remain valid and completion stays set.
        TEST_ASSERT(console_shutdown_detail::handle(event) == TRUE);
    }

    console_shutdown_detail::Registration registration;
    console_shutdown_detail::wake();
    TEST_ASSERT(console_shutdown_detail::wait());
}

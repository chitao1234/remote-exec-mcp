#pragma once

#include <atomic>
#include <chrono>
#include <future>
#include <thread>

#include "exec/process_session.h"
#include "test_commands.h"

// Exercise the physical reader, independently of process termination or EOF.
// The command is bounded even when an assertion aborts the test process.
void test_windows_output_reader_cancel() {
    const auto root = test_fs::unique_test_root("cpp-output-cancel");
    test_fs::create_directories(root);
    for (unsigned variant = 0U; variant < 3U; ++variant) {
        const bool tty = variant == 2U;
        if (tty && !process_session_supports_pty())
            continue;
        set_windows_missing_pipe_eof_for_test(variant == 1U);
        const auto process = ProcessSession::launch(
            test_commands::delay_command(10000U),
            root.string(),
            "cmd.exe",
            "",
            false,
            tty,
            1000U
        );
        set_windows_missing_pipe_eof_for_test(false);
        const auto entered = std::make_shared<std::promise<void>>();
        auto entering = entered->get_future();
        const auto done = std::make_shared<std::promise<void>>();
        auto completed = done->get_future();
        std::atomic<bool> cancelled(false);
        std::thread reader([&]() {
            std::string carry;
            bool eof = false;
            entered->set_value();
            // A tty may supply a setup/banner chunk before becoming quiet.
            while (!eof) {
                process->read_output(true, &eof, &carry);
                // The cancelling owner sets a separate fact; cancellation is
                // not converted into a source EOF/terminal by this test.
                if (cancelled.load())
                    break;
            }
            done->set_value();
        });
        TEST_ASSERT(entering.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
        TEST_ASSERT(
            completed.wait_for(std::chrono::milliseconds(100)) == std::future_status::timeout
        );
        int code = 0, signal = 0;
        TEST_ASSERT(!process->has_exited(&code, &signal));
        cancelled.store(true);
        process->cancel_output();
        TEST_ASSERT(completed.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
        reader.join();
        TEST_ASSERT(!process->has_exited(&code, &signal));
        process->terminate();
    }
    test_fs::remove_all(root);
}

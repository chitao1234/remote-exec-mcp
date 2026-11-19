#pragma once

#include <atomic>
#include <chrono>
#include <future>
#include <thread>

#include "exec/process_session.h"
#include "platform/win32_scoped.h"
#include "test_commands.h"

inline int run_windows_output_cancel_worker() {
    std::printf("WORKER-READY:%lu\n", static_cast<unsigned long>(GetCurrentProcessId()));
    std::fflush(stdout);
    Sleep(10000U);
    return 0;
}

// Exercise the physical reader, independently of process termination or EOF.
// The command is bounded even when an assertion aborts the test process.
void test_windows_output_reader_cancel() {
    const auto root = test_fs::unique_test_root("cpp-output-cancel");
    test_fs::create_directories(root);
    for (unsigned variant = 0U; variant < 3U; ++variant) {
        const bool tty = variant == 2U;
        if (tty && !process_session_supports_pty())
            continue;
        const auto workdir = root / std::to_string(variant);
        test_fs::create_directories(workdir);
        set_windows_missing_pipe_eof_for_test(variant == 1U);
        const auto process = ProcessSession::launch(
            test_commands::quote_shell_path(test_commands::executable_path())
                + " --exec-cancel-worker",
            workdir.string(),
            platform::resolve_default_shell(""),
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
        std::atomic<DWORD> child_pid(0U);
        std::thread reader([&]() {
            std::string carry;
            std::string output;
            bool eof = false;
            // A tty may supply a setup/banner chunk before becoming quiet.
            while (!eof) {
                output += process->read_output(true, &eof, &carry);
                if (!child_pid.load()) {
                    const auto marker = output.find("WORKER-READY:");
                    if (marker != std::string::npos
                        && output.find('\n', marker) != std::string::npos) {
                        child_pid.store(
                            static_cast<DWORD>(std::strtoul(
                                output.c_str() + marker + sizeof("WORKER-READY:") - 1U,
                                nullptr,
                                10
                            ))
                        );
                        entered->set_value();
                    }
                }
                // The cancelling owner sets a separate fact; cancellation is
                // not converted into a source EOF/terminal by this test.
                if (cancelled.load())
                    break;
            }
            done->set_value();
        });
        TEST_ASSERT(entering.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
        UniqueHandle child(OpenProcess(SYNCHRONIZE, FALSE, child_pid.load()));
        TEST_ASSERT(child.valid());
        TEST_ASSERT(WaitForSingleObject(child.get(), 0U) == WAIT_TIMEOUT);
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
        TEST_ASSERT(process->has_exited(&code, &signal));
        TEST_ASSERT(WaitForSingleObject(child.get(), 0U) == WAIT_OBJECT_0);
        // Repeated retirement must remain harmless after the same handles
        // already prove process exit. Removal checks the actual cwd lifetime.
        process->terminate();
        test_fs::remove_all(workdir);
    }
    test_fs::remove_all(root);
}

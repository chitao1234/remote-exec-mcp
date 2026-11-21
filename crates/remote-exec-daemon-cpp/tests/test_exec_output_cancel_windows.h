#pragma once

#include <atomic>
#include <chrono>
#include <future>
#include <thread>

#include "exec/process_session.h"
#include "platform/win32_pipe_reader.h"
#include "platform/win32_scoped.h"
#include "test_commands.h"

inline int run_windows_output_cancel_worker() {
    std::printf("WORKER-READY:%lu\n", static_cast<unsigned long>(GetCurrentProcessId()));
    std::fflush(stdout);
    Sleep(10000U);
    return 0;
}

inline void test_windows_native_pipe_cancel() {
    using remote_exec_win32::CancellablePipeReader;
    auto cancellation = remote_exec_win32::PipeCancellation::available();
    if (!cancellation.cancel_native)
        return;                       // Win9x has no native NT I/O backend.
    cancellation.cancel_io = nullptr; // Exercise the NT31 path on newer hosts too.
    for (unsigned variant = 0U; variant < 3U; ++variant) {
        const std::string name = "\\\\.\\pipe\\remote-exec-cancel-"
                                 + std::to_string(GetCurrentProcessId()) + "-"
                                 + std::to_string(variant);
        UniqueHandle pipe(CreateNamedPipeA(
            name.c_str(),
            PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_BYTE | PIPE_WAIT,
            1U,
            4096U,
            4096U,
            0U,
            nullptr
        ));
        TEST_ASSERT(pipe.valid());
        UniqueHandle writer(CreateFileA(
            name.c_str(),
            GENERIC_WRITE,
            0U,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr
        ));
        TEST_ASSERT(writer.valid());
        const BOOL connected = ConnectNamedPipe(pipe.get(), nullptr);
        TEST_ASSERT(connected || GetLastError() == ERROR_PIPE_CONNECTED);
        CancellablePipeReader reader(cancellation);
        if (variant == 0U) {
            // Cancellation is signaled by a different thread, but the thread
            // which submitted ReadFile must execute native cancellation.
            std::promise<void> submitted;
            std::promise<std::string> done;
            auto ready = submitted.get_future();
            auto result = done.get_future();
            std::thread worker([&]() {
                try {
                    bool eof = false;
                    TEST_ASSERT(reader.read(pipe.get(), 0U, &eof).empty());
                    TEST_ASSERT(!eof);
                    submitted.set_value();
                    auto bytes = reader.read(pipe.get(), INFINITE, &eof);
                    TEST_ASSERT(!eof);
                    done.set_value(std::move(bytes));
                } catch (...) {
                    done.set_exception(std::current_exception());
                }
            });
            TEST_ASSERT(ready.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
            reader.cancel();
            TEST_ASSERT(result.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
            TEST_ASSERT(result.get().empty());
            worker.join();
            // The writer remained open throughout cancellation; no process
            // termination or pipe EOF was needed to release the actual read.
            DWORD available = 0U;
            TEST_ASSERT(PeekNamedPipe(pipe.get(), nullptr, 0U, nullptr, &available, nullptr));
        } else if (variant == 1U) {
            bool eof = false;
            TEST_ASSERT(reader.read(pipe.get(), 0U, &eof).empty());
            const char data[] = "completed-before-cancel";
            DWORD written = 0U;
            TEST_ASSERT(WriteFile(writer.get(), data, sizeof(data) - 1U, &written, nullptr));
            TEST_ASSERT(written == sizeof(data) - 1U);
            TEST_ASSERT(
                WaitForSingleObject(reader.completion_event_for_test(), 3000U) == WAIT_OBJECT_0
            );
            reader.cancel();
            TEST_ASSERT(reader.read(pipe.get(), INFINITE, &eof) == data);
            TEST_ASSERT(!eof);
        } else {
            reader.cancel();
            bool eof = false;
            TEST_ASSERT(reader.read(pipe.get(), INFINITE, &eof).empty());
            TEST_ASSERT(!eof);
        }
        reader.finish(pipe.get());
    }
}

// Exercise the physical reader, independently of process termination or EOF.
// The command is bounded even when an assertion aborts the test process.
inline void test_windows_output_reader_cancel() {
    test_windows_native_pipe_cancel();
    const auto root = test_fs::unique_test_root("cpp-output-cancel");
    test_fs::create_directories(root);
    for (unsigned variant = 0U; variant < 3U; ++variant) {
        const bool tty = variant == 2U;
        if (tty && !process_session_supports_pty())
            continue;
        const auto workdir = root / std::to_string(variant);
        test_fs::create_directories(workdir);
        set_windows_missing_pipe_eof_for_test(variant == 1U);
        // Own the sleeping writer itself. A shell-launched grandchild would
        // make this I/O cancellation test depend on Toolhelp tree discovery,
        // which is unavailable on NT 3.x and NT 4.
        const auto process = ProcessSession::launch(
            "--exec-cancel-worker",
            workdir.string(),
            test_commands::executable_path().string(),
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

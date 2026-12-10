#pragma once

#include <atomic>
#include <chrono>
#include <future>
#include <thread>

#include "../src/exec/win32_pipe_io.h"
#include "core/blocking_pool.h"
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
            TEST_ASSERT_EQ((ready.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
            reader.cancel();
            TEST_ASSERT_EQ((result.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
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
            TEST_ASSERT_EQ((written), (sizeof(data) - 1U));
            TEST_ASSERT_EQ(
                (WaitForSingleObject(reader.completion_event_for_test(), 3000U)),
                (WAIT_OBJECT_0)
            );
            reader.cancel();
            TEST_ASSERT_EQ((reader.read(pipe.get(), INFINITE, &eof)), (data));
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

inline void test_windows_stdin_pipe_cancel() {
    const auto available_cancellation = remote_exec_win32::PipeCancellation::available();
    if (!available_cancellation.supported())
        return;
    const auto open_pipe = [](const std::string& suffix) {
        const auto name = "\\\\.\\pipe\\remote-exec-input-test-"
                          + std::to_string(GetCurrentProcessId()) + "-" + suffix;
        UniqueHandle reader(CreateNamedPipeA(
            name.c_str(),
            PIPE_ACCESS_INBOUND,
            PIPE_TYPE_BYTE | PIPE_WAIT,
            1U,
            4096U,
            4096U,
            0U,
            nullptr
        ));
        TEST_ASSERT(reader.valid());
        UniqueHandle writer(CreateFileA(
            name.c_str(),
            GENERIC_WRITE,
            0U,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED,
            nullptr
        ));
        TEST_ASSERT(writer.valid());
        const BOOL connected = ConnectNamedPipe(reader.get(), nullptr);
        TEST_ASSERT(connected || GetLastError() == ERROR_PIPE_CONNECTED);
        return std::make_pair(std::move(reader), std::move(writer));
    };

    BlockingPool pool(1U, 2U);
    for (bool use_native : {false, true}) {
        auto cancellation = available_cancellation;
        if (use_native) {
            if (!cancellation.cancel_native)
                continue;
            cancellation.cancel_io = nullptr;
        }
        auto blocked = open_pipe("blocked");
        UniqueHandle cancel(CreateEvent(nullptr, TRUE, FALSE, nullptr));
        TEST_ASSERT(cancel.valid());
        std::promise<bool> done;
        auto completed = done.get_future();
        TEST_ASSERT(pool.post([&]() {
            try {
                write_cancellable_pipe(
                    blocked.second.get(),
                    cancel.get(),
                    std::string(1024U * 1024U, 'x'),
                    cancellation
                );
                done.set_value(false);
            } catch (const ProcessStdinWriteTimeoutError&) {
                done.set_value(true);
            } catch (...) {
                done.set_exception(std::current_exception());
            }
        }));
        // Wait for the write to reach the pipe without consuming any bytes.
        platform::MonotonicDeadline deadline(3000U);
        DWORD pending = 0U;
        do {
            TEST_ASSERT(
                PeekNamedPipe(blocked.first.get(), nullptr, 0U, nullptr, &pending, nullptr)
            );
            if (pending)
                break;
            Sleep(1U);
        } while (!deadline.expired());
        TEST_ASSERT(pending != 0U);
        TEST_ASSERT_EQ(
            (completed.wait_for(std::chrono::milliseconds(1))),
            (std::future_status::timeout)
        );
        TEST_ASSERT(SetEvent(cancel.get()));
        TEST_ASSERT_FUTURE_READY(completed, std::chrono::seconds(3));
        TEST_ASSERT(completed.get());

        // The reader stayed open throughout cancellation. A fresh pipe can
        // now be written by the same worker, without waiting for process exit.
        auto fresh = open_pipe("next");
        TEST_ASSERT(ResetEvent(cancel.get()));
        std::promise<void> next;
        auto next_done = next.get_future();
        TEST_ASSERT(pool.post([&]() {
            try {
                write_cancellable_pipe(fresh.second.get(), cancel.get(), "next", cancellation);
                next.set_value();
            } catch (...) {
                next.set_exception(std::current_exception());
            }
        }));
        TEST_ASSERT_FUTURE_READY(next_done, std::chrono::seconds(3));
        next_done.get();
        char bytes[4];
        DWORD read = 0U;
        TEST_ASSERT(ReadFile(fresh.first.get(), bytes, sizeof(bytes), &read, nullptr));
        TEST_ASSERT_EQ((std::string(bytes, read)), ("next"));
    }
}

// The reader alone owns OVERLAPPED settlement and the final byte cutoff. Keep
// the writer alive, and add later data after selection, so EOF cannot disguise
// either a missed tail or a cutoff that grows with continued output.
inline void test_windows_native_pipe_finish() {
    using remote_exec_win32::CancellablePipeReader;
    auto cancellation = remote_exec_win32::PipeCancellation::available();
    if (!cancellation.cancel_native)
        return;
    cancellation.cancel_io = nullptr;
    for (unsigned variant = 0U; variant < 6U; ++variant) {
        const auto name = "\\\\.\\pipe\\remote-exec-finish-" + std::to_string(GetCurrentProcessId())
                          + "-" + std::to_string(variant);
        UniqueHandle pipe(CreateNamedPipeA(
            name.c_str(),
            PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_BYTE | PIPE_WAIT,
            1U,
            65536U,
            65536U,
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
        TEST_ASSERT(
            ConnectNamedPipe(pipe.get(), nullptr) || GetLastError() == ERROR_PIPE_CONNECTED
        );
        CancellablePipeReader reader(cancellation);
        std::string expected;
        for (unsigned block = 0U; block < 3U; ++block)
            expected += std::string(16384U, static_cast<char>('a' + block));
        bool eof = false;
        if (variant == 1U || variant == 5U) {
            TEST_ASSERT(reader.read(pipe.get(), 0U, &eof).empty());
            TEST_ASSERT(!eof); // A native read is pending before finish.
        }
        if (variant != 3U) {
            // Whole read-sized records make the later-write cutoff exact on
            // both old and current NPFS. Variant 5 deliberately uses one large
            // record: NT31 reports its full size even after partial consumption.
            const auto block = variant == 5U ? expected.size() : 16384U;
            for (std::size_t offset = 0U; offset < expected.size(); offset += block) {
                DWORD written = 0U;
                TEST_ASSERT(
                    WriteFile(writer.get(), expected.data() + offset, block, &written, nullptr)
                );
                TEST_ASSERT_EQ((written), (block));
            }
        } else {
            expected.clear(); // An inherited, quiet writer must not delay finish.
        }
        std::string captured;
        if (variant == 2U)
            captured = reader.read(pipe.get(), INFINITE, &eof);
        reader.request_finish();
        captured += reader.read(pipe.get(), INFINITE, &eof);
        if (variant == 4U) {
            TEST_ASSERT(!captured.empty() && !eof);
            reader.cancel();
            reader.request_finish(); // Abandonment cannot be downgraded.
            TEST_ASSERT(reader.read(pipe.get(), INFINITE, &eof).empty());
            DWORD remaining = 0U;
            TEST_ASSERT(PeekNamedPipe(pipe.get(), nullptr, 0U, nullptr, &remaining, nullptr));
            TEST_ASSERT_EQ((remaining), (expected.size() - captured.size()));
            reader.finish(pipe.get());
            continue;
        }
        if (variant != 3U && variant != 5U) {
            const std::string late = "new-data-after-the-cutoff";
            DWORD written = 0U;
            TEST_ASSERT(WriteFile(writer.get(), late.data(), late.size(), &written, nullptr));
            TEST_ASSERT_EQ((written), (late.size()));
        }
        for (unsigned batch = 0U; !eof && batch < 8U; ++batch)
            captured += reader.read(pipe.get(), 100U, &eof);
        TEST_ASSERT(eof);
        TEST_ASSERT_EQ((captured), (expected));
        if (variant != 3U && variant != 5U) {
            DWORD remaining = 0U;
            TEST_ASSERT(PeekNamedPipe(pipe.get(), nullptr, 0U, nullptr, &remaining, nullptr));
            TEST_ASSERT_EQ((remaining), (std::string("new-data-after-the-cutoff").size()));
        }
        reader.finish(pipe.get());
    }
    {
        CancellablePipeReader reader(cancellation);
        reader.request_finish();
        bool eof = false;
        bool failed = false;
        try {
            (void)reader.read(INVALID_HANDLE_VALUE, INFINITE, &eof);
        } catch (const std::exception& error) {
            failed = std::string(error.what()).find("PeekNamedPipe") != std::string::npos;
        }
        TEST_ASSERT(failed);
    }
}

inline void test_windows_sync_pipe_finish() {
    // This path runs on Win9x too: no named-pipe server, overlapped operation
    // or NT cancellation API is required for finite anonymous-pipe finish.
    for (const bool pre_read : {false, true}) {
        HANDLE read = nullptr, write = nullptr;
        TEST_ASSERT(CreatePipe(&read, &write, nullptr, 4096U));
        UniqueHandle pipe(read), writer(write);
        remote_exec_win32::CancellablePipeReader reader;
        DWORD written = 0U;
        TEST_ASSERT(WriteFile(writer.get(), "BEFORE", 6U, &written, nullptr));
        TEST_ASSERT_EQ((written), (6U));
        bool eof = false;
        std::string captured;
        if (pre_read) {
            captured = reader.read_available(pipe.get(), &eof);
            TEST_ASSERT(!eof);
        }
        reader.request_finish();
        captured += reader.read_available(pipe.get(), &eof);
        TEST_ASSERT(eof && captured == "BEFORE");
        TEST_ASSERT(WriteFile(writer.get(), "LATE", 4U, &written, nullptr));
        TEST_ASSERT_EQ((written), (4U));
        TEST_ASSERT(reader.read_available(pipe.get(), &eof).empty());
        TEST_ASSERT(eof);
        DWORD available = 0U;
        TEST_ASSERT(PeekNamedPipe(pipe.get(), nullptr, 0U, nullptr, &available, nullptr));
        TEST_ASSERT_EQ((available), (4U));
        reader.finish(pipe.get());
    }
}

// Exercise the physical reader, independently of process termination or EOF.
// The command is bounded even when an assertion aborts the test process.
inline void test_windows_output_reader_cancel() {
    test_windows_sync_pipe_finish();
    test_windows_native_pipe_cancel();
    test_windows_native_pipe_finish();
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
            tty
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
        TEST_ASSERT_EQ((entering.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
        UniqueHandle child(OpenProcess(SYNCHRONIZE, FALSE, child_pid.load()));
        TEST_ASSERT(child.valid());
        TEST_ASSERT_EQ((WaitForSingleObject(child.get(), 0U)), (WAIT_TIMEOUT));
        TEST_ASSERT_EQ(
            (completed.wait_for(std::chrono::milliseconds(100))),
            (std::future_status::timeout)
        );
        int code = 0, signal = 0;
        TEST_ASSERT(!process->has_exited(&code, &signal));
        cancelled.store(true);
        process->cancel_output();
        TEST_ASSERT_EQ((completed.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
        reader.join();
        TEST_ASSERT(!process->has_exited(&code, &signal));
        process->terminate();
        TEST_ASSERT(process->has_exited(&code, &signal));
        TEST_ASSERT_EQ((WaitForSingleObject(child.get(), 0U)), (WAIT_OBJECT_0));
        // Repeated retirement must remain harmless after the same handles
        // already prove process exit. Removal checks the actual cwd lifetime.
        process->terminate();
        test_fs::remove_all(workdir);
    }
    test_fs::remove_all(root);
}

#pragma once
#include "platform/platform_macro.h"

#include <chrono>
#include <condition_variable>
#include <mutex>

#include <atomic>
#include <future>
#include <thread>

#include "exec/process_session.h"
#include "mux/mux_ownership.h"
#include "platform/deadline.h"
#include "test_mux_peer.h"

#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
#include "platform/posix_fd.h"
#include <sys/ioctl.h>
#include <unistd.h>
#endif

namespace test_exec_finite_tail {

struct Output {
    explicit Output(bool pre_read) : pre_read(pre_read), finish(finished.get_future()) {
        for (unsigned block = 0U; block < 20U; ++block)
            expected += std::string(32768U, static_cast<char>('a' + block));
    }
    const bool pre_read;
    std::string expected;
    std::mutex mutex;
    std::condition_variable changed;
    bool finishing = false;
    bool abandoned = false;
    std::size_t offset = 0U;
    std::size_t remaining = 0U;
    unsigned reads = 0U;
    std::promise<void> finished;
    std::future<void> finish;
    std::atomic<unsigned> terminations{0U};
};

// Exercise the actual service, finite finish, serial replay and terminal owners.
// Each physical read is much smaller than the tail. A replay gate holds the
// old accepted batch past grace; neither terminal nor cleanup may overtake it.
class Process : public ProcessSession {
public:
    explicit Process(std::shared_ptr<Output> output) : output_(std::move(output)) {
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
        int descriptors[2];
        TEST_ASSERT_EQ((pipe(descriptors)), (0));
        read_.reset(descriptors[0]);
        write_.reset(descriptors[1]);
        if (output_->pre_read)
            readable();
#endif
    }
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    void write_stdin(const std::string&) override {}
#endif
    void resize_pty(unsigned short, unsigned short) override {}
    std::string flush_carry(std::string*) override { return {}; }
    bool has_exited(int* code, int* signal) override {
        *code = 17;
        *signal = 0;
        return true;
    }
    void wait_for_exit(int* code, int* signal) override {
        std::unique_lock<std::mutex> lock(output_->mutex);
        platform::MonotonicDeadline deadline(3000U);
        while (output_->pre_read && !output_->offset && !deadline.expired())
            output_->changed.wait_for(lock, std::chrono::milliseconds(deadline.remaining_ms()));
        TEST_ASSERT(!output_->pre_read || output_->offset);
        (void)has_exited(code, signal);
    }
    unsigned long post_exit_drain_ms() const override { return 10U; }
    void finish_output() override {
        std::lock_guard<std::mutex> lock(output_->mutex);
        TEST_ASSERT(!output_->finishing);
        output_->finishing = true;
        output_->remaining = output_->expected.size() - output_->offset;
        output_->finished.set_value();
        output_->changed.notify_all();
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
        if (!output_->pre_read)
            readable();
#endif
    }
    std::string read_output(bool, bool* eof, std::string*) override {
        std::unique_lock<std::mutex> lock(output_->mutex);
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
        platform::MonotonicDeadline deadline(3000U);
        while (!output_->pre_read && !output_->finishing && !output_->abandoned
               && !deadline.expired())
            output_->changed.wait_for(lock, std::chrono::milliseconds(deadline.remaining_ms()));
        TEST_ASSERT(output_->pre_read || output_->finishing || output_->abandoned);
#endif
        *eof = output_->abandoned;
        if (*eof)
            return {};
        ++output_->reads;
        const auto available =
            output_->finishing ? output_->remaining : output_->expected.size() - output_->offset;
        const auto count = std::min<std::size_t>(32768U, available);
        auto bytes = output_->expected.substr(output_->offset, count);
        output_->offset += count;
        output_->changed.notify_all();
        if (output_->finishing) {
            output_->remaining -= count;
            *eof = output_->remaining == 0U;
        }
        return bytes;
    }
    void cancel_output() override {
        std::lock_guard<std::mutex> lock(output_->mutex);
        output_->abandoned = true;
        output_->changed.notify_all();
    }
    void terminate() override {
        ++output_->terminations;
        cancel_output();
    }
    void close_io() override {
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
        read_.reset();
        write_.reset();
#endif
    }
    int output_fd() const override {
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
        return read_.get();
#elif defined(REMOTE_EXEC_CPP_PLATFORM_WIN32)
        return -1;
#endif
    }

private:
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
    void readable() {
        const char marker = 'r';
        TEST_ASSERT_EQ((write(write_.get(), &marker, 1U)), (1));
    }
    posix_fd::UniqueFd read_;
    posix_fd::UniqueFd write_;
#endif
    std::shared_ptr<Output> output_;
};

#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
inline void run_native_posix(const test_fs::path& root) {
    for (const bool tty : {false, true}) {
        if (tty && !process_session_supports_pty())
            continue;
        const auto gate_name = tty ? "late-pty-writer" : "late-pipe-writer";
        const auto gate = root / gate_name;
        const auto wait = "while [ ! -f " + test_fs::name_string(gate_name)
                          + " ]; do sleep 0.01; done; printf LATE";
        const auto command = tty ? "printf BEFORE; " + wait : "printf BEFORE; (" + wait + ") &";
        const auto process =
            ProcessSession::launch(command, root.string(), "/bin/sh", "", false, tty, 1000U);
        int code = 1, signal = 0;
        if (!tty) {
            process->wait_for_exit(&code, &signal);
            TEST_ASSERT(code == 0 && signal == 0);
        }
        auto deadline = platform::monotonic_ms() + 3000U;
        int available = 0;
        while (platform::monotonic_ms() < deadline) {
            TEST_ASSERT_EQ((ioctl(process->output_fd(), FIONREAD, &available)), (0));
            if (available == 6)
                break;
            platform::sleep_ms(1U);
        }
        TEST_ASSERT_EQ((available), (6));
        // No native read has run. For pipes the root has exited while its
        // descendant holds the writer; for PTYs the root is the gated writer.
        // Select BEFORE, then let that writer append LATE and exit.
        process->finish_output();
        test_fs::write_file_bytes(gate, "go");
        deadline = platform::monotonic_ms() + 3000U;
        while (platform::monotonic_ms() < deadline) {
            TEST_ASSERT_EQ((ioctl(process->output_fd(), FIONREAD, &available)), (0));
            if (available == 10)
                break;
            platform::sleep_ms(1U);
        }
        TEST_ASSERT_EQ((available), (10));
        bool eof = false;
        std::string carry;
        auto captured = process->read_output(false, &eof, &carry);
        TEST_ASSERT(eof);
        captured += process->flush_carry(&carry);
        TEST_ASSERT_EQ((captured), ("BEFORE"));
        TEST_ASSERT_EQ((ioctl(process->output_fd(), FIONREAD, &available)), (0));
        TEST_ASSERT_EQ((available), (4));
        if (tty) {
            process->wait_for_exit(&code, &signal);
            TEST_ASSERT(code == 0 && signal == 0);
        }
        process->close_io();
    }
}
#endif

inline void run() {
    using namespace test_mux_peer;
    const auto root = test_fs::unique_test_root("cpp-finite-output-tail");
    test_fs::create_directories(root);
    for (const bool pre_read : {false, true}) {
        DaemonConfig config;
        config.default_workdir = root.string();
        config.exec_replay.storage = ExecReplayStorage::Memory;
        AppMetadata metadata;
        metadata.default_shell = platform::resolve_default_shell("");
        metadata.capabilities = detect_daemon_capabilities(config);
        PathResolutionContext paths(config.default_workdir, config.windows_posix_root, nullptr);
        ExecRequestContext context(paths, metadata.capabilities, metadata.default_shell, false);
        EventLoop loop;
        BlockingPool pool(1U, 8U);
        ExecService exec(
            context,
            "finite-tail",
            "instance",
            1000U,
            1U,
            true,
            &loop,
            &pool,
            config.exec_replay,
            "finite-tail-daemon"
        );
        const auto output = std::make_shared<Output>(pre_read);
        exec.process_for_testing = [output]() {
            return std::unique_ptr<ProcessSession>(new Process(output));
        };
        const auto release = std::make_shared<std::promise<void>>();
        const auto released = release->get_future().share();
        const auto entered = std::make_shared<std::promise<void>>();
        auto blocked = entered->get_future();
        exec.spawned_for_testing = [entered, released](const std::shared_ptr<ExecReplayLog>& log) {
            log->enqueue_io(
                [entered, released]() {
                    entered->set_value();
                    released.wait();
                },
                [](std::exception_ptr error) { TEST_ASSERT(!error); }
            );
        };
        std::thread owner([&]() { loop.run(); });
        const auto broker = std::make_shared<MuxBrokerOwner>("finite-tail-owner");
        const auto started = std::make_shared<std::promise<ExecRpcOutcome>>();
        auto ready = started->get_future();
        remote_exec::wire::ExecStartRequest request;
        request.cmd = "ignored-by-test-backend";
        const auto interest = exec.start_async(
            remote_exec::wire::ExecOpen::start(std::move(request)),
            test_mux_peer::connection_lease(broker),
            [started](const ExecRpcOutcome& result) { started->set_value(result); }
        );
        TEST_ASSERT_EQ((ready.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
        const auto opened = ready.get();
        TEST_ASSERT(!opened.has_error);
        TEST_ASSERT_EQ((blocked.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
        TEST_ASSERT_EQ(
            (output->finish.wait_for(std::chrono::seconds(3))),
            (std::future_status::ready)
        );
        const auto log = exec.find_output(opened.response.daemon_session_id);
        TEST_ASSERT(log && !log->terminal());
        // The source must retain ownership while its accepted output is stalled.
        // In the pre-read case no second physical read can run before acceptance.
        {
            std::lock_guard<std::mutex> lock(output->mutex);
            TEST_ASSERT(output->reads <= 1U);
        }
        release->set_value();
        const auto deadline = platform::monotonic_ms() + 3000U;
        while (!log->terminal() && platform::monotonic_ms() < deadline)
            platform::sleep_ms(1U);
        const auto terminal = log->terminal();
        TEST_ASSERT(terminal && terminal->outcome.as_exited());
        TEST_ASSERT_EQ((*terminal->outcome.as_exited()->as_code()), (17));
        TEST_ASSERT_EQ((terminal->final_offset), (output->expected.size()));
        TEST_ASSERT_EQ((log->read(0U, output->expected.size()).bytes), (output->expected));
        TEST_ASSERT_EQ((output->terminations.load()), (0U));
        on_loop(loop, [&]() { loop.stop(); });
        owner.join();
        exec.cancel_all();
    }
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
    run_native_posix(root);
#endif
    test_fs::remove_all(root);
}

} // namespace test_exec_finite_tail

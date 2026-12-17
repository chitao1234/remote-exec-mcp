#pragma once
#include "platform/platform_macro.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <future>
#include <thread>
#include <unistd.h>

#include "exec/process_session.h"
#include "mux/mux_ownership.h"
#include "platform/posix_fd.h"
#include "test_mux_peer.h"

namespace test_exec_output_drain {

struct Output {
    posix_fd::UniqueFd writer;
    std::function<void(const ProcessExitResult&)> exit;
    std::promise<void> stop_handled;
    std::promise<void> captured;
    std::promise<void> closed;
};

// Hold the accepted replay batch while the exit timer closes the native
// reader. The terminal still has to wait for the batch to reach replay.
class Process : public ProcessSession {
public:
    Process(std::shared_ptr<Output> output, bool fail_stop)
        : output_(std::move(output)), fail_stop_(fail_stop) {
        int descriptors[2];
        TEST_ASSERT_EQ((pipe(descriptors)), (0));
        read_.reset(descriptors[0]);
        output_->writer.reset(descriptors[1]);
        TEST_ASSERT(posix_fd::set_nonblocking(read_.get()));
    }
    void resize_pty(unsigned short, unsigned short) override {}
    std::string flush_carry(std::string*) override { return {}; }
    bool has_exited(int*, int*) override {
        throw std::logic_error("the fake process reports exit through its observer");
    }
    void wait_for_exit(int*, int*) override {
        throw std::logic_error("the fake process reports exit through its observer");
    }
    bool observe_exit(const std::function<void(const ProcessExitResult&)>& observer) override {
        output_->exit = observer;
        return true;
    }
    unsigned long post_exit_drain_ms() const override { return 10U; }
    std::string read_output(bool, bool* eof, std::string*) override {
        TEST_ASSERT(read_.valid());
        char marker = 0;
        *eof = false;
        const auto count = posix_fd::read_retry(read_.get(), &marker, 1U);
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            // Cleanup requests a drain on the owner loop after terminate returns.
            if (stop_failed_.load() && !stop_handled_) {
                stop_handled_ = true;
                output_->stop_handled.set_value();
            }
            return {};
        }
        TEST_ASSERT_EQ((count), (1));
        TEST_ASSERT_EQ((marker), ('r'));
        output_->captured.set_value();
        return "accepted output";
    }
    void cancel_output() override { close_io(); }
    void terminate() override {
        if (fail_stop_) {
            stop_failed_.store(true);
            throw std::runtime_error("injected signal failure");
        }
    }
    void close_io() override {
        if (read_.valid()) {
            read_.reset();
            output_->closed.set_value();
        }
    }
    int output_fd() const override { return read_.get(); }

private:
    posix_fd::UniqueFd read_;
    std::shared_ptr<Output> output_;
    const bool fail_stop_;
    std::atomic<bool> stop_failed_{false};
    bool stop_handled_ = false;
};

enum class StopTest { NoStop, PreserveOutput, Abandon };

inline void verify_drain(StopTest stop_test) {
    using namespace test_mux_peer;
    const auto root = test_fs::unique_test_root("cpp-output-drain");
    test_fs::create_directories(root);
    {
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
            "output-drain",
            "instance",
            1000U,
            1U,
            true,
            &loop,
            &pool,
            config.exec_replay,
            "output-drain-daemon"
        );
        const auto output = std::make_shared<Output>();
        auto captured = output->captured.get_future();
        auto closed = output->closed.get_future();
        auto stop_handled = output->stop_handled.get_future();
        exec.process_for_testing = [output, stop_test]() {
            return std::unique_ptr<ProcessSession>(
                new Process(output, stop_test != StopTest::NoStop)
            );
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
        const auto broker = std::make_shared<MuxBrokerOwner>("output-drain-owner");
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
        const auto& id = opened.response.daemon_session_id;
        const auto log = exec.find_output(id);
        TEST_ASSERT(log);
        if (stop_test != StopTest::NoStop) {
            std::promise<void> stopped;
            auto stop_reply = stopped.get_future();
            exec.stop_async(
                id,
                test_mux_peer::connection_lease(broker),
                remote_exec::wire::ExecCloseCause::Cancelled,
                [&stopped](const ExecRpcOutcome& result) {
                    TEST_ASSERT(!result.has_error);
                    stopped.set_value();
                }
            );
            TEST_ASSERT_EQ(
                (stop_reply.wait_for(std::chrono::seconds(3))),
                (std::future_status::ready)
            );
            TEST_ASSERT_EQ(
                (stop_handled.wait_for(std::chrono::seconds(3))),
                (std::future_status::ready)
            );
            TEST_ASSERT(!exec.process_exited_for_testing(id));
            TEST_ASSERT(!log->terminal());
        }
        if (stop_test == StopTest::Abandon) {
            release->set_value();
            std::promise<ExecRpcOutcome> abandoned;
            auto reply = abandoned.get_future();
            exec.release_async(
                id,
                test_mux_peer::connection_lease(broker),
                remote_exec::wire::ExecReleaseMode::abandon(
                    remote_exec::wire::ExecCloseCause::Abandoned
                ),
                [&abandoned](const ExecRpcOutcome& result) { abandoned.set_value(result); }
            );
            TEST_ASSERT_EQ((reply.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
            TEST_ASSERT(!reply.get().has_error);
            TEST_ASSERT(!exec.find_output(id));
            TEST_ASSERT(log->discarded() && !log->terminal());
            TEST_ASSERT_EQ((closed.wait_for(std::chrono::seconds(0))), (std::future_status::ready));
        } else {
            const char marker = 'r';
            TEST_ASSERT_EQ((posix_fd::write_retry(output->writer.get(), &marker, 1U)), (1));
            TEST_ASSERT_EQ(
                (captured.wait_for(std::chrono::seconds(3))),
                (std::future_status::ready)
            );
            ProcessExitResult result;
            result.exit_code = 17;
            output->exit(result);
            TEST_ASSERT_EQ((closed.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
            TEST_ASSERT(!log->terminal());
            release->set_value();
            const auto deadline = platform::monotonic_ms() + 3000U;
            while (!log->terminal() && platform::monotonic_ms() < deadline)
                platform::sleep_ms(1U);
            const auto terminal = log->terminal();
            TEST_ASSERT(terminal && terminal->outcome.as_exited());
            TEST_ASSERT_EQ((*terminal->outcome.as_exited()->as_code()), (17));
            TEST_ASSERT_EQ((terminal->final_offset), (std::string("accepted output").size()));
            TEST_ASSERT_EQ((log->read(0U, terminal->final_offset).bytes), ("accepted output"));
        }
        on_loop(loop, [&]() { loop.stop(); });
        owner.join();
        exec.cancel_all();
    }
    test_fs::remove_all(root);
}

inline void run() {
    TEST_RUN(verify_drain(StopTest::NoStop));
    TEST_RUN(verify_drain(StopTest::PreserveOutput));
    TEST_RUN(verify_drain(StopTest::Abandon));
}

} // namespace test_exec_output_drain

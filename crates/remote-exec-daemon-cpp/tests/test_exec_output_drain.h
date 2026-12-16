#pragma once
#include "platform/platform_macro.h"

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
    std::promise<void> captured;
    std::promise<void> closed;
};

// Hold the accepted replay batch while the exit timer closes the native
// reader. The terminal still has to wait for the batch to reach replay.
class Process : public ProcessSession {
public:
    explicit Process(std::shared_ptr<Output> output) : output_(std::move(output)) {
        int descriptors[2];
        TEST_ASSERT_EQ((pipe(descriptors)), (0));
        read_.reset(descriptors[0]);
        write_.reset(descriptors[1]);
        const char marker = 'r';
        TEST_ASSERT_EQ((write(write_.get(), &marker, 1U)), (1));
    }
    void resize_pty(unsigned short, unsigned short) override {}
    std::string flush_carry(std::string*) override { return {}; }
    bool has_exited(int* code, int* signal) override {
        *code = 17;
        *signal = 0;
        return true;
    }
    void wait_for_exit(int* code, int* signal) override {
        auto captured = output_->captured.get_future();
        TEST_ASSERT_EQ((captured.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
        (void)has_exited(code, signal);
    }
    unsigned long post_exit_drain_ms() const override { return 10U; }
    std::string read_output(bool, bool* eof, std::string*) override {
        TEST_ASSERT(read_.valid());
        char marker = 0;
        TEST_ASSERT_EQ((read(read_.get(), &marker, 1U)), (1));
        *eof = false;
        output_->captured.set_value();
        return "accepted output";
    }
    void cancel_output() override { close_io(); }
    void terminate() override {}
    void close_io() override {
        if (read_.valid()) {
            read_.reset();
            output_->closed.set_value();
        }
    }
    int output_fd() const override { return read_.get(); }

private:
    posix_fd::UniqueFd read_;
    posix_fd::UniqueFd write_;
    std::shared_ptr<Output> output_;
};

inline void run() {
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
        auto closed = output->closed.get_future();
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
        TEST_ASSERT_EQ((closed.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
        const auto log = exec.find_output(opened.response.daemon_session_id);
        TEST_ASSERT(log && !log->terminal());
        release->set_value();
        const auto deadline = platform::monotonic_ms() + 3000U;
        while (!log->terminal() && platform::monotonic_ms() < deadline)
            platform::sleep_ms(1U);
        const auto terminal = log->terminal();
        TEST_ASSERT(terminal && terminal->outcome.as_exited());
        TEST_ASSERT_EQ((*terminal->outcome.as_exited()->as_code()), (17));
        TEST_ASSERT_EQ((terminal->final_offset), (std::string("accepted output").size()));
        TEST_ASSERT_EQ((log->read(0U, terminal->final_offset).bytes), ("accepted output"));
        on_loop(loop, [&]() { loop.stop(); });
        owner.join();
        exec.cancel_all();
    }
    test_fs::remove_all(root);
}

} // namespace test_exec_output_drain

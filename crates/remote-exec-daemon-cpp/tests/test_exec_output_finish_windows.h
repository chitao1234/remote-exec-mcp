#pragma once
#include "platform/platform_macro.h"

#include <condition_variable>
#include <mutex>

#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32

#include <atomic>
#include <chrono>
#include <thread>

#include "exec/process_session.h"
#include "platform/deadline.h"
#include "platform/win32_output_finish.h"
#include "test_mux_peer.h"

namespace test_exec_output_finish_windows {

enum class Scenario { FinalFlush, AgentWaitFailure, FlushFailure, InheritedPipe };

struct Output {
    explicit Output(Scenario scenario) : scenario(scenario) {
        for (std::size_t index = 0U; index < 5U; ++index)
            tail += std::string(16384U, static_cast<char>('a' + index));
        tail += "final-output-tail\n";
    }
    const Scenario scenario;
    std::string tail;
    std::mutex mutex;
    std::condition_variable changed;
    enum class Phase { WaitingForFlush, Draining, Cancelled };
    Phase phase = Phase::WaitingForFlush;
    std::size_t offset = 0U;
    std::atomic<unsigned> cancelled{0U};
    std::atomic<bool> cleanup_wait_returned{false};
};

// The real service/reader/replay/mux owners run unchanged. Only the physical
// backend is replaced, so delayed accepted output can be reproduced on Wine,
// where the production WinPTY capability probe is intentionally disabled.
class Process : public ProcessSession {
public:
    explicit Process(std::shared_ptr<Output> output) : output_(std::move(output)) {}
    void write_stdin(const std::string&) override {}
    void resize_pty(unsigned short, unsigned short) override {}
    std::string flush_carry(std::string*) override { return {}; }
    bool has_exited(int* code, int* signal) override {
        *code = 17;
        *signal = 0;
        return true;
    }
    void wait_for_exit(int* code, int* signal) override { (void)has_exited(code, signal); }
    unsigned long post_exit_drain_ms() const override { return 10U; }
    void finish_output() override {
        if (output_->scenario == Scenario::FlushFailure)
            throw std::runtime_error("injected final console scrape failure");
        if (output_->scenario == Scenario::InheritedPipe) {
            std::lock_guard<std::mutex> lock(output_->mutex);
            output_->phase = Output::Phase::Cancelled;
            output_->changed.notify_all();
            return;
        }
        if (output_->scenario == Scenario::AgentWaitFailure) {
            // Use the same native wait/release policy as WinPTY. This is an
            // actual WAIT_FAILED, after a successful final scrape, not a fake
            // capture exception which the test subsequently ignores.
            wait_for_windows_output_agent(nullptr);
            output_->cleanup_wait_returned.store(true);
        }
        {
            std::lock_guard<std::mutex> lock(output_->mutex);
            output_->phase = Output::Phase::Draining;
            output_->changed.notify_all();
        }
    }
    std::string read_output(bool, bool* eof, std::string*) override {
        *eof = false;
        std::unique_lock<std::mutex> lock(output_->mutex);
        platform::MonotonicDeadline deadline(3000U);
        while (output_->phase == Output::Phase::WaitingForFlush && !deadline.expired())
            output_->changed.wait_for(lock, std::chrono::milliseconds(deadline.remaining_ms()));
        if (output_->phase == Output::Phase::WaitingForFlush)
            throw std::runtime_error("test final flush did not wake its output reader");
        if (output_->phase == Output::Phase::Cancelled) {
            *eof = true;
            return {};
        }
        const auto count = std::min<std::size_t>(16384U, output_->tail.size() - output_->offset);
        if (!count) {
            *eof = true;
            return {};
        }
        const auto bytes = output_->tail.substr(output_->offset, count);
        output_->offset += count;
        // Model a slow physical reader. The finish worker has time to return
        // while several complete read batches remain, exposing synthetic EOF.
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        return bytes;
    }
    void cancel_output() override {
        ++output_->cancelled;
        std::lock_guard<std::mutex> lock(output_->mutex);
        output_->phase = Output::Phase::Cancelled;
        output_->changed.notify_all();
    }
    void close_io() override {}
    void terminate() override { cancel_output(); }

private:
    std::shared_ptr<Output> output_;
};

inline void run() {
    using namespace test_mux_peer;
    const auto root = test_fs::unique_test_root("cpp-output-finish");
    {
        DaemonConfig config;
        config.target = "output-finish";
        config.daemon_id = "output-finish-daemon";
        config.default_workdir = root.string();
        config.exec_replay.storage = ExecReplayStorage::Memory;
        AppMetadata metadata;
        metadata.daemon_instance_id = "output-finish-instance";
        metadata.default_shell = platform::resolve_default_shell("");
        metadata.capabilities = detect_daemon_capabilities(config);
        PathResolutionContext paths(config.default_workdir, config.windows_posix_root, nullptr);
        ExecRequestContext context(paths, metadata.capabilities, metadata.default_shell, false);
        EventLoop loop;
        BlockingPool pool(1U, 8U);
        ExecService exec(
            context,
            config.target,
            metadata.daemon_instance_id,
            1000U,
            1U,
            true,
            &loop,
            &pool,
            config.exec_replay,
            config.daemon_id
        );
        AppSandboxState sandbox;
        MuxRpc rpc(config, metadata, test_mux_peer::path_context(config, sandbox));
        MuxService service(config, metadata, &exec, &pool, {&loop}, [](std::size_t) {}, &rpc);
        std::thread owner([&]() { loop.run(); });
        Connection client(Mode::Client);
        UniqueSocket peer(connect_mux_service(service, loop, 1U, "output-finish-owner", client));
        for (const auto scenario :
             {Scenario::FinalFlush,
              Scenario::AgentWaitFailure,
              Scenario::FlushFailure,
              Scenario::InheritedPipe}) {
            const auto output = std::make_shared<Output>(scenario);
            exec.process_for_testing = [output]() {
                return std::unique_ptr<ProcessSession>(new Process(output));
            };
            remote_exec::wire::ExecStartRequest start;
            start.cmd = "echo mock-output-finish";
            const auto opened = exec_control(client, peer.get(), MessageKind::ExecOpen, start);
            const auto replay = exec.find_output(opened.daemon_session_id);
            TEST_ASSERT(replay);
            const auto deadline = platform::monotonic_ms() + 5000U;
            while (!replay->terminal() && platform::monotonic_ms() < deadline)
                platform::sleep_ms(1U);
            const auto terminal = replay->terminal();
            TEST_ASSERT(terminal);
            if (scenario == Scenario::FlushFailure) {
                const auto failure = terminal->outcome.as_capture_failed();
                TEST_ASSERT(failure);
                TEST_ASSERT_EQ((failure->error.message), (""));
                std::string phase;
                const auto phase_value = failure->error.details.get("phase");
                TEST_ASSERT(phase_value != nullptr);
                TEST_ASSERT(phase_value->get(remote_exec::id_tlv::ExtensionKind::String, &phase));
                TEST_ASSERT_EQ((phase), ("output_finish"));
                TEST_ASSERT(failure->process_exit.has);
                TEST_ASSERT_EQ((*failure->process_exit.value.as_code()), (17));
            } else {
                TEST_ASSERT(terminal->outcome.as_exited());
                TEST_ASSERT_EQ((*terminal->outcome.as_exited()->as_code()), (17));
                if (scenario != Scenario::InheritedPipe) {
                    TEST_ASSERT_EQ((replay->read(0U, output->tail.size()).bytes), (output->tail));
                    TEST_ASSERT_EQ((terminal->final_offset), (output->tail.size()));
                    TEST_ASSERT_EQ((output->cancelled.load()), (0U));
                    if (scenario == Scenario::AgentWaitFailure)
                        TEST_ASSERT(output->cleanup_wait_returned.load());
                } else {
                    TEST_ASSERT_EQ((output->cancelled.load()), (0U));
                }
            }
            // Explicit retirement uses the normal wire owner and physical
            // release path even for the expected capture-failure variant.
            std::uint32_t stream;
            TEST_ASSERT(client.open_stream(&stream));
            remote_exec::wire::ExecRelease release;
            release.daemon_session_id = opened.daemon_session_id;
            release.mode =
                scenario == Scenario::FlushFailure
                    ? remote_exec::wire::ExecReleaseMode::abandon(
                          remote_exec::wire::ExecCloseCause::Abandoned
                      )
                    : remote_exec::wire::ExecReleaseMode::committed(terminal->final_offset);
            send_tlv(client, peer.get(), stream, MessageKind::ExecRelease, release);
            MessageKind kind;
            std::vector<std::uint8_t> body;
            TEST_ASSERT(read_one(client, peer.get(), stream, &kind, &body));
            if (kind == MessageKind::Error) {
                const auto error = decode_tlv<remote_exec::wire::ErrorReply>(body);
                TEST_FAIL_MESSAGE("ExecRelease returned " + error.code + ": " + error.message);
            }
            TEST_ASSERT_EQ((kind), (MessageKind::ExecReleased));
            TEST_ASSERT(client.finish_stream(stream));
            pump(client, peer.get());
            started_exec_streams.erase(opened.daemon_session_id);
        }
        exec.process_for_testing = {};
        on_loop(loop, [&]() {
            service.close_all();
            loop.stop();
        });
        owner.join();
        exec.cancel_all();
    }
    test_fs::remove_all(root);
}

} // namespace test_exec_output_finish_windows

#endif

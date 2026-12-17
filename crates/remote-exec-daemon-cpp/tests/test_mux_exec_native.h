#pragma once
#include "platform/platform_macro.h"

#include <cstdint>
#include <cstdio>

#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
#include <unistd.h>
#endif

#include "exec/exec_service.h"
#include "exec/process_session.h"
#include "test_commands.h"
#include "test_mux_peer.h"

#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
#include "platform/scoped_file.h"
#include "test_exec_background_windows.h"
#endif

inline void trace_exec_native_phase(
    std::uint64_t started_ms,
    const char* phase,
    const std::string& detail = std::string()
) {
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    const unsigned long pid = static_cast<unsigned long>(GetCurrentProcessId());
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
    const unsigned long pid = static_cast<unsigned long>(::getpid());
#endif
    std::fprintf(
        stderr,
        "[ EXEC_NATIVE_TRACE ] pid=%lu elapsed_ms=%llu phase=%s%s%s\n",
        pid,
        static_cast<unsigned long long>(platform::monotonic_ms() - started_ms),
        phase,
        detail.empty() ? "" : " detail=",
        detail.c_str()
    );
    std::fflush(stderr);
}

// Exercise the same wire/session lifecycle with each platform's real process
// backend. Shell/PTY and escaped-child cases remain separate platform tests.
inline void test_exec_native_lifecycle_over_mux() {
    using namespace test_mux_peer;
    const auto trace_started = platform::monotonic_ms();
    trace_exec_native_phase(trace_started, "begin");
    const auto root = test_fs::unique_test_root("cpp-mux-native-exec");
    test_fs::create_directories(root);
    {
        DaemonConfig config;
        config.target = "native-exec";
        config.daemon_id = "native-exec-daemon";
        config.default_workdir = root.string();
        config.max_open_sessions = 1UL;
        config.max_sessions_per_broker = 1UL;
        config.exec_replay.dir = (root / "replay").string();
        AppMetadata metadata;
        metadata.daemon_instance_id = "native-exec-instance";
        metadata.default_shell = platform::resolve_default_shell("");
        metadata.capabilities = detect_daemon_capabilities(config);
        AppSandboxState sandbox;
        MuxRpc rpc(config, metadata, test_mux_peer::path_context(config, sandbox));
        EventLoop loop;
        BlockingPool pool(1U, 32U);
        PathResolutionContext paths(config.default_workdir, config.windows_posix_root, nullptr);
        ExecRequestContext request(paths, metadata.capabilities, metadata.default_shell, true);
        ExecService exec(
            request,
            config.target,
            metadata.daemon_instance_id,
            config.stdin_write_timeout_ms,
            config.max_open_sessions,
            true,
            &loop,
            &pool,
            config.exec_replay,
            config.daemon_id,
            1UL
        );
        MuxService service(config, metadata, &exec, &pool, {&loop}, [](std::size_t) {}, &rpc);
        std::thread owner([&]() { loop.run(); });
        Connection client(Mode::Client);
        UniqueSocket peer(connect_mux_service(service, loop, 1U, "native-owner", client));
        trace_exec_native_phase(trace_started, "connection_active");

        {
            trace_exec_native_phase(trace_started, "queued_start_gate_begin");
            PoolGate gate(pool, 1U);
            remote_exec::wire::ExecStartRequest start;
            start.cmd = "echo queued";
            std::vector<std::uint32_t> queued;
            // Fill the bounded exec start queue while preparation cannot complete.
            for (unsigned i = 0U; i < 33U; ++i) {
                std::uint32_t stream;
                TEST_ASSERT(client.open_stream(&stream));
                queued.push_back(stream);
                send_tlv(
                    client,
                    peer.get(),
                    stream,
                    MessageKind::ExecOpen,
                    remote_exec::wire::ExecOpen::start(start)
                );
            }
            trace_exec_native_phase(trace_started, "queued_start_requests_sent", "count=33");
            MessageKind kind;
            std::vector<std::uint8_t> body;
            TEST_ASSERT(read_one(client, peer.get(), queued.back(), &kind, &body));
            TEST_ASSERT_EQ((kind), (MessageKind::Error));
            const auto error = decode_tlv<remote_exec::wire::ErrorReply>(body);
            TEST_ASSERT_EQ((error.code), ("busy"));
            TEST_ASSERT_EQ((error.retryable), (true));
            trace_exec_native_phase(trace_started, "queued_start_busy_confirmed");
            queued.pop_back();
            for (const auto stream : queued)
                TEST_ASSERT(client.reset_stream(stream));
            pump(client, peer.get());
            trace_exec_native_phase(trace_started, "queued_start_resets_sent", "count=32");
            native_ping(client, peer.get(), 116U);
            trace_exec_native_phase(trace_started, "queued_start_resets_observed_by_server");
            gate.release();
            trace_exec_native_phase(trace_started, "queued_start_gate_released");
            drain_pool_work(pool, loop);
            trace_exec_native_phase(trace_started, "queued_start_pool_drained");
        }

        // Interrupt Start before Takeover at every relevant frame boundary.
        // The next start must regain the sole physical source slot.
        const auto takeover =
            request_frame(MessageKind::ExecTakeover, remote_exec::wire::ExecTakeover{});
        const std::size_t cuts[] = {0U, 1U, takeover.size() / 2U, takeover.size() - 1U};
        for (const auto cut : cuts) {
            const std::string iteration = "takeover_cut_" + std::to_string(cut);
            trace_exec_native_phase(trace_started, "takeover_start_begin", iteration);
            remote_exec::wire::ExecStartRequest start;
            start = test_commands::delay_request(30000UL);
            start.tty = false;
            std::uint32_t stream;
            TEST_ASSERT(client.open_stream(&stream));
            send_tlv(
                client,
                peer.get(),
                stream,
                MessageKind::ExecOpen,
                remote_exec::wire::ExecOpen::start(start)
            );
            MessageKind kind;
            std::vector<std::uint8_t> body;
            TEST_ASSERT(read_one(client, peer.get(), stream, &kind, &body));
            TEST_ASSERT_EQ((kind), (MessageKind::ExecOpened));
            const auto opened = decode_tlv<remote_exec::wire::ExecControlResponse>(body);
            TEST_ASSERT(exec.find_output(opened.daemon_session_id));
            trace_exec_native_phase(trace_started, "takeover_start_opened", iteration);
            if (cut)
                TEST_ASSERT(client.write_stream(stream, takeover.data(), cut));
            TEST_ASSERT(client.reset_stream(stream));
            pump(client, peer.get());
            trace_exec_native_phase(trace_started, "takeover_reset_sent", iteration);
            native_ping(client, peer.get(), 117U);
            trace_exec_native_phase(trace_started, "takeover_reset_observed_by_server", iteration);
            const auto deadline = platform::monotonic_ms() + 5000U;
            while (exec.find_output(opened.daemon_session_id)
                   && platform::monotonic_ms() < deadline)
                platform::sleep_ms(1U);
            if (const auto retained = exec.find_output(opened.daemon_session_id)) {
                TEST_FAIL_MESSAGE(
                    "unclaimed exec remained after reset at Takeover byte " + std::to_string(cut)
                    + "; replay=" + retained->path()
                    + "; discarded=" + std::to_string(retained->discarded())
                    + "; terminal=" + std::to_string(bool(retained->terminal()))
                );
            }
            trace_exec_native_phase(trace_started, "takeover_source_released", iteration);
        }

        remote_exec::wire::ExecStartRequest start;
        start.cmd = "echo native-mux-output";
        start.tty = false;
        trace_exec_native_phase(trace_started, "native_echo_open_begin");
        const auto opened = exec_control(client, peer.get(), MessageKind::ExecOpen, start);
        trace_exec_native_phase(trace_started, "native_echo_opened");
        const auto output = collect_exec(client, peer.get(), opened.daemon_session_id);
        trace_exec_native_phase(trace_started, "native_echo_collected");
        TEST_ASSERT_NE((output.output.find("native-mux-output")), (std::string::npos));
        TEST_ASSERT_EQ((output.exit_code), (0));
        TEST_ASSERT(!exec.find_output(opened.daemon_session_id));

#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
        if ((GetVersion() & 0x80000000UL) == 0U) {
            for (unsigned variant = 0U; variant < 3U; ++variant) {
                const bool tty = variant == 1U;
                if (tty && !process_session_supports_pty())
                    continue;
                const int code = variant == 2U ? 259 : 17;
                trace_exec_native_phase(
                    trace_started,
                    "background_variant_begin",
                    "variant=" + std::to_string(variant) + " tty=" + std::to_string(tty)
                );
                const auto name =
                    test_fs::name_string("background-" + std::to_string(variant) + ".pids");
                start.cmd = "--exec-background-root " + name + " " + std::to_string(code);
                if (variant == 2U) {
                    start.shell.has = true;
                    start.shell.value = test_commands::executable_path().string();
                } else {
                    start.cmd = test_commands::quote_shell_path(test_commands::executable_path())
                                + " " + start.cmd;
                }
                start.tty = tty;
                const auto before = platform::monotonic_ms();
                const auto background =
                    exec_control(client, peer.get(), MessageKind::ExecOpen, start);
                trace_exec_native_phase(
                    trace_started,
                    "background_variant_opened",
                    "variant=" + std::to_string(variant)
                );
                const auto pid_file = root / name;
                const auto ready_deadline = platform::monotonic_ms() + 2000U;
                // A rename can make the file visible before its handle stops blocking fopen.
                ScopedFile pids(test_fs::open_file(pid_file, "rb"));
                while (!pids.valid() && platform::monotonic_ms() < ready_deadline) {
                    platform::sleep_ms(1U);
                    pids.reset(test_fs::open_file(pid_file, "rb"));
                }
                if (!pids.valid()) {
                    const auto failed =
                        collect_exec(client, peer.get(), background.daemon_session_id);
                    TEST_FAIL_MESSAGE(
                        "background variant " + std::to_string(variant)
                        + " did not publish a readable PID file; exit="
                        + std::to_string(failed.exit_code) + "; output=" + failed.output
                    );
                }
                unsigned long root_pid = 0U, child_pid = 0U;
                TEST_ASSERT_EQ((std::fscanf(pids.get(), "%lu %lu", &root_pid, &child_pid)), (2));
                pids.reset();
                TEST_ASSERT(root_pid != 0U && child_pid != 0U);
                trace_exec_native_phase(
                    trace_started,
                    "background_variant_pids",
                    "variant=" + std::to_string(variant) + " root_pid=" + std::to_string(root_pid)
                        + " child_pid=" + std::to_string(child_pid)
                );
                // Pin this exact child before collecting the terminal, so a
                // broken implementation cannot make a reused PID look alive.
                test_exec_background_windows::ChildGuard remaining(child_pid);
                TEST_ASSERT(remaining.alive());
                const auto captured =
                    collect_exec(client, peer.get(), background.daemon_session_id);
                const auto elapsed = platform::monotonic_ms() - before;
                if (captured.exit_code != code)
                    TEST_FAIL_MESSAGE(
                        "background variant " + std::to_string(variant) + " expected exit "
                        + std::to_string(code) + ", received " + std::to_string(captured.exit_code)
                        + "; output=" + captured.output
                    );
                // Terminal plus committed release must finish while the child
                // still owns stdout/stderr; waiting for EOF would take >6s.
                TEST_ASSERT(elapsed >= 2000U && elapsed < 5500U);
                const char* markers[] = {"background-early", "background-late"};
                for (const auto marker : markers) {
                    const auto first = captured.output.find(marker);
                    TEST_ASSERT_NE((first), (std::string::npos));
                    TEST_ASSERT_EQ((captured.output.find(marker, first + 1U)), (std::string::npos));
                }
                TEST_ASSERT(!exec.find_output(background.daemon_session_id));
                TEST_ASSERT(remaining.alive());
                remaining.stop();
                trace_exec_native_phase(
                    trace_started,
                    "background_variant_child_stopped",
                    "variant=" + std::to_string(variant)
                );
            }
            start.tty = false;
            start.shell.has = false;
        }
#endif

        // An explicit abandon releases a running source through the real
        // process/output owners, and its response proves capacity is reusable.
        trace_exec_native_phase(trace_started, "abandon_start_begin");
        start = test_commands::delay_request(30000UL);
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
        start.cmd = "--test-delay-ready 30000";
#endif
        const auto running = exec_control(client, peer.get(), MessageKind::ExecOpen, start);
        trace_exec_native_phase(trace_started, "abandon_start_opened");
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
        const auto ready_output = exec.find_output(running.daemon_session_id);
        const auto ready_deadline = platform::monotonic_ms() + 1000U;
        while (ready_output && ready_output->total_bytes() == 0U
               && platform::monotonic_ms() < ready_deadline)
            platform::sleep_ms(1U);
        TEST_ASSERT(ready_output);
        TEST_ASSERT_EQ((ready_output->read(0U, 32U).bytes), ("READY\n"));
#endif
        std::uint32_t release_stream;
        TEST_ASSERT(client.open_stream(&release_stream));
        remote_exec::wire::ExecRelease release;
        release.daemon_session_id = running.daemon_session_id;
        release.mode = remote_exec::wire::ExecReleaseMode::abandon(
            remote_exec::wire::ExecCloseCause::Abandoned
        );
        send_tlv(client, peer.get(), release_stream, MessageKind::ExecRelease, release);
        MessageKind kind;
        std::vector<std::uint8_t> body;
        TEST_ASSERT(read_one(client, peer.get(), release_stream, &kind, &body));
        TEST_ASSERT_EQ((kind), (MessageKind::ExecReleased));
        TEST_ASSERT(!exec.find_output(running.daemon_session_id));
        trace_exec_native_phase(trace_started, "abandon_released");
        start = remote_exec::wire::ExecStartRequest();
        start.cmd = "echo after-abandon";
        const auto recovered = exec_control(client, peer.get(), MessageKind::ExecOpen, start);
        const auto recovered_output = collect_exec(client, peer.get(), recovered.daemon_session_id);
        trace_exec_native_phase(trace_started, "abandon_recovery_collected");
        TEST_ASSERT_NE((recovered_output.output.find("after-abandon")), (std::string::npos));
        TEST_ASSERT_EQ((recovered_output.exit_code), (0));

        on_loop(loop, [&]() {
            service.close_all();
            loop.stop();
        });
        owner.join();
        exec.cancel_all();
        pool.stop();
    }
    test_fs::remove_all(root);
    trace_exec_native_phase(trace_started, "complete");
}

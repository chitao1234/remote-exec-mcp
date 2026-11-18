#pragma once

#include "exec/exec_service.h"
#include "test_commands.h"
#include "test_mux_peer.h"

// Exercise the same wire/session lifecycle with each platform's real process
// backend. Shell/PTY and escaped-child cases remain separate platform tests.
inline void test_exec_native_lifecycle_over_mux() {
    using namespace test_mux_peer;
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
        MuxRpc rpc(config, metadata, sandbox);
        EventLoop loop;
        BlockingPool pool(1U, 8U);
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
        MuxService service(config, metadata, &exec, &pool, {&loop}, [](std::size_t) {}, {}, &rpc);
        std::thread owner([&]() { loop.run(); });
        Connection client(Mode::Client);
        UniqueSocket peer(connect_mux_service(service, loop, 1U, "native-owner", client));

        // Interrupt Start before Takeover at every relevant frame boundary.
        // The next start must regain the sole physical source slot.
        const auto takeover = request_frame(MessageKind::ExecTakeover, "{}");
        const std::size_t cuts[] = {0U, 1U, takeover.size() / 2U, takeover.size() - 1U};
        for (const auto cut : cuts) {
            remote_exec::wire::ExecStartRequest start;
            start.cmd = test_commands::delay_command(30000UL);
            start.tty = false;
            std::uint32_t stream;
            TEST_ASSERT(client.open_stream(&stream));
            send_fixture(
                client,
                peer.get(),
                stream,
                MessageKind::ExecOpen,
                remote_exec::wire::encode(remote_exec::wire::ExecOpen::start(start)).dump()
            );
            MessageKind kind;
            std::vector<std::uint8_t> body;
            TEST_ASSERT(read_one(client, peer.get(), stream, &kind, &body));
            TEST_ASSERT(kind == MessageKind::ExecOpened);
            const auto opened = decode_tlv<remote_exec::wire::ExecControlResponse>(body);
            TEST_ASSERT(exec.find_output(opened.daemon_session_id));
            if (cut)
                TEST_ASSERT(client.write_stream(stream, takeover.data(), cut));
            TEST_ASSERT(client.reset_stream(stream));
            pump(client, peer.get());
            native_ping(client, peer.get(), 117U);
            const auto deadline = platform::monotonic_ms() + 5000U;
            while (exec.find_output(opened.daemon_session_id)
                   && platform::monotonic_ms() < deadline)
                platform::sleep_ms(1U);
            if (const auto retained = exec.find_output(opened.daemon_session_id)) {
                TEST_FAIL_MESSAGE(
                    "unclaimed exec remained after reset at Takeover byte " + std::to_string(cut)
                    + "; replay=" + retained->session_dir()
                    + "; discarded=" + std::to_string(retained->discarded())
                    + "; terminal=" + std::to_string(bool(retained->terminal()))
                );
            }
        }

        remote_exec::wire::ExecStartRequest start;
        start.cmd = "echo native-mux-output";
        start.tty = false;
        const auto opened = exec_control(client, peer.get(), MessageKind::ExecOpen, start);
        const auto output = collect_exec(client, peer.get(), opened.daemon_session_id);
        TEST_ASSERT(output.output.find("native-mux-output") != std::string::npos);
        TEST_ASSERT(output.exit_code == 0);
        TEST_ASSERT(!exec.find_output(opened.daemon_session_id));

        // An explicit abandon releases a running source through the real
        // process/output owners, and its response proves capacity is reusable.
        start.cmd = test_commands::delay_command(30000UL);
        const auto running = exec_control(client, peer.get(), MessageKind::ExecOpen, start);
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
        TEST_ASSERT(kind == MessageKind::ExecReleased);
        TEST_ASSERT(!exec.find_output(running.daemon_session_id));
        start.cmd = "echo after-abandon";
        const auto recovered = exec_control(client, peer.get(), MessageKind::ExecOpen, start);
        const auto recovered_output = collect_exec(client, peer.get(), recovered.daemon_session_id);
        TEST_ASSERT(recovered_output.output.find("after-abandon") != std::string::npos);
        TEST_ASSERT(recovered_output.exit_code == 0);

        on_loop(loop, [&]() {
            service.close_all();
            loop.stop();
        });
        owner.join();
        exec.cancel_all();
        pool.stop();
    }
    test_fs::remove_all(root);
}

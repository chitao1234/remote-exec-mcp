#pragma once

#include "test_mux_peer.h"

inline void test_finite_exec_input_over_mux() {
    using namespace test_mux_peer;
    const auto root = test_fs::unique_test_root("cpp-finite-exec-input");
    test_fs::create_directories(root);
    {
        DaemonConfig config;
        config.target = "finite-input";
        config.daemon_id = "finite-input-daemon";
        config.default_workdir = root.string();
        config.exec_replay.dir = (root / "replay").string();
        AppMetadata metadata;
        metadata.daemon_instance_id = "finite-input-instance";
        metadata.default_shell = platform::resolve_default_shell("");
        metadata.capabilities = detect_daemon_capabilities(config);
        AppSandboxState sandbox;
        MuxRpc rpc(config, metadata, sandbox);
        EventLoop loop;
        BlockingPool pool(1U, 8U);
        PathResolutionContext paths(config.default_workdir, config.windows_posix_root, nullptr);
        ExecRequestContext context(paths, metadata.capabilities, metadata.default_shell, true);
        ExecService exec(
            context,
            config.target,
            metadata.daemon_instance_id,
            config.stdin_write_timeout_ms,
            config.max_open_sessions,
            true,
            &loop,
            &pool,
            config.exec_replay,
            config.daemon_id
        );
        MuxService service(config, metadata, &exec, &pool, {&loop}, [](std::size_t) {}, {}, &rpc);
        std::thread owner([&]() { loop.run(); });
        Connection client(Mode::Client);
        UniqueSocket peer(connect_mux_service(service, loop, 1U, "finite-owner", client));
        const auto write_data = [&](std::uint32_t stream, const std::string& data) {
            send_fixture(client, peer.get(), stream, MessageKind::RawData, data);
        };
        const auto begin = [&](const std::string& id, std::uint64_t length) {
            std::uint32_t stream;
            TEST_ASSERT(client.open_stream(&stream));
            remote_exec::wire::ExecWriteStart input;
            input.daemon_session_id = id;
            input.content_bytes = length;
            send_tlv(client, peer.get(), stream, MessageKind::ExecWriteStart, input);
            return stream;
        };
        const auto finish = [&](std::uint32_t stream) {
            TEST_ASSERT(client.finish_stream(stream));
            pump(client, peer.get());
        };
        const auto response = [&](std::uint32_t stream, MessageKind expected) {
            MessageKind kind;
            std::vector<std::uint8_t> body;
            TEST_ASSERT(read_one(client, peer.get(), stream, &kind, &body));
            TEST_ASSERT(kind == expected);
        };
        remote_exec::wire::ExecStartRequest start;
        start.cmd = test_commands::delay_command(30000UL);
        start.tty = false;
        const auto running = exec_control(client, peer.get(), MessageKind::ExecOpen, start);
        // A poll is finite too, including zero-length data frames. Its FIN does
        // not terminate the retained process, while non-tty input rejects early.
        const auto poll = begin(running.daemon_session_id, 0U);
        write_data(poll, "");
        finish(poll);
        response(poll, MessageKind::ExecWriteResponse);
        remote_exec::wire::ExecWriteStart interrupted;
        interrupted.daemon_session_id = running.daemon_session_id;
        interrupted.content_bytes = 1U;
        const auto preface = remote_exec::mux::encode_envelope(
            MessageKind::ExecWriteStart,
            remote_exec::id_tlv::encode(interrupted, remote_exec::contract::kMaxProtocolMinor)
        );
        for (std::size_t cut = 0U; cut < preface.size(); ++cut) {
            std::uint32_t stream;
            TEST_ASSERT(client.open_stream(&stream));
            if (cut)
                TEST_ASSERT(client.write_stream(stream, preface.data(), cut));
            TEST_ASSERT(client.reset_stream(stream));
            pump(client, peer.get());
        }
        native_ping(client, peer.get(), 303U);
        TEST_ASSERT(!exec.find_output(running.daemon_session_id)->terminal());
        const auto truncated = begin(running.daemon_session_id, 0U);
        const auto raw_header =
            remote_exec::mux::encode_envelope(MessageKind::RawData, std::vector<std::uint8_t>{'x'});
        TEST_ASSERT(client.write_stream(truncated, raw_header.data(), 1U));
        finish(truncated);
        response(truncated, MessageKind::Error);
        TEST_ASSERT(!exec.find_output(running.daemon_session_id)->terminal());
        const auto rejected = begin(running.daemon_session_id, 1024U * 1024U);
        response(rejected, MessageKind::Error);
        TEST_ASSERT(!exec.find_output(running.daemon_session_id)->terminal());
        const auto abandoned_poll = begin(running.daemon_session_id, 0U);
        TEST_ASSERT(client.reset_stream(abandoned_poll));
        pump(client, peer.get());
        native_ping(client, peer.get(), 301U);
        TEST_ASSERT(!exec.find_output(running.daemon_session_id)->terminal());
#ifndef _WIN32
        start.tty = true;
        start.cmd = "stty -echo; printf 'READY\\n'; IFS= read -r a; IFS= read -r b; printf 'A:%s "
                    "B:%s\\n' \"$a\" \"$b\"";
        const auto tty = exec_control(client, peer.get(), MessageKind::ExecOpen, start);
        const auto log = exec.find_output(tty.daemon_session_id);
        const auto ready = platform::monotonic_ms() + 3000U;
        while (log->read(0U, 4096U).bytes.find("READY") == std::string::npos
               && platform::monotonic_ms() < ready)
            platform::sleep_ms(1U);
        TEST_ASSERT(log->read(0U, 4096U).bytes.find("READY") != std::string::npos);
        const auto empty_cancel = begin(tty.daemon_session_id, 4U);
        native_ping(client, peer.get(), 305U);
        TEST_ASSERT(client.reset_stream(empty_cancel));
        pump(client, peer.get());
        native_ping(client, peer.get(), 306U);
        TEST_ASSERT(!log->terminal());
        const auto first = begin(tty.daemon_session_id, 5U);
        const auto cancelled = begin(tty.daemon_session_id, 4U);
        write_data(cancelled, "bad\n");
        TEST_ASSERT(client.reset_stream(cancelled));
        pump(client, peer.get());
        native_ping(client, peer.get(), 302U);
        // These two frames split CRLF. Normalization belongs to the finite
        // input owner and must not turn their LF into a second line.
        write_data(first, "one\r");
        write_data(first, "\n");
        finish(first);
        response(first, MessageKind::ExecWriteResponse);
        ExecInputRequest second;
        second.daemon_session_id = tty.daemon_session_id;
        second.chars = "two\n";
        exec_control(client, peer.get(), MessageKind::ExecWriteStart, second);
        const auto result = collect_exec(client, peer.get(), tty.daemon_session_id);
        TEST_ASSERT(result.exit_code == 0);
        TEST_ASSERT(result.output.find("A:one B:two") != std::string::npos);

        // A completed write block is observable before request FIN. Cancelling
        // then must stop and join the process instead of admitting later input.
        start.cmd = "stty raw -echo; printf 'READY\\n'; head -c 3 >/dev/null; printf "
                    "'CONSUMED\\n'; sleep 30";
        const auto partial = exec_control(client, peer.get(), MessageKind::ExecOpen, start);
        const auto partial_log = exec.find_output(partial.daemon_session_id);
        const auto ready_partial = platform::monotonic_ms() + 3000U;
        while (partial_log->read(0U, 4096U).bytes.find("READY") == std::string::npos
               && platform::monotonic_ms() < ready_partial)
            platform::sleep_ms(1U);
        const auto partial_input = begin(partial.daemon_session_id, 100U);
        write_data(partial_input, "abc");
        const auto consumed = platform::monotonic_ms() + 3000U;
        while (partial_log->read(0U, 4096U).bytes.find("CONSUMED") == std::string::npos
               && platform::monotonic_ms() < consumed)
            platform::sleep_ms(1U);
        TEST_ASSERT(partial_log->read(0U, 4096U).bytes.find("CONSUMED") != std::string::npos);
        TEST_ASSERT(client.reset_stream(partial_input));
        pump(client, peer.get());
        const auto stopped = platform::monotonic_ms() + 3000U;
        while (!partial_log->terminal() && platform::monotonic_ms() < stopped)
            platform::sleep_ms(1U);
        TEST_ASSERT(partial_log->terminal());
#endif
        // An empty poll does not retain physical source capacity. If release
        // wins before its FIN, its eventual error must also release callbacks.
        const auto late_poll = begin(running.daemon_session_id, 0U);
        native_ping(client, peer.get(), 304U);
        std::uint32_t release_stream;
        TEST_ASSERT(client.open_stream(&release_stream));
        remote_exec::wire::ExecRelease release;
        release.daemon_session_id = running.daemon_session_id;
        release.mode = remote_exec::wire::ExecReleaseMode::abandon(
            remote_exec::wire::ExecCloseCause::Abandoned
        );
        send_tlv(client, peer.get(), release_stream, MessageKind::ExecRelease, release);
        response(release_stream, MessageKind::ExecReleased);
        TEST_ASSERT(!exec.find_output(running.daemon_session_id));
        finish(late_poll);
        response(late_poll, MessageKind::Error);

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

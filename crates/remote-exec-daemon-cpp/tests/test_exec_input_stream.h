#pragma once
#include "platform/platform_macro.h"

#include "test_mux_peer.h"

#include <cctype>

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
        MuxRpc rpc(config, metadata, test_mux_peer::path_context(config, sandbox));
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
        MuxService service(config, metadata, &exec, &pool, {&loop}, [](std::size_t) {}, &rpc);
        std::thread owner([&]() { loop.run(); });
        Connection client(Mode::Client);
        UniqueSocket peer(connect_mux_service(service, loop, 1U, "finite-owner", client));
        const auto write_data = [&](std::uint32_t stream, const std::string& data) {
            send_tlv(client, peer.get(), stream, MessageKind::RawData, data);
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
        const auto response = [&](std::uint32_t stream,
                                  MessageKind expected) -> std::vector<std::uint8_t> {
            MessageKind kind;
            std::vector<std::uint8_t> body;
            TEST_ASSERT(read_one(client, peer.get(), stream, &kind, &body));
            if (kind != expected) {
                std::string diagnostic =
                    "finite exec input stream " + std::to_string(stream) + " expected "
                    + remote_exec::contract::message_kind_name(expected) + ", received "
                    + remote_exec::contract::message_kind_name(kind)
                    + "; body=" + std::to_string(body.size()) + " bytes";
                if (kind == MessageKind::Error) {
                    const auto error = decode_tlv<remote_exec::wire::ErrorReply>(body);
                    diagnostic += "; " + error.code + ": " + error.message;
                }
                TEST_FAIL_MESSAGE(diagnostic);
            }
            return body;
        };
        const auto rejected_interrupt = [&](std::uint32_t stream) {
            const auto error =
                decode_tlv<remote_exec::wire::ErrorReply>(response(stream, MessageKind::Error));
            TEST_ASSERT_EQ((error.code), ("invalid_non_pty_input"));
            TEST_ASSERT_EQ((error.message), (""));
        };
        remote_exec::wire::ExecStartRequest start;
        start = test_commands::delay_request(30000UL);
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
        const auto truncated_error =
            decode_tlv<remote_exec::wire::ErrorReply>(response(truncated, MessageKind::Error));
        TEST_ASSERT_EQ(
            (extension_string(truncated_error.details, "reason")),
            ("invalid_stdin_stream")
        );
        const auto short_body = begin(running.daemon_session_id, 6U);
        write_data(short_body, "xxxxx");
        finish(short_body);
        const auto short_error =
            decode_tlv<remote_exec::wire::ErrorReply>(response(short_body, MessageKind::Error));
        TEST_ASSERT_EQ((short_error.code), ("invalid_non_pty_input"));
        const auto oversized_frame = begin(running.daemon_session_id, 0U);
        write_data(oversized_frame, "x");
        finish(oversized_frame);
        const auto oversized_error = decode_tlv<remote_exec::wire::ErrorReply>(
            response(oversized_frame, MessageKind::Error)
        );
        TEST_ASSERT_EQ(
            (extension_string(oversized_error.details, "reason")),
            ("stdin_frame_limit")
        );
        const auto unexpected_frame = begin(running.daemon_session_id, 0U);
        remote_exec::wire::ExecProgress unexpected;
        unexpected.through_offset = 0U;
        send_tlv(client, peer.get(), unexpected_frame, MessageKind::ExecProgress, unexpected);
        finish(unexpected_frame);
        const auto unexpected_error = decode_tlv<remote_exec::wire::ErrorReply>(
            response(unexpected_frame, MessageKind::Error)
        );
        TEST_ASSERT_EQ(
            (extension_string(unexpected_error.details, "reason")),
            ("unexpected_stdin_frame")
        );
        TEST_ASSERT(!exec.find_output(running.daemon_session_id)->terminal());
        const auto rejected = begin(running.daemon_session_id, 1024U * 1024U);
        rejected_interrupt(rejected);
        TEST_ASSERT(!exec.find_output(running.daemon_session_id)->terminal());
        const auto abandoned_poll = begin(running.daemon_session_id, 0U);
        TEST_ASSERT(client.reset_stream(abandoned_poll));
        pump(client, peer.get());
        native_ping(client, peer.get(), 301U);
        TEST_ASSERT(!exec.find_output(running.daemon_session_id)->terminal());
        const auto wait_text = [&](const std::shared_ptr<ExecReplayLog>& output,
                                   const std::string& text) {
            const auto deadline = platform::monotonic_ms() + 5000U;
            while (output->read(0U, 4096U).bytes.find(text) == std::string::npos
                   && platform::monotonic_ms() < deadline)
                platform::sleep_ms(1U);
            TEST_ASSERT_NE((output->read(0U, 4096U).bytes.find(text)), (std::string::npos));
        };
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
        const auto stop = [&](const std::string& id) {
            std::uint32_t stream;
            TEST_ASSERT(client.open_stream(&stream));
            remote_exec::wire::ExecStop request;
            request.daemon_session_id = id;
            send_tlv(client, peer.get(), stream, MessageKind::ExecStop, request);
            response(stream, MessageKind::ExecStopped);
        };
        for (const bool ignores_interrupt : {false, true}) {
            start.cmd = ignores_interrupt
                            ? "trap '' INT TERM; printf READY; while :; do sleep 1; done"
                            : "trap 'printf interrupted; exit 23' INT; printf READY; "
                              "while :; do sleep 1; done";
            const auto child = exec_control(client, peer.get(), MessageKind::ExecOpen, start);
            const auto child_log = exec.find_output(child.daemon_session_id);
            wait_text(child_log, "READY");
            const auto reset = begin(child.daemon_session_id, 6U);
            write_data(reset, "Ctrl+C");
            TEST_ASSERT(client.reset_stream(reset));
            pump(client, peer.get());
            native_ping(client, peer.get(), 307U);
            const auto before_interrupt = platform::monotonic_ms() + 350U;
            while (!child_log->terminal() && platform::monotonic_ms() < before_interrupt)
                platform::sleep_ms(5U);
            TEST_ASSERT(!child_log->terminal());
            const auto invalid = begin(child.daemon_session_id, 6U);
            rejected_interrupt(invalid);
            TEST_ASSERT(!child_log->terminal());
            std::uint32_t interrupt;
            TEST_ASSERT(client.open_stream(&interrupt));
            remote_exec::wire::ExecInterruptRequest request;
            request.daemon_session_id = child.daemon_session_id;
            send_tlv(client, peer.get(), interrupt, MessageKind::ExecInterruptRequest, request);
            response(interrupt, MessageKind::ExecInterruptResponse);
            const auto result = collect_exec(client, peer.get(), child.daemon_session_id);
            if (ignores_interrupt) {
                TEST_ASSERT_EQ((result.exit_code), (137));
            } else {
                TEST_ASSERT_EQ((result.exit_code), (23));
                TEST_ASSERT_NE((result.output.find("interrupted")), (std::string::npos));
            }
        }
        start.tty = true;
        // The initial probe above deliberately uses a non-PTY session; switch
        // back before exercising normal terminal input semantics.
        start.cmd = "stty -echo; printf 'READY\\n'; IFS= read -r a; IFS= read -r b; printf 'A:%s "
                    "B:%s\\n' \"$a\" \"$b\"";
        const auto tty = exec_control(client, peer.get(), MessageKind::ExecOpen, start);
        const auto log = exec.find_output(tty.daemon_session_id);
        wait_text(log, "READY");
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
        TEST_ASSERT_EQ((result.exit_code), (0));
        TEST_ASSERT_NE((result.output.find("A:one B:two")), (std::string::npos));

        start.cmd = "stty raw -echo; printf READY; od -An -tx1 -N 9";
        const auto raw = exec_control(client, peer.get(), MessageKind::ExecOpen, start);
        wait_text(exec.find_output(raw.daemon_session_id), "READY");
        for (const std::string bytes : {"^C", "Ctrl+C", "\x03"}) {
            const auto input = begin(raw.daemon_session_id, bytes.size());
            write_data(input, bytes);
            finish(input);
            response(input, MessageKind::ExecWriteResponse);
        }
        const auto raw_result = collect_exec(client, peer.get(), raw.daemon_session_id);
        TEST_ASSERT_EQ((raw_result.exit_code), (0));
        std::string raw_hex;
        for (const unsigned char byte : raw_result.output) {
            if (!std::isspace(byte))
                raw_hex.push_back(static_cast<char>(byte));
        }
        TEST_ASSERT_NE((raw_hex.find("5e434374726c2b4303")), (std::string::npos));

        for (const bool explicit_stop : {false, true}) {
            start.cmd =
                "stty -echo; printf 'READY\\n'; IFS= read -r value; printf 'DONE:%s\\n' \"$value\"";
            if (explicit_stop)
                start.cmd += "; sleep 30";
            const auto completed = exec_control(client, peer.get(), MessageKind::ExecOpen, start);
            const auto completed_log = exec.find_output(completed.daemon_session_id);
            wait_text(completed_log, "READY");
            const auto input = begin(completed.daemon_session_id, 5U);
            write_data(input, "done\n");
            wait_text(completed_log, "DONE:done");
            if (explicit_stop)
                stop(completed.daemon_session_id);
            // The C++ source publishes terminal after its controls end. Observe
            // the actual exit waiter instead of letting request FIN win a race.
            bool exited = false;
            const auto deadline = platform::monotonic_ms() + 3000U;
            while (!exited && platform::monotonic_ms() < deadline) {
                on_loop(loop, [&]() {
                    exited = exec.process_exited_for_testing(completed.daemon_session_id);
                });
                if (!exited)
                    platform::sleep_ms(1U);
            }
            TEST_ASSERT(exited);
            finish(input);
            response(input, MessageKind::ExecWriteResponse);
            const auto late_input = begin(completed.daemon_session_id, 1U);
            const auto late_error =
                decode_tlv<remote_exec::wire::ErrorReply>(response(late_input, MessageKind::Error));
            TEST_ASSERT_EQ((late_error.code), ("exec_session_exited"));
            TEST_ASSERT_EQ((late_error.message), (""));
            const auto captured = collect_exec(client, peer.get(), completed.daemon_session_id);
            TEST_ASSERT_NE((captured.output.find("DONE:done")), (std::string::npos));
            if (!explicit_stop)
                TEST_ASSERT_EQ((captured.exit_code), (0));
        }

        start.cmd = "stty raw -echo; printf 'READY\\n'; head -c 1 >/dev/null; "
                    "printf 'CONSUMED\\n'; sleep 30";
        const auto unfinished = exec_control(client, peer.get(), MessageKind::ExecOpen, start);
        const auto unfinished_log = exec.find_output(unfinished.daemon_session_id);
        wait_text(unfinished_log, "READY");
        const auto unfinished_input = begin(unfinished.daemon_session_id, 2U);
        write_data(unfinished_input, "x");
        wait_text(unfinished_log, "CONSUMED");
        stop(unfinished.daemon_session_id);
        response(unfinished_input, MessageKind::Error);
        const auto after_stop = begin(unfinished.daemon_session_id, 1U);
        response(after_stop, MessageKind::Error);
        (void)collect_exec(client, peer.get(), unfinished.daemon_session_id);

        // Cancellation remains active both before and after all declared bytes
        // reach the process, while the finite request still lacks its FIN.
        for (const std::uint64_t length : {3U, 100U}) {
            start.cmd = "stty raw -echo; printf 'READY\\n'; head -c 3 >/dev/null; printf "
                        "'CONSUMED\\n'; sleep 30";
            const auto partial = exec_control(client, peer.get(), MessageKind::ExecOpen, start);
            const auto partial_log = exec.find_output(partial.daemon_session_id);
            wait_text(partial_log, "READY");
            const auto partial_input = begin(partial.daemon_session_id, length);
            write_data(partial_input, "abc");
            wait_text(partial_log, "CONSUMED");
            TEST_ASSERT(client.reset_stream(partial_input));
            pump(client, peer.get());
            const auto stopped = platform::monotonic_ms() + 3000U;
            while (!partial_log->terminal() && platform::monotonic_ms() < stopped)
                platform::sleep_ms(1U);
            TEST_ASSERT(partial_log->terminal());
        }
#elif defined(REMOTE_EXEC_CPP_PLATFORM_WIN32)
        start.cmd = "--test-delay-ready 30000";
        const auto interrupt_started = platform::monotonic_ms();
        const auto windows_child = exec_control(client, peer.get(), MessageKind::ExecOpen, start);
        const auto windows_output = exec.find_output(windows_child.daemon_session_id);
        TEST_ASSERT(windows_output);
        wait_text(windows_output, "READY");
        std::uint32_t windows_interrupt;
        TEST_ASSERT(client.open_stream(&windows_interrupt));
        remote_exec::wire::ExecInterruptRequest interrupt_request;
        interrupt_request.daemon_session_id = windows_child.daemon_session_id;
        send_tlv(
            client,
            peer.get(),
            windows_interrupt,
            MessageKind::ExecInterruptRequest,
            interrupt_request
        );
        response(windows_interrupt, MessageKind::ExecInterruptResponse);
        const auto windows_result =
            collect_exec(client, peer.get(), windows_child.daemon_session_id);
        if (windows_result.exit_code == 0)
            TEST_FAIL_MESSAGE(
                "Windows interrupt candidate unexpectedly exited successfully after "
                + std::to_string(platform::monotonic_ms() - interrupt_started) + " ms; command=`"
                + start.cmd + "`; shell=`"
                + (start.shell.has ? start.shell.value : std::string("<default>")) + "`; session=`"
                + windows_child.daemon_session_id + "`; output=" + windows_result.output
            );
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

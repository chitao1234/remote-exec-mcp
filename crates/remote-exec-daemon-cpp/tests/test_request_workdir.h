#pragma once
#include "platform/platform_macro.h"

#include "test_image_limits.h"
#include "test_mux_peer.h"

namespace request_workdir_tests {

using namespace test_mux_peer;

template <typename Request>
std::uint32_t send_request(
    Connection& client,
    SOCKET fd,
    MessageKind kind,
    const Request& request
) {
    std::uint32_t stream;
    TEST_ASSERT(client.open_stream(&stream));
    send_tlv(client, fd, stream, kind, request);
    TEST_ASSERT(client.finish_stream(stream));
    pump(client, fd);
    return stream;
}

inline std::vector<std::uint8_t> read_reply(
    Connection& client,
    SOCKET fd,
    std::uint32_t stream,
    MessageKind expected
) {
    MessageKind kind;
    std::vector<std::uint8_t> body;
    TEST_ASSERT(read_one(client, fd, stream, &kind, &body));
    if (kind != expected) {
        if (kind == MessageKind::Error)
            TEST_FAIL_MESSAGE(decode_tlv<remote_exec::wire::Error>(body).message);
        TEST_FAIL_MESSAGE("unexpected mux reply kind " + std::to_string(static_cast<int>(kind)));
    }
    return body;
}

inline void expect_error(Connection& client, SOCKET fd, std::uint32_t stream, const char* code) {
    const auto error =
        decode_tlv<remote_exec::wire::Error>(read_reply(client, fd, stream, MessageKind::Error));
    if (error.code != code)
        TEST_FAIL_MESSAGE(
            "expected " + std::string(code) + ", received " + error.code + ": " + error.message
        );
}

inline void exercise_file_paths(Connection& client, SOCKET fd, const test_fs::path& root) {
    remote_exec::wire::FileReadRequest read;
    read.path = test_fs::name_string("allowed/marker.txt");
    read.limit = 10U;
    read.max_bytes = 1024U;
    auto stream = send_request(client, fd, MessageKind::FileReadRequest, read);
    const auto text = read_reply(client, fd, stream, MessageKind::RawData);
    TEST_ASSERT_NE(
        (std::string(text.begin(), text.end()).find("allowed-marker")),
        (std::string::npos)
    );
    const auto complete = decode_tlv<remote_exec::wire::FileReadComplete>(
        read_reply(client, fd, stream, MessageKind::FileReadComplete)
    );
    TEST_ASSERT(complete.lines_returned == 1U && complete.eof);

    read.path = test_fs::name_string("blocked/marker.txt");
    stream = send_request(client, fd, MessageKind::FileReadRequest, read);
    expect_error(client, fd, stream, "sandbox_denied");

    TEST_ASSERT(client.open_stream(&stream));
    send_file_write(client, fd, stream, test_fs::name_string("allowed/new.txt"), "before\n", 1024U);
    const auto write = decode_tlv<remote_exec::wire::FileWriteResponse>(
        read_reply(client, fd, stream, MessageKind::FileWriteResponse)
    );
    TEST_ASSERT(write.created);
    TEST_ASSERT_EQ((test_fs::read_file_bytes(root / "allowed" / "new.txt")), ("before\n"));

    TEST_ASSERT(client.open_stream(&stream));
    send_file_write(client, fd, stream, test_fs::name_string("blocked/new.txt"), "denied\n", 1024U);
    expect_error(client, fd, stream, "sandbox_denied");
    TEST_ASSERT(!test_fs::exists(root / "blocked" / "new.txt"));

    remote_exec::wire::FileEditRequest edit;
    edit.path = test_fs::name_string("allowed/new.txt");
    edit.old_string = "before";
    edit.new_string = "after";
    edit.max_bytes = 1024U;
    stream = send_request(client, fd, MessageKind::FileEditRequest, edit);
    const auto edited = decode_tlv<remote_exec::wire::FileEditResponse>(
        read_reply(client, fd, stream, MessageKind::FileEditResponse)
    );
    TEST_ASSERT_EQ((edited.replacements), (1U));
    TEST_ASSERT_EQ((test_fs::read_file_bytes(root / "allowed" / "new.txt")), ("after\n"));

    const auto edit_target = root / "allowed" / "new.txt";
    const std::string original = "first\r\nsecond\r\nsecond\r\n";
    test_fs::write_file_bytes(edit_target, original);
    edit.replace_all = false;
    edit.old_string = "missing";
    stream = send_request(client, fd, MessageKind::FileEditRequest, edit);
    expect_error(client, fd, stream, "file_old_string_not_found");
    TEST_ASSERT_EQ((test_fs::read_file_bytes(edit_target)), (original));

    edit.old_string = "second";
    stream = send_request(client, fd, MessageKind::FileEditRequest, edit);
    expect_error(client, fd, stream, "file_old_string_ambiguous");
    TEST_ASSERT_EQ((test_fs::read_file_bytes(edit_target)), (original));

    edit.path = test_fs::name_string("blocked/marker.txt");
    edit.old_string = "blocked-marker";
    stream = send_request(client, fd, MessageKind::FileEditRequest, edit);
    expect_error(client, fd, stream, "sandbox_denied");
    TEST_ASSERT_EQ(
        (test_fs::read_file_bytes(root / "blocked" / "marker.txt")),
        ("blocked-marker\n")
    );
}

inline void exercise_patch_and_image(Connection& client, SOCKET fd, const test_fs::path& root) {
    remote_exec::wire::PatchApplyRequest patch;
    patch.patch = "*** Begin Patch\n*** Add File: " + test_fs::name_string("patch.txt")
                  + "\n+patched\n*** End Patch\n";
    patch.workdir.has = true;
    patch.workdir.value = test_fs::name_string("allowed");
    auto stream = send_request(client, fd, MessageKind::PatchApplyRequest, patch);
    const auto applied = decode_tlv<remote_exec::wire::PatchApplyResponse>(
        read_reply(client, fd, stream, MessageKind::PatchApplyResponse)
    );
    TEST_ASSERT_EQ((applied.updated_paths.size()), (1U));
    TEST_ASSERT_EQ((test_fs::read_file_bytes(root / "allowed" / "patch.txt")), ("patched\n"));
    TEST_ASSERT(!test_fs::exists(root / "patch.txt"));

    patch.workdir.value = test_fs::name_string("blocked");
    stream = send_request(client, fd, MessageKind::PatchApplyRequest, patch);
    expect_error(client, fd, stream, "sandbox_denied");
    TEST_ASSERT(!test_fs::exists(root / "blocked" / "patch.txt"));

    const auto png = image_limit_tests::png(1U, 1U);
    image_limit_tests::write(root / "allowed" / "image.png", png);
    image_limit_tests::write(root / "blocked" / "image.png", image_limit_tests::png(2U, 2U));
    remote_exec::wire::ImageReadRequest image;
    image.path = test_fs::name_string("image.png");
    image.workdir.has = true;
    image.workdir.value = test_fs::name_string("allowed");
    stream = send_request(client, fd, MessageKind::ImageReadRequest, image);
    TEST_ASSERT_EQ((read_reply(client, fd, stream, MessageKind::RawData)), (png));
    const auto result = decode_tlv<remote_exec::wire::ImageReadComplete>(
        read_reply(client, fd, stream, MessageKind::ImageReadComplete)
    );
    TEST_ASSERT_EQ((result.mime_type), ("image/png"));

    image.path = test_fs::name_string("../blocked/image.png");
    stream = send_request(client, fd, MessageKind::ImageReadRequest, image);
    expect_error(client, fd, stream, "sandbox_denied");
}

inline void abandon_exec_best_effort(Connection& client, SOCKET fd, const std::string& session_id) {
    try {
        const auto started = started_exec_streams.find(session_id);
        if (started != started_exec_streams.end()) {
            (void)client.reset_stream(started->second);
            started_exec_streams.erase(started);
        }

        std::uint32_t release_stream = 0U;
        if (client.open_stream(&release_stream)) {
            remote_exec::wire::ExecRelease release;
            release.daemon_session_id = session_id;
            release.mode = remote_exec::wire::ExecReleaseMode::abandon(
                remote_exec::wire::ExecCloseCause::Abandoned
            );
            const auto frame = request_frame(MessageKind::ExecRelease, release);
            if (client.write_stream(release_stream, frame.data(), frame.size()))
                (void)client.finish_stream(release_stream);
        }
    } catch (...) {
        // Session cleanup is not part of this request-validation test.
    }

    const auto pending = client.take_output();
    for (std::size_t offset = 0U; offset < pending.size();) {
        const int sent = send_bounded(
            fd,
            reinterpret_cast<const char*>(pending.data()) + offset,
            pending.size() - offset,
            0
        );
        if (sent < 0) {
            if (test_net::interrupted(last_socket_error()))
                continue;
            break;
        }
        if (sent == 0)
            break;
        offset += static_cast<std::size_t>(sent);
    }
}

inline void exercise_exec_options(Connection& client, SOCKET fd) {
    // Keep the child alive while the invalid resize requests are sent. A
    // short command such as `type` makes this test depend on process exit
    // scheduling, which is especially visible on legacy Windows.
    remote_exec::wire::ExecStartRequest start =
        test_commands::exec_hold_request(30000UL, test_fs::name_string("marker.txt"));
    start.login.has = true;
    start.login.value = false;
    start.workdir.has = true;
    start.workdir.value = test_fs::name_string("allowed");

    const auto opened = exec_control(client, fd, MessageKind::ExecOpen, start);
    ExecInputRequest resize;
    resize.daemon_session_id = opened.daemon_session_id;
    resize.pty_size.has = true;
    for (const bool zero_rows : {true, false}) {
        resize.pty_size.value.rows = zero_rows ? 0U : 24U;
        resize.pty_size.value.cols = zero_rows ? 80U : 0U;
        std::uint32_t stream;
        TEST_ASSERT(client.open_stream(&stream));
        send_exec_write(client, fd, stream, resize);
        expect_error(client, fd, stream, "invalid_pty_size");
    }

    // This case checks request validation while an exec session is live. Its
    // natural exit status and termination behavior are outside the test, so
    // abandon it without waiting for an exit or asserting cleanup success.
    abandon_exec_best_effort(client, fd, opened.daemon_session_id);

#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
    start.cmd = "printf '%s:' \"$0\"; cat marker.txt";
    start.shell.has = true;
    start.shell.value = "/bin/./sh";
    const auto shell_opened = exec_control(client, fd, MessageKind::ExecOpen, start);
    const auto shell_output = collect_exec(client, fd, shell_opened.daemon_session_id);
    TEST_ASSERT_EQ((shell_output.output), ("/bin/./sh:allowed-marker\n"));
#endif

    const auto expect_start_error = [&](const char* code) {
        std::uint32_t stream;
        TEST_ASSERT(client.open_stream(&stream));
        send_tlv(
            client,
            fd,
            stream,
            MessageKind::ExecOpen,
            remote_exec::wire::ExecOpen::start(start)
        );
        expect_error(client, fd, stream, code);
    };
    start.workdir.value = test_fs::name_string("blocked");
    expect_start_error("sandbox_denied");
    start.workdir.value = test_fs::name_string("allowed");
    start.tty = true;
    expect_start_error("tty_unsupported");
}

inline void run() {
    const auto root = test_fs::unique_test_root("cpp-request-workdir");
    test_fs::create_directories(root / "allowed");
    test_fs::create_directories(root / "blocked");
    test_fs::write_file_bytes(root / "marker.txt", "default-marker\n");
    test_fs::write_file_bytes(root / "allowed" / "marker.txt", "allowed-marker\n");
    test_fs::write_file_bytes(root / "blocked" / "marker.txt", "blocked-marker\n");
    {
        DaemonConfig config;
        config.target = "request-workdir";
        config.daemon_id = config.target;
        config.default_workdir = root.string();
        config.exec_replay.dir = (root / "replay").string();
        config.sandbox_configured = true;
        config.sandbox.exec_cwd.deny.push_back((root / "blocked").string());
        config.sandbox.read.deny = config.sandbox.exec_cwd.deny;
        config.sandbox.write.deny = config.sandbox.exec_cwd.deny;
        AppSandboxState sandbox;
        sandbox.enabled = true;
        sandbox.compiled = compile_filesystem_sandbox(config.sandbox);
        AppMetadata metadata;
        metadata.daemon_instance_id = "request-workdir-instance";
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
        metadata.default_shell = platform::resolve_default_shell("");
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
        metadata.default_shell = "/bin/sh";
#endif
        metadata.capabilities = detect_daemon_capabilities(config);
        metadata.capabilities.supports_pty = false;
        MuxRpc rpc(config, metadata, sandbox);
        EventLoop loop;
        BlockingPool pool(1U, 8U);
        const PathResolutionContext paths(
            config.default_workdir,
            config.windows_posix_root,
            sandbox.active()
        );
        const ExecRequestContext
            context(paths, metadata.capabilities, metadata.default_shell, false);
        ExecService exec(
            context,
            config.target,
            metadata.daemon_instance_id,
            config.stdin_write_timeout_ms,
            config.max_open_sessions,
            config.allow_exec,
            &loop,
            &pool,
            config.exec_replay,
            config.daemon_id
        );
        MuxService service(config, metadata, &exec, &pool, {&loop}, [](std::size_t) {}, {}, &rpc);
        std::thread owner([&]() { loop.run(); });
        Connection client(Mode::Client);
        UniqueSocket peer(connect_mux_service(service, loop, 1U, "workdir-owner", client));
        exercise_exec_options(client, peer.get());
        exercise_file_paths(client, peer.get(), root);
        exercise_patch_and_image(client, peer.get(), root);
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

} // namespace request_workdir_tests

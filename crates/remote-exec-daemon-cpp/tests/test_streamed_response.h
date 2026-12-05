#pragma once
#include "platform/platform_macro.h"

#include "test_image_limits.h"
#include "test_transfer_lifecycle.h"

namespace streamed_response_tests {

// Keep the real session, producer, connection and peer windows in the path.
// Holding receive credit exercises backpressure without timed sleeps.
struct ConnectionHarness {
    test_fs::path root = test_fs::unique_test_root("cpp-streamed-response");
    DaemonConfig config;
    AppMetadata metadata;
    AppSandboxState sandbox;
    std::unique_ptr<MuxRpc> rpc;
    EventLoop loop;
    BlockingPool pool{1U, 8U};
    std::shared_ptr<MuxConnection> connection;
    Connection client{Mode::Client};
    UniqueSocket peer;
    std::thread owner;

    ConnectionHarness() {
        test_fs::create_directories(root);
        config.default_workdir = root.string();
        config.target = "streamed-response";
        config.daemon_id = config.target;
        metadata.daemon_instance_id = "streamed-instance";
        rpc.reset(new MuxRpc(config, metadata, test_mux_peer::path_context(config, sandbox)));
        SOCKET sockets[2];
        test_net::connected_pair(sockets);
        peer.reset(sockets[1]);
        TEST_ASSERT(socket_set_nonblocking(sockets[0], true));
        MuxSession::Options options;
        options.config = &config;
        options.metadata = &metadata;
        options.mux_rpc = rpc.get();
        options.pool = &pool;
        connection = std::make_shared<MuxConnection>(
            1U,
            0U,
            make_socket_stream(UniqueSocket(sockets[0])),
            &loop,
            nullptr,
            options
        );
        connection->start("");
        owner = std::thread([&]() { loop.run(); });
        reset_pending_events();
        std::uint32_t control;
        TEST_ASSERT(client.open_stream(&control));
        send_tlv(client, peer.get(), control, MessageKind::Hello, hello_body("image-owner"));
        MessageKind kind;
        std::vector<std::uint8_t> welcome;
        TEST_ASSERT(read_one(client, peer.get(), control, &kind, &welcome));
        TEST_ASSERT_EQ((kind), (MessageKind::Welcome));
        activate_candidate(client, peer.get(), control, welcome);
    }
    ~ConnectionHarness() {
        on_loop(loop, [&]() { connection->close(); });
        pool.stop();
        on_loop(loop, [&]() { loop.stop(); });
        owner.join();
        test_fs::remove_all(root);
    }
    void drain_work() { drain_pool_work(pool, loop); }
    std::uint32_t begin_image(const std::string& path = "image.png") {
        std::uint32_t stream;
        TEST_ASSERT(client.open_stream(&stream));
        remote_exec::wire::ImageReadRequest request;
        request.path = path;
        request.detail.has = true;
        request.detail.value = "original";
        send_tlv(client, peer.get(), stream, MessageKind::ImageReadRequest, request);
        TEST_ASSERT(client.finish_stream(stream));
        pump(client, peer.get());
        return stream;
    }
    OwnedBytes receive_chunk(std::uint32_t stream, bool consume) {
        Event data;
        TEST_ASSERT(wait_event(client, peer.get(), EventType::StreamData, stream, 3000U, &data));
        if (consume) {
            // Parsing FIN can already retire a fully closed peer stream before
            // its final queued data event reaches this application consumer.
            (void)client.consume_stream(stream, data.data.size());
            TEST_ASSERT(!client.failed());
            pump(client, peer.get());
        }
        return std::move(data.data);
    }
    void receive(std::uint32_t stream, std::vector<std::uint8_t>* bytes, bool consume) {
        receive_chunk(stream, consume).for_each([&](ByteView part) {
            bytes->insert(bytes->end(), part.data, part.data + part.size);
        });
    }
    void hold_initial_window(std::uint32_t stream, std::vector<std::uint8_t>* bytes) {
        while (bytes->size() < remote_exec::mux::YAMUX_INITIAL_WINDOW)
            receive(stream, bytes, false);
        TEST_ASSERT_EQ((bytes->size()), (remote_exec::mux::YAMUX_INITIAL_WINDOW));
        native_ping(client, peer.get(), 713U);
        drain_work();
        on_loop(loop, [&]() {
            // The response is larger than the entire connection budget, yet
            // only its current independent read block is retained while stuck.
            TEST_ASSERT(connection->queued_stream_bytes(stream) > 0U);
            TEST_ASSERT(connection->retained_for_testing(stream) <= 64U * 1024U);
            TEST_ASSERT(connection->buffered_for_testing() <= 128U * 1024U);
            TEST_ASSERT(!connection->closed());
        });
    }
};

inline void test_image_path_errors_over_mux() {
    ConnectionHarness harness;
    const auto missing = harness.root / "missing.png";
    const auto directory = harness.root / "image-dir";
    test_fs::create_directories(directory);
    auto expect_error = [&](const test_fs::path& path, const char* code, int native_code) {
        const auto stream = harness.begin_image(path.filename().string());
        MessageKind kind;
        std::vector<std::uint8_t> body;
        TEST_ASSERT(read_one(harness.client, harness.peer.get(), stream, &kind, &body));
        TEST_ASSERT_EQ((kind), (MessageKind::Error));
        const auto error = decode_tlv<remote_exec::wire::ErrorReply>(body);
        if (error.code != code)
            TEST_FAIL_MESSAGE(
                "image " + path.filename().string() + ": " + error.code + ": " + error.message
            );
        TEST_ASSERT(!error.message.empty());
        TEST_ASSERT(
            extension_string(error.details, "path").find(path.filename().string())
            != std::string::npos
        );
        if (native_code) {
            TEST_ASSERT(error.system.has);
            TEST_ASSERT(error.system.value.os_code.has);
            TEST_ASSERT_EQ((error.system.value.os_code.value), (native_code));
        }
    };
    expect_error(missing, "image_missing", ENOENT);
    expect_error(directory, "image_not_file", 0);
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
    const auto loop = harness.root / "image-loop.png";
    test_fs::create_symlink(loop.filename(), loop);
    expect_error(loop, "file_read_failed", ELOOP);
    if (geteuid() != 0) {
        const auto unreadable = harness.root / "unreadable.png";
        image_limit_tests::write(unreadable, image_limit_tests::png(1U, 1U));
        TEST_ASSERT(path_utils::set_path_mode(unreadable.string(), 0U));
        expect_error(unreadable, "file_permission_denied", EACCES);
    }
#endif
    native_ping(harness.client, harness.peer.get(), 714U);
}

inline std::vector<std::uint8_t> large_image() {
    auto image = image_limit_tests::png(1U, 1U);
    image.resize(20U * 1024U * 1024U, 0x5aU);
    return image;
}

struct CompletedImage {
    std::vector<std::uint8_t> bytes;
    remote_exec::wire::ImageReadComplete metadata;
};

inline CompletedImage decode_completed_image(const std::vector<std::uint8_t>& frames) {
    CompletedImage result;
    std::size_t offset = 0U;
    bool complete = false;
    while (offset < frames.size()) {
        MessageKind kind;
        std::vector<std::uint8_t> body;
        std::size_t consumed;
        const std::vector<std::uint8_t> remaining(frames.begin() + offset, frames.end());
        TEST_ASSERT(remote_exec::mux::decode_envelope(remaining, &kind, &body, &consumed));
        offset += consumed;
        TEST_ASSERT(!complete);
        if (kind == MessageKind::RawData) {
            result.bytes.insert(result.bytes.end(), body.begin(), body.end());
        } else {
            TEST_ASSERT_EQ((kind), (MessageKind::ImageReadComplete));
            result.metadata = decode_tlv<remote_exec::wire::ImageReadComplete>(body);
            complete = true;
        }
    }
    TEST_ASSERT(complete);
    return result;
}

} // namespace streamed_response_tests

void test_twenty_mib_image_streams_through_a_smaller_connection_budget() {
    streamed_response_tests::ConnectionHarness fixture;
    const image_limit_tests::PaddedPng image(20U * 1024U * 1024U, 0x5aU);
    TEST_ASSERT(image.size() > MuxConnection::budget_for_testing());
    image.write(fixture.root / "image.png");
    const auto stream = fixture.begin_image();
    std::vector<std::uint8_t> received;
    fixture.hold_initial_window(stream, &received);
    TEST_ASSERT(fixture.client.consume_stream(stream, received.size()));
    pump(fixture.client, fixture.peer.get());
    remote_exec::mux::EnvelopeReader reader;
    TEST_ASSERT(reader.append(OwnedBytes(std::move(received))));
    std::size_t offset = 0U;
    for (;;) {
        remote_exec::mux::Envelope frame;
        const auto status = reader.next(0U, &frame);
        TEST_ASSERT_NE((status), (remote_exec::mux::EnvelopeStatus::Invalid));
        if (status == remote_exec::mux::EnvelopeStatus::Ok) {
            if (frame.kind == MessageKind::ImageReadComplete) {
                const auto metadata =
                    decode_tlv<remote_exec::wire::ImageReadComplete>(frame.body.flatten());
                TEST_ASSERT_EQ((metadata.mime_type), ("image/png"));
                TEST_ASSERT(metadata.detail.has && metadata.detail.value == "original");
                break;
            }
            TEST_ASSERT_EQ((frame.kind), (MessageKind::RawData));
            // Check every payload byte while its received backing is owned by
            // this frame. Keep only parser fragments, not another 20 MiB copy.
            frame.body.for_each([&](ByteView part) {
                image.check(offset, part);
                offset += part.size;
            });
        } else {
            TEST_ASSERT(reader.append(fixture.receive_chunk(stream, true)));
        }
    }
    TEST_ASSERT_EQ((offset), (image.size()));
    TEST_ASSERT(reader.empty());
    Event finished;
    TEST_ASSERT(wait_event(
        fixture.client,
        fixture.peer.get(),
        EventType::StreamClosed,
        stream,
        3000U,
        &finished
    ));
    fixture.drain_work();
    on_loop(fixture.loop, [&]() {
        TEST_ASSERT_EQ((fixture.connection->retained_for_testing(stream)), (0U));
        TEST_ASSERT_EQ((fixture.connection->queued_stream_bytes(stream)), (0U));
        TEST_ASSERT(!fixture.connection->closed());
    });
    test_fs::remove_all(fixture.root / "image.png");
}

void test_backpressured_image_cancel_and_disconnect_release_the_file() {
    const std::size_t image_bytes =
        test_assert::reduced_mux_profile_enabled() ? 512U * 1024U : 20U * 1024U * 1024U;
    for (const auto disconnect : {false, true}) {
        streamed_response_tests::ConnectionHarness fixture;
        const auto path = fixture.root / "image.png";
        image_limit_tests::PaddedPng(image_bytes, 0x5aU).write(path);
        const auto stream = fixture.begin_image();
        std::vector<std::uint8_t> prefix;
        fixture.hold_initial_window(stream, &prefix);
        if (disconnect) {
            on_loop(fixture.loop, [&]() { fixture.connection->close(); });
        } else {
            TEST_ASSERT(fixture.client.reset_stream(stream));
            pump(fixture.client, fixture.peer.get());
            native_ping(fixture.client, fixture.peer.get(), 714U);
        }
        fixture.drain_work();
        on_loop(fixture.loop, [&]() {
            TEST_ASSERT_EQ((fixture.connection->retained_for_testing(stream)), (0U));
            TEST_ASSERT_EQ((fixture.connection->queued_stream_bytes(stream)), (0U));
            TEST_ASSERT_EQ((fixture.connection->closed()), (disconnect));
        });
        // Native Windows also rejects this removal while the producer still
        // owns its open file, so the same test covers actual handle cleanup.
        test_fs::remove_all(path);
        TEST_ASSERT(!test_fs::exists(path));
    }
}

void test_image_response_uses_small_independent_fragments_and_waits_for_drain() {
    std::atomic<bool> sent(false);
    bool finished = false;
    std::size_t queued = 0U;
    unsigned fragments = 0U;
    std::vector<std::uint8_t> received;
    auto image = image_limit_tests::png(1U, 1U);
    image.resize(3U * 64U * 1024U + 17U, 0x5aU);
    TransferHarness fixture;
    image_limit_tests::write(fixture.root / "image.png", image);
    on_loop(fixture.loop, [&]() {
        fixture.queued_bytes = [&](std::uint32_t id) { return id == 3U ? queued : 0U; };
        fixture.send_override = [&](std::uint32_t id, OwnedBytes& bytes, bool finish) {
            TEST_ASSERT(id == 3U && !queued && !finished);
            TEST_ASSERT(bytes.size() <= 64U * 1024U);
            TEST_ASSERT(bytes.retained_size() <= 64U * 1024U);
            queued = bytes.size();
            const auto part = bytes.flatten();
            received.insert(received.end(), part.begin(), part.end());
            bytes.clear();
            ++fragments;
            finished = finish;
            sent.store(true);
            return MuxSendResult::Accepted;
        };
        fixture.session->on_stream_opened(3U);
    });
    fixture.feed(3U, MessageKind::ImageReadRequest, [&]() {
        remote_exec::wire::ImageReadRequest request;
        request.path = "image.png";
        request.detail.has = true;
        request.detail.value = "original";
        return request;
    }());
    for (;;) {
        TEST_ASSERT_ATOMIC_TRUE((sent), (3000U));
        fixture.drain_work();
        bool done = false;
        on_loop(fixture.loop, [&]() {
            const auto before = fragments;
            // Extra writable notifications while the previous block remains
            // queued must not read another block or enqueue duplicate bytes.
            fixture.session->on_stream_writable(3U);
            TEST_ASSERT_EQ((fragments), (before));
            done = finished;
            if (!done) {
                queued = 0U;
                sent.store(false);
                fixture.session->on_stream_writable(3U);
            }
        });
        if (done)
            break;
    }
    on_loop(fixture.loop, [&]() {
        const auto decoded = streamed_response_tests::decode_completed_image(received);
        TEST_ASSERT_EQ((decoded.bytes), (image));
        TEST_ASSERT_EQ((decoded.metadata.mime_type), ("image/png"));
        TEST_ASSERT(decoded.metadata.detail.has && decoded.metadata.detail.value == "original");
        TEST_ASSERT(fragments >= 4U); // Last data and terminal share one producer result.
        TEST_ASSERT_EQ((fixture.resets.load()), (0U));
    });
}

void test_image_response_truncation_returns_error_without_publishing_success() {
    std::atomic<bool> sent(false);
    std::size_t queued = 0U;
    unsigned fragments = 0U;
    remote_exec::wire::ErrorReply failure;
    auto image = image_limit_tests::png(1U, 1U);
    image.resize(2U * 64U * 1024U, 0x55U);
    TransferHarness fixture;
    const auto path = fixture.root / "image.png";
    image_limit_tests::write(path, image);
    on_loop(fixture.loop, [&]() {
        fixture.queued_bytes = [&](std::uint32_t id) { return id == 3U ? queued : 0U; };
        fixture.send_override = [&](std::uint32_t, OwnedBytes& bytes, bool finish) {
            if (finish) {
                MessageKind kind;
                std::vector<std::uint8_t> body;
                std::size_t consumed;
                TEST_ASSERT(remote_exec::mux::decode_envelope(bytes, &kind, &body, &consumed));
                TEST_ASSERT_EQ((kind), (MessageKind::Error));
                const auto error = decode_tlv<remote_exec::wire::ErrorReply>(body);
                TEST_ASSERT_EQ((error.code), ("file_read_failed"));
                failure = error;
            }
            ++fragments;
            queued = bytes.size();
            bytes.clear();
            sent.store(true);
            return MuxSendResult::Accepted;
        };
        fixture.session->on_stream_opened(3U);
    });
    fixture.feed(3U, MessageKind::ImageReadRequest, [&]() {
        remote_exec::wire::ImageReadRequest request;
        request.path = "image.png";
        return request;
    }());
    TEST_ASSERT_ATOMIC_TRUE((sent), (3000U));
    fixture.drain_work();
    test_fs::write_file_bytes(path, "short");
    on_loop(fixture.loop, [&]() {
        queued = 0U;
        fixture.session->on_stream_writable(3U);
    });
    fixture.drain_work();
    on_loop(fixture.loop, [&]() {
        TEST_ASSERT_EQ((fragments), (2U));
        TEST_ASSERT_EQ((extension_string(failure.details, "reason")), ("source_truncated"));
        TEST_ASSERT(failure.details.get("path") != nullptr);
        TEST_ASSERT(failure.details.get("offset") != nullptr);
        TEST_ASSERT_EQ((fixture.resets.load()), (0U));
    });
}

void test_image_stream_idle_counts_only_its_own_transport_progress() {
    const std::size_t window = remote_exec::mux::YAMUX_INITIAL_WINDOW;
    const unsigned long idle_ms = 500U;
    for (const bool stalled : {false, true}) {
        streamed_response_tests::ConnectionHarness fixture;
        auto image = image_limit_tests::png(1U, 1U);
        image.resize(3U * window, 0x55U);
        image_limit_tests::write(fixture.root / "image.png", image);
        on_loop(fixture.loop, [&]() { fixture.config.request_timeout_ms = idle_ms; });
        const auto stream = fixture.begin_image();
        std::vector<std::uint8_t> received;
        fixture.hold_initial_window(stream, &received);
        for (unsigned i = 0U; i < 4U; ++i) {
            platform::sleep_ms(idle_ms / 3U);
            native_ping(fixture.client, fixture.peer.get(), 714U + i);
            if (!stalled) {
                // Replenish exactly enough credit for another half-window.
                const auto next = received.size() + window / 2U;
                TEST_ASSERT(fixture.client.consume_stream(stream, window / 2U));
                pump(fixture.client, fixture.peer.get());
                while (received.size() < next)
                    fixture.receive(stream, &received, false);
            }
        }
        if (stalled) {
            Event reset;
            TEST_ASSERT(wait_event(
                fixture.client,
                fixture.peer.get(),
                EventType::StreamReset,
                stream,
                3000U,
                &reset
            ));
            native_ping(fixture.client, fixture.peer.get(), 720U);
        } else {
            // The image payload filled the final half-window. Release credit
            // to receive the remainder and the authoritative terminal frame.
            TEST_ASSERT(fixture.client.consume_stream(stream, window / 2U));
            pump(fixture.client, fixture.peer.get());
            Event event;
            TEST_ASSERT(wait_event(
                fixture.client,
                fixture.peer.get(),
                EventType::StreamClosed,
                stream,
                3000U,
                &event
            ));
            for (auto it = pending_events.begin(); it != pending_events.end();) {
                if (it->stream_id == stream && it->type == EventType::StreamData) {
                    it->data.for_each([&](ByteView part) {
                        received.insert(received.end(), part.data, part.data + part.size);
                    });
                    it = pending_events.erase(it);
                } else {
                    ++it;
                }
            }
            TEST_ASSERT_EQ(streamed_response_tests::decode_completed_image(received).bytes, image);
        }
    }
}

void test_file_write_idle_tracks_received_body_bytes() {
    streamed_response_tests::ConnectionHarness fixture;
    const unsigned long idle_ms = 500U;
    on_loop(fixture.loop, [&]() { fixture.config.request_timeout_ms = idle_ms; });
    std::uint32_t stream;
    TEST_ASSERT(fixture.client.open_stream(&stream));

    remote_exec::wire::FileWriteStart request;
    request.path = "stream.txt";
    request.content_bytes = 4U;
    send_tlv(fixture.client, fixture.peer.get(), stream, MessageKind::FileWriteStart, request);

    // Deliver one RawData envelope in pieces. The stream stays active while
    // finishing the envelope takes longer than its initial request deadline.
    const auto frame =
        mux_session_detail::EncodedMessage::raw_data(std::vector<std::uint8_t>{'a', 'b', 'c', 'd'})
            .take_envelope(0U)
            .flatten();
    for (const auto byte : frame) {
        platform::sleep_ms(idle_ms / 4U);
        TEST_ASSERT(fixture.client.write_stream(stream, &byte, 1U));
        pump(fixture.client, fixture.peer.get());
    }
    TEST_ASSERT(fixture.client.finish_stream(stream));
    pump(fixture.client, fixture.peer.get());
    MessageKind kind;
    std::vector<std::uint8_t> body;
    TEST_ASSERT(read_one(fixture.client, fixture.peer.get(), stream, &kind, &body));
    TEST_ASSERT_EQ(kind, MessageKind::FileWriteResponse);
    TEST_ASSERT_EQ(test_fs::read_file_bytes(fixture.root / "stream.txt"), "abcd");
}

class CleanupObservedResponse : public MuxRpc::Result::Producer {
public:
    explicit CleanupObservedResponse(std::shared_ptr<std::promise<std::thread::id>> done)
        : done_(std::move(done)) {}
    ~CleanupObservedResponse() override { done_->set_value(std::this_thread::get_id()); }
    MuxRpc::Result::Chunk next(std::size_t) override { return {OwnedBytes(), true}; }

private:
    std::shared_ptr<std::promise<std::thread::id>> done_;
};

void test_response_source_cleanup_remains_worker_owned_when_pool_is_full() {
    const auto destroyed = std::make_shared<std::promise<std::thread::id>>();
    auto done = destroyed->get_future();
    TransferHarness fixture(1U);
    {
        PoolGate gate(fixture.pool, 1U);
        TEST_ASSERT(fixture.pool.post([]() {}));
        auto result =
            MuxRpc::Result::produced(std::make_shared<CleanupObservedResponse>(destroyed));
        result.defer_cleanup(&fixture.pool);
        auto source = result.take_producer();
        on_loop(fixture.loop, [&]() { source.reset(); });
        TEST_ASSERT_EQ(
            (done.wait_for(std::chrono::milliseconds(0))),
            (std::future_status::timeout)
        );
    }
    TEST_ASSERT_EQ(
        (done.wait_for(std::chrono::milliseconds(test_assert::timeout_ms(3000UL)))),
        (std::future_status::ready)
    );
    TEST_ASSERT_NE((done.get()), (fixture.owner.get_id()));
}

void run_streamed_response_tests() {
    TEST_RUN(streamed_response_tests::test_image_path_errors_over_mux());
    if (test_assert::reduced_mux_profile_enabled()) {
        std::fprintf(
            stderr,
            "[ SKIPPED ] test_twenty_mib_image_streams_through_a_smaller_connection_budget() "
            "in REDUCED profile\n"
        );
    } else {
        TEST_RUN(test_twenty_mib_image_streams_through_a_smaller_connection_budget());
    }
    TEST_RUN(test_backpressured_image_cancel_and_disconnect_release_the_file());
    TEST_RUN(test_image_response_uses_small_independent_fragments_and_waits_for_drain());
    TEST_RUN(test_image_response_truncation_returns_error_without_publishing_success());
    TEST_RUN(test_image_stream_idle_counts_only_its_own_transport_progress());
    TEST_RUN(test_file_write_idle_tracks_received_body_bytes());
    TEST_RUN(test_response_source_cleanup_remains_worker_owned_when_pool_is_full());
}

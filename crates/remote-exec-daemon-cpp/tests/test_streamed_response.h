#pragma once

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
        rpc.reset(new MuxRpc(config, metadata, sandbox));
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
        send_fixture(client, peer.get(), control, MessageKind::Hello, hello_body("image-owner"));
        MessageKind kind;
        std::vector<std::uint8_t> welcome;
        TEST_ASSERT(read_one(client, peer.get(), control, &kind, &welcome));
        TEST_ASSERT(kind == MessageKind::Welcome);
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
    std::uint32_t begin_image() {
        std::uint32_t stream;
        TEST_ASSERT(client.open_stream(&stream));
        remote_exec::wire::ImageReadRequest request;
        request.path = "image.png";
        request.detail.has = true;
        request.detail.value = "original";
        send_tlv(client, peer.get(), stream, MessageKind::ImageReadRequest, request);
        TEST_ASSERT(client.finish_stream(stream));
        pump(client, peer.get());
        return stream;
    }
    void receive(std::uint32_t stream, std::vector<std::uint8_t>* bytes, bool consume) {
        Event data;
        TEST_ASSERT(wait_event(client, peer.get(), EventType::StreamData, stream, 3000U, &data));
        data.data.for_each([&](ByteView part) {
            bytes->insert(bytes->end(), part.data, part.data + part.size);
        });
        if (consume) {
            // Parsing FIN can already retire a fully closed peer stream before
            // its final queued data event reaches this application consumer.
            (void)client.consume_stream(stream, data.data.size());
            TEST_ASSERT(!client.failed());
            pump(client, peer.get());
        }
    }
    void hold_initial_window(std::uint32_t stream, std::vector<std::uint8_t>* bytes) {
        while (bytes->size() < remote_exec::mux::YAMUX_INITIAL_WINDOW)
            receive(stream, bytes, false);
        TEST_ASSERT(bytes->size() == remote_exec::mux::YAMUX_INITIAL_WINDOW);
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

inline std::vector<std::uint8_t> large_image() {
    auto image = image_limit_tests::png(1U, 1U);
    image.resize(20U * 1024U * 1024U, 0x5aU);
    return image;
}

} // namespace streamed_response_tests

void test_twenty_mib_image_streams_through_a_smaller_connection_budget() {
    streamed_response_tests::ConnectionHarness fixture;
    const auto image = streamed_response_tests::large_image();
    TEST_ASSERT(image.size() > MuxConnection::budget_for_testing());
    image_limit_tests::write(fixture.root / "image.png", image);
    const auto stream = fixture.begin_image();
    std::vector<std::uint8_t> received;
    received.reserve(image.size() + 1024U);
    fixture.hold_initial_window(stream, &received);
    TEST_ASSERT(fixture.client.consume_stream(stream, received.size()));
    pump(fixture.client, fixture.peer.get());
    MessageKind kind;
    std::vector<std::uint8_t> body;
    std::size_t consumed = 0U;
    for (;;) {
        const auto status =
            remote_exec::mux::decode_envelope_status(received, &kind, &body, &consumed);
        TEST_ASSERT(status != remote_exec::mux::EnvelopeStatus::Invalid);
        if (status == remote_exec::mux::EnvelopeStatus::Ok)
            break;
        fixture.receive(stream, &received, true);
    }
    TEST_ASSERT(kind == MessageKind::ImageReadResponse && consumed == received.size());
    const auto decoded = decode_tlv<remote_exec::wire::ImageReadResponse>(body);
    TEST_ASSERT(decoded.bytes == image);
    TEST_ASSERT(decoded.mime_type == "image/png");
    TEST_ASSERT(decoded.detail.has && decoded.detail.value == "original");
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
        TEST_ASSERT(fixture.connection->retained_for_testing(stream) == 0U);
        TEST_ASSERT(fixture.connection->queued_stream_bytes(stream) == 0U);
        TEST_ASSERT(!fixture.connection->closed());
    });
    test_fs::remove_all(fixture.root / "image.png");
}

void test_backpressured_image_cancel_and_disconnect_release_the_file() {
    for (const auto disconnect : {false, true}) {
        streamed_response_tests::ConnectionHarness fixture;
        const auto path = fixture.root / "image.png";
        image_limit_tests::write(path, streamed_response_tests::large_image());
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
            TEST_ASSERT(fixture.connection->retained_for_testing(stream) == 0U);
            TEST_ASSERT(fixture.connection->queued_stream_bytes(stream) == 0U);
            TEST_ASSERT(fixture.connection->closed() == disconnect);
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
    fixture.feed(
        3U,
        MessageKind::ImageReadRequest,
        Json{{"path", "image.png"}, {"detail", "original"}}
    );
    for (;;) {
        TEST_ASSERT(test_assert::wait_until_true(sent, 3000U));
        fixture.drain_work();
        bool done = false;
        on_loop(fixture.loop, [&]() {
            const auto before = fragments;
            // Extra writable notifications while the previous block remains
            // queued must not read another block or enqueue duplicate bytes.
            fixture.session->on_stream_writable(3U);
            TEST_ASSERT(fragments == before);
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
        MessageKind kind;
        std::vector<std::uint8_t> body;
        std::size_t consumed;
        TEST_ASSERT(remote_exec::mux::decode_envelope(received, &kind, &body, &consumed));
        TEST_ASSERT(kind == MessageKind::ImageReadResponse && consumed == received.size());
        const auto decoded = decode_tlv<remote_exec::wire::ImageReadResponse>(body);
        TEST_ASSERT(decoded.bytes == image);
        TEST_ASSERT(decoded.mime_type == "image/png");
        TEST_ASSERT(decoded.detail.has && decoded.detail.value == "original");
        TEST_ASSERT(fragments == 5U); // Small TLV header, three blocks and tail.
        TEST_ASSERT(fixture.resets.load() == 0U);
    });
}

void test_image_response_truncation_resets_instead_of_publishing_success() {
    std::atomic<bool> sent(false);
    std::size_t queued = 0U;
    unsigned fragments = 0U;
    auto image = image_limit_tests::png(1U, 1U);
    image.resize(2U * 64U * 1024U, 0x55U);
    TransferHarness fixture;
    const auto path = fixture.root / "image.png";
    image_limit_tests::write(path, image);
    on_loop(fixture.loop, [&]() {
        fixture.queued_bytes = [&](std::uint32_t id) { return id == 3U ? queued : 0U; };
        fixture.send_override = [&](std::uint32_t, OwnedBytes& bytes, bool finish) {
            TEST_ASSERT(!finish);
            ++fragments;
            queued = bytes.size();
            bytes.clear();
            sent.store(true);
            return MuxSendResult::Accepted;
        };
        fixture.session->on_stream_opened(3U);
    });
    fixture.feed(3U, MessageKind::ImageReadRequest, Json{{"path", "image.png"}});
    TEST_ASSERT(test_assert::wait_until_true(sent, 3000U));
    fixture.drain_work();
    test_fs::write_file_bytes(path, "short");
    on_loop(fixture.loop, [&]() {
        queued = 0U;
        fixture.session->on_stream_writable(3U);
    });
    fixture.drain_work();
    on_loop(fixture.loop, [&]() {
        TEST_ASSERT(fragments == 1U);
        TEST_ASSERT(fixture.resets.load() == 1U);
    });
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
        TEST_ASSERT(done.wait_for(std::chrono::milliseconds(0)) == std::future_status::timeout);
    }
    TEST_ASSERT(done.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
    TEST_ASSERT(done.get() != fixture.owner.get_id());
}

void run_streamed_response_tests() {
    test_twenty_mib_image_streams_through_a_smaller_connection_budget();
    test_backpressured_image_cancel_and_disconnect_release_the_file();
    test_image_response_uses_small_independent_fragments_and_waits_for_drain();
    test_image_response_truncation_resets_instead_of_publishing_success();
    test_response_source_cleanup_remains_worker_owned_when_pool_is_full();
}

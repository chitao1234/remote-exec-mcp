#pragma once

#include "test_transfer_lifecycle.h"

void test_control_replies_keep_fifo_order_while_backpressured() {
    DaemonConfig config;
    AppMetadata metadata;
    EventLoop loop;
    MuxSession::Options options;
    options.config = &config;
    options.metadata = &metadata;
    options.loop = &loop;
    const auto broker = std::make_shared<MuxBrokerOwner>("control-owner");
    const auto lease = std::make_shared<MuxConnectionLease>(1U, broker);
    options.activate = [lease](const std::string&) { return lease; };
    bool allow = false;
    std::string candidate;
    std::vector<MessageKind> accepted;
    unsigned attempts = 0U;
    const std::uint8_t* original = nullptr;
    options.send = [&](std::uint32_t id, OwnedBytes& bytes, bool finish) {
        TEST_ASSERT(id == 1U);
        MessageKind kind;
        std::vector<std::uint8_t> body;
        std::size_t consumed;
        TEST_ASSERT(remote_exec::mux::decode_envelope(bytes, &kind, &body, &consumed));
        TEST_ASSERT(finish == (kind == MessageKind::Activated));
        ++attempts;
        if (kind == MessageKind::Welcome) {
            candidate = decode_welcome(body).connection_id;
            if (!original)
                original = bytes.front().data;
            TEST_ASSERT(bytes.front().data == original);
        }
        if (!allow)
            return MuxSendResult::Backpressured;
        accepted.push_back(kind);
        bytes.clear();
        return MuxSendResult::Accepted;
    };
    const auto session = std::make_shared<MuxSession>(options);
    session->on_stream_opened(1U);
    session->on_stream_data(1U, request_frame(MessageKind::Hello, hello_body("control-owner")));
    TEST_ASSERT(!candidate.empty() && attempts == 1U && accepted.empty());
    // A peer that has already learned the candidate can advance the input
    // while its output is blocked. Activated must stay behind Welcome.
    session->on_stream_data(
        1U,
        request_frame(MessageKind::Activate, Json{{"connection_id", candidate}}.dump())
    );
    TEST_ASSERT(attempts == 1U && accepted.empty());
    allow = true;
    session->on_stream_writable(1U);
    TEST_ASSERT(attempts == 3U && accepted.size() == 2U);
    TEST_ASSERT(accepted[0] == MessageKind::Welcome && accepted[1] == MessageKind::Activated);
    session->on_stream_writable(1U);
    TEST_ASSERT(attempts == 3U);
    session->on_connection_closed();
}

// Reuse the loop, worker fences, framing and typed RPC fixture from transfer
// lifecycle tests. Only the sender's readiness changes in these cases.
void test_rpc_reply_waits_for_writable_and_survives_request_fin() {
    std::atomic<bool> blocked(false);
    bool allow = false;
    unsigned attempts = 0U;
    const std::uint8_t* allocation = nullptr;
    TransferHarness fixture;
    const std::string source(512U * 1024U, 'r');
    on_loop(fixture.loop, [&]() {
        fixture.send_filter = [&](std::uint32_t id, OwnedBytes& bytes, bool finish) {
            if (id != 3U)
                return MuxSendResult::Accepted;
            TEST_ASSERT(finish);
            ++attempts;
            if (!allocation)
                allocation = bytes.front().data;
            else
                TEST_ASSERT(bytes.front().data == allocation);
            if (!allow) {
                blocked.store(true);
                return MuxSendResult::Backpressured;
            }
            return MuxSendResult::Accepted;
        };
        fixture.session->on_stream_opened(3U);
    });
    fixture.feed(
        3U,
        MessageKind::PatchApplyRequest,
        Json{{"patch", "*** Begin Patch\n*** Add File: source\n+" + source + "\n*** End Patch\n"}}
    );
    TEST_ASSERT(test_assert::wait_until_true(blocked, 3000U));
    fixture.drain_work();
    on_loop(fixture.loop, [&]() {
        TEST_ASSERT(attempts == 1U);
        fixture.session->on_stream_closed(3U);
    });
    fixture.drain_work();
    on_loop(fixture.loop, [&]() {
        TEST_ASSERT(attempts == 1U);
        TEST_ASSERT(fixture.resets.load() == 0U);
        allow = true;
        fixture.session->on_stream_writable(3U);
    });
    const auto reply = fixture.reply(3U);
    TEST_ASSERT(reply.kind == MessageKind::PatchApplyResponse && reply.finish);
    TEST_ASSERT(
        test_wire_fixture::json(reply.kind, reply.body)["output"].get<std::string>().find(
            "A source"
        )
        != std::string::npos
    );
    on_loop(fixture.loop, [&]() {
        fixture.session->on_stream_writable(3U);
        TEST_ASSERT(attempts == 2U);
        TEST_ASSERT(fixture.resets.load() == 0U);
    });
}

void test_rpc_reply_reset_and_connection_close_release_pending_ownership() {
    for (const bool close_connection : {false, true}) {
        std::atomic<bool> blocked(false);
        unsigned attempts = 0U;
        std::weak_ptr<int> retained;
        TransferHarness fixture;
        on_loop(fixture.loop, [&]() {
            fixture.send_filter = [&](std::uint32_t id, OwnedBytes& bytes, bool finish) {
                if (id != 3U)
                    return MuxSendResult::Accepted;
                TEST_ASSERT(finish);
                ++attempts;
                const auto marker = std::make_shared<int>(1);
                retained = marker;
                bytes.retain(marker);
                blocked.store(true);
                return MuxSendResult::Backpressured;
            };
            fixture.session->on_stream_opened(3U);
        });
        fixture.feed(
            3U,
            MessageKind::FileReadRequest,
            Json{{"path", "missing"}, {"limit", 1U}, {"max_bytes", 1024U}}
        );
        TEST_ASSERT(test_assert::wait_until_true(blocked, 3000U));
        fixture.drain_work();
        on_loop(fixture.loop, [&]() {
            TEST_ASSERT(!retained.expired());
            if (close_connection)
                fixture.session->on_connection_closed();
            else
                fixture.session->on_stream_reset(3U);
            TEST_ASSERT(retained.expired());
            fixture.session->on_stream_writable(3U);
            TEST_ASSERT(attempts == 1U);
        });
    }
}

void test_transport_rejects_an_impossible_allocation_without_a_retry_loop() {
    SOCKET sockets[2];
    test_net::connected_pair(sockets);
    TEST_ASSERT(socket_set_nonblocking(sockets[0], true));
    EventLoop loop;
    DaemonConfig config;
    AppMetadata metadata;
    MuxSession::Options options;
    options.config = &config;
    options.metadata = &metadata;
    const auto connection = std::make_shared<MuxConnection>(
        1U,
        0U,
        make_socket_stream(UniqueSocket(sockets[0])),
        &loop,
        nullptr,
        options
    );
    connection->start("");
    std::uint32_t stream_id;
    TEST_ASSERT(connection->open_stream(&stream_id));
    std::vector<std::uint8_t> backing;
    backing.reserve(MuxConnection::budget_for_testing());
    backing.push_back('x');
    OwnedBytes bytes(std::move(backing));
    const auto pointer = bytes.front().data;
    TEST_ASSERT(connection->send_stream(stream_id, bytes, true) == MuxSendResult::Closed);
    TEST_ASSERT(bytes.front().data == pointer && bytes.size() == 1U);
    TEST_ASSERT(connection->retained_for_testing(stream_id) == 0U);
    TEST_ASSERT(!connection->closed());
    std::thread owner([&]() { loop.run(); });
    on_loop(loop, [&]() {
        TEST_ASSERT(connection->send_stream(stream_id, bytes, true) == MuxSendResult::Closed);
        TEST_ASSERT(!connection->closed());
        // Ordinary metadata near its existing 8 MiB envelope limit still fits
        // admission together with its TLV, envelope and yamux framing. Larger
        // file payloads use a producer instead of one whole-image allocation.
        std::uint32_t metadata_stream;
        TEST_ASSERT(connection->open_stream(&metadata_stream));
        remote_exec::wire::PatchApplyResponse response;
        response.output.assign(remote_exec::contract::limits::kMaxEnvelopeBytes - 1024U, 'm');
        auto metadata =
            mux_session_detail::encode_message<MessageKind::PatchApplyResponse>(response, 0U)
                .take_envelope(0U);
        const auto retained = metadata.retained_size();
        TEST_ASSERT(metadata.size() > 7U * 1024U * 1024U);
        TEST_ASSERT(
            connection->send_stream(metadata_stream, metadata, true) == MuxSendResult::Accepted
        );
        TEST_ASSERT(metadata.empty());
        TEST_ASSERT(connection->retained_for_testing(metadata_stream) == retained);
        TEST_ASSERT(connection->buffered_for_testing() < MuxConnection::budget_for_testing());
        connection->close();
        loop.stop();
    });
    owner.join();
    close_socket(sockets[1]);
}

void test_cancelled_queued_rpc_releases_its_unclaimed_request_body() {
    TransferHarness fixture;
    std::weak_ptr<int> retained;
    {
        PoolGate gate(fixture.pool, 1U);
        on_loop(fixture.loop, [&]() {
            fixture.session->on_stream_opened(3U);
            const auto marker = std::make_shared<int>(1);
            retained = marker;
            OwnedBytes request(request_frame(
                MessageKind::PatchApplyRequest,
                Json{{"patch", std::string(128U * 1024U, 'p')}}.dump()
            ));
            request.retain(marker);
            fixture.session->on_stream_data(3U, std::move(request));
        });
        TEST_ASSERT(!retained.expired());
        on_loop(fixture.loop, [&]() { fixture.session->on_stream_reset(3U); });
        // The worker queue still contains the cancelled task, but its handoff
        // slot no longer retains the original envelope allocation.
        TEST_ASSERT(retained.expired());
    }
    fixture.drain_work();
}

void run_rpc_backpressure_tests() {
    test_control_replies_keep_fifo_order_while_backpressured();
    test_rpc_reply_waits_for_writable_and_survives_request_fin();
    test_rpc_reply_reset_and_connection_close_release_pending_ownership();
    test_transport_rejects_an_impossible_allocation_without_a_retry_loop();
    test_cancelled_queued_rpc_releases_its_unclaimed_request_body();
}

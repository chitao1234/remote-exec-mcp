#pragma once

void test_activation_notification_requires_the_committed_activated_reply() {
    for (const bool invalid : {false, true}) {
        DaemonConfig config;
        config.target = "activation-test";
        AppMetadata metadata;
        metadata.daemon_instance_id = "activation-instance";
        unsigned notifications = 0U;
        bool accept = false;
        std::string candidate;
        MuxSession::Options options;
        options.config = &config;
        options.metadata = &metadata;
        options.activated = [&]() { ++notifications; };
        options.send = [&](std::uint32_t, OwnedBytes& owned, bool) {
            remote_exec::mux::EnvelopeReader reader;
            reader.append(owned.slice(0U, owned.size()));
            remote_exec::mux::Envelope frame;
            TEST_ASSERT_EQ((reader.next(0U, &frame)), (remote_exec::mux::EnvelopeStatus::Ok));
            if (frame.kind == MessageKind::Welcome)
                candidate = decode_welcome(frame.body.flatten()).connection_id;
            if (frame.kind == MessageKind::Activated && !accept)
                return MuxSendResult::Backpressured;
            owned.clear();
            return MuxSendResult::Accepted;
        };
        const auto session = std::make_shared<MuxSession>(options);
        session->on_stream_opened(1U);
        session->on_stream_data(1U, request_frame(MessageKind::Hello, hello_body("owner")));
        TEST_ASSERT_EQ((notifications), (0U));
        session->on_stream_data(1U, request_frame(MessageKind::Activate, [&]() {
                                    remote_exec::wire::Activate request;
                                    request.connection_id = invalid ? "wrong-candidate" : candidate;
                                    return request;
                                }()));
        TEST_ASSERT_EQ((notifications), (0U));
        accept = true;
        session->on_stream_writable(1U);
        TEST_ASSERT_EQ((notifications), ((invalid ? 0U : 1U)));
        session->on_stream_writable(1U);
        TEST_ASSERT_EQ((notifications), ((invalid ? 0U : 1U)));
        session->on_connection_closed();
    }
}

// Included by the mux integration test after its shared wire/pool helpers.
void test_session_dies_on_its_loop_while_a_cancelled_rpc_remains_queued() {
    const auto root = test_fs::unique_test_root("cpp-session-thread-owner");
    test_fs::create_directories(root);
    DaemonConfig config;
    config.default_workdir = root.string();
    config.target = "session-owner";
    config.daemon_id = "session-owner";
    AppMetadata metadata;
    metadata.daemon_instance_id = "session-instance";
    AppSandboxState sandbox;
    MuxRpc rpc(config, metadata, test_mux_peer::path_context(config, sandbox));
    EventLoop loop;
    BlockingPool pool(1U, 8U);
    const auto destroyed = std::make_shared<std::promise<std::thread::id>>();
    auto destruction = destroyed->get_future();
    std::shared_ptr<MuxSession> session;
    std::thread owner([&]() { loop.run(); });
    {
        PoolGate gate(pool, 1U);
        on_loop(loop, [&]() {
            const auto lease =
                test_mux_peer::connection_lease(std::make_shared<MuxBrokerOwner>("owner"));
            MuxSession::Options options;
            options.config = &config;
            options.metadata = &metadata;
            options.mux_rpc = &rpc;
            options.pool = &pool;
            options.loop = &loop;
            options.activate = [lease](const std::string&) { return lease; };
            options.destroyed_for_testing = [destroyed]() {
                destroyed->set_value(std::this_thread::get_id());
            };
            std::string candidate;
            options.send = [&candidate](std::uint32_t, OwnedBytes& owned, bool) {
                const auto bytes = owned.flatten();
                owned.clear();
                MessageKind kind;
                std::vector<std::uint8_t> body;
                std::size_t consumed;
                TEST_ASSERT(remote_exec::mux::decode_envelope(bytes, &kind, &body, &consumed));
                if (kind == MessageKind::Welcome)
                    candidate = decode_welcome(body).connection_id;
                return MuxSendResult::Accepted;
            };
            session = std::make_shared<MuxSession>(options);
            session->on_stream_opened(1U);
            session->on_stream_data(1U, request_frame(MessageKind::Hello, hello_body("owner")));
            session->on_stream_data(1U, request_frame(MessageKind::Activate, [&]() {
                                        remote_exec::wire::Activate request;
                                        request.connection_id = candidate;
                                        return request;
                                    }()));
            session->on_stream_opened(3U);
            remote_exec::wire::FileWriteStart request;
            request.path = "cancelled";
            request.content_bytes = 8U;
            session->on_stream_data(
                3U,
                remote_exec::mux::encode_envelope(
                    MessageKind::FileWriteStart,
                    remote_exec::id_tlv::encode(request, remote_exec::contract::kMaxProtocolMinor)
                )
            );
            session->on_connection_closed();
            TEST_ASSERT(!lease->available());
            session.reset();
        });
        TEST_ASSERT_EQ(
            (destruction.wait_for(std::chrono::seconds(3))),
            (std::future_status::ready)
        );
        TEST_ASSERT_EQ((destruction.get()), (owner.get_id()));
        // The session must already be gone before the queued job gets a turn.
    }
    pool.stop();
    on_loop(loop, [&]() { loop.stop(); });
    owner.join();
    TEST_ASSERT(!test_fs::exists(root / "cancelled"));
    test_fs::remove_all(root);
}

void test_pool_preserves_admitted_cleanup_when_full_and_stopping() {
    BlockingPool pool(1U, 1U);
    PoolGate gate(pool, 1U);
    TEST_ASSERT(pool.post([]() {}));
    const auto released = std::make_shared<std::promise<void>>();
    auto release = released->get_future();
    const auto queued = std::make_shared<std::promise<void>>();
    auto queued_cleanup = queued->get_future();
    std::atomic<unsigned> notifications(0U);
    pool.when_available([&]() {
        ++notifications;
        TEST_ASSERT(!pool.accepting());
        TEST_ASSERT(pool.post_cleanup([released]() { released->set_value(); }));
        queued->set_value();
    });
    const auto stopped = std::make_shared<std::promise<void>>();
    auto stop = stopped->get_future();
    std::thread shutdown([&]() {
        pool.stop();
        stopped->set_value();
    });
    // Notification is delivered by stop itself, while the worker remains gated.
    TEST_ASSERT_EQ((queued_cleanup.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
    gate.release();
    TEST_ASSERT_EQ((release.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
    TEST_ASSERT_EQ((stop.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
    shutdown.join();
    TEST_ASSERT_EQ((notifications.load()), (1U));
    TEST_ASSERT(!pool.post_cleanup([]() {}));
}

#pragma once

// Shared by the transcript lifecycle regressions in this integration target.
// Wire framing, owner-loop rendezvous and pool gates come from its shared helpers.
class TranscriptHarness {
public:
    struct Reply {
        MessageKind kind;
        std::vector<std::uint8_t> body;
        bool finish;
    };
    test_fs::path root = test_fs::unique_test_root("cpp-transcript-lifecycle");
    DaemonConfig config;
    AppMetadata metadata;
    EventLoop loop;
    BlockingPool pool;
    std::shared_ptr<TranscriptStore> store;
    std::shared_ptr<MuxOwnership> ownership = std::make_shared<MuxOwnership>(8U, 1024U * 1024U);
    std::shared_ptr<MuxBrokerOwner> broker = std::make_shared<MuxBrokerOwner>("transcript-owner");
    std::shared_ptr<MuxConnectionLease> lease = std::make_shared<MuxConnectionLease>(1U, broker);
    std::shared_ptr<MuxSession> session;
    std::thread owner;
    BasicMutex mutex;
    BasicCondVar changed;
    std::map<std::uint32_t, std::deque<Reply>> replies;
    std::atomic<bool> backpressured{false};
    std::atomic<unsigned> resets{0U};
    bool blocked = false; // owner loop only
    std::string candidate;

    explicit TranscriptHarness(std::size_t queue = 8U) : pool(1U, queue) {
        test_fs::create_directories(root);
        config.default_workdir = root.string();
        config.target = "transcript-test";
        config.daemon_id = config.target;
        metadata.daemon_instance_id = "transcript-test-instance";
        TranscriptStore::Config store_config;
        store_config.dir = root.string();
        store = std::make_shared<TranscriptStore>(store_config);
        owner = std::thread([&]() { loop.run(); });
        on_loop(loop, [&]() {
            MuxSession::Options options;
            options.config = &config;
            options.metadata = &metadata;
            options.pool = &pool;
            options.loop = &loop;
            options.ownership = ownership;
            options.transcript_store = store;
            options.activate = [&](const std::string&) { return lease; };
            options.reset = [&](std::uint32_t) { ++resets; };
            options.send =
                [&](std::uint32_t id, const std::vector<std::uint8_t>& data, bool finish) {
                    if (blocked && id != 1U) {
                        backpressured.store(true);
                        return MuxSendResult::Backpressured;
                    }
                    if (data.empty())
                        return MuxSendResult::Accepted;
                    MessageKind kind;
                    std::vector<std::uint8_t> body;
                    std::size_t consumed;
                    TEST_ASSERT(remote_exec::mux::decode_envelope(data, &kind, &body, &consumed));
                    if (id == 1U) {
                        if (kind == MessageKind::Welcome)
                            candidate =
                                Json::parse(bytes_string(body))["connection_id"].get<std::string>();
                    } else {
                        BasicLockGuard lock(mutex);
                        replies[id].push_back({kind, body, finish});
                        changed.broadcast();
                    }
                    return MuxSendResult::Accepted;
                };
            session = std::make_shared<MuxSession>(options);
            session->on_stream_opened(1U);
            session->on_stream_data(
                1U,
                request_frame(MessageKind::Hello, hello_body("transcript-owner"))
            );
            session->on_stream_data(
                1U,
                request_frame(MessageKind::Activate, Json{{"connection_id", candidate}}.dump())
            );
        });
    }
    ~TranscriptHarness() {
        on_loop(loop, [&]() {
            if (session)
                session->on_connection_closed();
            session.reset();
        });
        pool.stop();
        on_loop(loop, [&]() { loop.stop(); });
        owner.join();
        test_fs::remove_all(root);
    }
    void feed(std::uint32_t stream, const std::vector<std::uint8_t>& data) {
        on_loop(loop, [&]() { session->on_stream_data(stream, data); });
    }
    void open(std::uint32_t stream, const std::string& id, bool wait = true) {
        on_loop(loop, [&]() {
            session->on_stream_opened(stream);
            session->on_stream_data(
                stream,
                request_frame(MessageKind::TranscriptOpen, Json{{"public_session_id", id}}.dump())
            );
        });
        if (wait)
            TEST_ASSERT(reply(stream).kind == MessageKind::TranscriptOpenResult);
    }
    Reply reply(std::uint32_t stream) {
        BasicLockGuard lock(mutex);
        const auto deadline = platform::monotonic_ms() + 3000U;
        while (replies[stream].empty() && platform::monotonic_ms() < deadline)
            changed.timed_wait_ms(mutex, 100U);
        TEST_ASSERT(!replies[stream].empty());
        Reply value = replies[stream].front();
        replies[stream].pop_front();
        return value;
    }
    void append(std::uint32_t stream, std::uint64_t from, const std::string& bytes) {
        auto frame = request_frame(
            MessageKind::TranscriptAppendHeader,
            Json{{"from_offset", from}, {"length", bytes.size()}}.dump()
        );
        const auto payload = request_frame(MessageKind::RawData, bytes);
        frame.insert(frame.end(), payload.begin(), payload.end());
        feed(stream, frame);
    }
    void drain() {
        pool.stop();
        on_loop(loop, []() {});
    }
};

void test_transcript_cancelled_queued_open_and_store_wait_have_no_side_effect() {
    {
        TranscriptHarness fixture(1U);
        PoolGate gate(fixture.pool, 1U);
        TEST_ASSERT(fixture.pool.post([]() {})); // force owner-held admission retry
        fixture.open(3U, "reset-open", false);
        fixture.open(5U, "replaced-open", false);
        on_loop(fixture.loop, [&]() {
            fixture.session->on_stream_reset(3U);
            fixture.lease->valid.store(false);
        });
        const std::weak_ptr<MuxSession> weak = fixture.session;
        on_loop(fixture.loop, [&]() {
            fixture.session->on_connection_closed();
            fixture.session.reset();
        });
        TEST_ASSERT(weak.expired());
        gate.release();
        fixture.drain();
        TEST_ASSERT(!test_fs::exists(fixture.root / "session-reset-open.log"));
        TEST_ASSERT(!test_fs::exists(fixture.root / "session-replaced-open.log"));
    }
    {
        TranscriptHarness fixture;
        std::promise<void> entered, release;
        auto started = entered.get_future();
        auto released = release.get_future().share();
        std::thread holder([&]() {
            fixture.store->perform(
                []() { return true; },
                {},
                [&](TranscriptStore::Locked&) {
                    entered.set_value();
                    released.wait();
                }
            );
        });
        TEST_ASSERT(started.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
        fixture.open(3U, "store-wait", false);
        on_loop(fixture.loop, [&]() { fixture.session->on_stream_reset(3U); });
        release.set_value();
        holder.join();
        fixture.drain();
        TEST_ASSERT(!test_fs::exists(fixture.root / "session-store-wait.log"));
    }
}

void test_transcript_replay_uses_store_cursor_and_cancelled_append_is_fenced() {
    TranscriptHarness fixture;
    fixture.open(3U, "shared");
    fixture.open(5U, "shared");
    fixture.append(3U, 0U, "data");
    TEST_ASSERT(fixture.reply(3U).kind == MessageKind::TranscriptAck);
    fixture.append(5U, 0U, "data");
    TEST_ASSERT(fixture.reply(5U).kind == MessageKind::TranscriptAck);
    TEST_ASSERT(fixture.ownership->transcript_bytes_for_session("shared") == 4U);
    {
        PoolGate gate(fixture.pool, 1U);
        fixture.append(3U, 4U, "obsolete");
        on_loop(fixture.loop, [&]() { fixture.session->on_stream_reset(3U); });
        gate.release();
    }
    fixture.drain();
    TEST_ASSERT(read_text_file(fixture.root / "session-shared.log") == "data");
    TEST_ASSERT(fixture.ownership->transcript_bytes_for_session("shared") == 4U);
    fixture.ownership->expire_owner(fixture.broker);
    const auto replacement = std::make_shared<MuxBrokerOwner>(fixture.broker->principal);
    std::string error;
    TEST_ASSERT(fixture.ownership->claim_transcript(replacement, "shared", &error));
    TEST_ASSERT(fixture.ownership->add_transcript_bytes(replacement, "shared", 8U, &error));
    fixture.ownership->subtract_transcript_bytes_for_session("shared", 8U, fixture.broker->token);
    fixture.ownership->release_transcript("shared", fixture.broker->token);
    TEST_ASSERT(fixture.ownership->transcript_bytes_for_session("shared") == 8U);
}

void test_transcript_persist_failure_does_not_ack_and_reopen_retries_metadata() {
    TranscriptHarness fixture;
    fixture.open(3U, "persist");
    const auto blocker = fixture.root / "session-persist.json.tmp";
    test_fs::create_directories(blocker); // deterministic even for a privileged test runner
    fixture.append(3U, 0U, "saved");
    const auto failure = fixture.reply(3U);
    TEST_ASSERT(failure.kind == MessageKind::Error && failure.finish);
    TEST_ASSERT(read_text_file(fixture.root / "session-persist.log") == "saved");
    TEST_ASSERT(fixture.ownership->transcript_bytes_for_session("persist") == 5U);
    test_fs::remove_all(blocker);
    fixture.open(5U, "persist");
    fixture.append(5U, 0U, "saved");
    TEST_ASSERT(fixture.reply(5U).kind == MessageKind::TranscriptAck);
    TEST_ASSERT(read_text_file(fixture.root / "session-persist.log") == "saved");
    TEST_ASSERT(fixture.ownership->transcript_bytes_for_session("persist") == 5U);
    fixture.feed(
        5U,
        request_frame(
            MessageKind::ExecGap,
            Json{{"from_offset", 5U}, {"to_offset", 8U}, {"reason", "sink_outage"}}.dump()
        )
    );
    TEST_ASSERT(fixture.reply(5U).kind == MessageKind::TranscriptAck);
    const auto metadata = read_text_file(fixture.root / "session-persist.json");
    TEST_ASSERT(metadata.find("sink_outage") != std::string::npos);
}

void test_transcript_backpressure_retains_one_bounded_read_and_resumes() {
    TranscriptHarness fixture;
    fixture.open(3U, "read");
    fixture.append(3U, 0U, std::string(128U * 1024U, 'r'));
    TEST_ASSERT(fixture.reply(3U).kind == MessageKind::TranscriptAck);
    on_loop(fixture.loop, [&]() { fixture.blocked = true; });
    std::vector<std::uint8_t> batch;
    for (unsigned n = 0U; n < 3U; ++n) {
        const auto frame = request_frame(
            MessageKind::TranscriptRead,
            Json{{"from_offset", 0U}, {"max_bytes", std::uint64_t(1U) << 40U}}.dump()
        );
        batch.insert(batch.end(), frame.begin(), frame.end());
    }
    fixture.feed(3U, batch);
    TEST_ASSERT(test_assert::wait_until_true(fixture.backpressured, 3000U));
    TEST_ASSERT(fixture.resets.load() == 0U);
    on_loop(fixture.loop, [&]() {
        fixture.blocked = false;
        fixture.session->on_stream_writable(3U);
    });
    for (unsigned n = 0U; n < 3U; ++n) {
        const auto metadata = fixture.reply(3U);
        TEST_ASSERT(metadata.kind == MessageKind::TranscriptReadResult);
        TEST_ASSERT(
            Json::parse(bytes_string(metadata.body))["length"].get<std::uint64_t>() == 64U * 1024U
        );
        const auto data = fixture.reply(3U);
        TEST_ASSERT(data.kind == MessageKind::RawData && data.body.size() == 64U * 1024U);
    }
    TEST_ASSERT(fixture.resets.load() == 0U);
}

void test_transcript_seal_and_ttl_cleanup_reconcile_quota_before_reopen() {
    for (unsigned scenario = 0U; scenario < 2U; ++scenario) {
        const auto root = test_fs::unique_test_root("cpp-transcript-cleanup-quota");
        test_fs::create_directories(root);
        TranscriptStore::Config config;
        config.dir = root.string();
        config.max_entries = scenario ? 8U : 1U;
        config.ttl_seconds = scenario ? 0U : 100U;
        TranscriptStore store(config);
        auto ownership = std::make_shared<MuxOwnership>(8U, 8U);
        auto owner = std::make_shared<MuxBrokerOwner>("owner");
        const auto reconcile = [ownership](const std::vector<TranscriptRotation>& rotations) {
            for (const auto& rotation : rotations) {
                const auto token = ownership->transcript_token(rotation.session_id);
                if (rotation.removed)
                    ownership->release_transcript(rotation.session_id, token);
                else
                    ownership->subtract_transcript_bytes_for_session(
                        rotation.session_id,
                        rotation.freed_bytes,
                        token
                    );
            }
        };
        std::string error;
        store.perform(
            []() { return true; },
            reconcile,
            [&](TranscriptStore::Locked& locked) {
                TranscriptOpenResult opened;
                TEST_ASSERT(locked.open_session("old", &opened, &error));
                TEST_ASSERT(ownership->claim_transcript(owner, "old", &error));
                TEST_ASSERT(ownership->add_transcript_bytes(owner, "old", 4U, &error));
                TEST_ASSERT(locked.append("old", 0U, "data", nullptr, &error));
                if (!scenario)
                    TEST_ASSERT(locked.open_session("other", &opened, &error));
                TEST_ASSERT(locked.seal("old", test_exec::seal(4U), &error));
            }
        );
        if (scenario) {
            platform::sleep_ms(2U); // advance the real TTL boundary, not worker scheduling
            store.perform(
                []() { return true; },
                reconcile,
                [&](TranscriptStore::Locked& locked) {
                    TranscriptOpenResult opened;
                    TEST_ASSERT(locked.open_session("old", &opened, &error));
                    TEST_ASSERT(opened.total_bytes == 0U);
                    TEST_ASSERT(ownership->claim_transcript(owner, "old", &error));
                }
            );
        }
        TEST_ASSERT(ownership->transcript_bytes_for_session("old") == 0U);
        if (scenario)
            TEST_ASSERT(ownership->transcript_token("old") == owner->token);
        test_fs::remove_all(root);
    }
}

void test_transcript_expiry_cannot_reclaim_during_the_old_locked_operation() {
    const auto root = test_fs::unique_test_root("cpp-transcript-expiry-lock");
    test_fs::create_directories(root);
    TranscriptStore::Config config;
    config.dir = root.string();
    TranscriptStore store(config);
    const auto ownership = std::make_shared<MuxOwnership>(8U, 8U);
    const auto old_owner = std::make_shared<MuxBrokerOwner>("owner");
    const auto new_owner = std::make_shared<MuxBrokerOwner>("owner");
    const auto reconcile = [ownership](const std::vector<TranscriptRotation>& rotations) {
        for (const auto& rotation : rotations) {
            const auto token = ownership->transcript_token(rotation.session_id);
            if (rotation.removed)
                ownership->release_transcript(rotation.session_id, token);
            else
                ownership->subtract_transcript_bytes_for_session(
                    rotation.session_id,
                    rotation.freed_bytes,
                    token
                );
        }
    };
    std::string error;
    store.perform(
        []() { return true; },
        reconcile,
        [&](TranscriptStore::Locked& locked) {
            TranscriptOpenResult opened;
            TEST_ASSERT(locked.open_session("shared", &opened, &error));
            TEST_ASSERT(ownership->claim_transcript(old_owner, "shared", &error));
            TEST_ASSERT(ownership->add_transcript_bytes(old_owner, "shared", 4U, &error));
            TEST_ASSERT(locked.append("shared", 0U, "data", nullptr, &error));
        }
    );
    std::promise<void> old_entered, release_old, new_entered;
    auto entered = old_entered.get_future();
    auto release = release_old.get_future().share();
    auto attempted = new_entered.get_future();
    std::atomic<bool> reclaimed(false);
    std::thread old([&]() {
        store.perform(
            []() { return true; },
            reconcile,
            [&](TranscriptStore::Locked& locked) {
                old_entered.set_value();
                release.wait();
                std::uint64_t freed = 0U;
                TEST_ASSERT(locked.rotate_for_quota("shared", 4U, &freed, nullptr));
                TEST_ASSERT(freed == 4U);
            }
        );
    });
    TEST_ASSERT(entered.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
    ownership->expire_owner(old_owner);
    std::thread replacement([&]() {
        new_entered.set_value();
        store.perform(
            []() { return true; },
            reconcile,
            [&](TranscriptStore::Locked& locked) {
                TranscriptOpenResult opened;
                std::string error;
                TEST_ASSERT(locked.open_session("shared", &opened, &error));
                TEST_ASSERT(ownership->claim_transcript(new_owner, "shared", &error));
                TEST_ASSERT(ownership->add_transcript_bytes(new_owner, "shared", 4U, &error));
                reclaimed.store(true);
            }
        );
    });
    TEST_ASSERT(attempted.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
    TEST_ASSERT(!reclaimed.load());
    release_old.set_value();
    old.join();
    replacement.join();
    TEST_ASSERT(reclaimed.load());
    TEST_ASSERT(ownership->transcript_bytes_for_session("shared") == 4U);
    TEST_ASSERT(ownership->transcript_token("shared") == new_owner->token);
    test_fs::remove_all(root);
}

void test_mux_transcript_lifecycle() {
    test_transcript_cancelled_queued_open_and_store_wait_have_no_side_effect();
    test_transcript_replay_uses_store_cursor_and_cancelled_append_is_fenced();
    test_transcript_persist_failure_does_not_ack_and_reopen_retries_metadata();
    test_transcript_backpressure_retains_one_bounded_read_and_resumes();
    test_transcript_seal_and_ttl_cleanup_reconcile_quota_before_reopen();
    test_transcript_expiry_cannot_reclaim_during_the_old_locked_operation();
}

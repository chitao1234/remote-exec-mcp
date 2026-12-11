#pragma once

#include <chrono>
#include <condition_variable>
#include <mutex>

const std::string& transcript_test_broker_id() {
    static const std::string id = "00000000-0000-4000-8000-0000000000a1";
    return id;
}

const std::string& transcript_test_other_broker_id() {
    static const std::string id = "00000000-0000-4000-8000-0000000000a2";
    return id;
}

test_fs::path transcript_owner_directory(const test_fs::path& root, const std::string& broker_id) {
    return test_fs::path::physical(path_utils::join_path(root.string(), broker_id));
}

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
    std::shared_ptr<MuxOwnership> ownership = std::make_shared<MuxOwnership>(8U);
    std::shared_ptr<MuxBrokerOwner> broker =
        std::make_shared<MuxBrokerOwner>(transcript_test_broker_id());
    std::shared_ptr<MuxConnectionLease> lease = std::make_shared<MuxConnectionLease>(1U, broker);
    std::shared_ptr<MuxSession> session;
    std::thread owner;
    std::mutex mutex;
    std::condition_variable changed;
    std::map<std::uint32_t, std::deque<Reply>> replies;
    std::atomic<bool> backpressured{false};
    std::atomic<unsigned> resets{0U};
    bool blocked = false; // owner loop only
    std::string candidate;

    explicit TranscriptHarness(std::size_t queue = 8U, std::uint64_t ttl_seconds = 24U * 60U * 60U)
        : pool(1U, queue) {
        test_fs::create_directories(root);
        config.default_workdir = root.string();
        config.target = "transcript-test";
        config.daemon_id = config.target;
        metadata.daemon_instance_id = "transcript-test-instance";
        TranscriptStore::Config store_config;
        store_config.dir = root.string();
        store_config.ttl_seconds = ttl_seconds;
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
            options.send = [&](std::uint32_t id, OwnedBytes& owned, bool finish) {
                if (blocked && id != 1U) {
                    backpressured.store(true);
                    return MuxSendResult::Backpressured;
                }
                if (owned.empty())
                    return MuxSendResult::Accepted;
                const auto data = owned.flatten();
                owned.clear();
                MessageKind kind;
                std::vector<std::uint8_t> body;
                std::size_t consumed;
                TEST_ASSERT(remote_exec::mux::decode_envelope(data, &kind, &body, &consumed));
                if (id == 1U) {
                    if (kind == MessageKind::Welcome)
                        candidate = decode_welcome(body).connection_id;
                } else {
                    std::lock_guard<std::mutex> lock(mutex);
                    replies[id].push_back({kind, body, finish});
                    changed.notify_all();
                }
                return MuxSendResult::Accepted;
            };
            session = std::make_shared<MuxSession>(options);
            session->on_stream_opened(1U);
            session->on_stream_data(
                1U,
                request_frame(MessageKind::Hello, hello_body(transcript_test_broker_id()))
            );
            session->on_stream_data(1U, request_frame(MessageKind::Activate, [&]() {
                                        remote_exec::wire::Activate request;
                                        request.connection_id = candidate;
                                        return request;
                                    }()));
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
        store.reset();
        test_fs::remove_all(root);
    }
    void feed(std::uint32_t stream, const std::vector<std::uint8_t>& data) {
        on_loop(loop, [&]() { session->on_stream_data(stream, data); });
    }
    void open(
        std::uint32_t stream,
        const std::string& id,
        bool wait = true,
        remote_exec::wire::TranscriptOpenMode mode =
            remote_exec::wire::TranscriptOpenMode::CreateNew,
        std::uint64_t from_offset = 0U
    ) {
        on_loop(loop, [&]() {
            session->on_stream_opened(stream);
            session->on_stream_data(stream, request_frame(MessageKind::TranscriptOpen, [&]() {
                                        remote_exec::wire::TranscriptOpen request;
                                        request.public_session_id = id;
                                        request.mode = mode;
                                        request.from_offset = from_offset;
                                        return request;
                                    }()));
        });
        if (wait)
            TEST_ASSERT_EQ((reply(stream).kind), (MessageKind::TranscriptOpenResult));
    }
    Reply reply(std::uint32_t stream) {
        std::unique_lock<std::mutex> lock(mutex);
        const auto deadline = platform::monotonic_ms() + 3000U;
        while (replies[stream].empty() && platform::monotonic_ms() < deadline)
            changed.wait_for(lock, std::chrono::milliseconds(100U));
        TEST_ASSERT(!replies[stream].empty());
        Reply value = replies[stream].front();
        replies[stream].pop_front();
        return value;
    }
    void append(std::uint32_t stream, std::uint64_t from, const std::string& bytes) {
        auto frame = request_frame(MessageKind::TranscriptAppendHeader, [&]() {
            remote_exec::wire::TranscriptAppendHeader request;
            request.from_offset = from;
            request.length = bytes.size();
            return request;
        }());
        const auto payload = request_frame(MessageKind::RawData, bytes);
        frame.insert(frame.end(), payload.begin(), payload.end());
        feed(stream, frame);
    }
    void drain() {
        pool.stop();
        on_loop(loop, []() {});
    }
};

void test_transcript_invalid_open_can_drain_its_error_after_peer_fin() {
    TranscriptHarness fixture;
    on_loop(fixture.loop, [&]() { fixture.blocked = true; });
    fixture.open(3U, "", false);
    TEST_ASSERT(fixture.backpressured.load());
    fixture.feed(3U, request_frame(MessageKind::RawData, "ignored"));
    on_loop(fixture.loop, [&]() {
        fixture.session->on_stream_closed(3U);
        fixture.blocked = false;
        fixture.session->on_stream_writable(3U);
    });
    const auto reply = fixture.reply(3U);
    TEST_ASSERT_EQ((reply.kind), (MessageKind::Error));
    TEST_ASSERT_EQ((decode_tlv<remote_exec::wire::ErrorReply>(reply.body).code), ("bad_request"));
    TEST_ASSERT(reply.finish);
    fixture.open(5U, "valid-open");
}

void test_transcript_cancelled_queued_open_and_store_wait_have_no_side_effect() {
    {
        TranscriptHarness fixture(1U);
        PoolGate gate(fixture.pool, 1U);
        TEST_ASSERT(fixture.pool.post([]() {})); // force owner-held admission retry
        fixture.open(3U, "reset-open", false);
        fixture.open(5U, "replaced-open", false);
        on_loop(fixture.loop, [&]() {
            fixture.session->on_stream_reset(3U);
            fixture.lease->revoke();
        });
        const std::weak_ptr<MuxSession> weak = fixture.session;
        on_loop(fixture.loop, [&]() {
            fixture.session->on_connection_closed();
            fixture.session.reset();
        });
        TEST_ASSERT(weak.expired());
        gate.release();
        fixture.drain();
        TEST_ASSERT(!test_fs::exists(
            transcript_owner_directory(fixture.root, transcript_test_broker_id()) / "reset-open.log"
        ));
        TEST_ASSERT(!test_fs::exists(
            transcript_owner_directory(fixture.root, transcript_test_broker_id())
            / "replaced-open.log"
        ));
    }
    {
        TranscriptHarness fixture;
        std::promise<void> entered, release;
        auto started = entered.get_future();
        auto released = release.get_future().share();
        std::thread holder([&]() {
            fixture.store->perform(
                fixture.broker->principal,
                "store-wait",
                []() { return true; },
                [&](TranscriptStore::Locked&) {
                    entered.set_value();
                    released.wait();
                }
            );
        });
        TEST_ASSERT_EQ((started.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
        fixture.open(3U, "store-wait", false);
        on_loop(fixture.loop, [&]() { fixture.session->on_stream_reset(3U); });
        release.set_value();
        holder.join();
        fixture.drain();
        TEST_ASSERT(!test_fs::exists(
            transcript_owner_directory(fixture.root, transcript_test_broker_id()) / "store-wait.log"
        ));
    }
}

void test_transcript_replay_uses_store_cursor_and_cancelled_append_is_fenced() {
    TranscriptHarness fixture;
    fixture.open(3U, "shared");
    fixture.open(5U, "shared", true, remote_exec::wire::TranscriptOpenMode::Resume);
    fixture.append(3U, 0U, "data");
    TEST_ASSERT_EQ((fixture.reply(3U).kind), (MessageKind::TranscriptAck));
    fixture.append(5U, 0U, "data");
    TEST_ASSERT_EQ((fixture.reply(5U).kind), (MessageKind::TranscriptAck));
    TEST_ASSERT_EQ((fixture.store->retained_bytes_for_broker(fixture.broker->principal)), (4U));
    {
        PoolGate gate(fixture.pool, 1U);
        fixture.append(3U, 4U, "obsolete");
        on_loop(fixture.loop, [&]() { fixture.session->on_stream_reset(3U); });
        gate.release();
    }
    fixture.drain();
    TEST_ASSERT_EQ(
        (read_text_file(
            transcript_owner_directory(fixture.root, transcript_test_broker_id()) / "shared.log"
        )),
        ("data")
    );
    TEST_ASSERT_EQ((fixture.store->retained_bytes_for_broker(fixture.broker->principal)), (4U));
    fixture.ownership->expire_owner(fixture.broker);
    // Expiring the connection owner does not erase retained file accounting.
    TEST_ASSERT_EQ((fixture.store->retained_bytes_for_broker(fixture.broker->principal)), (4U));
}

void test_transcript_persist_failure_does_not_ack_and_reopen_retries_metadata() {
    TranscriptHarness fixture;
    fixture.open(3U, "persist");
    const auto blocker =
        transcript_owner_directory(fixture.root, transcript_test_broker_id()) / "persist.tlv.tmp";
    test_fs::create_directories(blocker); // deterministic even for a privileged test runner
    fixture.append(3U, 0U, "saved");
    TEST_ASSERT_EQ((fixture.reply(3U).kind), (MessageKind::TranscriptAck));
    fixture.feed(3U, request_frame(MessageKind::ExecGap, [&]() {
                     remote_exec::wire::GapInfo request;
                     request.from_offset = 5U;
                     request.to_offset = 8U;
                     request.reason = remote_exec::wire::GapReason::SinkOutage;
                     return request;
                 }()));
    const auto failure = fixture.reply(3U);
    TEST_ASSERT(failure.kind == MessageKind::Error && failure.finish);
    TEST_ASSERT_EQ(
        (read_text_file(
            transcript_owner_directory(fixture.root, transcript_test_broker_id()) / "persist.log"
        )),
        ("saved")
    );
    TEST_ASSERT_EQ((fixture.store->retained_bytes_for_broker(fixture.broker->principal)), (5U));
    test_fs::remove_all(blocker);
    fixture.open(5U, "persist", true, remote_exec::wire::TranscriptOpenMode::Resume);
    TEST_ASSERT_EQ(
        (TranscriptGapReason::from_storage("sink_outage").kind),
        (TranscriptGapReason::Kind::SinkOutage)
    );
    const auto unknown_reason = TranscriptGapReason::from_storage("future_gap_reason");
    TEST_ASSERT_EQ((unknown_reason.stored_value()), ("future_gap_reason"));
    fixture.append(5U, 0U, "saved");
    TEST_ASSERT_EQ((fixture.reply(5U).kind), (MessageKind::TranscriptAck));
    TEST_ASSERT_EQ(
        (read_text_file(
            transcript_owner_directory(fixture.root, transcript_test_broker_id()) / "persist.log"
        )),
        ("saved\n[remote-exec: output gap 5..8; 3 bytes unavailable; sink_outage]\n")
    );
    TEST_ASSERT_EQ((fixture.store->retained_bytes_for_broker(fixture.broker->principal)), (5U));
    fixture.feed(5U, request_frame(MessageKind::ExecGap, [&]() {
                     remote_exec::wire::GapInfo request;
                     request.from_offset = 8U;
                     request.to_offset = 10U;
                     request.reason = remote_exec::wire::GapReason::SinkOutage;
                     return request;
                 }()));
    TEST_ASSERT_EQ((fixture.reply(5U).kind), (MessageKind::TranscriptAck));
    const auto metadata = read_text_file(
        transcript_owner_directory(fixture.root, transcript_test_broker_id()) / "persist.tlv"
    );
    TEST_ASSERT_NE((metadata.find("sink_outage")), (std::string::npos));
}

void test_transcript_backpressure_retains_one_bounded_read_and_resumes() {
    TranscriptHarness fixture;
    fixture.open(3U, "read");
    fixture.append(3U, 0U, std::string(128U * 1024U, 'r'));
    TEST_ASSERT_EQ((fixture.reply(3U).kind), (MessageKind::TranscriptAck));
    on_loop(fixture.loop, [&]() { fixture.blocked = true; });
    std::vector<std::uint8_t> batch;
    for (unsigned n = 0U; n < 3U; ++n) {
        const auto frame = request_frame(MessageKind::TranscriptRead, [&]() {
            remote_exec::wire::TranscriptRead request;
            request.from_offset = 0U;
            request.max_bytes = std::uint64_t(1U) << 40U;
            return request;
        }());
        batch.insert(batch.end(), frame.begin(), frame.end());
    }
    fixture.feed(3U, batch);
    TEST_ASSERT_ATOMIC_TRUE((fixture.backpressured), (3000U));
    TEST_ASSERT_EQ((fixture.resets.load()), (0U));
    on_loop(fixture.loop, [&]() {
        fixture.blocked = false;
        fixture.session->on_stream_writable(3U);
    });
    for (unsigned n = 0U; n < 3U; ++n) {
        const auto metadata = fixture.reply(3U);
        TEST_ASSERT_EQ((metadata.kind), (MessageKind::TranscriptReadResult));
        TEST_ASSERT_EQ(
            (decode_tlv<remote_exec::wire::TranscriptReadResult>(metadata.body).length),
            (64U * 1024U)
        );
        const auto data = fixture.reply(3U);
        TEST_ASSERT(data.kind == MessageKind::RawData && data.body.size() == 64U * 1024U);
    }
    TEST_ASSERT_EQ((fixture.resets.load()), (0U));
}

void test_transcript_history_cleanup_updates_store_owned_byte_accounting() {
    for (unsigned scenario = 0U; scenario < 2U; ++scenario) {
        const auto root = test_fs::unique_test_root("cpp-transcript-cleanup-quota");
        test_fs::create_directories(root);
        TranscriptStore::Config config;
        config.dir = root.string();
        config.max_entries = scenario ? 8U : 1U;
        config.ttl_seconds = scenario ? 1U : 100U;
        {
            TranscriptStore store(config);
            std::string error;
            TranscriptOpenResult opened;
            TEST_ASSERT(store.create_session(transcript_test_broker_id(), "old", &opened, &error));
            TEST_ASSERT(store.append(transcript_test_broker_id(), "old", 0U, "data", &error));
            const auto path = opened.path;
            if (!scenario) {
                TEST_ASSERT(
                    store.seal(transcript_test_broker_id(), "old", test_exec::seal(4U), &error)
                );
                TEST_ASSERT(
                    store.create_session(transcript_test_broker_id(), "other", &opened, &error)
                );
            } else {
                platform::sleep_ms(2200U);
                TEST_ASSERT(store.maintain(&error));
            }
            // Neither TTL nor count eviction depends on a final seal from a
            // broker that may have disappeared permanently.
            TEST_ASSERT(!store.open_session(transcript_test_broker_id(), "old", &opened, &error));
            TEST_ASSERT(!test_fs::exists(test_fs::path(path)));
            TEST_ASSERT_EQ((store.retained_bytes_for_broker(transcript_test_broker_id())), (0U));
            if (scenario) {
                TEST_ASSERT(store.perform(
                    transcript_test_broker_id(),
                    "old",
                    {},
                    [&](TranscriptStore::Locked& view) {
                        TEST_ASSERT(view.append(4U, "next", &error));
                        TEST_ASSERT(view.open_session(&opened, &error));
                        TEST_ASSERT(opened.earliest_offset == 4U && opened.total_bytes == 8U);
                        TEST_ASSERT(read_text_file(test_fs::path(path)) == "next");
                    }
                ));
            }
        }
        test_fs::remove_all(root);
    }
}

void test_transcript_expired_owner_does_not_cancel_an_accepted_store_operation() {
    const auto root = test_fs::unique_test_root("cpp-transcript-expiry-lock");
    test_fs::create_directories(root);
    TranscriptStore::Config config;
    config.dir = root.string();
    {
        TranscriptStore store(config);
        const auto old_owner = std::make_shared<MuxBrokerOwner>(transcript_test_broker_id());
        TranscriptOpenResult opened;
        std::string error;
        TEST_ASSERT(store.create_session(transcript_test_broker_id(), "shared", &opened, &error));
        TEST_ASSERT(store.append(transcript_test_broker_id(), "shared", 0U, "data", &error));
        std::promise<void> old_entered, release_old;
        auto entered = old_entered.get_future();
        auto release = release_old.get_future().share();
        std::thread old([&]() {
            TEST_ASSERT(store.perform(
                transcript_test_broker_id(),
                "shared",
                [old_owner]() { return !old_owner->is_expired(); },
                [&](TranscriptStore::Locked& locked) {
                    old_entered.set_value();
                    release.wait();
                    std::uint64_t freed = 0U;
                    TEST_ASSERT(locked.rotate_for_quota(4U, &freed, nullptr));
                    TEST_ASSERT(freed == 4U);
                }
            ));
        });
        TEST_ASSERT_EQ((entered.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
        old_owner->expire();
        std::atomic<bool> replacement_ran(false);
        std::thread replacement([&]() {
            TEST_ASSERT(store.perform(
                transcript_test_broker_id(),
                "shared",
                {},
                [&](TranscriptStore::Locked& locked) {
                    std::string error;
                    TEST_ASSERT(locked.append(4U, "next", &error));
                    replacement_ran.store(true);
                }
            ));
        });
        TEST_ASSERT(!replacement_ran.load());
        release_old.set_value();
        old.join();
        replacement.join();
        TEST_ASSERT(replacement_ran.load());
        TEST_ASSERT_EQ((store.retained_bytes_for_broker(transcript_test_broker_id())), (4U));
        TEST_ASSERT(!store.perform(
            transcript_test_broker_id(),
            "shared",
            [old_owner]() { return !old_owner->is_expired(); },
            [&](TranscriptStore::Locked&) { TEST_ASSERT(false); }
        ));
    }
    test_fs::remove_all(root);
}

void test_transcript_independent_archive_operations_do_not_share_an_io_lock() {
    const auto root = test_fs::unique_test_root("cpp-transcript-independent");
    test_fs::create_directories(root);
    TranscriptStore::Config config;
    config.dir = root.string();
    {
        TranscriptStore store(config);
        TranscriptOpenResult opened;
        std::string error;
        TEST_ASSERT(store.create_session(transcript_test_broker_id(), "a", &opened, &error));
        TEST_ASSERT(store.create_session(transcript_test_broker_id(), "b", &opened, &error));
        std::promise<void> entered, release;
        auto started = entered.get_future();
        auto gate = release.get_future().share();
        std::thread first([&]() {
            store.perform(
                transcript_test_broker_id(),
                "a",
                []() { return true; },
                [&](TranscriptStore::Locked&) {
                    entered.set_value();
                    gate.wait();
                }
            );
        });
        TEST_ASSERT_EQ((started.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
        auto second = std::async(std::launch::async, [&]() {
            std::string failure;
            return store.append(transcript_test_broker_id(), "b", 0U, "independent", &failure);
        });
        const bool finished = second.wait_for(std::chrono::seconds(3)) == std::future_status::ready;
        release.set_value();
        first.join();
        TEST_ASSERT(finished && second.get());
    }
    test_fs::remove_all(root);
}

void test_transcript_append_checkpoint_recovery_and_bulk_trim_keep_a_plain_file() {
    const auto root = test_fs::unique_test_root("cpp-transcript-checkpoints");
    test_fs::create_directories(root);
    TranscriptStore::Config config;
    config.dir = root.string();
    config.per_session_bytes = 16U;
    std::string error;
    TranscriptOpenResult opened;
    {
        TranscriptStore store(config);
        TEST_ASSERT(store.create_session(transcript_test_broker_id(), "append", &opened, &error));
        const auto metadata = read_text_file(
            transcript_owner_directory(root, transcript_test_broker_id()) / "append.tlv"
        );
        TEST_ASSERT(store.append(transcript_test_broker_id(), "append", 0U, "abc", &error));
        TEST_ASSERT(store.append(transcript_test_broker_id(), "append", 3U, "def", &error));
        TEST_ASSERT_EQ(
            (read_text_file(
                transcript_owner_directory(root, transcript_test_broker_id()) / "append.tlv"
            )),
            (metadata)
        );
        TEST_ASSERT_EQ(
            (read_text_file(
                transcript_owner_directory(root, transcript_test_broker_id()) / "append.log"
            )),
            ("abcdef")
        );
        TEST_ASSERT(store.record_gap(
            transcript_test_broker_id(),
            "append",
            6U,
            10U,
            TranscriptGapReason(TranscriptGapReason::Kind::SinkOutage),
            &error
        ));
        TEST_ASSERT(store.append(transcript_test_broker_id(), "append", 10U, "ghij", &error));
        TEST_ASSERT_EQ(
            (read_text_file(
                transcript_owner_directory(root, transcript_test_broker_id()) / "append.log"
            )),
            ("abcdef\n[remote-exec: output gap 6..10; 4 bytes unavailable; sink_outage]\nghij")
        );
        // A killed writer can leave only a partial UTF-8 character beyond the
        // checkpoint. Recovery discards that suffix, never acknowledged text.
        {
            std::ofstream partial(
                (transcript_owner_directory(root, transcript_test_broker_id()) / "append.log")
                    .string()
                    .c_str(),
                std::ios::binary | std::ios::app
            );
            partial << "\xE2\x82";
        }
        TEST_ASSERT(store.create_session(transcript_test_broker_id(), "trim", &opened, &error));
        TEST_ASSERT(
            store.append(transcript_test_broker_id(), "trim", 0U, "0123456789abcdef", &error)
        );
        TEST_ASSERT(store.append(transcript_test_broker_id(), "trim", 16U, "g", &error));
        std::uint64_t earliest, total;
        TEST_ASSERT(store.offsets(transcript_test_broker_id(), "trim", &earliest, &total, &error));
        TEST_ASSERT(earliest == 5U && total == 17U);
        TEST_ASSERT_EQ(
            (read_text_file(
                transcript_owner_directory(root, transcript_test_broker_id()) / "trim.log"
            )),
            ("56789abcdefg")
        );
        const auto checkpoint = read_text_file(
            transcript_owner_directory(root, transcript_test_broker_id()) / "trim.tlv"
        );
        TEST_ASSERT(store.append(transcript_test_broker_id(), "trim", 17U, "hij", &error));
        TEST_ASSERT_EQ(
            (read_text_file(
                transcript_owner_directory(root, transcript_test_broker_id()) / "trim.tlv"
            )),
            (checkpoint)
        );
        TEST_ASSERT_EQ(
            (read_text_file(
                transcript_owner_directory(root, transcript_test_broker_id()) / "trim.log"
            )),
            ("56789abcdefghij")
        );
    }
    {
        TranscriptStore store(config);
        TEST_ASSERT(store.open_session(transcript_test_broker_id(), "append", &opened, &error));
        TEST_ASSERT_EQ((opened.total_bytes), (14U));
        std::string bytes;
        std::uint64_t from = 0U, total = 0U, earliest = 0U;
        TEST_ASSERT(store.read(
            transcript_test_broker_id(),
            "append",
            6U,
            64U,
            &bytes,
            &from,
            &total,
            &earliest,
            &error
        ));
        TEST_ASSERT(from == 10U && bytes == "ghij");
        TEST_ASSERT(store.open_session(transcript_test_broker_id(), "trim", &opened, &error));
        TEST_ASSERT(opened.earliest_offset == 5U && opened.total_bytes == 20U);
        TEST_ASSERT(store.seal(transcript_test_broker_id(), "trim", test_exec::seal(20U), &error));
    }
    test_fs::remove_all(root);
}

void test_transcript_cleanup_failure_does_not_block_other_archive_operations() {
    const auto root = test_fs::unique_test_root("cpp-transcript-cleanup-failure");
    test_fs::create_directories(root);
    TranscriptStore::Config config;
    config.dir = root.string();
    config.max_entries = 2U;
    {
        TranscriptStore store(config);
        TranscriptOpenResult opened;
        std::string error;
        TEST_ASSERT(store.create_session(transcript_test_broker_id(), "bad", &opened, &error));
        TEST_ASSERT(store.append(transcript_test_broker_id(), "bad", 0U, "old", &error));
        TEST_ASSERT(store.seal(transcript_test_broker_id(), "bad", test_exec::seal(3U), &error));
        test_fs::remove_all(
            transcript_owner_directory(root, transcript_test_broker_id()) / "bad.tlv"
        );
        test_fs::create_directories(
            transcript_owner_directory(root, transcript_test_broker_id()) / "bad.tlv"
        );
        test_fs::write_file_bytes(
            transcript_owner_directory(root, transcript_test_broker_id()) / "bad.tlv" / "blocker",
            "cannot unlink a nonempty directory"
        );
        TEST_ASSERT(store.create_session(transcript_test_broker_id(), "active", &opened, &error));
        TEST_ASSERT(store.create_session(transcript_test_broker_id(), "good", &opened, &error));
        TEST_ASSERT(store.append(transcript_test_broker_id(), "good", 0U, "history", &error));
        // There are now three catalog entries. The oldest cannot be fully removed,
        // but its failure must not make another archive's append/read/seal fail.
        TEST_ASSERT(store.append(transcript_test_broker_id(), "active", 0U, "live", &error));
        std::string text;
        TEST_ASSERT(store.read(
            transcript_test_broker_id(),
            "active",
            0U,
            32U,
            &text,
            nullptr,
            nullptr,
            nullptr,
            &error
        ));
        TEST_ASSERT_EQ((text), ("live"));
        TEST_ASSERT(store.seal(transcript_test_broker_id(), "good", test_exec::seal(7U), &error));
        TEST_ASSERT(!test_fs::exists(
            transcript_owner_directory(root, transcript_test_broker_id()) / "good.log"
        ));
        TEST_ASSERT(
            test_fs::exists(
                transcript_owner_directory(root, transcript_test_broker_id()) / "bad.tlv"
                / "blocker"
            )
        );
        TEST_ASSERT(store.seal(transcript_test_broker_id(), "active", test_exec::seal(4U), &error));
        TEST_ASSERT_EQ(
            (read_text_file(
                transcript_owner_directory(root, transcript_test_broker_id()) / "active.log"
            )),
            ("live")
        );
    }
    test_fs::remove_all(root);
}

void test_transcript_failed_rotation_removes_its_temporary_file() {
    const auto root = test_fs::unique_test_root("cpp-transcript-rotation-failure");
    test_fs::create_directories(root);
    TranscriptStore::Config config;
    config.dir = root.string();
    {
        TranscriptStore store(config);
        TranscriptOpenResult opened;
        std::string error;
        TEST_ASSERT(store.create_session(transcript_test_broker_id(), "broken", &opened, &error));
        TEST_ASSERT(store.append(transcript_test_broker_id(), "broken", 0U, "abcdef", &error));
        // Close the store-owned writer before simulating external corruption.
        TEST_ASSERT(store.seal(transcript_test_broker_id(), "broken", test_exec::seal(6U), &error));
        test_fs::write_file_bytes(
            transcript_owner_directory(root, transcript_test_broker_id()) / "broken.log",
            "abc"
        );
        std::uint64_t freed = 0U;
        TEST_ASSERT(
            !store.rotate_for_quota(transcript_test_broker_id(), "broken", 2U, &freed, &error)
        );
        TEST_ASSERT(!test_fs::exists(
            transcript_owner_directory(root, transcript_test_broker_id()) / "broken.log.tmp"
        ));
    }
    test_fs::remove_all(root);
}

void test_transcript_broker_namespaces_and_soft_quota_survive_restart() {
    const auto root = test_fs::unique_test_root("cpp-transcript-owner-restart");
    test_fs::create_directories(root);
    TranscriptStore::Config config;
    config.dir = root.string();
    config.per_session_bytes = 1024U;
    config.total_bytes = 4096U;
    config.max_transcript_bytes_per_broker = 100U;
    std::string error;
    std::string a_path, b_path;
    {
        TranscriptStore store(config);
        TranscriptOpenResult a, b, live;
        TEST_ASSERT(store.create_session(transcript_test_broker_id(), "same", &a, &error));
        TEST_ASSERT(store.create_session(transcript_test_other_broker_id(), "same", &b, &error));
        TEST_ASSERT_NE((a.path), (b.path));
        TEST_ASSERT_NE((a.path.find(transcript_test_broker_id())), (std::string::npos));
        TEST_ASSERT_NE((b.path.find(transcript_test_other_broker_id())), (std::string::npos));
        a_path = a.path;
        b_path = b.path;
        TEST_ASSERT(
            store.append(transcript_test_broker_id(), "same", 0U, std::string(60U, 'a'), &error)
        );
        TEST_ASSERT(store.seal(transcript_test_broker_id(), "same", test_exec::seal(60U), &error));
        TEST_ASSERT(store.append(
            transcript_test_other_broker_id(),
            "same",
            0U,
            std::string(70U, 'b'),
            &error
        ));
        TEST_ASSERT(store.create_session(transcript_test_broker_id(), "live", &live, &error));
        TEST_ASSERT(
            store.append(transcript_test_broker_id(), "live", 0U, std::string(50U, 'x'), &error)
        );
        TEST_ASSERT(!test_fs::exists(test_fs::path(a_path)));
        TEST_ASSERT_EQ((store.retained_bytes_for_broker(transcript_test_broker_id())), (50U));
        TEST_ASSERT_EQ((store.retained_bytes_for_broker(transcript_test_other_broker_id())), (70U));
        TEST_ASSERT(
            store.append(transcript_test_broker_id(), "live", 50U, std::string(40U, 'y'), &error)
        );
        TEST_ASSERT_EQ((store.retained_bytes_for_broker(transcript_test_broker_id())), (90U));
        TEST_ASSERT(
            store.append(transcript_test_broker_id(), "live", 90U, std::string(20U, 'z'), &error)
        );
        TEST_ASSERT_EQ((store.retained_bytes_for_broker(transcript_test_broker_id())), (75U));
        TEST_ASSERT_EQ((read_text_file(test_fs::path(b_path))), (std::string(70U, 'b')));
        TEST_ASSERT(store.offsets(
            transcript_test_broker_id(),
            "live",
            &live.earliest_offset,
            &live.total_bytes,
            &error
        ));
        TEST_ASSERT(live.total_bytes == 110U && live.earliest_offset == 35U);
        // Continuous appends intentionally do not checkpoint the cursor. On
        // restart, actual payload length must restore both offsets and quota.
        TEST_ASSERT(
            store.append(transcript_test_broker_id(), "live", 110U, std::string(10U, 'm'), &error)
        );
        TEST_ASSERT_EQ((store.retained_bytes_for_broker(transcript_test_broker_id())), (85U));
    }
    {
        TranscriptStore store(config);
        TEST_ASSERT_EQ((store.retained_bytes_for_broker(transcript_test_broker_id())), (85U));
        TEST_ASSERT_EQ((store.retained_bytes_for_broker(transcript_test_other_broker_id())), (70U));
        TEST_ASSERT(
            store.append(transcript_test_broker_id(), "live", 120U, std::string(20U, 'r'), &error)
        );
        TEST_ASSERT_EQ((store.retained_bytes_for_broker(transcript_test_broker_id())), (75U));
        TEST_ASSERT_EQ((store.retained_bytes_for_broker(transcript_test_other_broker_id())), (70U));
        TranscriptOpenResult reopened;
        TEST_ASSERT(store.open_session(transcript_test_broker_id(), "live", &reopened, &error));
        TEST_ASSERT(reopened.total_bytes == 140U && reopened.earliest_offset == 65U);
        TEST_ASSERT_EQ((read_text_file(test_fs::path(reopened.path)).size()), (75U));
        bool invalid_broker_rejected = false;
        try {
            (void)store.create_session("../broker-a", "same", &reopened, &error);
        } catch (const std::invalid_argument&) {
            invalid_broker_rejected = true;
        }
        TEST_ASSERT(invalid_broker_rejected);
    }
    test_fs::remove_all(root);
}

void test_transcript_broker_quota_counts_physical_bytes_and_keeps_global_cap() {
    const auto root = test_fs::unique_test_root("cpp-transcript-owner-gap");
    test_fs::create_directories(root);
    TranscriptStore::Config config;
    config.dir = root.string();
    config.per_session_bytes = 1024U;
    config.total_bytes = 100U;
    config.max_transcript_bytes_per_broker = 8U;
    std::string error;
    {
        TranscriptStore store(config);
        TranscriptOpenResult opened;
        TEST_ASSERT(store.create_session(transcript_test_broker_id(), "gap", &opened, &error));
        TEST_ASSERT(store.append(transcript_test_broker_id(), "gap", 0U, "abc", &error));
        TEST_ASSERT(store.record_gap(
            transcript_test_broker_id(),
            "gap",
            3U,
            1000U,
            TranscriptGapReason(TranscriptGapReason::Kind::SinkOutage),
            &error
        ));
        TEST_ASSERT(store.append(transcript_test_broker_id(), "gap", 1000U, "defg", &error));
        TEST_ASSERT_EQ((store.retained_bytes_for_broker(transcript_test_broker_id())), (7U));
        TEST_ASSERT(store.append(transcript_test_broker_id(), "gap", 1004U, "hijk", &error));
        TEST_ASSERT_EQ((store.retained_bytes_for_broker(transcript_test_broker_id())), (6U));
        TEST_ASSERT_EQ((read_text_file(test_fs::path(opened.path))), ("fghijk"));
    }
    {
        TranscriptStore store(config);
        TEST_ASSERT_EQ((store.retained_bytes_for_broker(transcript_test_broker_id())), (6U));
    }
    test_fs::remove_all(root);
    test_fs::create_directories(root);
    config.max_transcript_bytes_per_broker = 1000U;
    {
        TranscriptStore store(config);
        TranscriptOpenResult a, b;
        TEST_ASSERT(store.create_session(transcript_test_broker_id(), "same", &a, &error));
        TEST_ASSERT(store.create_session(transcript_test_other_broker_id(), "same", &b, &error));
        TEST_ASSERT(
            store.append(transcript_test_broker_id(), "same", 0U, std::string(70U, 'a'), &error)
        );
        TEST_ASSERT(store.append(
            transcript_test_other_broker_id(),
            "same",
            0U,
            std::string(60U, 'b'),
            &error
        ));
        TEST_ASSERT(
            store.retained_bytes_for_broker(transcript_test_broker_id())
                + store.retained_bytes_for_broker(transcript_test_other_broker_id())
            <= 100U
        );
        TEST_ASSERT(store.retained_bytes_for_broker(transcript_test_broker_id()) < 70U);
    }
    test_fs::remove_all(root);
}

void test_transcript_store_root_has_one_lifetime_owner() {
    const auto root = test_fs::unique_test_root("cpp-transcript-root-lock");
    test_fs::create_directories(root);
    TranscriptStore::Config config;
    config.dir = root.string();
    {
        TranscriptStore store(config);
        bool rejected = false;
        try {
            TranscriptStore other(config);
        } catch (const std::runtime_error& error) {
            rejected = std::string(error.what()).find("already in use") != std::string::npos;
        }
        TEST_ASSERT_EQ((rejected), (file_locks_enabled()));
    }
    {
        TranscriptStore reopened(config);
        TranscriptOpenResult opened;
        std::string error;
        TEST_ASSERT(
            reopened.create_session(transcript_test_broker_id(), "session", &opened, &error)
        );
    }
    test_fs::remove_all(root);
}

void test_transcript_ignores_flat_legacy_files() {
    const auto root = test_fs::unique_test_root("cpp-transcript-flat-ignore");
    test_fs::create_directories(root);
    test_fs::write_file_bytes(root / "session-old.log", "retained old output");
    TranscriptStore::Config config;
    config.dir = root.string();
    TranscriptStore store(config);
    TranscriptOpenResult opened;
    std::string error;
    TEST_ASSERT(store.create_session(transcript_test_broker_id(), "current", &opened, &error));
    TEST_ASSERT_EQ((read_text_file(root / "session-old.log")), ("retained old output"));
    test_fs::remove_all(root);
}

void test_transcript_create_new_rejects_occupied_names_without_touching_output() {
    const auto root = test_fs::unique_test_root("cpp-transcript-create-new");
    test_fs::create_directories(root);
    TranscriptStore::Config config;
    config.dir = root.string();
    const std::string broker = "00000000-0000-4000-8000-0000000000a1";
    {
        TranscriptStore store(config);
        TranscriptOpenResult opened;
        std::string error;
        bool exists = false;
        const std::string id = "sess_0123456789abcdef";
        TEST_ASSERT(store.create_session(broker, id, &opened, &error, &exists));
        TEST_ASSERT(!exists);
        const auto owner = transcript_owner_directory(root, broker);
        TEST_ASSERT_EQ((opened.path), ((owner / (id + ".log")).string()));
        TEST_ASSERT(!store.create_session(broker, id, &opened, &error, &exists));
        TEST_ASSERT(exists); // Empty, already claimed archives still collide.
        TEST_ASSERT(store.append(broker, id, 0U, "kept", &error));
        TEST_ASSERT(store.open_session(broker, id, &opened, &error));
        TEST_ASSERT_EQ((opened.total_bytes), (4U));
        TEST_ASSERT_EQ((read_text_file(test_fs::path(opened.path))), ("kept"));

        const auto orphan = owner / "orphan.log";
        test_fs::write_file_bytes(orphan, "unmapped");
        TEST_ASSERT(!store.create_session(broker, "orphan", &opened, &error, &exists));
        TEST_ASSERT(exists && read_text_file(orphan) == "unmapped");
        test_fs::remove_all(orphan);
        const auto orphan_metadata = owner / "orphan.tlv";
        test_fs::write_file_bytes(orphan_metadata, "unmapped metadata");
        TEST_ASSERT(!store.create_session(broker, "orphan", &opened, &error, &exists));
        TEST_ASSERT(exists && !test_fs::exists(orphan));
        TEST_ASSERT_EQ((read_text_file(orphan_metadata)), ("unmapped metadata"));
        test_fs::remove_all(orphan_metadata);

        std::atomic<unsigned> created{0U}, collisions{0U};
        const auto create = [&]() {
            TranscriptOpenResult value;
            std::string failure;
            bool occupied = false;
            if (store.create_session(broker, "racing", &value, &failure, &occupied))
                ++created;
            else if (occupied)
                ++collisions;
            else
                TEST_ASSERT(false);
        };
        std::thread one(create), two(create);
        one.join();
        two.join();
        TEST_ASSERT(created.load() == 1U && collisions.load() == 1U);
        // Prefix-shaped IDs remain distinct from the old layout's prefix.
        for (const std::string id : {"x", "session-x"}) {
            TEST_ASSERT(store.create_session(broker, id, &opened, &error));
            TEST_ASSERT(store.append(broker, id, 0U, id, &error));
        }
    }
    {
        TranscriptStore store(config);
        TranscriptOpenResult opened;
        std::string error;
        bool exists = false;
        TEST_ASSERT(!store.create_session(broker, "racing", &opened, &error, &exists));
        TEST_ASSERT(exists);
        TEST_ASSERT(store.open_session(broker, "sess_0123456789abcdef", &opened, &error));
        TEST_ASSERT_EQ((opened.total_bytes), (4U));
        for (const std::string id : {"x", "session-x"}) {
            TEST_ASSERT(store.open_session(broker, id, &opened, &error));
            TEST_ASSERT_EQ((read_text_file(test_fs::path(opened.path))), (id));
        }
    }
    test_fs::remove_all(root);
}

void test_transcript_ignores_legacy_broker_directories() {
    const auto root = test_fs::unique_test_root("cpp-transcript-short-migration");
    test_fs::create_directories(root);
    TranscriptStore::Config config;
    config.dir = root.string();
    const auto legacy = root / "broker-746573742d62726f6b6572";
    test_fs::create_directories(legacy);
    test_fs::write_file_bytes(legacy / "session-old.log", "old transcript");
    test_fs::write_file_bytes(legacy / "session-old.tlv", "old metadata");
    TranscriptStore store(config);
    TEST_ASSERT_EQ((store.retained_bytes_for_broker(transcript_test_broker_id())), (0U));
    TEST_ASSERT(test_fs::exists(legacy / "session-old.log"));
    TEST_ASSERT(test_fs::exists(legacy / "session-old.tlv"));
    test_fs::remove_all(root);
}

void test_transcript_create_conflict_is_a_stream_error_and_resume_remains_usable() {
    TranscriptHarness fixture;
    fixture.open(3U, "collision");
    fixture.open(5U, "collision", false);
    const auto rejected = fixture.reply(5U);
    TEST_ASSERT_EQ((rejected.kind), (MessageKind::Error));
    const auto error = decode_tlv<remote_exec::wire::ErrorReply>(rejected.body);
    TEST_ASSERT(error.code == "transcript_exists" && error.kind == "conflict");
    fixture.append(3U, 0U, "kept");
    TEST_ASSERT_EQ((fixture.reply(3U).kind), (MessageKind::TranscriptAck));
    fixture.open(7U, "collision", true, remote_exec::wire::TranscriptOpenMode::Resume);
}

void test_transcript_open_sink_continues_after_retention_and_reports_retained_base() {
    TranscriptHarness fixture(8U, 1U);
    fixture.open(3U, "retained");
    fixture.append(3U, 0U, "old!");
    TEST_ASSERT_EQ((fixture.reply(3U).kind), (MessageKind::TranscriptAck));
    platform::sleep_ms(1050U);
    fixture.open(5U, "replacement");
    const auto owner = transcript_owner_directory(fixture.root, transcript_test_broker_id());
    TEST_ASSERT(!test_fs::exists(owner / "retained.log"));

    fixture.append(3U, 4U, "next");
    const auto ack = fixture.reply(3U);
    TEST_ASSERT_EQ((ack.kind), (MessageKind::TranscriptAck));
    const auto value = decode_tlv<remote_exec::wire::TranscriptAck>(ack.body);
    TEST_ASSERT(value.through_offset == 8U && value.earliest_offset == 4U);
    TEST_ASSERT_EQ((read_text_file(owner / "retained.log")), ("next"));
    fixture.feed(3U, request_frame(MessageKind::TranscriptRead, [&]() {
                     remote_exec::wire::TranscriptRead request;
                     request.from_offset = 0U;
                     request.max_bytes = 64U;
                     return request;
                 }()));
    const auto read = fixture.reply(3U);
    TEST_ASSERT_EQ((read.kind), (MessageKind::TranscriptReadResult));
    const auto range = decode_tlv<remote_exec::wire::TranscriptReadResult>(read.body);
    TEST_ASSERT(range.earliest_offset == 4U && range.from_offset == 4U);
    TEST_ASSERT_EQ((fixture.reply(3U).kind), (MessageKind::RawData));
    fixture.feed(3U, request_frame(MessageKind::TranscriptSeal, test_exec::seal(8U)));
    const auto sealed = fixture.reply(3U);
    TEST_ASSERT_EQ((sealed.kind), (MessageKind::TranscriptSealed));
    TEST_ASSERT_EQ(
        (decode_tlv<remote_exec::wire::TranscriptSealed>(sealed.body).earliest_offset),
        (4U)
    );

    fixture.open(7U, "unavailable", false, remote_exec::wire::TranscriptOpenMode::Resume);
    const auto missing = fixture.reply(7U);
    TEST_ASSERT_EQ((missing.kind), (MessageKind::Error));
    TEST_ASSERT_EQ(
        (decode_tlv<remote_exec::wire::ErrorReply>(missing.body).code),
        ("transcript_not_found")
    );
    TEST_ASSERT(!test_fs::exists(owner / "unavailable.log"));
}

void test_transcript_missing_archive_is_distinct_from_a_damaged_pair() {
    TranscriptHarness fixture(8U, 1U);
    const auto owner = transcript_owner_directory(fixture.root, transcript_test_broker_id());
    fixture.open(3U, "expired-read");
    fixture.open(5U, "expired-seal");
    fixture.append(3U, 0U, "old!");
    TEST_ASSERT_EQ((fixture.reply(3U).kind), (MessageKind::TranscriptAck));
    fixture.append(5U, 0U, "old!");
    TEST_ASSERT_EQ((fixture.reply(5U).kind), (MessageKind::TranscriptAck));
    platform::sleep_ms(1050U);
    std::string failure;
    TEST_ASSERT(fixture.store->maintain(&failure));
    TEST_ASSERT(!test_fs::exists(owner / "expired-read.log"));
    fixture.feed(3U, request_frame(MessageKind::TranscriptRead, [&]() {
                     remote_exec::wire::TranscriptRead request;
                     request.from_offset = 0U;
                     request.max_bytes = 64U;
                     return request;
                 }()));
    const auto missing = fixture.reply(3U);
    TEST_ASSERT_EQ((missing.kind), (MessageKind::Error));
    const auto missing_error = decode_tlv<remote_exec::wire::ErrorReply>(missing.body);
    TEST_ASSERT(missing_error.code == "transcript_not_found" && missing_error.kind == "not_found");
    TEST_ASSERT(!test_fs::exists(owner / "expired-read.log"));

    // Finishing a known source is a continuation even if no append follows
    // expiry. Its terminal is retained at the known nonzero capture cursor.
    fixture.feed(5U, request_frame(MessageKind::TranscriptSeal, test_exec::seal(4U)));
    const auto sealed = fixture.reply(5U);
    TEST_ASSERT_EQ((sealed.kind), (MessageKind::TranscriptSealed));
    TEST_ASSERT_EQ(
        (decode_tlv<remote_exec::wire::TranscriptSealed>(sealed.body).earliest_offset),
        (4U)
    );
    TEST_ASSERT(read_text_file(owner / "expired-seal.log").empty());

    // Both physical half-pairs remain corruption, including an unknown name
    // introduced after the store scanned its root.
    test_fs::write_file_bytes(owner / "payload-only.log", "keep");
    test_fs::write_file_bytes(owner / "metadata-only.tlv", "keep metadata");
    for (const auto& request : std::vector<std::pair<std::uint32_t, std::string>>{
             {7U, "payload-only"},
             {9U, "metadata-only"}
         }) {
        fixture.open(
            request.first,
            request.second,
            false,
            remote_exec::wire::TranscriptOpenMode::Resume
        );
        const auto damaged = fixture.reply(request.first);
        TEST_ASSERT_EQ((damaged.kind), (MessageKind::Error));
        TEST_ASSERT_EQ(
            (decode_tlv<remote_exec::wire::ErrorReply>(damaged.body).code),
            ("internal_error")
        );
    }
    TEST_ASSERT_EQ((read_text_file(owner / "payload-only.log")), ("keep"));
    TEST_ASSERT_EQ((read_text_file(owner / "metadata-only.tlv")), ("keep metadata"));
}

void test_transcript_ttl_and_no_ttl_retention_survive_restart() {
    const auto root = test_fs::unique_test_root("cpp-transcript-retention-restart");
    test_fs::create_directories(root);
    TranscriptStore::Config config;
    config.dir = root.string();
    const auto owner = transcript_owner_directory(root, transcript_test_broker_id());
    const auto path = owner / "session.log";
    std::string error;
    TranscriptOpenResult opened;
    {
        TranscriptStore store(config);
        TEST_ASSERT(store.create_session(transcript_test_broker_id(), "session", &opened, &error));
        TEST_ASSERT(store.append(transcript_test_broker_id(), "session", 0U, "old!", &error));
        const auto checkpoint = read_text_file(owner / "session.tlv");
        TEST_ASSERT(store.open_session(transcript_test_broker_id(), "session", &opened, &error));
        TEST_ASSERT_EQ((read_text_file(owner / "session.tlv")), (checkpoint));
    }
    config.ttl_seconds = 0U;
    {
        TranscriptStore retained(config);
        TEST_ASSERT(test_fs::exists(path));
        TEST_ASSERT(retained.open_session(transcript_test_broker_id(), "session", &opened, &error));
    }
    config.ttl_seconds = 1U;
    test_fs::set_modified_time_seconds_ago(test_fs::path(path), 10U);
    test_fs::set_modified_time_seconds_ago(owner / "session.tlv", 10U);
    {
        TranscriptStore expired(config);
        TEST_ASSERT(!test_fs::exists(path));
        TEST_ASSERT(!test_fs::exists(owner));
        TEST_ASSERT(!expired.open_session(transcript_test_broker_id(), "session", &opened, &error));
        TEST_ASSERT(!test_fs::exists(owner));
    }
    config.ttl_seconds = 100U;
    {
        TranscriptStore store(config);
        TEST_ASSERT(
            store.continue_session(transcript_test_broker_id(), "session", 4U, &opened, &error)
        );
        TEST_ASSERT(opened.earliest_offset == 4U && opened.total_bytes == 4U);
        TEST_ASSERT(store.append(transcript_test_broker_id(), "session", 4U, "next", &error));
        TEST_ASSERT_EQ((read_text_file(path)), ("next"));
        test_fs::write_file_bytes(owner / "partial.log", "unmapped");
        TEST_ASSERT(
            !store.continue_session(transcript_test_broker_id(), "partial", 8U, &opened, &error)
        );
        TEST_ASSERT_EQ((read_text_file(owner / "partial.log")), ("unmapped"));
    }
    test_fs::remove_all(root);
}

void test_transcript_startup_removes_only_empty_unpublished_archives_and_temps() {
    const auto root = test_fs::unique_test_root("cpp-transcript-startup-cleanup");
    const auto owner = transcript_owner_directory(root, transcript_test_broker_id());
    test_fs::create_directories(owner);
    test_fs::write_file_bytes(owner / "empty.log", "");
    test_fs::write_file_bytes(owner / "empty.tlv.tmp", "unfinished checkpoint");
    test_fs::write_file_bytes(owner / "empty.log.tmp", "unfinished rotation");
    TranscriptStore::Config config;
    config.dir = root.string();
    {
        TranscriptStore store(config);
        TEST_ASSERT(!test_fs::exists(owner));
        TranscriptOpenResult opened;
        std::string error;
        TEST_ASSERT(
            store.create_session(transcript_test_broker_id(), "published", &opened, &error)
        );
    }
    test_fs::remove_all(owner / "published.log");
    TranscriptStore damaged(config);
    TEST_ASSERT(test_fs::exists(owner / "published.tlv"));
    TranscriptOpenResult opened;
    std::string error;
    TEST_ASSERT(!damaged.open_session(transcript_test_broker_id(), "published", &opened, &error));
    TEST_ASSERT(error.find("no readable payload") != std::string::npos);
    bool occupied = false;
    TEST_ASSERT(
        !damaged
             .create_session(transcript_test_broker_id(), "published", &opened, &error, &occupied)
    );
    TEST_ASSERT(occupied);
    TEST_ASSERT(damaged.create_session(transcript_test_broker_id(), "healthy", &opened, &error));
    TEST_ASSERT(damaged.append(transcript_test_broker_id(), "healthy", 0U, "available", &error));
    std::string bytes;
    TEST_ASSERT(damaged.read(
        transcript_test_broker_id(),
        "healthy",
        0U,
        32U,
        &bytes,
        nullptr,
        nullptr,
        nullptr,
        &error
    ));
    TEST_ASSERT_EQ((bytes), ("available"));
    test_fs::remove_all(root);
}

void test_transcript_retention_removes_damaged_archive_and_keeps_healthy_sibling() {
    const auto root = test_fs::unique_test_root("cpp-transcript-damaged-retention");
    TranscriptStore::Config config;
    config.dir = root.string();
    config.ttl_seconds = 1U;
    const auto owner = transcript_owner_directory(root, transcript_test_broker_id());
    {
        TranscriptStore store(config);
        TranscriptOpenResult opened;
        std::string error;
        TEST_ASSERT(store.create_session(transcript_test_broker_id(), "damaged", &opened, &error));
        TEST_ASSERT(
            store.append(transcript_test_broker_id(), "damaged", 0U, "lost output", &error)
        );
        TEST_ASSERT(
            store.seal(transcript_test_broker_id(), "damaged", test_exec::seal(11U), &error)
        );
        TEST_ASSERT(store.create_session(transcript_test_broker_id(), "healthy", &opened, &error));
        TEST_ASSERT(store.append(transcript_test_broker_id(), "healthy", 0U, "available", &error));
    }
    test_fs::write_file_bytes(owner / "damaged.tlv", "invalid metadata");
    test_fs::set_modified_time_seconds_ago(test_fs::path(owner / "damaged.log"), 10U);
    test_fs::set_modified_time_seconds_ago(test_fs::path(owner / "damaged.tlv"), 10U);
    {
        TranscriptStore store(config);
        TEST_ASSERT(!test_fs::exists(owner / "damaged.log"));
        TEST_ASSERT(!test_fs::exists(owner / "damaged.tlv"));
        TranscriptOpenResult opened;
        std::string error, bytes;
        TEST_ASSERT(store.open_session(transcript_test_broker_id(), "healthy", &opened, &error));
        TEST_ASSERT(store.read(
            transcript_test_broker_id(),
            "healthy",
            0U,
            32U,
            &bytes,
            nullptr,
            nullptr,
            nullptr,
            &error
        ));
        TEST_ASSERT_EQ((bytes), ("available"));
    }
    test_fs::remove_all(root);
}

void test_mux_transcript_lifecycle() {
    test_transcript_missing_archive_is_distinct_from_a_damaged_pair();
    test_transcript_open_sink_continues_after_retention_and_reports_retained_base();
    test_transcript_ttl_and_no_ttl_retention_survive_restart();
    test_transcript_startup_removes_only_empty_unpublished_archives_and_temps();
    test_transcript_retention_removes_damaged_archive_and_keeps_healthy_sibling();
    test_transcript_create_new_rejects_occupied_names_without_touching_output();
    test_transcript_ignores_legacy_broker_directories();
    test_transcript_create_conflict_is_a_stream_error_and_resume_remains_usable();
    test_transcript_broker_namespaces_and_soft_quota_survive_restart();
    test_transcript_broker_quota_counts_physical_bytes_and_keeps_global_cap();
    test_transcript_ignores_flat_legacy_files();
    test_transcript_store_root_has_one_lifetime_owner();
    test_transcript_cleanup_failure_does_not_block_other_archive_operations();
    test_transcript_failed_rotation_removes_its_temporary_file();
    test_transcript_independent_archive_operations_do_not_share_an_io_lock();
    test_transcript_append_checkpoint_recovery_and_bulk_trim_keep_a_plain_file();
    test_transcript_invalid_open_can_drain_its_error_after_peer_fin();
    test_transcript_cancelled_queued_open_and_store_wait_have_no_side_effect();
    test_transcript_replay_uses_store_cursor_and_cancelled_append_is_fenced();
    test_transcript_persist_failure_does_not_ack_and_reopen_retries_metadata();
    test_transcript_backpressure_retains_one_bounded_read_and_resumes();
    test_transcript_history_cleanup_updates_store_owned_byte_accounting();
    test_transcript_expired_owner_does_not_cancel_an_accepted_store_operation();
}

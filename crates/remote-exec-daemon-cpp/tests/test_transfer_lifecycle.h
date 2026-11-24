#pragma once

#include "platform/scoped_file.h"
#include "transfer/transfer_warnings.h"

// Uses the mux integration target's existing framing, loop rendezvous and pool
// gates. This fixture owns only the transfer-specific runtime and observations.
class TransferHarness {
public:
    struct Reply {
        MessageKind kind;
        std::vector<std::uint8_t> body;
        bool finish;
    };
    test_fs::path root = test_fs::unique_test_root("cpp-transfer-lifecycle");
    DaemonConfig config;
    AppMetadata metadata;
    AppSandboxState sandbox;
    std::unique_ptr<MuxRpc> rpc;
    EventLoop loop;
    BlockingPool pool;
    std::unique_ptr<ExecService> exec;
    std::shared_ptr<MuxBrokerOwner> broker = std::make_shared<MuxBrokerOwner>("transfer-owner");
    std::shared_ptr<MuxConnectionLease> lease = std::make_shared<MuxConnectionLease>(1U, broker);
    std::shared_ptr<MuxSession> session;
    std::thread owner;
    BasicMutex mutex;
    BasicCondVar changed;
    std::map<std::uint32_t, std::deque<Reply>> replies;
    bool block_data = false;
    std::atomic<bool> backpressured{false};
    std::atomic<unsigned> blocked_attempts{0U};
    std::atomic<unsigned> resets{0U};
    std::string candidate;
    std::function<MuxSendResult(std::uint32_t, OwnedBytes&, bool)> send_filter;
    std::function<MuxSendResult(std::uint32_t, OwnedBytes&, bool)> send_override;
    std::function<std::size_t(std::uint32_t)> queued_bytes;
    std::function<void(std::uint32_t, std::size_t)> consumed;

    explicit TransferHarness(std::size_t queue = 8U, bool with_exec = false) : pool(1U, queue) {
        test_fs::create_directories(root);
        config.default_workdir = root.string();
        config.target = "transfer-owner";
        config.daemon_id = config.target;
        metadata.daemon_instance_id = "transfer-instance";
        if (with_exec) {
            config.exec_replay.dir = (root / "replay").string();
            metadata.default_shell = platform::resolve_default_shell("");
            PathResolutionContext paths(config.default_workdir, config.windows_posix_root, nullptr);
            ExecRequestContext context(paths, metadata.capabilities, metadata.default_shell, true);
            exec.reset(new ExecService(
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
            ));
        }
        rpc.reset(new MuxRpc(config, metadata, sandbox));
        owner = std::thread([&]() { loop.run(); });
        on_loop(loop, [&]() {
            MuxSession::Options options;
            options.config = &config;
            options.metadata = &metadata;
            options.mux_rpc = rpc.get();
            options.pool = &pool;
            options.exec = exec.get();
            options.loop = &loop;
            options.activate = [&](const std::string&) { return lease; };
            options.reset = [&](std::uint32_t) { ++resets; };
            options.queued_bytes = [&](std::uint32_t id) {
                return queued_bytes ? queued_bytes(id) : 0U;
            };
            options.consume = [&](std::uint32_t id, std::size_t bytes) {
                if (consumed)
                    consumed(id, bytes);
            };
            options.send = [&](std::uint32_t id, OwnedBytes& owned, bool finish) {
                if (send_override)
                    return send_override(id, owned, finish);
                if (send_filter) {
                    const auto filtered = send_filter(id, owned, finish);
                    if (filtered != MuxSendResult::Accepted)
                        return filtered;
                }
                const auto bytes = owned.flatten();
                MessageKind kind;
                std::vector<std::uint8_t> body;
                std::size_t consumed;
                TEST_ASSERT(remote_exec::mux::decode_envelope(bytes, &kind, &body, &consumed));
                if (block_data && kind == MessageKind::RawData) {
                    ++blocked_attempts;
                    backpressured.store(true);
                    changed.broadcast();
                    return MuxSendResult::Backpressured;
                }
                owned.clear();
                if (id == 1U) {
                    if (kind == MessageKind::Welcome)
                        candidate = decode_welcome(body).connection_id;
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
                request_frame(MessageKind::Hello, hello_body("transfer-owner"))
            );
            session->on_stream_data(
                1U,
                request_frame(MessageKind::Activate, Json{{"connection_id", candidate}}.dump())
            );
        });
    }
    ~TransferHarness() {
        on_loop(loop, [&]() {
            if (session)
                session->on_connection_closed();
            session.reset();
        });
        if (exec) {
            const auto done = std::make_shared<std::promise<void>>();
            auto retired = done->get_future();
            exec->evict_owner_async(broker, [done]() { done->set_value(); });
            TEST_ASSERT_EQ(
                (retired.wait_for(std::chrono::seconds(10))),
                (std::future_status::ready)
            );
            // Retirement and its posted handoffs must run before stopping the
            // loop. Windows does not permit deleting an open replay file.
            on_loop(loop, []() {});
        }
        pool.stop();
        on_loop(loop, [&]() { loop.stop(); });
        owner.join();
        exec.reset();
        test_fs::remove_all(root);
    }
    void feed(std::uint32_t id, MessageKind kind, const Json& body) {
        on_loop(loop, [&]() { session->on_stream_data(id, request_frame(kind, body.dump())); });
    }
    Reply reply(std::uint32_t id) {
        BasicLockGuard lock(mutex);
        const auto deadline = platform::monotonic_ms() + 3000U;
        while (replies[id].empty() && platform::monotonic_ms() < deadline)
            changed.timed_wait_ms(mutex, 100U);
        TEST_ASSERT(!replies[id].empty());
        const auto result = replies[id].front();
        replies[id].pop_front();
        return result;
    }
    void drain_work() { drain_pool_work(pool, loop); }
    remote_exec::wire::TransferAccept import(std::uint32_t id) {
        remote_exec::wire::ImportOpen open;
        open.transfer_id = "lifecycle-import";
        open.destination = (root / "destination").string();
        open.mode = remote_exec::wire::TransferMode::Exact;
        open.overwrite = remote_exec::wire::TransferOverwrite::Merge;
        open.create_parent = true;
        open.compression = remote_exec::wire::TransferCompression::None;
        remote_exec::wire::Root source;
        source.name = "source";
        source.kind = remote_exec::wire::RootKind::File;
        open.roots.push_back(source);
        on_loop(loop, [&]() {
            session->on_stream_opened(id);
            session->on_stream_data(
                id,
                request_frame(MessageKind::ImportOpen, remote_exec::wire::encode(open).dump())
            );
        });
        const auto accepted = reply(id);
        TEST_ASSERT_EQ((accepted.kind), (MessageKind::TransferAccept));
        remote_exec::wire::TransferAccept value;
        std::string error;
        TEST_ASSERT(
            remote_exec::wire::decode(
                test_wire_fixture::json(accepted.kind, accepted.body),
                &value,
                &error
            )
        );
        return value;
    }
    void begin_file(std::uint32_t id, const std::string& name) {
        remote_exec::wire::RootStart root;
        root.root_index = 0U;
        root.name = name;
        remote_exec::wire::EntryStart entry;
        entry.root_index = 0U;
        entry.rel_path = "";
        entry.kind = remote_exec::wire::EntryKind::File;
        entry.size = 4U;
        auto batch = request_frame(MessageKind::RootStart, remote_exec::wire::encode(root).dump());
        const auto start =
            request_frame(MessageKind::EntryStart, remote_exec::wire::encode(entry).dump());
        batch.insert(batch.end(), start.begin(), start.end());
        const auto data = request_frame(MessageKind::RawData, "data");
        batch.insert(batch.end(), data.begin(), data.end());
        on_loop(loop, [&]() { session->on_stream_data(id, batch); });
    }
};

void test_transfer_saturated_prepare_retries_and_cancelled_waiter_releases() {
    {
        TransferHarness fixture(1U);
        PoolGate gate(fixture.pool, 1U);
        TEST_ASSERT(fixture.pool.post([]() {}));
        remote_exec::wire::ExportOpen open;
        open.transfer_id = "saturated-prepare";
        const auto source = fixture.root / "source";
        test_fs::write_file_bytes(source, "data");
        open.sources.push_back(source.string());
        open.symlink_mode = remote_exec::wire::TransferSymlinkMode::Preserve;
        on_loop(fixture.loop, [&]() {
            fixture.session->on_stream_opened(3U);
            fixture.session->on_stream_data(
                3U,
                request_frame(MessageKind::ExportOpen, remote_exec::wire::encode(open).dump())
            );
        });
        gate.release();
        TEST_ASSERT_EQ((fixture.reply(3U).kind), (MessageKind::Roots));
        TEST_ASSERT_EQ((fixture.resets.load()), (0U));
        on_loop(fixture.loop, [&]() { fixture.session->on_stream_reset(3U); });
    }
    {
        TransferHarness fixture(1U);
        PoolGate gate(fixture.pool, 1U);
        TEST_ASSERT(fixture.pool.post([]() {}));
        remote_exec::wire::ExportOpen open;
        open.transfer_id = "cancelled-admission";
        open.sources.push_back((fixture.root / "never-read").string());
        open.symlink_mode = remote_exec::wire::TransferSymlinkMode::Preserve;
        const auto weak = std::weak_ptr<MuxSession>(fixture.session);
        on_loop(fixture.loop, [&]() {
            fixture.session->on_stream_opened(3U);
            fixture.session->on_stream_data(
                3U,
                request_frame(MessageKind::ExportOpen, remote_exec::wire::encode(open).dump())
            );
            fixture.session->on_connection_closed();
            fixture.session.reset();
        });
        TEST_ASSERT(weak.expired());
        // Shutdown wakes capacity waiters once and keeps accepted cleanup
        // executable. Neither the loop nor a vanished session must resubmit it.
        const auto stopped = std::make_shared<std::promise<void>>();
        auto done = stopped->get_future();
        std::thread shutdown([&]() {
            fixture.pool.stop();
            stopped->set_value();
        });
        gate.release();
        TEST_ASSERT_EQ((done.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
        shutdown.join();
    }
}

void test_transfer_idle_cancel_owns_cleanup_under_full_pool() {
    TransferHarness fixture(1U);
    const auto accepted = fixture.import(3U);
    fixture.begin_file(3U, accepted.root_plan[0]);
    fixture.drain_work();
    const auto closed = std::make_shared<std::promise<std::thread::id>>();
    auto released = closed->get_future();
    transfer_stream::set_lifecycle_observer_for_testing([closed](bool importing) {
        TEST_ASSERT(importing);
        closed->set_value(std::this_thread::get_id());
    });
    {
        PoolGate gate(fixture.pool, 1U);
        TEST_ASSERT(fixture.pool.post([]() {}));
        const std::weak_ptr<MuxSession> weak = fixture.session;
        on_loop(fixture.loop, [&]() {
            fixture.session->on_stream_reset(3U);
            fixture.session->on_connection_closed();
            fixture.session.reset();
        });
        TEST_ASSERT(weak.expired());
        TEST_ASSERT_EQ(
            (released.wait_for(std::chrono::milliseconds(0))),
            (std::future_status::timeout)
        );
        gate.release();
    }
    TEST_ASSERT_EQ((released.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
    TEST_ASSERT_NE((released.get()), (fixture.owner.get_id()));
    fixture.pool.stop();
    transfer_stream::set_lifecycle_observer_for_testing({});
}

void test_transfer_queued_work_checks_connection_lease() {
    TransferHarness fixture(1U);
    const auto accepted = fixture.import(3U);
    const auto closed = std::make_shared<std::promise<std::thread::id>>();
    auto released = closed->get_future();
    transfer_stream::set_lifecycle_observer_for_testing([closed](bool) {
        closed->set_value(std::this_thread::get_id());
    });
    {
        PoolGate gate(fixture.pool, 1U);
        fixture.begin_file(3U, accepted.root_plan[0]);
        on_loop(fixture.loop, [&]() { fixture.lease->valid.store(false); });
        gate.release();
    }
    TEST_ASSERT_EQ((released.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
    TEST_ASSERT_NE((released.get()), (fixture.owner.get_id()));
    TEST_ASSERT(!test_fs::exists(fixture.root / "destination"));
    fixture.pool.stop();
    transfer_stream::set_lifecycle_observer_for_testing({});
}

void test_transfer_export_backpressure_waits_for_writable_without_timer() {
    TransferHarness fixture;
    const std::string contents =
        std::string(256U * 1024U, 'a') + std::string(256U * 1024U, 'b') + "tail-after-chunks";
    const auto source = fixture.root / "source";
    test_fs::write_file_bytes(source, contents);
    remote_exec::wire::ExportOpen open;
    open.transfer_id = "lifecycle-export";
    open.sources.push_back(source.string());
    open.symlink_mode = remote_exec::wire::TransferSymlinkMode::Preserve;
    on_loop(fixture.loop, [&]() {
        fixture.session->on_stream_opened(3U);
        fixture.session->on_stream_data(
            3U,
            request_frame(MessageKind::ExportOpen, remote_exec::wire::encode(open).dump())
        );
        fixture.block_data = true;
    });
    TEST_ASSERT_EQ((fixture.reply(3U).kind), (MessageKind::Roots));
    remote_exec::wire::TransferAccept accept;
    accept.compression = remote_exec::wire::TransferCompression::None;
    accept.root_plan.push_back("source");
    fixture.feed(3U, MessageKind::TransferAccept, remote_exec::wire::encode(accept));
    TEST_ASSERT_ATOMIC_TRUE((fixture.backpressured), (3000U));
    fixture.drain_work();
    const auto attempts = fixture.blocked_attempts.load();
    on_loop(fixture.loop, []() {});
    fixture.drain_work();
    TEST_ASSERT_EQ((fixture.blocked_attempts.load()), (attempts));
    TEST_ASSERT_EQ((fixture.resets.load()), (0U));
    on_loop(fixture.loop, [&]() {
        fixture.block_data = false;
        fixture.session->on_stream_writable(3U);
    });
    std::string captured;
    for (;;) {
        const auto value = fixture.reply(3U);
        if (value.kind == MessageKind::RawData)
            captured += bytes_string(value.body);
        if (value.kind == MessageKind::TransferComplete) {
            TEST_ASSERT(value.finish);
            break;
        }
        TEST_ASSERT_NE((value.kind), (MessageKind::Error));
    }
    TEST_ASSERT_EQ((captured), (contents));
    TEST_ASSERT_EQ((fixture.resets.load()), (0U));
}

void test_transfer_fin_and_late_events_follow_the_installed_handler() {
    TransferHarness fixture;
    const auto accepted = fixture.import(3U);
    fixture.begin_file(3U, accepted.root_plan[0]);
    on_loop(fixture.loop, [&]() { fixture.session->on_stream_closed(3U); });
    const auto failed = fixture.reply(3U);
    TEST_ASSERT(failed.kind == MessageKind::Error && failed.finish);
    TEST_ASSERT_EQ((test_wire_fixture::json(failed.kind, failed.body)["code"]), ("bad_request"));
    fixture.drain_work();
    on_loop(fixture.loop, [&]() {
        // The transfer handler has retired. A decoded suffix or queued wake
        // must not recreate a request handler or affect another live stream.
        fixture.session->on_stream_data(3U, request_frame(MessageKind::RawData, "late"));
        fixture.session->on_stream_writable(3U);
        fixture.session->on_stream_closed(3U);
        fixture.session->on_stream_reset(3U);
    });
    const auto next = fixture.import(5U);
    fixture.begin_file(5U, next.root_plan[0]);
    fixture
        .feed(5U, MessageKind::EntryEnd, remote_exec::wire::encode(remote_exec::wire::EntryEnd()));
    fixture.feed(
        5U,
        MessageKind::TransferComplete,
        remote_exec::wire::encode(remote_exec::wire::TransferComplete())
    );
    TEST_ASSERT_EQ((fixture.reply(5U).kind), (MessageKind::TransferComplete));
    TEST_ASSERT_EQ((test_fs::read_file_bytes(fixture.root / "destination")), ("data"));
    TEST_ASSERT_EQ((fixture.resets.load()), (0U));
}

void test_plain_import_slow_writer_propagates_credit_beyond_old_queue_cap() {
    TransferHarness fixture;
    const auto accepted = fixture.import(3U);
    const std::size_t length = 9U * 1024U * 1024U + 7U;
    remote_exec::wire::RootStart root;
    root.root_index = 0U;
    root.name = accepted.root_plan[0];
    remote_exec::wire::EntryStart entry;
    entry.root_index = 0U;
    entry.kind = remote_exec::wire::EntryKind::File;
    entry.size = length;
    fixture.feed(3U, MessageKind::RootStart, remote_exec::wire::encode(root));
    fixture.feed(3U, MessageKind::EntryStart, remote_exec::wire::encode(entry));
    fixture.drain_work();
    std::atomic<std::size_t> credited(0U);
    on_loop(fixture.loop, [&]() {
        fixture.consumed = [&](std::uint32_t id, std::size_t count) {
            TEST_ASSERT_EQ((id), (3U));
            credited.fetch_add(count);
        };
    });
    std::size_t sent = 0U, at = 0U, frame_at = 0U;
    std::vector<std::uint8_t> frame;
    auto send_available = [&]() {
        if (frame_at == frame.size()) {
            const auto count = std::min<std::size_t>(256U * 1024U, length - at);
            frame = request_frame(MessageKind::RawData, std::string(count, 'i'));
            frame_at = 0U;
            at += count;
        }
        const auto available = remote_exec::mux::YAMUX_INITIAL_WINDOW + credited.load() - sent;
        const auto count = std::min<std::size_t>(available, frame.size() - frame_at);
        if (!count)
            return false;
        on_loop(fixture.loop, [&]() {
            fixture.session->on_stream_data(
                3U,
                OwnedBytes(
                    std::vector<std::uint8_t>(
                        frame.begin() + frame_at,
                        frame.begin() + frame_at + count
                    )
                )
            );
        });
        frame_at += count;
        sent += count;
        return true;
    };
    {
        PoolGate slow(fixture.pool, 1U);
        TEST_ASSERT(send_available());
        on_loop(fixture.loop, []() {});
        TEST_ASSERT_EQ((sent), (remote_exec::mux::YAMUX_INITIAL_WINDOW));
        TEST_ASSERT_EQ((credited.load()), (0U));
        TEST_ASSERT(!send_available());
        TEST_ASSERT_EQ((fixture.resets.load()), (0U));
    }
    while (at < length || frame_at < frame.size()) {
        if (!send_available())
            fixture.drain_work();
    }
    fixture.drain_work();
    fixture
        .feed(3U, MessageKind::EntryEnd, remote_exec::wire::encode(remote_exec::wire::EntryEnd()));
    fixture.feed(
        3U,
        MessageKind::TransferComplete,
        remote_exec::wire::encode(remote_exec::wire::TransferComplete())
    );
    TEST_ASSERT_EQ((fixture.reply(3U).kind), (MessageKind::TransferComplete));
    fixture.drain_work();
    {
        ScopedFile output(test_fs::open_file(fixture.root / "destination", "rb"));
        TEST_ASSERT(output.valid());
        char block[16U * 1024U];
        for (std::size_t offset = 0U; offset < length;) {
            const auto count = std::min<std::size_t>(sizeof(block), length - offset);
            TEST_ASSERT_EQ((std::fread(block, 1U, count, output.get())), (count));
            TEST_ASSERT(std::all_of(block, block + count, [](char byte) { return byte == 'i'; }));
            offset += count;
        }
        TEST_ASSERT_EQ((std::fgetc(output.get())), (EOF));
        TEST_ASSERT(!std::ferror(output.get()));
    }
    TEST_ASSERT(credited.load() >= sent);
    TEST_ASSERT_EQ((fixture.resets.load()), (0U));
}

void run_transfer_lifecycle_tests() {
    {
        std::vector<remote_exec::wire::TransferWarning> warnings;
        remote_exec::wire::TransferWarning warning;
        warning.code = "skipped";
        warning.message.assign(8192U, '\\');
        for (unsigned i = 0U; i < 10000U; ++i)
            append_transfer_warning(warnings, warning);
        TEST_ASSERT_EQ((warnings.size()), (8U));
        TEST_ASSERT_EQ((warnings.back().code), ("transfer_warnings_omitted"));
        TEST_ASSERT_EQ((warnings.back().message), ("Omitted 9993 additional transfer warnings."));
    }
    test_transfer_saturated_prepare_retries_and_cancelled_waiter_releases();
    test_transfer_idle_cancel_owns_cleanup_under_full_pool();
    test_transfer_queued_work_checks_connection_lease();
    test_transfer_export_backpressure_waits_for_writable_without_timer();
    test_transfer_fin_and_late_events_follow_the_installed_handler();
    test_plain_import_slow_writer_propagates_credit_beyond_old_queue_cap();
}

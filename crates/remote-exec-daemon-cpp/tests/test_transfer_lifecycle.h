#pragma once

#include <chrono>
#include <condition_variable>
#include <mutex>

#include "mux/error_reply.h"
#include "platform/path_encoding.h"
#include "platform/scoped_file.h"
#include "policy/filesystem_sandbox.h"
#include "policy/path_compare.h"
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
    std::mutex mutex;
    std::condition_variable changed;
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

    explicit TransferHarness(
        std::size_t queue = 8U,
        bool with_exec = false,
        bool with_sandbox = false,
        const std::string& filename_encoding = "UTF-8"
    )
        : pool(1U, queue) {
        test_fs::create_directories(root);
        config.default_workdir = root.string();
        config.posix_filename_encoding = filename_encoding;
        config.target = "transfer-owner";
        config.daemon_id = config.target;
        metadata.daemon_instance_id = "transfer-instance";
        if (with_sandbox) {
            FilesystemSandbox policy;
            policy.read.allow_present = true;
            policy.read.allow.push_back(root.string());
            policy.read.deny.push_back((root / "private").string());
            sandbox.compiled = compile_filesystem_sandbox(policy, filename_encoding);
            sandbox.enabled = true;
        }
        if (with_exec) {
            config.exec_replay.dir = (root / "replay").string();
            metadata.default_shell = platform::resolve_default_shell("");
            PathResolutionContext paths(
                config.default_workdir,
                config.windows_posix_root,
                nullptr,
                filename_encoding
            );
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
        rpc.reset(new MuxRpc(config, metadata, test_mux_peer::path_context(config, sandbox)));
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
                    changed.notify_all();
                    return MuxSendResult::Backpressured;
                }
                owned.clear();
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
                request_frame(MessageKind::Hello, hello_body("transfer-owner"))
            );
            session->on_stream_data(1U, request_frame(MessageKind::Activate, [&]() {
                                        remote_exec::wire::Activate request;
                                        request.connection_id = candidate;
                                        return request;
                                    }()));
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
                (retired.wait_for(std::chrono::milliseconds(test_assert::timeout_ms(10000UL)))),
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
    template <typename T> void feed(std::uint32_t id, MessageKind kind, const T& body) {
        on_loop(loop, [&]() { session->on_stream_data(id, request_frame(kind, body)); });
    }
    Reply reply_at(std::uint32_t id, const char* caller_file, int caller_line) {
        std::unique_lock<std::mutex> lock(mutex);
        const auto started = platform::monotonic_ms();
        const auto timeout = test_assert::timeout_ms(3000UL);
        const auto deadline = started + timeout;
        while (replies[id].empty() && platform::monotonic_ms() < deadline)
            changed.wait_for(lock, std::chrono::milliseconds(100U));
        if (replies[id].empty()) {
            test_assert::DiagnosticContext context;
            context.field("operation", "waiting for transfer fixture reply")
                .field("caller_file", caller_file)
                .field("caller_line", caller_line)
                .field("stream_id", id)
                .field("timeout_ms", timeout)
                .field("wait_elapsed_ms", platform::monotonic_ms() - started)
                .field("resets", resets.load())
                .field("lease_availability", static_cast<int>(lease->availability()));
            lock.unlock();
            // Session state belongs to the loop. A bounded diagnostic handoff
            // distinguishes a stalled loop from a missing business response.
            const auto status = std::make_shared<std::promise<bool>>();
            auto ready = status->get_future();
            const std::weak_ptr<MuxSession> weak = session;
            loop.post([weak, status]() {
                const auto current = weak.lock();
                status->set_value(!current || current->closed());
            });
            const bool responded =
                ready.wait_for(std::chrono::milliseconds(250U)) == std::future_status::ready;
            context.field("loop_responded", responded);
            if (responded)
                context.field("session_closed", ready.get());
            TEST_ASSERT_WITH(context, false);
        }
        auto result = std::move(replies[id].front());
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
            session->on_stream_data(id, request_frame(MessageKind::ImportOpen, open));
        });
        const auto accepted = reply_at(id, __FILE__, __LINE__);
        TEST_ASSERT_EQ((accepted.kind), (MessageKind::TransferAccept));
        remote_exec::wire::TransferAccept value;
        std::string error;
        TEST_ASSERT(
            remote_exec::id_tlv::decode(
                accepted.body,
                &value,
                remote_exec::contract::kMaxProtocolMinor,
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
        auto batch = request_frame(MessageKind::RootStart, root);
        const auto start = request_frame(MessageKind::EntryStart, entry);
        batch.insert(batch.end(), start.begin(), start.end());
        const auto data = request_frame(MessageKind::RawData, "data");
        batch.insert(batch.end(), data.begin(), data.end());
        on_loop(loop, [&]() { session->on_stream_data(id, batch); });
    }
};

void test_transfer_reply_encoding_never_truncates_a_destination_snapshot() {
    remote_exec::wire::TransferComplete snapshot;
    snapshot.files = 1U;
    snapshot.entries = 1U;
    snapshot.bytes = 4U;
    snapshot.destination_state = remote_exec::wire::DestinationState::Partial;
    snapshot.committed_roots.push_back("/destination/first");
    remote_exec::wire::TransferWarning warning;
    warning.code = "kept_warning";
    warning.message = "keep the destination warning";
    snapshot.warnings.push_back(warning);
    remote_exec::wire::ErrorReply error;
    error.kind = "unavailable";
    error.code = "source_test_failure";
    error.retryable = true;
    error.system.has = true;
    error.system.value.kind = "other";
    error.system.value.os_code.has = true;
    error.system.value.os_code.value = EIO;
    error.transfer_result.has = true;
    error.transfer_result.value.outcome = remote_exec::wire::TransferOutcome::snapshot(snapshot);
    // Model a native diagnostic which cannot be serialized, independently of
    // path conversion. The filesystem result itself is fully representable.
    error.message.assign(1U, char(0xff));
    const auto message = mux_session_detail::encode_error_response(error, 0U, 3U);
    const auto decoded = decode_tlv<remote_exec::wire::ErrorReply>(message.body());
    TEST_ASSERT_EQ((decoded.kind), (error.kind));
    TEST_ASSERT_EQ((decoded.code), (error.code));
    TEST_ASSERT_EQ((decoded.retryable), (error.retryable));
    TEST_ASSERT_EQ((decoded.message), ("\\xFF"));
    TEST_ASSERT(decoded.system.has && decoded.system.value.os_code.has);
    TEST_ASSERT_EQ((decoded.system.value.os_code.value), (EIO));
    TEST_ASSERT(decoded.transfer_result.has && decoded.transfer_result.value.outcome.as_snapshot());
    TEST_ASSERT_EQ(
        (remote_exec::id_tlv::encode(*decoded.transfer_result.value.outcome.as_snapshot(), 0U)),
        (remote_exec::id_tlv::encode(snapshot, 0U))
    );

    // An unrepresentable result is reported as unconfirmed, never as a
    // truncated authoritative snapshot. No protocol or codec fault hook is used.
    snapshot.committed_roots[0].assign(1U, char(0xff));
    error.transfer_result.value.outcome = remote_exec::wire::TransferOutcome::snapshot(snapshot);
    const auto unencodable = mux_session_detail::encode_error_response(error, 0U, 3U);
    const auto unconfirmed = decode_tlv<remote_exec::wire::ErrorReply>(unencodable.body());
    TEST_ASSERT_EQ((unconfirmed.code), (error.code));
    TEST_ASSERT(unconfirmed.transfer_result.value.outcome.as_unconfirmed());
    TEST_ASSERT_EQ(
        (extension_string(unconfirmed.details, "reason")),
        ("transfer_result_encode_failed")
    );
    TEST_ASSERT_EQ(
        (error.transfer_result.value.outcome.as_snapshot()->committed_roots.size()),
        (1U)
    );
}

void test_large_transfer_error_keeps_committed_roots_and_releases_the_writer() {
    if (test_assert::reduced_mux_profile_enabled()) {
        std::fprintf(stderr, "[ SKIPPED ] full-envelope transfer error in REDUCED profile\n");
        return;
    }
    TransferHarness fixture;
    const auto destination = fixture.root / "destination";
    remote_exec::wire::ImportOpen open;
    open.transfer_id = "large-error";
    open.destination = destination.string();
    open.mode = remote_exec::wire::TransferMode::IntoDirectory;
    open.overwrite = remote_exec::wire::TransferOverwrite::Merge;
    open.create_parent = true;
    for (const char* name : {"first", "second"}) {
        remote_exec::wire::Root root;
        root.name = test_fs::name_string(name);
        root.kind = remote_exec::wire::RootKind::File;
        open.roots.push_back(root);
    }
    on_loop(fixture.loop, [&]() {
        fixture.session->on_stream_opened(3U);
        fixture.session->on_stream_data(3U, request_frame(MessageKind::ImportOpen, open));
    });
    const auto accepted = fixture.reply_at(3U, __FILE__, __LINE__);
    TEST_ASSERT_EQ((accepted.kind), (MessageKind::TransferAccept));
    const auto plan = decode_tlv<remote_exec::wire::TransferAccept>(accepted.body);
    remote_exec::wire::RootStart first;
    first.root_index = 0U;
    first.name = plan.root_plan[0];
    remote_exec::wire::EntryStart entry;
    entry.root_index = 0U;
    entry.kind = remote_exec::wire::EntryKind::File;
    entry.size = 4U;
    remote_exec::wire::RootStart second;
    second.root_index = 1U;
    second.name = plan.root_plan[1];
    std::vector<std::uint8_t> prefix;
    for (const auto& frame : {
             request_frame(MessageKind::RootStart, first),
             request_frame(MessageKind::EntryStart, entry),
             request_frame(MessageKind::RawData, "data"),
             request_frame(MessageKind::EntryEnd, remote_exec::wire::EntryEnd{}),
             request_frame(MessageKind::RootStart, second),
         })
        prefix.insert(prefix.end(), frame.begin(), frame.end());
    const auto remaining = std::make_shared<std::size_t>(prefix.size());
    const auto consumed = std::make_shared<std::promise<void>>();
    auto credited = consumed->get_future();
    on_loop(fixture.loop, [&]() {
        fixture.consumed = [remaining, consumed](std::uint32_t id, std::size_t count) {
            TEST_ASSERT_EQ((id), (3U));
            TEST_ASSERT(count <= *remaining);
            *remaining -= count;
            if (!*remaining)
                consumed->set_value();
        };
        fixture.session->on_stream_data(3U, std::move(prefix));
    });
    // The following Error occupies almost the whole receive buffer. Respect
    // receive credit instead of assuming earlier frames have already left it.
    TEST_ASSERT_FUTURE_READY(credited, std::chrono::seconds(3));
    on_loop(fixture.loop, [&]() { fixture.consumed = {}; });

    const auto released = std::make_shared<std::atomic<unsigned>>(0U);
    transfer_stream::set_lifecycle_observer_for_testing([released](bool importing) {
        if (importing)
            released->fetch_add(1U);
    });
    remote_exec::wire::ErrorReply error;
    error.kind = "unavailable";
    error.code = "source_test_failure";
    error.retryable = true;
    const auto limit = static_cast<std::size_t>(remote_exec::contract::limits::kMaxEnvelopeBytes);
    const auto overhead =
        remote_exec::id_tlv::Codec<remote_exec::wire::ErrorReply>::size(error, 0U);
    // Leave room for the message field's larger length varint. The endpoint's
    // destination snapshot takes the valid incoming Error past the frame limit.
    error.message.assign(limit - overhead - 8U, 'x');
    fixture.feed(3U, MessageKind::Error, error);
    const auto reply = fixture.reply_at(3U, __FILE__, __LINE__);
    TEST_ASSERT_EQ((reply.kind), (MessageKind::Error));
    TEST_ASSERT(reply.finish);
    const auto failure = decode_tlv<remote_exec::wire::ErrorReply>(reply.body);
    TEST_ASSERT_EQ((failure.code), (error.code));
    TEST_ASSERT_EQ((failure.kind), (error.kind));
    const auto snapshot = failure.transfer_result.value.outcome.as_snapshot();
    TEST_ASSERT(snapshot);
    TEST_ASSERT_EQ((snapshot->files), (1U));
    TEST_ASSERT_EQ((snapshot->bytes), (4U));
    TEST_ASSERT_EQ((snapshot->destination_state), (remote_exec::wire::DestinationState::Partial));
    TEST_ASSERT_EQ((snapshot->committed_roots.size()), (1U));
    const auto first_path = destination / "first";
    TEST_ASSERT(
        host_path_equal(snapshot->committed_roots[0], canonicalize_for_sandbox(first_path.string()))
    );
    TEST_ASSERT_EQ((test_fs::read_file_bytes(first_path)), ("data"));
    TEST_ASSERT_EQ((released->load()), (1U));
    transfer_stream::set_lifecycle_observer_for_testing({});
    TEST_ASSERT_EQ((fixture.resets.load()), (0U));
    fixture.import(5U);
}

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
            fixture.session->on_stream_data(3U, request_frame(MessageKind::ExportOpen, open));
        });
        gate.release();
        TEST_ASSERT_EQ((fixture.reply_at(3U, __FILE__, __LINE__).kind), (MessageKind::Roots));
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
            fixture.session->on_stream_data(3U, request_frame(MessageKind::ExportOpen, open));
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
        TEST_ASSERT_EQ(
            (done.wait_for(std::chrono::milliseconds(test_assert::timeout_ms(3000UL)))),
            (std::future_status::ready)
        );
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
    TEST_ASSERT_EQ(
        (released.wait_for(std::chrono::milliseconds(test_assert::timeout_ms(3000UL)))),
        (std::future_status::ready)
    );
    TEST_ASSERT_NE((released.get()), (fixture.owner.get_id()));
    fixture.pool.stop();
    transfer_stream::set_lifecycle_observer_for_testing({});
}

void test_transfer_queued_work_checks_connection_lease() {
    for (const bool expire_owner : {false, true}) {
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
            on_loop(fixture.loop, [&]() {
                if (expire_owner)
                    fixture.broker->expire();
                else
                    fixture.lease->revoke();
            });
            gate.release();
        }
        TEST_ASSERT_EQ(
            (released.wait_for(std::chrono::milliseconds(test_assert::timeout_ms(3000UL)))),
            (std::future_status::ready)
        );
        TEST_ASSERT_NE((released.get()), (fixture.owner.get_id()));
        TEST_ASSERT(!test_fs::exists(fixture.root / "destination"));
        fixture.pool.stop();
        transfer_stream::set_lifecycle_observer_for_testing({});
    }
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
        fixture.session->on_stream_data(3U, request_frame(MessageKind::ExportOpen, open));
        fixture.block_data = true;
    });
    TEST_ASSERT_EQ((fixture.reply_at(3U, __FILE__, __LINE__).kind), (MessageKind::Roots));
    remote_exec::wire::TransferAccept accept;
    accept.compression = remote_exec::wire::TransferCompression::None;
    accept.root_plan.push_back("source");
    fixture.feed(3U, MessageKind::TransferAccept, accept);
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
        const auto value = fixture.reply_at(3U, __FILE__, __LINE__);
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
    const auto failed = fixture.reply_at(3U, __FILE__, __LINE__);
    TEST_ASSERT(failed.kind == MessageKind::Error && failed.finish);
    TEST_ASSERT_EQ((decode_tlv<remote_exec::wire::ErrorReply>(failed.body).code), ("bad_request"));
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
    fixture.feed(5U, MessageKind::EntryEnd, remote_exec::wire::EntryEnd());
    fixture.feed(5U, MessageKind::TransferComplete, remote_exec::wire::TransferComplete());
    TEST_ASSERT_EQ(
        (fixture.reply_at(5U, __FILE__, __LINE__).kind),
        (MessageKind::TransferComplete)
    );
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
    fixture.feed(3U, MessageKind::RootStart, root);
    fixture.feed(3U, MessageKind::EntryStart, entry);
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
    fixture.feed(3U, MessageKind::EntryEnd, remote_exec::wire::EntryEnd());
    fixture.feed(3U, MessageKind::TransferComplete, remote_exec::wire::TransferComplete());
    TEST_ASSERT_EQ(
        (fixture.reply_at(3U, __FILE__, __LINE__).kind),
        (MessageKind::TransferComplete)
    );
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

#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
void test_transfer_non_utf8_paths_return_errors_and_release_the_backend() {
    const auto native_name = std::string("raw-") + char(0xff);
    {
        TransferHarness probe;
        // The capability probe and transfer fixture must use the same raw
        // bytes. A logical path join maps this name to ASCII under DOS 8.3.
        const auto path = test_fs::physical_child(probe.root, native_name);
        errno = 0;
        FILE* file = std::fopen(path.c_str(), "wb");
        if (file == nullptr && (errno == EILSEQ || errno == EINVAL)) {
            std::fprintf(
                stderr,
                "[ SKIPPED ] transfer non-UTF-8 path checks "
                "(filesystem rejects non-UTF-8 filenames)\n"
            );
            return;
        }
        TEST_ASSERT_NE((file), (nullptr));
        TEST_ASSERT_EQ((std::fclose(file)), (0));
        TEST_ASSERT_EQ((std::remove(path.c_str())), (0));
    }
    for (const bool symlink_target : {false, true}) {
        TransferHarness fixture;
        const auto source = fixture.root / "source";
        const auto native_file = test_fs::physical_child(source, native_name);
        if (symlink_target) {
            test_fs::create_symlink(test_fs::path::physical(native_name), source);
        } else {
            test_fs::create_directories(source);
            test_fs::write_file_bytes(native_file, "native contents");
        }
        const auto released = std::make_shared<std::atomic<unsigned>>(0U);
        transfer_stream::set_lifecycle_observer_for_testing([released](bool importing) {
            if (!importing)
                released->fetch_add(1U);
        });
        remote_exec::wire::ExportOpen open;
        open.transfer_id = "non-utf8-source";
        open.sources.push_back(source.string());
        open.symlink_mode = remote_exec::wire::TransferSymlinkMode::Preserve;
        on_loop(fixture.loop, [&]() {
            fixture.session->on_stream_opened(3U);
            fixture.session->on_stream_data(3U, request_frame(MessageKind::ExportOpen, open));
        });
        TEST_ASSERT_EQ((fixture.reply_at(3U, __FILE__, __LINE__).kind), (MessageKind::Roots));
        remote_exec::wire::TransferAccept accept;
        accept.compression = remote_exec::wire::TransferCompression::None;
        accept.root_plan.push_back(source.filename().string());
        fixture.feed(3U, MessageKind::TransferAccept, accept);
        for (;;) {
            const auto reply = fixture.reply_at(3U, __FILE__, __LINE__);
            TEST_ASSERT(
                reply.kind != MessageKind::RawData && reply.kind != MessageKind::TransferComplete
            );
            if (reply.kind != MessageKind::Error)
                continue;
            const auto failure = decode_tlv<remote_exec::wire::ErrorReply>(reply.body);
            TEST_ASSERT(reply.finish);
            TEST_ASSERT_EQ((failure.code), ("transfer_source_unsupported"));
            std::string path;
            TEST_ASSERT(
                failure.details.get("path")->get(remote_exec::id_tlv::ExtensionKind::String, &path)
            );
            TEST_ASSERT_NE((path.find("\\xFF")), (std::string::npos));
            TEST_ASSERT_EQ((released->load()), (1U));
            break;
        }
        transfer_stream::set_lifecycle_observer_for_testing({});
        fixture.import(5U);
        TEST_ASSERT_EQ((fixture.resets.load()), (0U));
        if (!symlink_target)
            TEST_ASSERT_EQ((::unlink(native_file.c_str())), (0));
    }

    // A valid wire spelling can resolve through an ASCII symlink to native
    // bytes. A denied canonical path must still produce one usable response.
    TransferHarness fixture(8U, false, true);
    test_fs::create_directories(fixture.root / "private");
    const auto native_directory = test_fs::physical_child(fixture.root / "private", native_name);
    TEST_ASSERT_EQ((::mkdir(native_directory.c_str(), 0700)), (0));
    test_fs::create_symlink(native_directory, fixture.root / "alias");
    remote_exec::wire::ExportOpen open;
    open.transfer_id = "denied-native-path";
    open.sources.push_back((fixture.root / "alias").string());
    open.symlink_mode = remote_exec::wire::TransferSymlinkMode::Follow;
    on_loop(fixture.loop, [&]() {
        fixture.session->on_stream_opened(3U);
        fixture.session->on_stream_data(3U, request_frame(MessageKind::ExportOpen, open));
    });
    const auto reply = fixture.reply_at(3U, __FILE__, __LINE__);
    TEST_ASSERT(reply.kind == MessageKind::Error && reply.finish);
    const auto failure = decode_tlv<remote_exec::wire::ErrorReply>(reply.body);
    TEST_ASSERT_EQ((failure.code), ("sandbox_denied"));
    TEST_ASSERT_NE((extension_string(failure.details, "path").find("\\xFF")), (std::string::npos));
    fixture.import(5U);
    TEST_ASSERT_EQ((fixture.resets.load()), (0U));
    TEST_ASSERT_EQ((::rmdir(native_directory.c_str())), (0));

    TransferHarness canonical;
    const auto native_root = test_fs::physical_child(canonical.root, native_name);
    TEST_ASSERT_EQ((::mkdir(native_root.c_str(), 0700)), (0));
    test_fs::create_symlink(native_root, canonical.root / "alias");
    open.sources.assign(1U, (canonical.root / "alias").string());
    on_loop(canonical.loop, [&]() {
        canonical.session->on_stream_opened(3U);
        canonical.session->on_stream_data(3U, request_frame(MessageKind::ExportOpen, open));
    });
    const auto source_error = canonical.reply_at(3U, __FILE__, __LINE__);
    TEST_ASSERT_EQ((source_error.kind), (MessageKind::Error));
    TEST_ASSERT_EQ(
        (decode_tlv<remote_exec::wire::ErrorReply>(source_error.body).code),
        ("transfer_source_unsupported")
    );
    remote_exec::wire::ImportOpen destination;
    destination.transfer_id = "non-utf8-destination";
    destination.destination = (canonical.root / "alias" / "new").string();
    destination.mode = remote_exec::wire::TransferMode::Exact;
    destination.overwrite = remote_exec::wire::TransferOverwrite::Merge;
    destination.create_parent = true;
    remote_exec::wire::Root root;
    root.name = test_fs::name_string("source");
    root.kind = remote_exec::wire::RootKind::File;
    destination.roots.push_back(root);
    on_loop(canonical.loop, [&]() {
        canonical.session->on_stream_opened(5U);
        canonical.session->on_stream_data(5U, request_frame(MessageKind::ImportOpen, destination));
    });
    const auto destination_error = canonical.reply_at(5U, __FILE__, __LINE__);
    TEST_ASSERT_EQ((destination_error.kind), (MessageKind::Error));
    const auto rejected = decode_tlv<remote_exec::wire::ErrorReply>(destination_error.body);
    TEST_ASSERT_EQ((rejected.code), ("transfer_destination_unsupported"));
    TEST_ASSERT(rejected.transfer_result.has);
    TEST_ASSERT_EQ(
        (rejected.transfer_result.value.outcome.as_snapshot()->destination_state),
        (remote_exec::wire::DestinationState::Unchanged)
    );
    TEST_ASSERT(
        !test_fs::exists(test_fs::physical_child(native_root, test_fs::name_string("new")))
    );
    canonical.import(7U);
    TEST_ASSERT_EQ((canonical.resets.load()), (0U));
    TEST_ASSERT_EQ((::rmdir(native_root.c_str())), (0));
}
#endif

#if defined(REMOTE_EXEC_CPP_PLATFORM_POSIX) && defined(REMOTE_EXEC_CPP_HAS_POSIX_ICONV)
void test_transfer_converts_native_names_and_targets_at_wire_boundaries() {
    try {
        if (path_encoding::resolve_codeset("GBK") != "GBK")
            return;
    } catch (const path_encoding::Error&) {
        return;
    }
    TransferHarness fixture(8U, false, false, "GBK");
    const auto source = fixture.root / "source";
    test_fs::create_directories(source);
    const std::string native_name = "\xD6\xD0.txt";
    const std::string utf8_name = "\xE4\xB8\xAD.txt";
    const auto native_file = test_fs::path::physical(source.string() + "/" + native_name);
    ScopedFile native_output(test_fs::open_file(native_file, "wb"));
    if (!native_output.valid()) {
        std::fprintf(
            stderr,
            "[ SKIPPED ] test_transfer_converts_native_names_and_targets_at_wire_boundaries "
            "(filesystem does not accept non-UTF-8 filenames)\n"
        );
        return;
    }
    const std::string contents = "contents";
    TEST_ASSERT_EQ(
        (std::fwrite(contents.data(), 1U, contents.size(), native_output.get())),
        (contents.size())
    );
    TEST_ASSERT_EQ((native_output.close()), (0));
    test_fs::create_symlink(test_fs::path::physical(native_name), source / "link");
    remote_exec::wire::ExportOpen exporting;
    exporting.transfer_id = "native-codec-export";
    exporting.sources.push_back(source.string());
    exporting.symlink_mode = remote_exec::wire::TransferSymlinkMode::Preserve;
    on_loop(fixture.loop, [&]() {
        fixture.session->on_stream_opened(3U);
        fixture.session->on_stream_data(3U, request_frame(MessageKind::ExportOpen, exporting));
    });
    const auto roots_reply = fixture.reply_at(3U, __FILE__, __LINE__);
    TEST_ASSERT_EQ((roots_reply.kind), (MessageKind::Roots));
    const auto roots = decode_tlv<remote_exec::wire::Roots>(roots_reply.body);
    remote_exec::wire::ImportOpen importing;
    importing.transfer_id = "native-codec-import";
    const std::string destination_name = "\xE7\x9B\xAE\xE6\xA0\x87";
    const std::string resolved_destination =
        path_utils::join_path(canonicalize_for_sandbox(fixture.root.string()), destination_name);
    importing.destination = path_utils::join_path(fixture.root.string(), destination_name);
    importing.mode = remote_exec::wire::TransferMode::Exact;
    importing.overwrite = remote_exec::wire::TransferOverwrite::Merge;
    importing.create_parent = true;
    importing.compression = remote_exec::wire::TransferCompression::None;
    importing.roots = roots.roots;
    importing.source_endpoint_id = roots.source_endpoint_id;
    on_loop(fixture.loop, [&]() {
        fixture.session->on_stream_opened(5U);
        fixture.session->on_stream_data(5U, request_frame(MessageKind::ImportOpen, importing));
    });
    const auto accept_reply = fixture.reply_at(5U, __FILE__, __LINE__);
    TEST_ASSERT_EQ((accept_reply.kind), (MessageKind::TransferAccept));
    const auto accept = decode_tlv<remote_exec::wire::TransferAccept>(accept_reply.body);
    TEST_ASSERT_EQ((accept.resolved_destination), (resolved_destination));
    fixture.feed(3U, MessageKind::TransferAccept, accept);
    bool found_file = false, found_link = false;
    for (;;) {
        const auto reply = fixture.reply_at(3U, __FILE__, __LINE__);
        TEST_ASSERT(reply.kind != MessageKind::Error);
        if (reply.kind == MessageKind::TransferComplete) {
            fixture.feed(5U, MessageKind::TransferComplete, remote_exec::wire::TransferComplete());
            break;
        }
        if (reply.kind == MessageKind::EntryStart) {
            const auto entry = decode_tlv<remote_exec::wire::EntryStart>(reply.body);
            if (entry.kind == remote_exec::wire::EntryKind::File) {
                TEST_ASSERT_EQ((entry.rel_path), (utf8_name));
                found_file = true;
            } else if (entry.kind == remote_exec::wire::EntryKind::Symlink) {
                TEST_ASSERT(entry.symlink_target.has);
                TEST_ASSERT_EQ((entry.symlink_target.value), (utf8_name));
                found_link = true;
            }
        }
        const auto frame = remote_exec::mux::encode_envelope(reply.kind, reply.body);
        on_loop(fixture.loop, [&]() { fixture.session->on_stream_data(5U, frame); });
    }
    TEST_ASSERT(found_file && found_link);
    const auto complete_reply = fixture.reply_at(5U, __FILE__, __LINE__);
    TEST_ASSERT_EQ((complete_reply.kind), (MessageKind::TransferComplete));
    const auto complete = decode_tlv<remote_exec::wire::TransferComplete>(complete_reply.body);
    TEST_ASSERT_EQ((complete.committed_roots.size()), (1U));
    TEST_ASSERT_EQ((complete.committed_roots[0]), (resolved_destination));
    const std::string native_destination = fixture.root.string() + "/\xC4\xBF\xB1\xEA";
    TEST_ASSERT_EQ(
        (test_fs::read_file_bytes(test_fs::path::physical(native_destination + "/" + native_name))),
        ("contents")
    );
    std::string target;
    TEST_ASSERT(
        path_utils::read_symlink_target(
            path_utils::join_path(native_destination, test_fs::name_string("link")),
            target
        )
    );
    TEST_ASSERT_EQ((target), (native_name));

    // An unrepresentable link target must fail before replacing an existing
    // regular file. The destination owner publishes the unchanged snapshot.
    const auto kept = fixture.root / "keep";
    test_fs::write_file_bytes(kept, "keep");
    importing.destination = kept.string();
    importing.roots[0].kind = remote_exec::wire::RootKind::File;
    on_loop(fixture.loop, [&]() {
        fixture.session->on_stream_opened(7U);
        fixture.session->on_stream_data(7U, request_frame(MessageKind::ImportOpen, importing));
    });
    const auto kept_accept_reply = fixture.reply_at(7U, __FILE__, __LINE__);
    TEST_ASSERT_EQ((kept_accept_reply.kind), (MessageKind::TransferAccept));
    const auto kept_accept = decode_tlv<remote_exec::wire::TransferAccept>(kept_accept_reply.body);
    remote_exec::wire::RootStart start;
    start.root_index = 0U;
    start.name = kept_accept.root_plan[0];
    fixture.feed(7U, MessageKind::RootStart, start);
    remote_exec::wire::EntryStart entry;
    entry.root_index = 0U;
    entry.kind = remote_exec::wire::EntryKind::Symlink;
    entry.symlink_target.has = true;
    entry.symlink_target.value = "\xF0\x9F\x98\x80";
    fixture.feed(7U, MessageKind::EntryStart, entry);
    const auto rejected_reply = fixture.reply_at(7U, __FILE__, __LINE__);
    TEST_ASSERT_EQ((rejected_reply.kind), (MessageKind::Error));
    const auto rejected = decode_tlv<remote_exec::wire::ErrorReply>(rejected_reply.body);
    TEST_ASSERT_EQ((rejected.code), ("transfer_destination_unsupported"));
    TEST_ASSERT(rejected.transfer_result.has);
    TEST_ASSERT_EQ(
        (rejected.transfer_result.value.outcome.as_snapshot()->destination_state),
        (remote_exec::wire::DestinationState::Unchanged)
    );
    TEST_ASSERT_EQ((test_fs::read_file_bytes(kept)), ("keep"));
    TEST_ASSERT_EQ((fixture.resets.load()), (0U));
}
#endif

void run_transfer_lifecycle_tests() {
    TEST_RUN(test_transfer_reply_encoding_never_truncates_a_destination_snapshot());
    TEST_RUN(test_large_transfer_error_keeps_committed_roots_and_releases_the_writer());
    {
        TEST_PHASE("transfer warning omission");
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
    TEST_RUN(test_transfer_saturated_prepare_retries_and_cancelled_waiter_releases());
    TEST_RUN(test_transfer_idle_cancel_owns_cleanup_under_full_pool());
    TEST_RUN(test_transfer_queued_work_checks_connection_lease());
    TEST_RUN(test_transfer_export_backpressure_waits_for_writable_without_timer());
    TEST_RUN(test_transfer_fin_and_late_events_follow_the_installed_handler());
    TEST_RUN(test_plain_import_slow_writer_propagates_credit_beyond_old_queue_cap());
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
    TEST_RUN(test_transfer_non_utf8_paths_return_errors_and_release_the_backend());
#ifdef REMOTE_EXEC_CPP_HAS_POSIX_ICONV
    TEST_RUN(test_transfer_converts_native_names_and_targets_at_wire_boundaries());
#endif
#endif
}

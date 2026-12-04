#pragma once

#include "core/worker_notify.h"
#include "test_transfer_lifecycle.h"

void test_pending_send_commits_only_accepted_frames_and_keeps_backing() {
    struct Frame : PendingSend {
        Frame(OwnedBytes bytes, bool finish, unsigned cursor)
            : PendingSend(std::move(bytes), finish), cursor(cursor) {}
        unsigned cursor;
    };
    std::deque<Frame> queue;
    queue.emplace_back(OwnedBytes(std::string(4096U, 'p')), false, 4096U);
    queue.emplace_back(OwnedBytes(), true, 4096U);
    const auto original = queue.front().bytes.front().data;
    bool allow = false;
    unsigned committed = 0U;
    unsigned calls = 0U;
    const auto send = [&](OwnedBytes& bytes, bool finish) {
        ++calls;
        if (!finish)
            TEST_ASSERT(bytes.front().data == original && bytes.size() == 4096U);
        else
            TEST_ASSERT(bytes.empty());
        if (!allow)
            return MuxSendResult::Backpressured;
        bytes.clear();
        return MuxSendResult::Accepted;
    };
    const auto commit = [&](const Frame& frame) { committed = frame.cursor; };
    TEST_ASSERT_EQ((drain_pending(queue, send, commit)), (PendingDrain::Backpressured));
    TEST_ASSERT_EQ((drain_pending(queue, send, commit)), (PendingDrain::Backpressured));
    TEST_ASSERT(committed == 0U && queue.size() == 2U && calls == 2U);
    allow = true;
    TEST_ASSERT_EQ((drain_pending(queue, send, commit)), (PendingDrain::TerminalAccepted));
    TEST_ASSERT(committed == 4096U && queue.empty() && calls == 4U);
}

void test_capacity_waiter_does_not_own_cancelled_work() {
    TransferHarness fixture(1U);
    bool resumed = false;
    {
        PoolGate gate(fixture.pool, 1U);
        TEST_ASSERT(fixture.pool.post([]() {}));
        auto work = std::make_shared<std::string>(512U * 1024U, 'w');
        const std::weak_ptr<std::string> pending = work;
        when_available_on(
            fixture.pool,
            fixture.loop,
            pending,
            [&](const std::shared_ptr<std::string>&) { resumed = true; }
        );
        work.reset();
        TEST_ASSERT(pending.expired());
    }
    fixture.drain_work();
    on_loop(fixture.loop, [&]() { TEST_ASSERT(!resumed); });
}

void test_export_reads_one_block_while_an_unrelated_rpc_advances() {
    TransferHarness fixture;
    test_fs::write_file_bytes(fixture.root / "source", std::string(2U * 1024U * 1024U, 'x'));
    std::size_t queued = 0U;
    unsigned blocks = 0U;
    on_loop(fixture.loop, [&]() {
        fixture.queued_bytes = [&](std::uint32_t id) { return id == 3U ? queued : 0U; };
        fixture.send_filter = [&](std::uint32_t id, OwnedBytes& bytes, bool) {
            if (id == 3U) {
                remote_exec::mux::EnvelopeReader reader;
                reader.append(bytes.slice(0U, bytes.size()));
                remote_exec::mux::Envelope frame;
                TEST_ASSERT_EQ((reader.next(0U, &frame)), (remote_exec::mux::EnvelopeStatus::Ok));
                if (frame.kind == MessageKind::RawData) {
                    ++blocks;
                    queued = bytes.size();
                }
            }
            return MuxSendResult::Accepted;
        };
        fixture.session->on_stream_opened(3U);
    });
    remote_exec::wire::ExportOpen open;
    open.transfer_id = "single-block-export";
    open.sources.push_back((fixture.root / "source").string());
    open.symlink_mode = remote_exec::wire::TransferSymlinkMode::Preserve;
    fixture.feed(3U, MessageKind::ExportOpen, open);
    TEST_ASSERT_EQ((fixture.reply_at(3U, __FILE__, __LINE__).kind), (MessageKind::Roots));
    remote_exec::wire::TransferAccept accept;
    accept.compression = remote_exec::wire::TransferCompression::None;
    accept.root_plan.push_back("source");
    fixture.feed(3U, MessageKind::TransferAccept, accept);
    for (;;) {
        if (fixture.reply_at(3U, __FILE__, __LINE__).kind == MessageKind::RawData)
            break;
    }
    fixture.drain_work();
    on_loop(fixture.loop, [&]() {
        TEST_ASSERT(blocks == 1U && queued <= 256U * 1024U + 16U);
        fixture.session->on_stream_opened(5U);
    });
    fixture.feed(5U, MessageKind::FileReadRequest, [&]() {
        remote_exec::wire::FileReadRequest request;
        request.path = "missing";
        request.limit = 1U;
        return request;
    }());
    TEST_ASSERT_EQ((fixture.reply_at(5U, __FILE__, __LINE__).kind), (MessageKind::Error));
    on_loop(fixture.loop, [&]() {
        TEST_ASSERT_EQ((blocks), (1U));
        queued = 0U;
        fixture.session->on_stream_writable(3U);
    });
    TEST_ASSERT_EQ((fixture.reply_at(3U, __FILE__, __LINE__).kind), (MessageKind::RawData));
    fixture.drain_work();
    on_loop(fixture.loop, [&]() {
        TEST_ASSERT_EQ((blocks), (2U));
        fixture.session->on_stream_reset(3U);
    });
}

void test_exec_reads_one_block_and_keeps_opened_in_its_fifo() {
    TransferHarness fixture(8U, true);
    std::size_t queued = 0U;
    unsigned blocks = 0U;
    bool allow_opened = false;
    std::atomic<bool> blocked_opened(false);
    const std::uint8_t* opened_backing = nullptr;
    on_loop(fixture.loop, [&]() {
        fixture.queued_bytes = [&](std::uint32_t id) { return id == 3U ? queued : 0U; };
        fixture.send_filter = [&](std::uint32_t id, OwnedBytes& bytes, bool) {
            if (id != 3U)
                return MuxSendResult::Accepted;
            remote_exec::mux::EnvelopeReader reader;
            reader.append(bytes.slice(0U, bytes.size()));
            remote_exec::mux::Envelope frame;
            TEST_ASSERT_EQ((reader.next(0U, &frame)), (remote_exec::mux::EnvelopeStatus::Ok));
            if (frame.kind == MessageKind::ExecOpened) {
                if (!opened_backing)
                    opened_backing = bytes.front().data;
                TEST_ASSERT_EQ((opened_backing), (bytes.front().data));
                if (!allow_opened) {
                    blocked_opened.store(true);
                    return MuxSendResult::Backpressured;
                }
            } else if (frame.kind == MessageKind::ExecOutputChunk) {
                ++blocks;
                queued = bytes.size();
            }
            return MuxSendResult::Accepted;
        };
        fixture.session->on_stream_opened(3U);
    });
    remote_exec::wire::ExecStartRequest start;
    start = test_commands::delay_request(30000U);
    start.tty = false;
    fixture.feed(3U, MessageKind::ExecOpen, remote_exec::wire::ExecOpen::start(start));
    TEST_ASSERT_ATOMIC_TRUE((blocked_opened), (3000U));
    fixture.drain_work();
    on_loop(fixture.loop, [&]() {
        TEST_ASSERT_EQ((blocks), (0U));
        allow_opened = true;
        fixture.session->on_stream_writable(3U);
    });
    const auto opened = fixture.reply_at(3U, __FILE__, __LINE__);
    TEST_ASSERT_EQ((opened.kind), (MessageKind::ExecOpened));
    remote_exec::wire::ExecControlResponse control;
    std::string error;
    TEST_ASSERT(remote_exec::id_tlv::decode(opened.body, &control, 0U, &error));
    const auto output = fixture.exec->find_output(control.daemon_session_id);
    TEST_ASSERT(output && output->append(std::string(2U * 1024U * 1024U, 'e')));
    fixture.feed(3U, MessageKind::ExecTakeover, remote_exec::wire::ExecTakeover{});
    TEST_ASSERT_EQ((fixture.reply_at(3U, __FILE__, __LINE__).kind), (MessageKind::ReplayInfo));
    TEST_ASSERT_EQ((fixture.reply_at(3U, __FILE__, __LINE__).kind), (MessageKind::ExecOutputChunk));
    fixture.drain_work();
    on_loop(fixture.loop, [&]() {
        TEST_ASSERT(blocks == 1U && queued <= 256U * 1024U + 128U);
        fixture.session->on_stream_opened(5U);
    });
    fixture.feed(5U, MessageKind::FileReadRequest, [&]() {
        remote_exec::wire::FileReadRequest request;
        request.path = "missing";
        request.limit = 1U;
        return request;
    }());
    TEST_ASSERT_EQ((fixture.reply_at(5U, __FILE__, __LINE__).kind), (MessageKind::Error));
    on_loop(fixture.loop, [&]() {
        TEST_ASSERT_EQ((blocks), (1U));
        queued = 0U;
        fixture.session->on_stream_writable(3U);
    });
    TEST_ASSERT_EQ((fixture.reply_at(3U, __FILE__, __LINE__).kind), (MessageKind::ExecOutputChunk));
    fixture.drain_work();
    on_loop(fixture.loop, [&]() {
        TEST_ASSERT_EQ((blocks), (2U));
        fixture.session->on_stream_reset(3U);
    });
}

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
        TEST_ASSERT_EQ((id), (1U));
        MessageKind kind;
        std::vector<std::uint8_t> body;
        std::size_t consumed;
        TEST_ASSERT(remote_exec::mux::decode_envelope(bytes, &kind, &body, &consumed));
        TEST_ASSERT_EQ((finish), ((kind == MessageKind::Activated)));
        ++attempts;
        if (kind == MessageKind::Welcome) {
            candidate = decode_welcome(body).connection_id;
            if (!original)
                original = bytes.front().data;
            TEST_ASSERT_EQ((bytes.front().data), (original));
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
    session->on_stream_data(1U, request_frame(MessageKind::Activate, [&]() {
                                remote_exec::wire::Activate request;
                                request.connection_id = candidate;
                                return request;
                            }()));
    TEST_ASSERT(attempts == 1U && accepted.empty());
    allow = true;
    session->on_stream_writable(1U);
    TEST_ASSERT(attempts == 3U && accepted.size() == 2U);
    TEST_ASSERT(accepted[0] == MessageKind::Welcome && accepted[1] == MessageKind::Activated);
    session->on_stream_writable(1U);
    TEST_ASSERT_EQ((attempts), (3U));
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
                TEST_ASSERT_EQ((bytes.front().data), (allocation));
            if (!allow) {
                blocked.store(true);
                return MuxSendResult::Backpressured;
            }
            return MuxSendResult::Accepted;
        };
        fixture.session->on_stream_opened(3U);
    });
    fixture.feed(3U, MessageKind::PatchApplyRequest, [&]() {
        remote_exec::wire::PatchApplyRequest request;
        request.patch = "*** Begin Patch\n*** Add File: source\n+" + source + "\n*** End Patch\n";
        return request;
    }());
    TEST_ASSERT_ATOMIC_TRUE((blocked), (3000U));
    fixture.drain_work();
    on_loop(fixture.loop, [&]() {
        TEST_ASSERT_EQ((attempts), (1U));
        fixture.session->on_stream_closed(3U);
    });
    fixture.drain_work();
    on_loop(fixture.loop, [&]() {
        TEST_ASSERT_EQ((attempts), (1U));
        TEST_ASSERT_EQ((fixture.resets.load()), (0U));
        allow = true;
        fixture.session->on_stream_writable(3U);
    });
    const auto reply = fixture.reply_at(3U, __FILE__, __LINE__);
    TEST_ASSERT(reply.kind == MessageKind::PatchApplyResponse && reply.finish);
    TEST_ASSERT_NE(
        (decode_tlv<remote_exec::wire::PatchApplyResponse>(reply.body).output.find("A source")),
        (std::string::npos)
    );
    on_loop(fixture.loop, [&]() {
        fixture.session->on_stream_writable(3U);
        TEST_ASSERT_EQ((attempts), (2U));
        TEST_ASSERT_EQ((fixture.resets.load()), (0U));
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
        fixture.feed(3U, MessageKind::FileReadRequest, [&]() {
            remote_exec::wire::FileReadRequest request;
            request.path = "missing";
            request.limit = 1U;
            return request;
        }());
        TEST_ASSERT_ATOMIC_TRUE((blocked), (3000U));
        fixture.drain_work();
        on_loop(fixture.loop, [&]() {
            TEST_ASSERT(!retained.expired());
            if (close_connection)
                fixture.session->on_connection_closed();
            else
                fixture.session->on_stream_reset(3U);
            TEST_ASSERT(retained.expired());
            fixture.session->on_stream_writable(3U);
            TEST_ASSERT_EQ((attempts), (1U));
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
    std::thread owner([&]() { loop.run(); });
    // The rejected backing and the later near-limit metadata exercise separate
    // admissions. Release one before constructing the other.
    {
        std::uint32_t stream_id;
        on_loop(loop, [&]() { TEST_ASSERT(connection->open_stream(&stream_id)); });
        std::vector<std::uint8_t> backing;
        backing.reserve(MuxConnection::budget_for_testing());
        backing.push_back('x');
        OwnedBytes bytes(std::move(backing));
        const auto pointer = bytes.front().data;
        on_loop(loop, [&]() {
            TEST_ASSERT_EQ(
                (connection->send_stream(stream_id, bytes, true)),
                (MuxSendResult::Closed)
            );
            TEST_ASSERT(bytes.front().data == pointer && bytes.size() == 1U);
            TEST_ASSERT_EQ((connection->retained_for_testing(stream_id)), (0U));
            TEST_ASSERT(!connection->closed());
        });
        on_loop(loop, [&]() {
            TEST_ASSERT_EQ(
                (connection->send_stream(stream_id, bytes, true)),
                (MuxSendResult::Closed)
            );
            TEST_ASSERT(!connection->closed());
        });
    }
    on_loop(loop, [&]() {
        // Ordinary metadata near its existing 8 MiB envelope limit still fits
        // admission together with its TLV, envelope and yamux framing. Larger
        // file payloads use a producer instead of one whole-image allocation.
        std::uint32_t metadata_stream;
        TEST_ASSERT(connection->open_stream(&metadata_stream));
        OwnedBytes metadata;
        {
            remote_exec::wire::PatchApplyResponse response;
            response.output.assign(remote_exec::contract::limits::kMaxEnvelopeBytes - 1024U, 'm');
            metadata =
                mux_session_detail::encode_message<MessageKind::PatchApplyResponse>(response, 0U)
                    .take_envelope(0U);
        }
        const auto retained = metadata.retained_size();
        TEST_ASSERT(metadata.size() > 7U * 1024U * 1024U);
        TEST_ASSERT_EQ(
            (connection->send_stream(metadata_stream, metadata, true)),
            (MuxSendResult::Accepted)
        );
        TEST_ASSERT(metadata.empty());
        TEST_ASSERT_EQ((connection->retained_for_testing(metadata_stream)), (retained));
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
            OwnedBytes request(request_frame(MessageKind::PatchApplyRequest, [&]() {
                remote_exec::wire::PatchApplyRequest request;
                request.patch = std::string(128U * 1024U, 'p');
                return request;
            }()));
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

void test_error_reply_encoding_failure_stays_on_its_stream() {
    TransferHarness fixture;
    remote_exec::wire::ErrorReply failure;
    failure.kind = "unavailable";
    failure.code = "native_failure";
    failure.retryable = true;
    failure.message = std::string("native cause: ") + char(0xff);
    failure.operation.has = true;
    failure.operation.value = "file_read";
    failure.details.set("phase", remote_exec::id_tlv::ExtensionValue::string("read"));
    failure.system.has = true;
    failure.system.value.kind = "other";
    failure.system.value.os_code.has = true;
    failure.system.value.os_code.value = EIO;
    failure.system.value.endpoint.has = true;
    failure.system.value.endpoint.value.assign(1U, char(0xff));
    on_loop(fixture.loop, [&]() {
        MuxSessionTestAccess::send_error(*fixture.session, 3U, failure);
    });
    const auto reply = fixture.reply_at(3U, __FILE__, __LINE__);
    TEST_ASSERT(reply.kind == MessageKind::Error && reply.finish);
    const auto decoded = decode_tlv<remote_exec::wire::ErrorReply>(reply.body);
    TEST_ASSERT_EQ((decoded.kind), (failure.kind));
    TEST_ASSERT_EQ((decoded.code), (failure.code));
    TEST_ASSERT_EQ((decoded.retryable), (failure.retryable));
    TEST_ASSERT_EQ((decoded.message), ("native cause: \\xFF"));
    TEST_ASSERT_EQ((decoded.operation.value), (failure.operation.value));
    TEST_ASSERT_EQ((extension_string(decoded.details, "phase")), ("read"));
    TEST_ASSERT_EQ((decoded.system.value.os_code.value), (EIO));
    TEST_ASSERT_EQ((decoded.system.value.endpoint.value), ("\\xFF"));
    // A valid error keeps all text and extensions exactly as supplied.
    failure.message = "original native cause";
    failure.system.value.endpoint.value = "original endpoint";
    on_loop(fixture.loop, [&]() {
        MuxSessionTestAccess::send_error(*fixture.session, 7U, failure);
    });
    TEST_ASSERT_EQ(
        (fixture.reply_at(7U, __FILE__, __LINE__).body),
        (remote_exec::id_tlv::encode(failure, 0U))
    );
    // A later real RPC still completes on this same loop/session.
    on_loop(fixture.loop, [&]() { fixture.session->on_stream_opened(5U); });
    fixture.feed(5U, MessageKind::FileReadRequest, [&]() {
        remote_exec::wire::FileReadRequest request;
        request.path = "missing";
        request.limit = 1U;
        return request;
    }());
    TEST_ASSERT_EQ((fixture.reply_at(5U, __FILE__, __LINE__).kind), (MessageKind::Error));
    TEST_ASSERT_EQ((fixture.resets.load()), (0U));
}

void test_oversized_error_reply_preserves_classification_and_native_context() {
    if (test_assert::reduced_mux_profile_enabled()) {
        std::fprintf(stderr, "[ SKIPPED ] full-envelope RPC error in REDUCED profile\n");
        return;
    }
    TransferHarness fixture;
    remote_exec::wire::ErrorReply failure;
    failure.kind = "unavailable";
    failure.code = "native_failure";
    failure.retryable = true;
    failure.message.assign(remote_exec::contract::limits::kMaxEnvelopeBytes, 'x');
    failure.details.set("phase", remote_exec::id_tlv::ExtensionValue::string("read"));
    failure.system.has = true;
    failure.system.value.kind = "other";
    failure.system.value.os_code.has = true;
    failure.system.value.os_code.value = EIO;
    on_loop(fixture.loop, [&]() {
        MuxSessionTestAccess::send_error(*fixture.session, 3U, failure);
    });
    const auto reply = fixture.reply_at(3U, __FILE__, __LINE__);
    TEST_ASSERT(reply.kind == MessageKind::Error && reply.finish);
    const auto decoded = decode_tlv<remote_exec::wire::ErrorReply>(reply.body);
    TEST_ASSERT_EQ((decoded.kind), (failure.kind));
    TEST_ASSERT_EQ((decoded.code), (failure.code));
    TEST_ASSERT_EQ((decoded.retryable), (failure.retryable));
    TEST_ASSERT_EQ((decoded.system.value.os_code.value), (EIO));
    TEST_ASSERT_EQ((extension_string(decoded.details, "phase")), ("read"));
    TEST_ASSERT(decoded.message.size() < 8192U);
    TEST_ASSERT(decoded.message.find("truncated") != std::string::npos);
    // Extension values are already valid at construction, but may be too large.
    failure.message = "original native cause";
    failure.details.set(
        "large",
        remote_exec::id_tlv::ExtensionValue::bytes(
            std::vector<std::uint8_t>(remote_exec::contract::limits::kMaxEnvelopeBytes, 0U)
        )
    );
    on_loop(fixture.loop, [&]() {
        MuxSessionTestAccess::send_error(*fixture.session, 5U, failure);
    });
    const auto compact =
        decode_tlv<remote_exec::wire::ErrorReply>(fixture.reply_at(5U, __FILE__, __LINE__).body);
    TEST_ASSERT_EQ((compact.message), (failure.message));
    TEST_ASSERT_EQ((compact.code), (failure.code));
    TEST_ASSERT_EQ((compact.system.value.os_code.value), (EIO));
    TEST_ASSERT_EQ((extension_string(compact.details, "reason")), ("error_reply_encode_failed"));
    TEST_ASSERT_EQ((fixture.resets.load()), (0U));
}

void test_duplicate_terminal_keeps_the_first_backpressured_reply() {
    TransferHarness fixture;
    bool allow = false;
    unsigned attempts = 0U;
    remote_exec::wire::ErrorReply first;
    first.kind = "invalid_input";
    first.code = "bad_request";
    first.message = "first terminal";
    auto second = first;
    second.message = "late terminal";
    on_loop(fixture.loop, [&]() {
        fixture.send_filter = [&](std::uint32_t id, OwnedBytes&, bool) {
            if (id != 3U)
                return MuxSendResult::Accepted;
            ++attempts;
            return allow ? MuxSendResult::Accepted : MuxSendResult::Backpressured;
        };
        MuxSessionTestAccess::send_error(*fixture.session, 3U, first);
        TEST_ASSERT_EQ((attempts), (1U));
        MuxSessionTestAccess::send_error(*fixture.session, 3U, second);
        TEST_ASSERT_EQ((attempts), (1U));
        allow = true;
        fixture.session->on_stream_writable(3U);
    });
    const auto reply = fixture.reply_at(3U, __FILE__, __LINE__);
    TEST_ASSERT(reply.kind == MessageKind::Error && reply.finish);
    TEST_ASSERT_EQ(
        (decode_tlv<remote_exec::wire::ErrorReply>(reply.body).message),
        (first.message)
    );
    on_loop(fixture.loop, [&]() {
        fixture.session->on_stream_writable(3U);
        TEST_ASSERT_EQ((attempts), (2U));
    });
    std::lock_guard<std::mutex> lock(fixture.mutex);
    TEST_ASSERT(fixture.replies[3U].empty());
    TEST_ASSERT_EQ((fixture.resets.load()), (0U));
}

void test_streamed_error_encoding_failure_finishes_and_releases_the_source() {
    struct Source : MuxRpc::Result::Producer {
        explicit Source(std::shared_ptr<int> marker) : marker(std::move(marker)) {}
        std::shared_ptr<int> marker;
        MuxRpc::Result::Chunk next(std::size_t) override {
            MuxRpc::Result::Chunk chunk;
            chunk.error.reset(new RpcFailure(remote_exec::contract::RpcErrorCode::FileReadFailed));
            chunk.error->message = "native read failed";
            chunk.error->system.has = true;
            chunk.error->system.value.kind = "other";
            chunk.error->system.value.endpoint.has = true;
            chunk.error->system.value.endpoint.value.assign(1U, char(0xff));
            // Even a producer which forgot finish cannot leave an Error open.
            return chunk;
        }
        const char* operation() const override { return "file_read"; }
    };
    TransferHarness fixture;
    auto marker = std::make_shared<int>(1);
    const std::weak_ptr<int> retained = marker;
    auto source = std::make_shared<Source>(std::move(marker));
    on_loop(fixture.loop, [&]() {
        MuxSessionTestAccess::produce(*fixture.session, 3U, std::move(source));
    });
    const auto reply = fixture.reply_at(3U, __FILE__, __LINE__);
    TEST_ASSERT(reply.kind == MessageKind::Error && reply.finish);
    const auto error = decode_tlv<remote_exec::wire::ErrorReply>(reply.body);
    TEST_ASSERT_EQ((error.code), ("file_read_failed"));
    TEST_ASSERT_EQ((error.message), ("native read failed"));
    TEST_ASSERT_EQ((error.operation.value), ("file_read"));
    TEST_ASSERT_EQ((error.system.value.endpoint.value), ("\\xFF"));
    fixture.drain_work();
    on_loop(fixture.loop, [&]() {
        TEST_ASSERT(retained.expired());
        TEST_ASSERT(!fixture.session->closed());
        TEST_ASSERT_EQ((fixture.resets.load()), (0U));
    });
}

void run_rpc_backpressure_tests() {
    test_error_reply_encoding_failure_stays_on_its_stream();
    test_oversized_error_reply_preserves_classification_and_native_context();
    test_duplicate_terminal_keeps_the_first_backpressured_reply();
    test_streamed_error_encoding_failure_finishes_and_releases_the_source();
    test_pending_send_commits_only_accepted_frames_and_keeps_backing();
    test_capacity_waiter_does_not_own_cancelled_work();
    if (test_assert::reduced_mux_profile_enabled()) {
        std::fprintf(
            stderr,
            "[ SKIPPED ] export and exec multi-megabyte backpressure tests in REDUCED profile\n"
        );
    } else {
        test_export_reads_one_block_while_an_unrelated_rpc_advances();
        test_exec_reads_one_block_and_keeps_opened_in_its_fifo();
    }
    test_control_replies_keep_fifo_order_while_backpressured();
    test_rpc_reply_waits_for_writable_and_survives_request_fin();
    test_rpc_reply_reset_and_connection_close_release_pending_ownership();
    test_transport_rejects_an_impossible_allocation_without_a_retry_loop();
    test_cancelled_queued_rpc_releases_its_unclaimed_request_body();
}

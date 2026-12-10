#pragma once

#include <chrono>
#include <condition_variable>
#include <mutex>

// Exercise relay ownership against the real connection admission budget. The
// sink transport drains bytes eagerly; exhausted yamux windows retain filler
// backing until the test explicitly releases those unrelated streams.
struct ForwardBudgetHarness {
    struct Sent {
        std::uint32_t stream;
        std::vector<std::uint8_t> bytes;
        bool finish;
    };
    EventLoop loop;
    BlockingPool pool{1U, 8U};
    DaemonConfig config;
    AppMetadata metadata;
    std::shared_ptr<MuxConnection> connection;
    std::unique_ptr<MuxForwardManager> manager;
    std::shared_ptr<MuxOwnership> ownership;
    std::shared_ptr<MuxForwardRegistry> registry;
    UniqueSocket peer;
    std::thread worker;
    std::vector<std::uint32_t> fillers;
    std::vector<Sent> sent;
    std::set<std::uint32_t> awaiting_drain;
    std::uint64_t fill_elapsed_ms = 0U;
    std::size_t refused = 0U;
    bool accepted_while_queued = false;
    std::size_t resets = 0U;
    std::mutex changed_mutex;
    std::condition_variable changed;

    ForwardBudgetHarness() {
        SOCKET pair[2];
        test_net::connected_pair(pair);
        peer.reset(pair[1]);
        TEST_ASSERT(socket_set_nonblocking(pair[0], true));
        MuxSession::Options session;
        session.config = &config;
        session.metadata = &metadata;
        connection = std::make_shared<MuxConnection>(
            77U,
            0U,
            std::make_shared<EagerWriteStream>(make_socket_stream(UniqueSocket(pair[0]))),
            &loop,
            nullptr,
            session
        );
        connection->start("");
        MuxForwardManager::Options options;
        options.limits = &config.port_forward_limits;
        ownership = std::make_shared<MuxOwnership>(32U);
        registry = std::make_shared<MuxForwardRegistry>(ownership, &loop, 3600000U);
        registry->set_self(registry);
        options.registry = registry;
        options.loop = &loop;
        options.pool = &pool;
        options.open_stream = [&](std::uint32_t* id) { return connection->open_stream(id); };
        options.queued_bytes = [&](std::uint32_t id) {
            return connection->queued_stream_bytes(id);
        };
        options.send = [&](std::uint32_t id, OwnedBytes& bytes, bool finish) {
            const auto contents = bytes.flatten();
            const auto pointer = bytes.front().data;
            const auto queued = connection->queued_stream_bytes(id);
            const auto result = connection->send_stream(id, bytes, finish);
            {
                std::lock_guard<std::mutex> lock(changed_mutex);
                if (result == MuxSendResult::Accepted) {
                    TEST_ASSERT(bytes.empty());
                    accepted_while_queued |= queued != 0U;
                    sent.push_back({id, contents, finish});
                    awaiting_drain.insert(id);
                } else if (result == MuxSendResult::Backpressured) {
                    TEST_ASSERT(bytes.front().data == pointer && bytes.flatten() == contents);
                    ++refused;
                }
                changed.notify_all();
            }
            return result;
        };
        options.reset = [&](std::uint32_t id) {
            ++resets;
            connection->reset_stream(id);
        };
        manager.reset(new MuxForwardManager(options));
        manager->set_owner("budget-owner", ownership, 0U);
        worker = std::thread([&]() { loop.run(); });
    }
    ~ForwardBudgetHarness() {
        on_loop(loop, [&]() {
            manager->close();
            registry->shutdown();
        });
        pool.stop();
        on_loop(loop, [&]() {
            manager.reset();
            connection->close();
            loop.stop();
        });
        worker.join();
    }
    remote_exec::wire::ForwardRegisterAck listen(bool udp) {
        remote_exec::wire::ForwardRegister request;
        request.forward_id = udp ? "udp-budget" : "tcp-budget";
        request.role = remote_exec::wire::ForwardRole::Listen;
        request.protocol =
            udp ? remote_exec::wire::ForwardProtocol::Udp : remote_exec::wire::ForwardProtocol::Tcp;
        request.listen_endpoint = "127.0.0.1:0";
        request.connect_endpoint = "127.0.0.1:9";
        auto reply = std::make_shared<std::promise<remote_exec::wire::ForwardRegisterAck>>();
        auto result = reply->get_future();
        on_loop(loop, [&]() {
            manager->register_forward_async(
                request,
                [reply](const remote_exec::wire::ForwardRegisterAck& ack) { reply->set_value(ack); }
            );
        });
        TEST_ASSERT_EQ((result.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
        auto ack = result.get();
        TEST_ASSERT(!ack.error.has);
        return ack;
    }
    void fill() {
        const auto started = platform::monotonic_ms();
        on_loop(loop, [&]() {
            for (unsigned i = 0U; i < 3U; ++i) {
                std::uint32_t id;
                TEST_ASSERT(connection->open_stream(&id));
                fillers.push_back(id);
                OwnedBytes prime(
                    std::vector<std::uint8_t>(remote_exec::mux::YAMUX_INITIAL_WINDOW, 'p')
                );
                TEST_ASSERT_EQ(
                    (connection->send_stream(id, prime, false)),
                    (MuxSendResult::Accepted)
                );
            }
        });
        // Exhaust filler windows and drain their headers first, so subsequent
        // socket writes cannot free incidental header capacity and hide pressure
        // on a tiny ForwardAccept or FIN.
        bool drained = false;
        const auto deadline = platform::monotonic_ms() + 3000U;
        while (!drained && platform::monotonic_ms() < deadline)
            on_loop(loop, [&]() { drained = connection->buffered_for_testing() == 0U; });
        TEST_ASSERT(drained);
        on_loop(loop, [&]() {
            const auto budget = MuxConnection::data_budget_for_testing();
            std::size_t lane = 0U;
            for (;;) {
                auto free = budget - connection->buffered_for_testing();
                if (free < 13U)
                    break;
                auto id = fillers[lane];
                if (connection->queued_stream_bytes(id) > budget / 3U) {
                    TEST_ASSERT(++lane < fillers.size());
                    continue;
                }
                auto count = std::min<std::size_t>(512U * 1024U, free - 12U);
                while (count + ((count + 16383U) / 16384U) * 12U > free)
                    --count;
                TEST_ASSERT(count);
                OwnedBytes block(std::vector<std::uint8_t>(count, 'f'));
                TEST_ASSERT_EQ(
                    (connection->send_stream(id, block, false)),
                    (MuxSendResult::Accepted)
                );
            }
            TEST_ASSERT(budget - connection->buffered_for_testing() < 12U);
        });
        fill_elapsed_ms += platform::monotonic_ms() - started;
    }
    void release(std::uint32_t relay) {
        on_loop(loop, [&]() {
            for (const auto id : fillers)
                connection->reset_stream(id);
            fillers.clear();
            // The connection runtime delivers this notification to its session;
            // this fixture owns the forward manager directly.
            manager->on_stream_writable(relay);
        });
    }
    void wait_counts(std::size_t messages, std::size_t blocked) {
        const auto started = platform::monotonic_ms();
        const unsigned long timeout_ms = test_assert::timeout_ms(5000UL);
        const auto deadline = started + timeout_ms;
        bool ready = false;
        while (!ready && platform::monotonic_ms() < deadline) {
            // The standalone manager does not sit inside connection->session_.
            // Forward the real application-drain transition normally routed
            // there by on_stream_writable, without pretending queued bytes are
            // already gone when send_stream first accepts their ownership.
            on_loop(loop, [&]() {
                const auto waiting = awaiting_drain;
                for (const auto id : waiting) {
                    if (connection->queued_stream_bytes(id) == 0U) {
                        awaiting_drain.erase(id);
                        manager->on_stream_writable(id);
                    }
                }
            });
            std::unique_lock<std::mutex> lock(changed_mutex);
            ready = sent.size() >= messages && refused >= blocked && awaiting_drain.empty();
            if (!ready)
                changed.wait_for(lock, std::chrono::milliseconds(10U));
        }
        bool connection_closed = false;
        bool hello_complete = false;
        std::size_t connection_buffered = 0U;
        on_loop(loop, [&]() {
            connection_closed = connection->closed();
            hello_complete = connection->hello_complete();
            connection_buffered = connection->buffered_for_testing();
        });
        std::lock_guard<std::mutex> lock(changed_mutex);
        test_assert::DiagnosticContext context;
        context.field("operation", "forward budget admission")
            .field("expected_sent_messages", messages)
            .field("actual_sent_messages", sent.size())
            .field("expected_backpressured_messages", blocked)
            .field("actual_backpressured_messages", refused)
            .field("resets", resets)
            .field("awaiting_drain", awaiting_drain.size())
            .field("fill_elapsed_ms", fill_elapsed_ms)
            .field("connection_closed", connection_closed)
            .field("hello_complete", hello_complete)
            .field("connection_buffered_bytes", connection_buffered)
            .field("timeout_ms", timeout_ms)
            .field("elapsed_ms", platform::monotonic_ms() - started);
        TEST_ASSERT_WITH(
            context,
            sent.size() >= messages && refused >= blocked && awaiting_drain.empty()
        );
    }
};

void test_forward_connection_budget_preserves_tcp_bytes_and_fin() {
    ForwardBudgetHarness fixture;
    const auto ack = fixture.listen(false);
    fixture.fill();
    const auto destination = parse_port_forward_peer(ack.listen_endpoint.value);
    UniqueSocket client(create_socket_cloexec(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    TEST_ASSERT_EQ(
        (connect_socket(client.get(), destination.sockaddr_ptr(), destination.address_len)),
        (0)
    );
    fixture.wait_counts(0U, 1U); // Even ForwardAccept must survive rejected admission.
    std::uint32_t relay = 0U;
    on_loop(fixture.loop, [&]() {
        // Locally initiated streams are even on this server connection. Fillers
        // precede the accepted relay, which is the most recently opened stream.
        relay = fixture.fillers.back() + 2U;
    });
    write_all(client.get(), string_bytes("kept across connection pressure"));
    fixture.release(relay);
    fixture.wait_counts(2U, 1U);
    on_loop(fixture.loop, [&]() {
        TEST_ASSERT_EQ((fixture.sent[0].stream), (relay));
        TEST_ASSERT_EQ((fixture.sent[1].bytes), (string_bytes("kept across connection pressure")));
        TEST_ASSERT(!fixture.sent[1].finish && fixture.resets == 0U);
    });
    fixture.fill();
    write_all(client.get(), string_bytes("data waits too"));
    fixture.wait_counts(2U, 2U);
    fixture.release(relay);
    fixture.wait_counts(3U, 2U);
    on_loop(fixture.loop, [&]() {
        TEST_ASSERT_EQ((fixture.sent[2].bytes), (string_bytes("data waits too")));
        TEST_ASSERT(!fixture.sent[2].finish && fixture.resets == 0U);
    });
    fixture.fill();
    shutdown_socket_send(client.get());
    fixture.wait_counts(3U, 3U);
    on_loop(fixture.loop, [&]() { fixture.manager->on_stream_closed(relay); });
    fixture.release(relay);
    fixture.wait_counts(4U, 3U);
    on_loop(fixture.loop, [&]() {
        TEST_ASSERT(fixture.sent[3].stream == relay && fixture.sent[3].finish);
        TEST_ASSERT(fixture.sent[3].bytes.empty() && fixture.resets == 0U);
    });
}

void test_forward_connection_budget_preserves_udp_datagram() {
    ForwardBudgetHarness fixture;
    const auto ack = fixture.listen(true);
    fixture.wait_counts(1U, 0U);
    std::uint32_t relay = 0U;
    on_loop(fixture.loop, [&]() { relay = fixture.sent.front().stream; });
    fixture.fill();
    UniqueSocket client(bind_port_forward_socket("127.0.0.1:0", "udp"));
    const auto destination = parse_port_forward_peer(ack.listen_endpoint.value);
    const auto payload = string_bytes("one complete datagram");
    TEST_ASSERT_EQ(
        (send_port_forward_datagram(
            client.get(),
            reinterpret_cast<const char*>(payload.data()),
            payload.size(),
            destination.sockaddr_ptr(),
            destination.address_len
        )),
        (static_cast<int>(payload.size()))
    );
    fixture.wait_counts(1U, 1U);
    // While the mux is full, the current datagram remains owned by the relay.
    // The next readiness batch can submit multiple packets once credit returns.
    on_loop(fixture.loop, [&]() {
        for (int i = 0; i < 2; ++i) {
            TEST_ASSERT_EQ(
                (send_port_forward_datagram(
                    client.get(),
                    reinterpret_cast<const char*>(payload.data()),
                    payload.size(),
                    destination.sockaddr_ptr(),
                    destination.address_len
                )),
                (static_cast<int>(payload.size()))
            );
        }
    });
    on_loop(fixture.loop, [&]() { TEST_ASSERT_EQ((fixture.refused), (1U)); });
    fixture.release(relay);
    fixture.wait_counts(4U, 1U);
    on_loop(fixture.loop, [&]() {
        TEST_ASSERT(fixture.accepted_while_queued);
        for (std::size_t i = 1U; i < 4U; ++i) {
            remote_exec::mux::EnvelopeReader reader;
            TEST_ASSERT(reader.append(
                OwnedBytes::copy(
                    ByteView(fixture.sent[i].bytes.data(), fixture.sent[i].bytes.size())
                )
            ));
            remote_exec::mux::Envelope message;
            TEST_ASSERT_EQ((reader.next(0U, &message)), (remote_exec::mux::EnvelopeStatus::Ok));
            TEST_ASSERT_EQ((message.kind), (MessageKind::DatagramHeader));
            TEST_ASSERT_EQ((reader.next(0U, &message)), (remote_exec::mux::EnvelopeStatus::Ok));
            TEST_ASSERT(message.kind == MessageKind::RawData && message.body.flatten() == payload);
            TEST_ASSERT(reader.empty());
        }
        TEST_ASSERT_EQ((fixture.resets), (0U));
    });
    on_loop(fixture.loop, [&]() {
        fixture.manager->on_stream_reset(relay);
        fixture.connection->reset_stream(relay);
    });
    const auto rebound = fixture.listen(true);
    TEST_ASSERT_EQ((rebound.listen_endpoint.value), (ack.listen_endpoint.value));
    fixture.wait_counts(5U, 1U);
    on_loop(fixture.loop, [&]() { TEST_ASSERT(fixture.sent.back().stream != relay); });
}

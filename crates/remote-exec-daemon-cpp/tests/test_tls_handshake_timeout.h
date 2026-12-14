#pragma once

#include "tls/features.h"

#if defined(REMOTE_EXEC_CPP_HAS_TLS)
#include <chrono>
#include <functional>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "core/event_loop.h"
#include "mux/handshake_codec.h"
#include "mux/yamux.h"
#include "platform/platform.h"
#include "platform/socket.h"
#include "port_forward/port_forward_socket_ops.h"
#include "runtime/reactor_server.h"
#include "test_assert.h"
#include "test_tls_shared_context.h"
#include "tls/tls_connection_transport.h"

namespace tls_timeout_test {

// Use the real listener/reverse runtime. Only its normal owner thread runs in
// the background; the test's thread waits on readiness and explicit timers.
class RunningServer {
public:
    explicit RunningServer(const DaemonConfig& config) : server(config) {
        std::string error;
        TEST_ASSERT(server.start(&error));
        thread = std::thread([this]() { server.run(); });
    }
    ~RunningServer() {
        server.request_stop();
        thread.join();
    }
    std::string endpoint() const { return "127.0.0.1:" + std::to_string(server.bound_port()); }
    ReactorServer server;

private:
    std::thread thread;
};

inline DaemonConfig configuration() {
    DaemonConfig config = tls_shared_test::configuration();
    config.target = "tls-timeout-test";
    config.daemon_id = "00000000-0000-4000-8000-0000000000d1";
    config.default_workdir = ".";
    config.listen_host = "127.0.0.1";
    config.listen_port = 0;
    config.io_threads = 1U;
    config.blocking_workers = 1U;
    config.max_connections = 1U;
    config.allow_exec = false;
    config.tls_handshake_timeout_ms = 500UL;
    return config;
}

inline bool wait_closed(SOCKET socket, unsigned long timeout_ms) {
    const auto started = platform::monotonic_ms();
    const unsigned long effective_timeout_ms = test_assert::timeout_ms(timeout_ms);
    const auto deadline = started + effective_timeout_ms;
    std::size_t bytes_received = 0U;
    while (platform::monotonic_ms() < deadline) {
        const auto now = platform::monotonic_ms();
        if (now >= deadline)
            break;
        const int ready = wait_socket_readable(socket, static_cast<unsigned long>(deadline - now));
        if (ready < 0) {
            const int error = last_socket_error();
            test_assert::DiagnosticContext context;
            context.field("operation", "wait for TLS peer close")
                .field("socket", socket)
                .field("result", "socket readiness failed")
                .field("socket_error", error)
                .field("socket_error_message", socket_error_message("wait_socket_readable", error))
                .field("bytes_received", bytes_received)
                .field("elapsed_ms", platform::monotonic_ms() - started);
            TEST_RECORD_CONTEXT(context);
            return false;
        }
        if (ready == 0)
            break;
        char buffer[4096];
        const int received = recv_bounded(socket, buffer, sizeof(buffer), 0);
        if (!received)
            return true;
        if (received < 0) {
            const int error = last_socket_error();
            if (peer_disconnected_send_error(error))
                return true;
            test_assert::DiagnosticContext context;
            context.field("operation", "receive while waiting for TLS peer close")
                .field("socket", socket)
                .field("recv_result", received)
                .field("socket_error", error)
                .field("socket_error_message", socket_error_message("recv", error))
                .field("bytes_received", bytes_received)
                .field("elapsed_ms", platform::monotonic_ms() - started);
            TEST_RECORD_CONTEXT(context);
            return false;
        }
        bytes_received += static_cast<std::size_t>(received);
    }
    test_assert::DiagnosticContext context;
    context.field("operation", "wait for TLS peer close")
        .field("socket", socket)
        .field("result", "timed out")
        .field("requested_timeout_ms", timeout_ms)
        .field("effective_timeout_ms", effective_timeout_ms)
        .field("bytes_received", bytes_received)
        .field("elapsed_ms", platform::monotonic_ms() - started);
    TEST_RECORD_CONTEXT(context);
    return false;
}

inline const char* io_status_name(IoStatus status) {
    switch (status) {
    case IoStatus::Ok:
        return "ok";
    case IoStatus::Eof:
        return "eof";
    case IoStatus::WouldBlock:
        return "would_block";
    case IoStatus::Error:
        return "error";
    }
    return "unknown";
}

// Each TLS provider selects its own next readiness. In particular a successful
// handshake can still own an encrypted final flight which must be flushed.
inline bool stream_operation(
    const std::shared_ptr<Stream>& stream,
    const std::function<IoStatus()>& operation
) {
    EventLoop loop;
    bool complete = false;
    bool timed_out = false;
    std::size_t steps = 0U;
    int last_ready_events = 0;
    std::string failure_detail;
    std::function<void(const SocketReadyEvents&)> step;
    step = [&](const SocketReadyEvents& ready) {
        ++steps;
        int events = 0;
        if (ready.readable || ready.exceptional)
            events |= IO_READ;
        if (ready.writable || ready.exceptional)
            events |= IO_WRITE;
        last_ready_events = events;
        const auto transport = stream->progress_transport(events);
        if (transport.status == IoStatus::Error || transport.status == IoStatus::Eof) {
            failure_detail = std::string("transport progress returned ")
                             + io_status_name(transport.status)
                             + ", bytes=" + std::to_string(transport.bytes)
                             + ", stream_failure=" + stream->failure();
            loop.stop();
            return;
        }
        const auto status = operation();
        if (status != IoStatus::Ok && status != IoStatus::WouldBlock) {
            failure_detail = std::string("operation returned ") + io_status_name(status)
                             + ", stream_failure=" + stream->failure();
            loop.stop();
            return;
        }
        const auto flushed = stream->progress_transport(IO_WRITE);
        if (flushed.status == IoStatus::Error || flushed.status == IoStatus::Eof) {
            failure_detail = std::string("transport flush returned ")
                             + io_status_name(flushed.status)
                             + ", bytes=" + std::to_string(flushed.bytes)
                             + ", stream_failure=" + stream->failure();
            loop.stop();
            return;
        }
        if (status == IoStatus::Ok && !(stream->transport_events() & IO_WRITE)) {
            complete = true;
            loop.stop();
            return;
        }
        const auto needed = stream->wanted_events() | stream->transport_events();
        TEST_ASSERT(loop.set_interest(stream->native_fd(), needed ? needed : IO_READ));
        if (stream->buffered_read()) {
            loop.post([&]() {
                SocketReadyEvents buffered;
                buffered.readable = true;
                buffered.writable = true;
                step(buffered);
            });
        }
    };
    TEST_ASSERT(loop.add(stream->native_fd(), IO_READ | IO_WRITE, step));
    const unsigned long timeout_ms = test_assert::timeout_ms(3000UL);
    const auto started = platform::monotonic_ms();
    auto timer = loop.add_timer(started + timeout_ms, [&](const EventLoop::TimerKey&) {
        timed_out = true;
        loop.stop();
    });
    loop.post([&]() {
        SocketReadyEvents ready;
        ready.readable = true;
        ready.writable = true;
        step(ready);
    });
    loop.run();
    loop.remove(stream->native_fd());
    if (!complete) {
        test_assert::DiagnosticContext context;
        context.field("operation", "TLS stream operation")
            .field("socket", stream->native_fd())
            .field("result", timed_out ? "timed out" : "transport or operation failed")
            .field("failure_detail", failure_detail)
            .field("requested_timeout_ms", 3000UL)
            .field("effective_timeout_ms", timeout_ms)
            .field("steps", steps)
            .field("last_ready_events", last_ready_events)
            .field("wanted_events", stream->wanted_events())
            .field("transport_events", stream->transport_events())
            .field("buffered_read", stream->buffered_read())
            .field("stream_failure", stream->failure())
            .field("elapsed_ms", platform::monotonic_ms() - started);
        TEST_RECORD_CONTEXT(context);
    }
    return complete;
}

inline bool native_ping(const std::shared_ptr<Stream>& stream) {
    using namespace remote_exec::mux;
    Connection client(Mode::Client);
    TEST_ASSERT(client.ping(771U));
    const auto output = client.take_output();
    std::size_t sent = 0U;
    bool answered = false;
    return stream_operation(stream, [&]() {
        if (answered)
            return IoStatus::Ok;
        if (sent < output.size()) {
            const auto result = stream->write(
                reinterpret_cast<const char*>(output.data()) + sent,
                output.size() - sent
            );
            if (result.status != IoStatus::Ok)
                return result.status;
            sent += result.bytes;
        }
        char buffer[4096];
        const auto result = stream->read(buffer, sizeof(buffer));
        if (result.status != IoStatus::Ok)
            return result.status;
        client.on_input(reinterpret_cast<const std::uint8_t*>(buffer), result.bytes);
        for (const auto& event : client.take_events())
            if (event.type == EventType::PingAck && event.ping_value == 771U)
                answered = true;
        return answered ? IoStatus::Ok : IoStatus::WouldBlock;
    });
}

inline void wait_past_handshake_deadline(RunningServer& running) {
    const auto elapsed = std::make_shared<std::promise<void>>();
    auto delayed = elapsed->get_future();
    auto timer = running.server.loop_for_testing(0U)->add_timer(
        platform::monotonic_ms() + running.server.config().tls_handshake_timeout_ms * 2U,
        [elapsed](const EventLoop::TimerKey&) { elapsed->set_value(); }
    );
    TEST_ASSERT_EQ((delayed.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
}

inline void listener_timeout_releases_capacity() {
    auto config = configuration();
    config.transport = Transport::Tls;
    RunningServer running(config);
    UniqueSocket stalled(connect_port_forward_socket(running.endpoint(), "tcp"));
    const auto connected = platform::monotonic_ms();
    // Send no ClientHello. This must use the configured TLS deadline, not the
    // ten-second application Hello deadline, and release the sole live slot.
    TEST_ASSERT(wait_closed(stalled.get(), 3000UL));
    TEST_ASSERT(platform::monotonic_ms() - connected >= config.tls_handshake_timeout_ms / 2U);
    stalled.reset();

    UniqueSocket socket(connect_port_forward_socket(running.endpoint(), "tcp"));
    TEST_ASSERT(socket_set_nonblocking(socket.get(), true));
    const auto peer = make_tls_client_stream(
        std::move(socket),
        make_tls_test_broker_client_context(config),
        "localhost"
    );
    TEST_ASSERT(stream_operation(peer, [&]() { return peer->handshake(); }));

    // Keep the new TLS transport idle past its old handshake timer while the
    // separate application Hello deadline is still pending.
    wait_past_handshake_deadline(running);
    TEST_ASSERT(native_ping(peer));
    peer->close();
}

inline void client_rejects_a_mismatched_dns_name() {
    auto config = configuration();
    config.transport = Transport::Tls;
    RunningServer running(config);

    UniqueSocket socket(connect_port_forward_socket(running.endpoint(), "tcp"));
    TEST_ASSERT(socket_set_nonblocking(socket.get(), true));
    const auto peer = make_tls_client_stream(
        std::move(socket),
        make_tls_test_broker_client_context(config),
        "wrong.invalid"
    );
    IoStatus status = IoStatus::WouldBlock;
    TEST_ASSERT(!stream_operation(peer, [&]() {
        status = peer->handshake();
        return status;
    }));
    TEST_ASSERT_EQ((status), (IoStatus::Error));
    const auto failure = peer->failure();
    TEST_ASSERT(!failure.empty());
    TEST_ASSERT_NE((failure.find("TLS")), (std::string::npos));
    peer->close();
    TEST_ASSERT_EQ((peer->failure()), (failure));
}

inline void reverse_handshake_timeout_retries() {
    UniqueSocket listener(bind_port_forward_socket("127.0.0.1:0", "tcp"));
    const auto port = socket_bound_port_or_zero(listener.get());
    auto config = configuration();
    config.connection_mode = ConnectionMode::Reverse;
    config.reverse_transport = Transport::Tls;
    config.reverse_broker_host = "127.0.0.1";
    config.reverse_broker_port = port;
    config.reverse_tls_server_name = "localhost";
    config.reverse_tls_verify_server_name = true;
    config.reverse_route = "separate-route";
    config.reverse_tls_cert_pem = config.tls_cert_pem;
    config.reverse_tls_key_pem = config.tls_key_pem;
    config.reverse_reconnect_ms = 25UL;
    RunningServer running(config);

    TEST_ASSERT_SOCKET_READABLE((listener.get()), (3000UL));
    UniqueSocket first(accept_port_forward_peer(listener.get(), nullptr, nullptr));
    TEST_ASSERT(first.valid());
    const auto accepted = platform::monotonic_ms();
    // A TCP accept is not a TLS handshake: leave the ClientHello unanswered.
    // The configured short deadline must close it and start another attempt.
    TEST_ASSERT(wait_closed(first.get(), 3000UL));
    TEST_ASSERT(platform::monotonic_ms() - accepted >= config.tls_handshake_timeout_ms / 2U);
    TEST_ASSERT_SOCKET_READABLE((listener.get()), (3000UL));
    UniqueSocket second(accept_port_forward_peer(listener.get(), nullptr, nullptr));
    TEST_ASSERT(second.valid());
    TEST_ASSERT(socket_set_nonblocking(second.get(), true));
    const auto peer = make_tls_server_stream(
        std::move(second),
        make_tls_test_broker_server_context(tls_shared_test::configuration())
    );
    TEST_ASSERT(stream_operation(peer, [&]() { return peer->handshake(); }));
    std::string registration;
    TEST_ASSERT(stream_operation(peer, [&]() {
        char buffer[4096];
        const auto read = peer->read(buffer, sizeof(buffer));
        if (read.status != IoStatus::Ok)
            return read.status;
        registration.append(buffer, read.bytes);
        if (registration.size() < 14U)
            return IoStatus::WouldBlock;
        TEST_ASSERT(registration.compare(0U, 8U, remote_exec::contract::kProtocolMagic, 8U) == 0);
        TEST_ASSERT(
            static_cast<unsigned char>(registration[8])
            == (remote_exec::contract::kProtocolMajor & 0xffU)
        );
        TEST_ASSERT(
            static_cast<unsigned char>(registration[9])
            == (remote_exec::contract::kProtocolMajor >> 8U)
        );
        std::uint32_t length = 0U;
        for (unsigned i = 10U; i < 14U; ++i)
            length = (length << 8U) | static_cast<unsigned char>(registration[i]);
        TEST_ASSERT(length <= 16384U);
        if (registration.size() >= 14U + length) {
            remote_exec::wire::ReverseRegistration message;
            std::string error;
            TEST_ASSERT(
                remote_exec::id_tlv::decode(
                    std::vector<std::uint8_t>(
                        registration.begin() + 14U,
                        registration.begin() + 14U + length
                    ),
                    &message,
                    0U,
                    &error
                )
            );
            TEST_ASSERT_EQ((message.target), ("separate-route"));
        }
        return registration.size() >= 14U + length ? IoStatus::Ok : IoStatus::WouldBlock;
    }));
    // Handshake succeeded, but registration is deliberately still waiting for
    // its ACK. The old short TLS timer must not close that next phase.
    wait_past_handshake_deadline(running);
    remote_exec::wire::ReverseRegistrationAck reply;
    reply.accepted = true;
    reply.message = "accepted";
    const auto body = remote_exec::id_tlv::encode(reply, 0U);
    const auto prefix = remote_exec::mux::handshake_codec::with_preface({});
    std::string ack(prefix.begin(), prefix.end());
    for (unsigned shift = 32U; shift; shift -= 8U)
        ack.push_back(static_cast<char>((body.size() >> (shift - 8U)) & 0xffU));
    ack.append(body.begin(), body.end());
    std::size_t sent = 0U;
    TEST_ASSERT(stream_operation(peer, [&]() {
        if (sent == ack.size())
            return IoStatus::Ok;
        const auto result = peer->write(ack.data() + sent, ack.size() - sent);
        if (result.status != IoStatus::Ok)
            return result.status;
        sent += result.bytes;
        return sent == ack.size() ? IoStatus::Ok : IoStatus::WouldBlock;
    }));
    TEST_ASSERT(native_ping(peer));
    peer->close();
}

} // namespace tls_timeout_test

inline void test_tls_handshake_deadlines() {
    tls_timeout_test::listener_timeout_releases_capacity();
    tls_timeout_test::reverse_handshake_timeout_retries();
}
#endif

#include "platform/platform_macro.h"
#include "test_assert.h"
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
#include "test_console_shutdown_windows.h"
#include "test_error_mode_windows.h"
#include "test_exec_output_cancel_windows.h"
#include "test_exec_output_windows.h"
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
#include "exec/locale.h"
#include "test_posix_child_reaper.h"
#endif

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "core/byte_buffer.h"
#include "core/event_loop.h"
#include "core/event_loop_timer_queue.h"
#include "core/exception_message.h"
#include "core/stream.h"
#include "mux/handshake_codec.h"
#include "mux/mux_connection.h"
#include "mux/yamux.h"
#include "platform/platform.h"
#include "platform/socket.h"
#include "port_forward/port_forward_socket_ops.h"
#include "runtime/reactor_server.h"
#include "test_event_loop_dispatch.h"
#include "test_event_loop_lifecycle.h"
#include "test_event_loop_wake.h"
#include "test_reactor_shutdown.h"
#include "test_reconnect_diagnostics.h"
#include "test_socket.h"
#include "test_tls_handshake_timeout.h"

namespace {

#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
void test_locale_environment_plan() {
    using Kind = LocaleStrategyKind;
    const struct {
        std::vector<std::string> available;
        Kind kind;
        const char* locale;
    } cases[] = {
        {{"C.utf8", "en_US.UTF-8", "  C.UTF-8\r"}, Kind::Direct, "C.UTF-8"},
        {{"en_US.UTF-8", "C.utf8"}, Kind::Direct, "C.utf8"},
        {{"en_US.utf8", "en_GB.UTF-8", "EN_US.UTF-8"}, Kind::HybridCType, "EN_US.UTF-8"},
        {{"en_GB.UTF-8", "en_US.utf8"}, Kind::HybridCType, "en_US.utf8"},
        {{"en_GB.utf8", "en_CA.UTF-8", "en_GB.UTF-8"}, Kind::HybridCType, "en_GB.UTF-8"},
        {{"de_DE.UTF-8", "en_GB.utf8", "en_AU.utf8"}, Kind::HybridCType, "en_GB.utf8"},
        {{"ja_JP.UTF-8", "en_CA.UTF-8", " en_AU.utf8 "}, Kind::HybridCType, "en_AU.utf8"},
        {{"ja_JP.utf8", "de_DE.UTF-8"}, Kind::HybridCType, "de_DE.UTF-8"},
        {{"C", "POSIX", "en_US.ISO8859-1", "en_US.UTF-8@euro", "UTF8", "  "}, Kind::LangCOnly, ""},
        {{}, Kind::LangCOnly, ""},
    };
    for (const auto& item : cases) {
        const auto plan = locale_env_plan_for_locales(item.available);
        TEST_ASSERT_EQ((plan.strategy.kind), (item.kind));
        TEST_ASSERT_EQ((plan.strategy.locale), (item.locale));
        std::vector<std::pair<std::string, std::string>> expected;
        switch (item.kind) {
        case Kind::Direct:
            expected = {{"LANG", item.locale}, {"LC_CTYPE", item.locale}, {"LC_ALL", item.locale}};
            break;
        case Kind::HybridCType:
            expected = {{"LANG", "C"}, {"LC_CTYPE", item.locale}};
            break;
        case Kind::LangCOnly:
            expected = {{"LANG", "C"}};
            break;
        }
        TEST_ASSERT_EQ((plan.as_pairs()), (expected));
    }
}
#endif

void test_socket_capacity_and_thread_configuration() {
    NetworkSession network;
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
    test_posix_child_reaper();
#endif
    EventLoop loop;
    TEST_ASSERT(loop.valid());
    std::vector<UniqueSocket> sockets;
    std::atomic<bool> readable(false);
    // One loop must own sockets beyond a single Windows fd_set. Its local
    // watcher budget is independent of the number of broker transports.
    for (std::size_t i = 0U; i < 80U; ++i) {
        UniqueSocket socket(bind_port_forward_socket("127.0.0.1:0", "udp"));
        TEST_ASSERT(loop.add(socket.get(), IO_READ, [&readable](const SocketReadyEvents&) {
            readable.store(true);
        }));
        sockets.push_back(std::move(socket));
    }
    const auto destination = parse_port_forward_peer(socket_local_endpoint(sockets.back().get()));
    const char byte = 'x';
    TEST_ASSERT_EQ(
        (send_port_forward_datagram(
            sockets[0].get(),
            &byte,
            1U,
            destination.sockaddr_ptr(),
            destination.address_len
        )),
        (1)
    );
    std::thread worker([&loop]() { loop.run(); });
    TEST_ASSERT_ATOMIC_TRUE((readable), (3000U));
    loop.stop();
    worker.join();
    for (const auto& socket : sockets)
        loop.remove(socket.get());

    EventLoop bounded(1U);
    TEST_ASSERT(bounded.add(sockets[0].get(), IO_READ, [](const SocketReadyEvents&) {}));
    TEST_ASSERT(!bounded.add(sockets[1].get(), IO_READ, [](const SocketReadyEvents&) {}));
    bounded.remove(sockets[0].get());
    TEST_ASSERT(bounded.add(sockets[1].get(), IO_READ, [](const SocketReadyEvents&) {}));

    DaemonConfig config;
    config.target = "capacity-test";
    config.default_workdir = ".";
    config.max_connections = 10000U;
    config.io_threads = 2U;
    ReactorServer server(config);
    TEST_ASSERT_EQ((server.shard_count()), (2U));
}

void test_native_connect_and_accept_classification() {
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    TEST_ASSERT(socket_connect_pending_error(WSAEINPROGRESS));
    TEST_ASSERT(socket_connect_pending_error(WSAEWOULDBLOCK));
    TEST_ASSERT(socket_connect_pending_error(WSAEALREADY));
    TEST_ASSERT(!socket_connect_pending_error(WSAECONNREFUSED));
    TEST_ASSERT(accept_connection_aborted_error(WSAECONNABORTED));
    TEST_ASSERT(!accept_connection_aborted_error(WSAECONNRESET));
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
    TEST_ASSERT(socket_connect_pending_error(EINPROGRESS));
    TEST_ASSERT(socket_connect_pending_error(EAGAIN));
    TEST_ASSERT(socket_connect_pending_error(EWOULDBLOCK));
    TEST_ASSERT(socket_connect_pending_error(EINTR));
    TEST_ASSERT(socket_connect_pending_error(EALREADY));
    TEST_ASSERT(!socket_connect_pending_error(ECONNREFUSED));
    TEST_ASSERT(accept_connection_aborted_error(ECONNABORTED));
    TEST_ASSERT(!accept_connection_aborted_error(ECONNRESET));
#endif
}

void test_explicit_connect_error_preserves_the_socket_result() {
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    const int refused = WSAECONNREFUSED, timed_out = WSAETIMEDOUT;
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
    const int refused = ECONNREFUSED, timed_out = ETIMEDOUT;
#endif
    // SO_ERROR does not become the thread's last socket error. Format the
    // returned result itself, so different connect failures stay observable.
    const auto first = socket_error_message("reverse broker TCP connect", refused);
    const auto second = socket_error_message("reverse broker TCP connect", timed_out);
    TEST_ASSERT_NE((first), (second));
    TEST_ASSERT_NE((first.find("reverse broker TCP connect")), (std::string::npos));
}

int test_event_loop_observes_failed_nonblocking_connect() {
    UniqueSocket listener(bind_port_forward_socket("127.0.0.1:0", "tcp"));
    const auto endpoint = socket_local_endpoint(listener.get());
    const auto destination = parse_port_forward_peer(endpoint);
    listener.reset();
    UniqueSocket socket(create_socket_cloexec(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    TEST_ASSERT(socket.valid());
    TEST_ASSERT(socket_set_nonblocking(socket.get(), true));
    const SocketConnectResult started =
        start_socket_connect(socket.get(), destination.sockaddr_ptr(), destination.address_len);
    if (started.status == SocketConnectStatus::Failed) {
        TEST_ASSERT(test_net::is_refused_connect_error(started.native_error));
        return started.native_error;
    }
    TEST_ASSERT_EQ((started.status), (SocketConnectStatus::Pending));
    EventLoop loop;
    bool completed = false;
    int native_error = 0;
    SocketReadyEvents completion_events;
    const bool watcher_added =
        loop.add(socket.get(), IO_WRITE, [&](const SocketReadyEvents& events) {
            completion_events = events;
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
            errno = EDOM;
            TEST_ASSERT_EQ((wait_socket_readable(socket.get(), 0U)), (1));
#endif
            const SocketConnectResult result = finish_socket_connect(socket.get(), events);
            if (result.status == SocketConnectStatus::Pending)
                return;
            TEST_ASSERT(result.status == SocketConnectStatus::Failed);
            native_error = result.native_error;
            completed = true;
            loop.stop();
        });
    TEST_ASSERT(watcher_added);
    auto timer = loop.add_timer(
        platform::monotonic_ms() + test_net::refused_connect_timeout_ms(),
        [&](const EventLoop::TimerKey&) { loop.stop(); }
    );
    loop.run();
    loop.remove(socket.get());
#ifdef REMOTE_EXEC_CPP_PLATFORM_MACOS
    if (!completed) {
        std::fprintf(
            stderr,
            "[ SKIPPED ] closed loopback connect readiness "
            "(hosted macOS runner filtered the refusal)\n"
        );
        return 0;
    }
#endif
    TEST_ASSERT(completed);
    TEST_ASSERT(completion_events.exceptional);
    if (!test_net::is_refused_connect_error(native_error)) {
        TEST_FAIL_MESSAGE(
            "closed loopback connect returned unexpected native error "
            + std::to_string(native_error)
        );
    }
    return native_error;
}

void test_connect_success_requires_a_connected_peer() {
    UniqueSocket unconnected(create_socket_cloexec(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    TEST_ASSERT(unconnected.valid());
    SocketReadyEvents no_completion;
    TEST_ASSERT_EQ(
        (finish_socket_connect(unconnected.get(), no_completion).status),
        (SocketConnectStatus::Pending)
    );
    SOCKET pair[2];
    test_net::connected_pair(pair);
    UniqueSocket server(pair[0]), client(pair[1]);
    SocketReadyEvents connected;
    connected.writable = true;
    TEST_ASSERT_EQ(
        (finish_socket_connect(server.get(), connected).status),
        (SocketConnectStatus::Connected)
    );
    TEST_ASSERT_EQ(
        (finish_socket_connect(client.get(), connected).status),
        (SocketConnectStatus::Connected)
    );
}

void test_exceptional_connect_completion_with_empty_socket_error_fails() {
    UniqueSocket socket(create_socket_cloexec(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    TEST_ASSERT(socket.valid());
    SocketReadyEvents exceptional;
    exceptional.exceptional = true;
    const SocketConnectResult result = finish_socket_connect(socket.get(), exceptional);
    TEST_ASSERT_EQ((result.status), (SocketConnectStatus::Failed));
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    TEST_ASSERT_EQ((result.native_error), (WSAENOTCONN));
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
    TEST_ASSERT_EQ((result.native_error), (ENOTCONN));
#endif
}

void test_connect_result_query_failure_is_not_a_connection_failure() {
    UniqueSocket socket(create_socket_cloexec(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    TEST_ASSERT(socket.valid());
    const SOCKET closed = socket.release();
    close_socket(closed);

    SocketReadyEvents completed;
    completed.writable = true;
    const SocketConnectResult result = finish_socket_connect(closed, completed);
    TEST_ASSERT_EQ((result.status), (SocketConnectStatus::Error));
    TEST_ASSERT_NE((result.native_error), (0));
}

void test_socket_stream_preserves_its_first_native_failure() {
    UniqueSocket socket(create_socket_cloexec(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    TEST_ASSERT(socket.valid());
    const auto stream = make_socket_stream(std::move(socket));
    char byte = 0;
    TEST_ASSERT_EQ((stream->read(&byte, 0U).status), (IoStatus::Ok));
    TEST_ASSERT_EQ((stream->write(&byte, 0U).status), (IoStatus::Ok));
    TEST_ASSERT(stream->failure().empty());
    // Reading an unconnected TCP socket produces a real native error, rather
    // than the synthetic "already closed" branch in the stream wrapper.
    TEST_ASSERT_EQ((stream->read(&byte, 1U).status), (IoStatus::Error));
    const auto first = stream->failure();
    TEST_ASSERT_NE((first.find("recv")), (std::string::npos));
    TEST_ASSERT_NE((first), ("recv on a closed socket"));
    stream->close();
    TEST_ASSERT_EQ((stream->read(&byte, 1U).status), (IoStatus::Error));
    TEST_ASSERT_EQ((stream->failure()), (first));

    SOCKET pair[2];
    test_net::connected_pair(pair);
    const auto healthy = make_socket_stream(UniqueSocket(pair[0]));
    TEST_ASSERT(socket_set_nonblocking(healthy->native_fd(), true));
    TEST_ASSERT_EQ((healthy->read(&byte, 1U).status), (IoStatus::WouldBlock));
    TEST_ASSERT(healthy->failure().empty());
    close_socket(pair[1]);
    // A TCP peer's close can return before its FIN reaches this socket.
    TEST_ASSERT_SOCKET_READABLE((healthy->native_fd()), (3000UL));
    TEST_ASSERT_EQ((healthy->read(&byte, 1U).status), (IoStatus::Eof));
    TEST_ASSERT(healthy->failure().empty());
}

class CloseFailureStream : public Stream {
public:
    explicit CloseFailureStream(UniqueSocket socket)
        : source_(make_socket_stream(std::move(socket))) {}
    SOCKET native_fd() const override { return source_->native_fd(); }
    ReadResult read(char* bytes, std::size_t size) override { return source_->read(bytes, size); }
    WriteResult write(const char* bytes, std::size_t size) override {
        return source_->write(bytes, size);
    }
    void close() override {
        ++closes;
        source_->close();
        throw std::runtime_error("injected cleanup failure");
    }
    unsigned closes = 0U;

private:
    std::shared_ptr<Stream> source_;
};

void test_connection_cleanup_failure_does_not_interrupt_teardown() {
    SOCKET pair[2];
    test_net::connected_pair(pair);
    EventLoop loop;
    const auto source = std::make_shared<CloseFailureStream>(UniqueSocket(pair[0]));
    const auto connection =
        std::make_shared<MuxConnection>(1U, 0U, source, loop, nullptr, MuxSession::Options());
    connection->start("");
    TEST_ASSERT_EQ((loop.watched_socket_count()), (1U));
    connection->close();
    TEST_ASSERT(connection->closed());
    TEST_ASSERT_EQ((loop.watched_socket_count()), (0U));
    connection->close();
    TEST_ASSERT_EQ((source->closes), (1U));
    close_socket(pair[1]);
}

void test_failed_shard_preserves_cause_and_closes_on_its_owner() {
    DaemonConfig config;
    config.target = "failed-shard";
    config.default_workdir = ".";
    config.io_threads = 2U;
    ReactorServer server(config);
    std::vector<std::thread::id> closed(2U);
    std::thread::id failing_owner;
    server.shard_closed_for_testing([&](std::size_t shard) {
        closed[shard] = std::this_thread::get_id();
    });
    server.loop_for_testing(1U)->post([&]() {
        failing_owner = std::this_thread::get_id();
        try {
            throw std::runtime_error("native callback cause");
        } catch (...) {
            std::throw_with_nested(std::runtime_error("callback handoff failed"));
        }
    });
    auto result = std::async(std::launch::async, [&]() {
        try {
            server.run();
        } catch (...) {
            return exception_message(std::current_exception());
        }
        return std::string();
    });
    TEST_ASSERT_EQ((result.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
    const auto message = result.get();
    TEST_ASSERT_NE((message.find("callback handoff failed")), (std::string::npos));
    TEST_ASSERT_NE((message.find("native callback cause")), (std::string::npos));
    TEST_ASSERT_EQ((closed[1]), (failing_owner));
    TEST_ASSERT_NE((closed[0]), (std::thread::id()));
    TEST_ASSERT_NE((closed[0]), (closed[1]));
}

void test_byte_buffer() {
    ByteBuffer buffer(4U);
    TEST_ASSERT(buffer.append("abc", 3U));
    TEST_ASSERT(!buffer.append("de", 2U));
    TEST_ASSERT_EQ((buffer.size()), (3U));
    buffer.consume(1U);
    TEST_ASSERT_EQ((std::string(buffer.data(), buffer.size())), ("bc"));
    TEST_ASSERT(buffer.append("de", 2U));
    TEST_ASSERT_EQ((buffer.size()), (4U));
    TEST_ASSERT_EQ((buffer.take()), ("bcde"));
    TEST_ASSERT(buffer.empty());
}

void test_reverse_bootstrap_rejections_retry_and_preserve_yamux_boundary() {
    NetworkSession network;
    UniqueSocket listener(bind_port_forward_socket("127.0.0.1:0", "tcp"));
    DaemonConfig config;
    config.target = "reverse-bootstrap-test";
    config.daemon_id = "reverse-bootstrap-daemon";
    config.default_workdir = ".";
    config.connection_mode = ConnectionMode::Reverse;
    config.reverse_transport = Transport::Http;
    config.reverse_allow_insecure_http = true;
    config.reverse_broker_host = "127.0.0.1";
    config.reverse_broker_port = socket_bound_port_or_zero(listener.get());
    config.reverse_reconnect_ms = 1UL;
    config.io_threads = 1U;
    config.blocking_workers = 1U;
    config.allow_exec = false;
    ReactorServer server(config);
    std::string error;
    TEST_ASSERT(server.start(&error));
    std::thread worker([&]() { server.run(); });
    const auto prefix = remote_exec::mux::handshake_codec::with_preface({});
    auto framed = [&](const std::vector<std::uint8_t>& body) {
        auto bytes = prefix;
        for (unsigned shift = 32U; shift; shift -= 8U)
            bytes.push_back(static_cast<std::uint8_t>((body.size() >> (shift - 8U)) & 0xffU));
        bytes.insert(bytes.end(), body.begin(), body.end());
        return bytes;
    };
    remote_exec::wire::ReverseRegistrationAck accepted;
    accepted.accepted = true;
    accepted.message = "accepted";
    const auto valid = framed(remote_exec::id_tlv::encode(accepted, 0U));
    std::vector<std::vector<std::uint8_t>> failures;
    auto wrong_major = valid;
    wrong_major[8] ^= 1U;
    failures.push_back(wrong_major);
    failures.push_back(framed({}));
    failures.push_back(framed({1U, 1U, 2U, 2U, 0U}));             // invalid bool
    failures.push_back(framed({1U, 1U, 1U}));                     // missing required message
    failures.push_back(framed({1U, 1U, 1U, 1U, 1U, 1U, 2U, 0U})); // duplicate
    auto oversized = prefix;
    oversized.insert(oversized.end(), {0U, 0U, 0x40U, 1U});
    failures.push_back(oversized);
    for (std::size_t cut = 0U; cut < valid.size(); ++cut)
        failures.push_back(std::vector<std::uint8_t>(valid.begin(), valid.begin() + cut));
    // Every rejected candidate must close and retry; the last candidate then
    // proves a complete ACK leaves the following yamux bytes untouched.
    for (std::size_t attempt = 0U; attempt <= failures.size(); ++attempt) {
        TEST_ASSERT_SOCKET_READABLE((listener.get()), (3000UL));
        UniqueSocket peer(accept_port_forward_peer(listener.get(), nullptr, nullptr));
        auto read_exact = [&](std::size_t size) {
            std::vector<std::uint8_t> bytes(size);
            for (std::size_t offset = 0U; offset < size;) {
                TEST_ASSERT_SOCKET_READABLE((peer.get()), (3000UL));
                const auto count = recv_bounded(
                    peer.get(),
                    reinterpret_cast<char*>(&bytes[offset]),
                    size - offset,
                    0
                );
                if (count <= 0)
                    TEST_FAIL_MESSAGE(
                        "reverse bootstrap attempt " + std::to_string(attempt)
                        + " registration read at " + std::to_string(offset) + "/"
                        + std::to_string(size) + ": "
                        + (count == 0 ? "unexpected EOF" : socket_error_message("recv"))
                    );
                offset += static_cast<std::size_t>(count);
            }
            return bytes;
        };
        const auto header = read_exact(14U);
        TEST_ASSERT(std::equal(prefix.begin(), prefix.end(), header.begin()));
        std::size_t size = 0U;
        for (std::size_t i = 10U; i < 14U; ++i)
            size = (size << 8U) | header[i];
        TEST_ASSERT(size <= 16384U);
        remote_exec::wire::ReverseRegistration registration;
        TEST_ASSERT(remote_exec::id_tlv::decode(read_exact(size), &registration, 0U, &error));
        TEST_ASSERT_EQ((registration.target), (config.target));
        TEST_ASSERT(registration.daemon_instance_id.compare(0U, 5U, "inst_") == 0);
        TEST_ASSERT_EQ((registration.daemon_instance_id.size()), (37U));
        for (std::size_t index = 5U; index < registration.daemon_instance_id.size(); ++index) {
            const char digit = registration.daemon_instance_id[index];
            TEST_ASSERT((digit >= '0' && digit <= '9') || (digit >= 'a' && digit <= 'f'));
        }
        if (attempt < failures.size()) {
            const auto& bytes = failures[attempt];
            for (std::size_t sent = 0U; sent < bytes.size();) {
                const auto count = send_bounded(
                    peer.get(),
                    reinterpret_cast<const char*>(bytes.data()) + sent,
                    bytes.size() - sent,
                    0
                );
                TEST_ASSERT(count > 0);
                sent += static_cast<std::size_t>(count);
            }
            shutdown_socket_send(peer.get());
            TEST_ASSERT_NE((wait_socket_readable(peer.get(), 3000UL)), (0));
            char byte;
            TEST_ASSERT(recv(peer.get(), &byte, 1U, 0) <= 0);
        } else {
            remote_exec::mux::Connection client(remote_exec::mux::Mode::Client);
            TEST_ASSERT(client.ping(771U));
            auto bytes = valid;
            const auto ping = client.take_output();
            bytes.insert(bytes.end(), ping.begin(), ping.end());
            for (const auto byte : bytes)
                TEST_ASSERT_EQ(
                    (send_bounded(peer.get(), reinterpret_cast<const char*>(&byte), 1U, 0)),
                    (1)
                );
            bool pong = false;
            while (!pong) {
                const auto bytes = read_exact(12U);
                client.on_input(bytes.data(), bytes.size());
                for (const auto& event : client.take_events())
                    if (event.type == remote_exec::mux::EventType::PingAck
                        && event.ping_value == 771U)
                        pong = true;
            }
        }
    }
    server.request_stop();
    worker.join();
}

void test_shutdown_waits_for_each_shards_owner_cleanup() {
    DaemonConfig config;
    config.target = "shutdown-shards";
    config.default_workdir = ".";
    config.io_threads = 2U;
    ReactorServer server(config);
    const auto entered = std::make_shared<std::promise<std::thread::id>>();
    auto blocked = entered->get_future();
    std::promise<void> release;
    const auto resume = release.get_future().share();
    const auto main_closed = std::make_shared<std::promise<void>>();
    auto main_done = main_closed->get_future();
    const auto child_closed = std::make_shared<std::promise<std::thread::id>>();
    auto child_done = child_closed->get_future();
    const auto main_once = std::make_shared<std::atomic<bool>>(false);
    const auto child_once = std::make_shared<std::atomic<bool>>(false);
    std::atomic<bool> returned(false);
    server.shard_closed_for_testing([=](std::size_t shard) {
        if (shard == 0U && !main_once->exchange(true))
            main_closed->set_value();
        else if (shard == 1U && !child_once->exchange(true))
            child_closed->set_value(std::this_thread::get_id());
    });
    server.loop_for_testing(1U)->post([entered, resume]() {
        entered->set_value(std::this_thread::get_id());
        resume.wait();
    });
    std::thread running([&]() {
        server.run();
        returned.store(true);
    });
    TEST_ASSERT_EQ((blocked.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
    const auto child_owner = blocked.get();
    server.request_stop();
    TEST_ASSERT_EQ((main_done.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
    TEST_ASSERT(!returned.load());
    release.set_value();
    TEST_ASSERT_EQ((child_done.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
    TEST_ASSERT_EQ((child_done.get()), (child_owner));
    running.join();
    TEST_ASSERT(returned.load());
}

void test_timer_cancellation_and_arm_identity() {
    const auto queue = std::make_shared<EventLoopTimerQueue>();
    bool cancelled_fired = false;
    EventLoop::Timer second;
    auto first = queue->add(0U, [&](const EventLoop::TimerKey&) { TEST_ASSERT(second.cancel()); });
    second = queue->add(0U, [&](const EventLoop::TimerKey&) { cancelled_fired = true; });
    std::vector<EventLoop::TimerKey> due;
    queue->collect_due(0U, &due);
    TEST_ASSERT_EQ((due.size()), (2U));
    for (const auto& key : due) {
        auto callback = queue->claim(key);
        if (callback)
            callback(key);
    }
    TEST_ASSERT(!cancelled_fired);
    TEST_ASSERT(!second.cancel());

    // An arm which has already been claimed must not consume its replacement.
    EventLoop::Timer slot;
    unsigned consumed = 0U;
    auto action = [&](const EventLoop::TimerKey& key) {
        if (slot.consume(key))
            ++consumed;
    };
    slot = queue->add(0U, action);
    queue->collect_due(0U, &due);
    TEST_ASSERT_EQ((due.size()), (1U));
    const auto old_key = due.front();
    auto old_callback = queue->claim(old_key);
    slot = queue->add(1U, action);
    old_callback(old_key);
    TEST_ASSERT(consumed == 0U && slot);
    queue->collect_due(1U, &due);
    const auto new_key = due.front();
    queue->claim(new_key)(new_key);
    TEST_ASSERT(consumed == 1U && !slot);

    // Releasing a cancelled callback can cancel another registration. This
    // destructor must run outside the timer queue's mutex.
    struct CancelOnDrop {
        EventLoop::Timer* other;
        ~CancelOnDrop() { other->cancel(); }
    };
    auto other = queue->add(100U, [](const EventLoop::TimerKey&) {});
    auto probe = std::make_shared<CancelOnDrop>();
    probe->other = &other;
    std::weak_ptr<CancelOnDrop> released = probe;
    auto timer = queue->add(100U, [probe](const EventLoop::TimerKey&) {});
    probe.reset();
    TEST_ASSERT(timer.cancel());
    TEST_ASSERT(released.expired() && !other);
    queue->collect_due(100U, &due);
    TEST_ASSERT(due.empty());
}

void test_timer_added_to_an_idle_loop_wakes_it() {
    EventLoop loop;
    std::atomic<bool> fired(false);
    std::thread runner([&]() { loop.run(); });
    // No periodic timer or posted work can rescue a missing deadline wake.
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    auto timer = loop.add_timer(platform::monotonic_ms() + 10U, [&](const EventLoop::TimerKey&) {
        fired.store(true);
        loop.stop();
    });
    const bool woke = test_assert::wait_until_true(fired, 2000U);
    loop.stop();
    runner.join();
    TEST_ASSERT(woke);
}

void test_cached_watchers_follow_interest_and_callback_changes() {
    EventLoop loop;
    SOCKET fds[2];
    test_net::connected_pair(fds);
    unsigned writes = 0U;
    std::atomic<bool> received(false);
    TEST_ASSERT(loop.add(fds[0], IO_WRITE, [&](const SocketReadyEvents& events) {
        if (events.writable) {
            TEST_ASSERT(++writes == 1U);
            TEST_ASSERT(loop.set_interest(fds[0], IO_READ));
            loop.post([&]() {
                const char byte = 'i';
                TEST_ASSERT(send_bounded(fds[1], &byte, 1U, 0) == 1);
            });
        } else {
            TEST_ASSERT(events.readable);
            char byte;
            TEST_ASSERT(recv_bounded(fds[0], &byte, 1U, 0) == 1);
            TEST_ASSERT(byte == 'i');
            // Reuse the same descriptor with a different callback. Cached
            // membership must not retain its former readiness or callback.
            loop.remove(fds[0]);
            TEST_ASSERT(loop.add(fds[0], IO_READ, [&](const SocketReadyEvents& ready) {
                TEST_ASSERT(ready.readable);
                char byte;
                TEST_ASSERT(recv_bounded(fds[0], &byte, 1U, 0) == 1);
                TEST_ASSERT(byte == 'r');
                loop.remove(fds[0]);
                received.store(true);
                loop.stop();
            }));
            loop.post([&]() {
                const char next = 'r';
                TEST_ASSERT(send_bounded(fds[1], &next, 1U, 0) == 1);
            });
        }
    }));
    std::thread running([&]() { loop.run(); });
    const bool completed = test_assert::wait_until_true(received, 2000U);
    loop.stop();
    running.join();
    close_socket(fds[0]);
    close_socket(fds[1]);
    TEST_ASSERT(completed);
}

void test_event_loop() {
    EventLoop loop;
    TEST_ASSERT(loop.valid());

    SOCKET fds[2];
    test_net::connected_pair(fds);

    std::atomic<bool> timer_fired(false);
    std::atomic<bool> post_fired(false);
    std::atomic<bool> read_fired(false);

    TEST_ASSERT(loop.add(fds[0], IO_READ, [&](const SocketReadyEvents& events) {
        char byte = 0;
        if (events.readable && recv_bounded(fds[0], &byte, 1U, 0) == 1) {
            read_fired.store(true);
        }
    }));

    std::thread loop_thread([&]() { loop.run(); });

    auto timer = loop.add_timer(platform::monotonic_ms() + 20U, [&](const EventLoop::TimerKey&) {
        timer_fired.store(true);
    });
    loop.post([&]() { post_fired.store(true); });

    const char byte = 'x';
    TEST_ASSERT_EQ((send_bounded(fds[1], &byte, 1U, 0)), (1));

    TEST_ASSERT_ATOMIC_TRUE((timer_fired), (2000U));
    TEST_ASSERT_ATOMIC_TRUE((post_fired), (2000U));
    TEST_ASSERT_ATOMIC_TRUE((read_fired), (2000U));

    loop.stop();
    loop_thread.join();
    close_socket(fds[0]);
    close_socket(fds[1]);

    // EventLoop must release callbacks while its internal state is still
    // usable so owners can deregister from their own destructors.
    SOCKET probe_fds[2];
    test_net::connected_pair(probe_fds);
    struct LoopCallbackProbe {
        LoopCallbackProbe(EventLoop* loop_value, SOCKET fd_value)
            : loop(loop_value), fd(fd_value) {}

        ~LoopCallbackProbe() {
            loop->remove(fd);
            timer.cancel();
        }

        EventLoop* loop;
        SOCKET fd;
        EventLoop::Timer timer;
    };
    EventLoop::Timer doomed_timer;
    {
        EventLoop doomed;
        TEST_ASSERT(doomed.valid());
        std::shared_ptr<LoopCallbackProbe> probe(new LoopCallbackProbe(&doomed, probe_fds[0]));
        TEST_ASSERT(doomed.add(probe_fds[0], IO_READ, [probe](const SocketReadyEvents&) {}));
        doomed_timer =
            doomed.add_timer(platform::monotonic_ms() + 1000U, [probe](const EventLoop::TimerKey&) {
            });
        doomed.post([probe]() {});
    }
    close_socket(probe_fds[0]);
    close_socket(probe_fds[1]);
}
} // namespace

int main(int argc, char** argv) {
    TEST_SUITE("reactor-core");
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    const std::string mode = argc == 2                                   ? argv[1]
                             : argc == 3 && std::string(argv[1]) == "/C" ? argv[2]
                                                                         : "";
    if (mode == "--error-mode-child" || mode == "--error-mode-crash")
        return error_mode_testing::child(mode == "--error-mode-crash");
    if (mode == "--error-mode-worker")
        return error_mode_testing::worker();
    if (mode == "--error-mode") {
        error_mode_testing::test_startup();
        return 0;
    }
    if ((argc == 2 && std::string(argv[1]) == "--exec-cancel-worker")
        || (argc == 3 && std::string(argv[1]) == "/C"
            && std::string(argv[2]) == "--exec-cancel-worker"))
        return run_windows_output_cancel_worker();
    if (argc == 2 && std::string(argv[1]) == "--exec-input-cancel") {
        test_windows_stdin_pipe_cancel();
        return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--exec-cancel") {
        test_windows_stdin_pipe_cancel();
        test_windows_output_reader_cancel();
        return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--emit-exec-output")
        return emit_windows_exec_output();
    if (argc == 2 && std::string(argv[1]) == "--exec-output") {
        test_windows_external_process_output();
        return 0;
    }
#endif
    NetworkSession network;
    if (argc == 2 && std::string(argv[1]) == "--event-loop-wake") {
        event_loop_wake_test::run();
        return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--event-loop-dispatch") {
        event_loop_dispatch_test::run();
        return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--event-loop") {
        event_loop_wake_test::run();
        event_loop_dispatch_test::run();
        event_loop_lifecycle_test::run();
        reactor_shutdown_test::run();
        return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--connect-refused") {
        std::printf(
            "closed loopback connect native error: %d\n",
            test_event_loop_observes_failed_nonblocking_connect()
        );
        return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--reverse-bootstrap") {
        test_reverse_bootstrap_rejections_retry_and_preserve_yamux_boundary();
        return 0;
    }
    const bool network_only = argc == 2 && std::string(argv[1]) == "--network";
    if (argc != 1 && !network_only)
        return 2;
    test_reconnect_diagnostic_episodes_and_candidate_isolation();
    test_socket_capacity_and_thread_configuration();
    test_native_connect_and_accept_classification();
    test_explicit_connect_error_preserves_the_socket_result();
    test_connect_success_requires_a_connected_peer();
    test_exceptional_connect_completion_with_empty_socket_error_fails();
    test_connect_result_query_failure_is_not_a_connection_failure();
    test_event_loop_observes_failed_nonblocking_connect();
    test_socket_stream_preserves_its_first_native_failure();
    test_connection_cleanup_failure_does_not_interrupt_teardown();
    test_byte_buffer();
    test_timer_cancellation_and_arm_identity();
    test_timer_added_to_an_idle_loop_wakes_it();
    event_loop_wake_test::run();
    event_loop_dispatch_test::run();
    event_loop_lifecycle_test::run();
    test_cached_watchers_follow_interest_and_callback_changes();
    test_event_loop();
    test_reverse_bootstrap_rejections_retry_and_preserve_yamux_boundary();
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
    test_locale_environment_plan();
#endif
    test_shutdown_waits_for_each_shards_owner_cleanup();
    test_failed_shard_preserves_cause_and_closes_on_its_owner();
    reactor_shutdown_test::run();
#ifdef REMOTE_EXEC_CPP_HAS_TLS
    test_tls_handshake_deadlines();
    tls_timeout_test::client_rejects_a_mismatched_dns_name();
#endif
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    if (!network_only) {
        error_mode_testing::test_startup();
        test_windows_external_process_output();
        test_console_shutdown_waits_for_cleanup();
        test_windows_stdin_pipe_cancel();
        test_windows_output_reader_cancel();
    }
#endif
    return 0;
}

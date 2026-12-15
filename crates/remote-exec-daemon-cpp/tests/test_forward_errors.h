#pragma once
#include "platform/platform_macro.h"

namespace forward_error_test {

inline void send_shutdown_preserves_the_native_result() {
    UniqueSocket unconnected(create_socket_cloexec(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    TEST_ASSERT(unconnected.valid());
    TEST_ASSERT_NE((shutdown_port_forward_send(unconnected.get())), (0));
    const int error = last_socket_error();
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    TEST_ASSERT_EQ((error), (WSAENOTCONN));
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
    TEST_ASSERT_EQ((error), (ENOTCONN));
#endif
    TEST_ASSERT(!socket_error_message("shutdown send", error).empty());

    SOCKET pair[2];
    test_net::connected_pair(pair);
    UniqueSocket sender(pair[0]);
    UniqueSocket receiver(pair[1]);
    TEST_ASSERT_EQ((shutdown_port_forward_send(sender.get())), (0));
    TEST_ASSERT_SOCKET_READABLE((receiver.get()), (3000UL));
    char byte;
    TEST_ASSERT_EQ((recv_bounded(receiver.get(), &byte, 1U, 0)), (0));
}

inline void endpoint_boundaries() {
    const struct {
        const char* input;
        const char* normalized;
        const char* host;
        const char* port;
    } accepted[] = {
        {" 0080 ", "127.0.0.1:80", "127.0.0.1", "80"},
        {"0", "127.0.0.1:0", "127.0.0.1", "0"},
        {"65535", "127.0.0.1:65535", "127.0.0.1", "65535"},
        {"localhost:80", "localhost:80", "localhost", "80"},
        {"[::1]:80", "[::1]:80", "::1", "80"},
        // Both the broker and the daemon split an unbracketed endpoint at its last colon.
        {"::1:80", "::1:80", "::1", "80"},
    };
    for (const auto& item : accepted) {
        const auto normalized = normalize_port_forward_endpoint(item.input);
        TEST_ASSERT_EQ((normalized), (item.normalized));
        const auto parsed = parse_port_forward_endpoint(normalized);
        TEST_ASSERT(parsed.host == item.host && parsed.port == item.port);
    }

    for (const auto input :
         {"",
          " \t",
          "localhost",
          ":80",
          "[]:80",
          "[::1:80",
          "[::1]",
          "[::1]x:80",
          "localhost:",
          "localhost:+1",
          "localhost:-1",
          "localhost:80x",
          "localhost:65536",
          "65536"}) {
        bool rejected = false;
        try {
            (void)normalize_port_forward_endpoint(input);
        } catch (const PortForwardError& error) {
            TEST_ASSERT_EQ((error.code()), (remote_exec::contract::RpcErrorCode::InvalidEndpoint));
            rejected = true;
        }
        if (!rejected)
            TEST_FAIL_MESSAGE("accepted invalid port forward endpoint: " + std::string(input));
    }

    bool rejected = false;
    try {
        (void)parse_port_forward_peer("[::1::]:80");
    } catch (const PortForwardError& error) {
#if !REMOTE_EXEC_CPP_HAVE_IPV6
        TEST_ASSERT_EQ((error.code()), (remote_exec::contract::RpcErrorCode::InvalidEndpoint));
#else
        TEST_ASSERT_EQ((error.code()), (remote_exec::contract::RpcErrorCode::UnknownEndpoint));
        TEST_ASSERT(error.system().has && error.system().value.kind == "name_resolution");
#endif
        rejected = true;
    }
    TEST_ASSERT(rejected);
}

inline void ipv6_loopback_round_trip() {
#if !REMOTE_EXEC_CPP_HAVE_IPV6
    std::fprintf(stderr, "[  SKIPPED ] IPv6 forward (unavailable in this build)\n");
#else
    // Probe the native loopback independently of the forwarding resolver and binder.
    {
        UniqueSocket probe(create_socket_cloexec(AF_INET6, SOCK_STREAM, IPPROTO_TCP));
        sockaddr_in6 address = {};
        address.sin6_family = AF_INET6;
        address.sin6_addr.s6_addr[15] = 1;
        if (!probe.valid()
            || bind_socket(
                   probe.get(),
                   reinterpret_cast<const sockaddr*>(&address),
                   static_cast<socklen_t>(sizeof(address))
               ) != 0) {
            const int error = last_socket_error();
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
            const bool unavailable = error == WSAEAFNOSUPPORT || error == WSAEPROTONOSUPPORT
                                     || error == WSAEADDRNOTAVAIL;
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
            const bool unavailable =
                error == EAFNOSUPPORT || error == EPROTONOSUPPORT || error == EADDRNOTAVAIL;
#endif
            const auto message = socket_error_message("IPv6 loopback probe", error);
            if (!unavailable)
                TEST_FAIL_MESSAGE(message);
            std::fprintf(stderr, "[  SKIPPED ] IPv6 forward (%s)\n", message.c_str());
            return;
        }
    }

    EventLoop loop;
    BlockingPool pool(1U, 8U);
    DaemonConfig config;
    config.target = "ipv6-forward";
    AppMetadata metadata;
    metadata.daemon_instance_id = "ipv6-forward-instance";
    MuxService service(config, metadata, nullptr, &pool, {&loop}, [](std::size_t) {});
    std::thread worker([&]() { loop.run(); });
    Connection client(Mode::Client);
    UniqueSocket mux(connect_mux_service(service, loop, 1U, "ipv6-broker", client));
    std::string endpoint;
    TEST_ASSERT(register_forward(
        client,
        mux.get(),
        &pending_events,
        1U,
        "ipv6-loopback",
        remote_exec::wire::ForwardRole::Listen,
        remote_exec::wire::ForwardProtocol::Tcp,
        "[::1]:0",
        "127.0.0.1:9",
        &endpoint
    ));
    TEST_ASSERT(!endpoint.empty() && endpoint.front() == '[');
    UniqueSocket peer(connect_port_forward_socket(endpoint, "tcp", 3000UL));
    Event opened;
    TEST_ASSERT(next_event(
        client,
        mux.get(),
        &pending_events,
        EventType::StreamOpened,
        true,
        0U,
        3000UL,
        &opened
    ));
    MessageKind kind = MessageKind::Error;
    std::vector<std::uint8_t> body;
    TEST_ASSERT(read_one(client, mux.get(), opened.stream_id, &kind, &body));
    TEST_ASSERT_EQ((kind), (MessageKind::ForwardAccept));
    const auto accept = decode_tlv<remote_exec::wire::ForwardAccept>(body);
    TEST_ASSERT_EQ((accept.forward_id), ("ipv6-loopback"));
    TEST_ASSERT(!accept.peer.empty() && accept.peer.front() == '[');
    TEST_ASSERT_EQ((accept.peer), (socket_local_endpoint(peer.get())));

    const auto payload = string_bytes("v");
    write_all(peer.get(), payload);
    Event received;
    TEST_ASSERT(
        wait_event(client, mux.get(), EventType::StreamData, opened.stream_id, 3000UL, &received)
    );
    const auto bytes = received.data.flatten();
    TEST_ASSERT_EQ((bytes), (payload));
    TEST_ASSERT(client.consume_stream(opened.stream_id, bytes.size()));
    TEST_ASSERT(client.write_stream(opened.stream_id, bytes.data(), bytes.size()));
    pump(client, mux.get());
    TEST_ASSERT_SOCKET_READABLE((peer.get()), (3000UL));
    char echoed = 0;
    TEST_ASSERT(recv_bounded(peer.get(), &echoed, 1U, 0) == 1 && echoed == 'v');

    on_loop(loop, [&]() {
        service.close_all();
        loop.stop();
    });
    worker.join();
#endif
}

inline void refused_connect_preserves_the_native_result() {
    UniqueSocket listener(bind_port_forward_socket("127.0.0.1:0", "tcp"));
    const auto endpoint = socket_local_endpoint(listener.get());
    listener.reset();
    bool failed = false;
    try {
        UniqueSocket unexpected(
            connect_port_forward_socket(endpoint, "tcp", test_net::refused_connect_timeout_ms())
        );
    } catch (const PortForwardError& error) {
        failed = true;
        TEST_ASSERT_EQ((error.code()), (remote_exec::contract::RpcErrorCode::PortConnectFailed));
        TEST_ASSERT(error.system().has);
        TEST_ASSERT(error.system().value.os_code.has);
        const int native_error = error.system().value.os_code.value;
        bool expected_native_result = test_net::is_refused_connect_error(native_error);
#ifdef REMOTE_EXEC_CPP_PLATFORM_MACOS
        // Hosted macOS runners may filter closed loopback ports rather than
        // returning an immediate TCP reset to the process.
        expected_native_result = expected_native_result || native_error == ETIMEDOUT;
#endif
        if (!expected_native_result)
            TEST_FAIL_MESSAGE(
                "expected a native connect failure, got " + error.system().value.kind + ": "
                + error.what()
            );
        TEST_ASSERT_EQ((error.system().value.kind), (socket_error_kind(native_error)));
        TEST_ASSERT(error.system().value.endpoint.has);
        TEST_ASSERT_EQ((error.system().value.endpoint.value), (endpoint));
        TEST_ASSERT_NE((std::string(error.what()).find("connect")), (std::string::npos));
    }
    TEST_ASSERT(failed);
}

inline void failed_dial_does_not_strand_retirement(remote_exec::wire::ForwardProtocol protocol) {
    EventLoop loop;
    BlockingPool pool(1U, 8U);
    DaemonConfig config;
    auto ownership = std::make_shared<MuxOwnership>(1U);
    auto registry = std::make_shared<MuxForwardRegistry>(ownership, &loop, 3600000U);
    registry->set_self(registry);
    const auto reset = std::make_shared<std::promise<std::uint32_t>>();
    auto reset_ready = reset->get_future();
    MuxForwardManager::Options options;
    options.limits = &config.port_forward_limits;
    options.loop = &loop;
    options.pool = &pool;
    options.registry = registry;
    options.reset = [reset](std::uint32_t stream) { reset->set_value(stream); };
    auto manager = std::make_shared<MuxForwardManager>(options);
    manager->set_owner("failed-dial-owner", ownership, remote_exec::contract::kMaxProtocolMinor);
    std::thread worker([&]() { loop.run(); });

    remote_exec::wire::ForwardRegister request;
    request.forward_id = "failed-dial";
    request.role = remote_exec::wire::ForwardRole::Connect;
    request.protocol = protocol;
    // Registration installs a connect role without resolving it. Resolution
    // fails on the accepted worker, and must still deliver its completion.
    request.connect_endpoint = "127.0.0.1:invalid-port";
    request.listen_endpoint = "127.0.0.1:0";
    const auto registered = std::make_shared<std::promise<remote_exec::wire::ForwardRegisterAck>>();
    auto registration = registered->get_future();
    on_loop(loop, [&]() {
        manager->register_forward_async(
            request,
            [registered](const remote_exec::wire::ForwardRegisterAck& ack) {
                registered->set_value(ack);
            }
        );
    });
    TEST_ASSERT_EQ((registration.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
    TEST_ASSERT(!registration.get().error.has);
    on_loop(loop, [&]() {
        remote_exec::wire::ForwardDial dial;
        dial.forward_id = request.forward_id;
        manager->on_dial(71U, dial);
    });
    TEST_ASSERT_EQ((reset_ready.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
    TEST_ASSERT_EQ((reset_ready.get()), (71U));
    const auto removed = std::make_shared<std::promise<void>>();
    auto removal = removed->get_future();
    on_loop(loop, [&]() {
        TEST_ASSERT(!manager->owns_stream(71U));
        manager->remove_forward_async(request.forward_id, [removed]() { removed->set_value(); });
    });
    TEST_ASSERT_EQ((removal.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
    std::string error;
    TEST_ASSERT(ownership->reserve_forward("failed-dial-owner", &error));
    ownership->release_forward("failed-dial-owner");

    // The same ID can be admitted again after the failed worker and removal.
    request.connect_endpoint = "127.0.0.1:9";
    const auto replacement =
        std::make_shared<std::promise<remote_exec::wire::ForwardRegisterAck>>();
    auto replaced = replacement->get_future();
    on_loop(loop, [&]() {
        manager->register_forward_async(
            request,
            [replacement](const remote_exec::wire::ForwardRegisterAck& ack) {
                replacement->set_value(ack);
            }
        );
    });
    TEST_ASSERT_EQ((replaced.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
    TEST_ASSERT(!replaced.get().error.has);
    on_loop(loop, [&]() {
        manager->close();
        registry->shutdown();
    });
    pool.stop();
    on_loop(loop, [&]() {
        manager.reset();
        loop.stop();
    });
    worker.join();
}

inline void bind_failure_keeps_the_management_error() {
    UniqueSocket occupied(bind_port_forward_socket("127.0.0.1:0", "tcp"));
    const auto endpoint = socket_local_endpoint(occupied.get());
    EventLoop loop;
    BlockingPool pool(1U, 8U);
    DaemonConfig config;
    auto ownership = std::make_shared<MuxOwnership>(1U);
    auto registry = std::make_shared<MuxForwardRegistry>(ownership, &loop, 3600000U);
    registry->set_self(registry);
    unsigned resets = 0U;
    MuxForwardManager::Options options;
    options.limits = &config.port_forward_limits;
    options.loop = &loop;
    options.pool = &pool;
    options.registry = registry;
    options.reset = [&](std::uint32_t) { ++resets; };
    auto manager = std::make_shared<MuxForwardManager>(options);
    manager->set_owner("failed-bind-owner", ownership, remote_exec::contract::kMaxProtocolMinor);
    std::thread worker([&]() { loop.run(); });
    remote_exec::wire::ForwardRegister request;
    request.forward_id = "failed-bind";
    request.role = remote_exec::wire::ForwardRole::Listen;
    request.protocol = remote_exec::wire::ForwardProtocol::Tcp;
    request.listen_endpoint = endpoint;
    request.connect_endpoint = "127.0.0.1:9";
    const auto registered = std::make_shared<std::promise<remote_exec::wire::ForwardRegisterAck>>();
    auto registration = registered->get_future();
    on_loop(loop, [&]() {
        manager->register_forward_async(
            request,
            [registered](const remote_exec::wire::ForwardRegisterAck& ack) {
                registered->set_value(ack);
            }
        );
    });
    TEST_ASSERT_EQ((registration.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
    const auto ack = registration.get();
    TEST_ASSERT(ack.error.has);
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    // SO_REUSEADDR may let bind succeed and make listen report the conflict.
    TEST_ASSERT(
        ack.error.value.code == "port_in_use" || ack.error.value.code == "port_bind_failed"
    );
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
    TEST_ASSERT_EQ((ack.error.value.code), ("port_in_use"));
#endif
    TEST_ASSERT(ack.error.value.system.has);
    TEST_ASSERT_EQ((ack.error.value.system.value.kind), ("address_in_use"));
    TEST_ASSERT(ack.error.value.system.value.os_code.has);
    TEST_ASSERT(ack.error.value.system.value.endpoint.has);
    TEST_ASSERT_EQ((ack.error.value.system.value.endpoint.value), (endpoint));
    on_loop(loop, [&]() {
        TEST_ASSERT_EQ((resets), (0U));
        manager->close();
        registry->shutdown();
    });
    pool.stop();
    on_loop(loop, [&]() {
        manager.reset();
        loop.stop();
    });
    worker.join();
}

inline void failed_registration_waiter_keeps_the_committed_result() {
    EventLoop loop;
    BlockingPool pool(1U, 8U);
    DaemonConfig config;
    auto ownership = std::make_shared<MuxOwnership>(1U);
    auto registry = std::make_shared<MuxForwardRegistry>(ownership, &loop, 3600000U);
    registry->set_self(registry);
    MuxForwardManager::Options options;
    options.limits = &config.port_forward_limits;
    options.loop = &loop;
    options.pool = &pool;
    options.registry = registry;
    auto manager = std::make_shared<MuxForwardManager>(options);
    manager->set_owner("result-owner", ownership, remote_exec::contract::kMaxProtocolMinor);
    std::thread worker([&]() { loop.run(); });
    remote_exec::wire::ForwardRegister request;
    request.forward_id = "result-listener";
    request.role = remote_exec::wire::ForwardRole::Listen;
    request.protocol = remote_exec::wire::ForwardProtocol::Tcp;
    request.listen_endpoint = "127.0.0.1:0";
    request.connect_endpoint = "127.0.0.1:9";
    const auto registered = std::make_shared<std::promise<remote_exec::wire::ForwardRegisterAck>>();
    auto registration = registered->get_future();
    {
        PoolGate gate(pool, 1U);
        on_loop(loop, [&]() {
            manager->register_forward_async(
                request,
                [registered](const remote_exec::wire::ForwardRegisterAck& ack) {
                    registered->set_value(ack);
                },
                1U
            );
            manager->register_forward_async(
                request,
                [](const remote_exec::wire::ForwardRegisterAck& ack) {
                    TEST_ASSERT(ack.error.has);
                },
                2U
            );
            manager->cancel_registration(request.forward_id, request.role, 2U);
        });
        gate.release();
    }
    TEST_ASSERT_EQ((registration.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
    const auto ack = registration.get();
    TEST_ASSERT(!ack.error.has && ack.listen_endpoint.has);
    UniqueSocket peer(connect_port_forward_socket(ack.listen_endpoint.value, "tcp", 1000U));
    peer.reset();
    on_loop(loop, [&]() {
        manager->register_forward_async(
            request,
            [](const remote_exec::wire::ForwardRegisterAck& result) {
                TEST_ASSERT(!result.error.has);
                throw std::runtime_error("already committed result consumer failed");
            }
        );
        manager->remove_forward_async(request.forward_id, []() {
            throw std::runtime_error("removal result consumer failed");
        });
    });
    // Removal notification is queued after physical retirement. A later owner
    // callback still runs even when that external result consumer throws.
    on_loop(loop, []() {});
    std::string error;
    TEST_ASSERT(ownership->reserve_forward("result-owner", &error));
    ownership->release_forward("result-owner");
    on_loop(loop, [&]() {
        manager->close();
        registry->shutdown();
    });
    pool.stop();
    on_loop(loop, [&]() {
        manager.reset();
        loop.stop();
    });
    worker.join();
}

inline void failed_activation_notification_keeps_the_committed_connection() {
    EventLoop loop;
    DaemonConfig config;
    config.target = "activation-result";
    AppMetadata metadata;
    metadata.daemon_instance_id = "activation-result-instance";
    MuxService service(config, metadata, nullptr, nullptr, {&loop}, [](std::size_t) {});
    SOCKET pair[2];
    test_net::connected_pair(pair);
    TEST_ASSERT(socket_set_nonblocking(pair[0], true));
    unsigned activated = 0U;
    bool closed = false;
    service.adopt_reverse(
        31U,
        make_socket_stream(UniqueSocket(pair[0])),
        [&](bool, const std::string&) { closed = true; },
        [&]() {
            ++activated;
            throw std::runtime_error("activation result observer failed");
        }
    );
    std::thread worker([&]() { loop.run(); });
    reset_pending_events();
    Connection client(Mode::Client);
    std::uint32_t control;
    TEST_ASSERT(client.open_stream(&control));
    send_tlv(client, pair[1], control, MessageKind::Hello, hello_body("result-broker"));
    MessageKind kind;
    std::vector<std::uint8_t> welcome;
    TEST_ASSERT(read_one(client, pair[1], control, &kind, &welcome));
    TEST_ASSERT_EQ((kind), (MessageKind::Welcome));
    activate_candidate(client, pair[1], control, welcome);
    native_ping(client, pair[1], 6731U);
    on_loop(loop, [&]() {
        TEST_ASSERT(activated == 1U && !closed);
        const auto lease = service.observe(test_mux_peer::test_identity_id("result-broker"));
        TEST_ASSERT(lease && lease->available());
        service.close_all();
        loop.stop();
    });
    worker.join();
    close_socket(pair[1]);
}

inline void run() {
    send_shutdown_preserves_the_native_result();
    endpoint_boundaries();
    ipv6_loopback_round_trip();
    refused_connect_preserves_the_native_result();
    failed_dial_does_not_strand_retirement(remote_exec::wire::ForwardProtocol::Tcp);
    failed_dial_does_not_strand_retirement(remote_exec::wire::ForwardProtocol::Udp);
    bind_failure_keeps_the_management_error();
    failed_registration_waiter_keeps_the_committed_result();
    failed_activation_notification_keeps_the_committed_connection();
}

} // namespace forward_error_test

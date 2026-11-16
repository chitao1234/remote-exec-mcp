#include "test_assert.h"

#include <atomic>
#include <cstddef>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "core/byte_buffer.h"
#include "core/event_loop.h"
#include "core/json_value.h"
#include "platform/platform.h"
#include "platform/socket.h"
#include "port_forward/port_forward_socket_ops.h"
#include "runtime/reactor_server.h"

namespace {

void test_socket_capacity_and_thread_configuration() {
    NetworkSession network;
    EventLoop loop;
    TEST_ASSERT(loop.valid());
    std::vector<UniqueSocket> sockets;
    std::atomic<bool> readable(false);
    // One loop must own sockets beyond a single Windows fd_set. Its local
    // watcher budget is independent of the number of broker transports.
    for (std::size_t i = 0U; i < 80U; ++i) {
        UniqueSocket socket(bind_port_forward_socket("127.0.0.1:0", "udp"));
        TEST_ASSERT(loop.add(socket.get(), IO_READ, [&readable](int) { readable.store(true); }));
        sockets.push_back(std::move(socket));
    }
    const auto destination = parse_port_forward_peer(socket_local_endpoint(sockets.back().get()));
    const char byte = 'x';
    TEST_ASSERT(
        send_port_forward_datagram(
            sockets[0].get(),
            &byte,
            1U,
            destination.sockaddr_ptr(),
            destination.address_len
        )
        == 1
    );
    std::thread worker([&loop]() { loop.run(); });
    TEST_ASSERT(test_assert::wait_until_true(readable, 3000U));
    loop.stop();
    worker.join();
    for (const auto& socket : sockets)
        loop.remove(socket.get());

    EventLoop bounded(1U);
    TEST_ASSERT(bounded.add(sockets[0].get(), IO_READ, [](int) {}));
    TEST_ASSERT(!bounded.add(sockets[1].get(), IO_READ, [](int) {}));
    bounded.remove(sockets[0].get());
    TEST_ASSERT(bounded.add(sockets[1].get(), IO_READ, [](int) {}));

    DaemonConfig config;
    config.target = "capacity-test";
    config.default_workdir = ".";
    config.max_connections = 10000U;
    config.io_threads = 2U;
    ReactorServer server(config);
    TEST_ASSERT(server.shard_count() == 2U);
}

void test_byte_buffer() {
    ByteBuffer buffer(4U);
    TEST_ASSERT(buffer.append("abc", 3U));
    TEST_ASSERT(!buffer.append("de", 2U));
    TEST_ASSERT(buffer.size() == 3U);
    buffer.consume(1U);
    TEST_ASSERT(std::string(buffer.data(), buffer.size()) == "bc");
    TEST_ASSERT(buffer.append("de", 2U));
    TEST_ASSERT(buffer.size() == 4U);
    TEST_ASSERT(buffer.take() == "bcde");
    TEST_ASSERT(buffer.empty());
}

void test_json_depth_limit() {
    bool parsed = false;
    try {
        (void)parse_request_json_object("{\"cmd\":\"dir\"}");
        parsed = true;
    } catch (const JsonRequestError&) {
    }
    TEST_ASSERT(parsed);

    bool rejected = false;
    try {
        (void)parse_request_json_object("{\"cmd\":");
    } catch (const JsonRequestError&) {
        rejected = true;
    }
    TEST_ASSERT(rejected);

    std::string deep = "{\"x\":";
    for (int i = 0; i < 40; ++i) {
        deep += "[";
    }
    for (int i = 0; i < 40; ++i) {
        deep += "]";
    }
    deep += "}";
    rejected = false;
    try {
        (void)parse_request_json_object(deep);
    } catch (const JsonRequestError&) {
        rejected = true;
    }
    TEST_ASSERT(rejected);

    rejected = false;
    try {
        (void)parse_request_json_object("[]");
    } catch (const JsonRequestError&) {
        rejected = true;
    }
    TEST_ASSERT(rejected);
}

#ifndef _WIN32
void test_event_loop() {
    EventLoop loop;
    TEST_ASSERT(loop.valid());

    int fds[2];
    TEST_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);

    std::atomic<bool> timer_fired(false);
    std::atomic<bool> post_fired(false);
    std::atomic<bool> read_fired(false);

    TEST_ASSERT(loop.add(fds[0], IO_READ, [&](int) {
        char byte = 0;
        if (read(fds[0], &byte, 1U) == 1) {
            read_fired.store(true);
        }
    }));

    std::thread loop_thread([&]() { loop.run(); });

    loop.add_timer(platform::monotonic_ms() + 20U, [&]() { timer_fired.store(true); });
    loop.post([&]() { post_fired.store(true); });

    const char byte = 'x';
    TEST_ASSERT(write(fds[1], &byte, 1U) == 1);

    TEST_ASSERT(test_assert::wait_until_true(timer_fired, 2000U));
    TEST_ASSERT(test_assert::wait_until_true(post_fired, 2000U));
    TEST_ASSERT(test_assert::wait_until_true(read_fired, 2000U));

    loop.stop();
    loop_thread.join();
    close(fds[0]);
    close(fds[1]);

    // EventLoop must release callbacks while its internal state is still
    // usable so owners can deregister from their own destructors.
    int probe_fds[2];
    TEST_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, probe_fds) == 0);
    struct LoopCallbackProbe {
        LoopCallbackProbe(EventLoop* loop_value, SOCKET fd_value)
            : loop(loop_value), fd(fd_value) {}

        ~LoopCallbackProbe() {
            loop->remove(fd);
            loop->cancel_timer(0U);
        }

        EventLoop* loop;
        SOCKET fd;
    };
    {
        EventLoop doomed;
        TEST_ASSERT(doomed.valid());
        std::shared_ptr<LoopCallbackProbe> probe(new LoopCallbackProbe(&doomed, probe_fds[0]));
        TEST_ASSERT(doomed.add(probe_fds[0], IO_READ, [probe](int) {}));
        doomed.add_timer(platform::monotonic_ms() + 1000U, [probe]() {});
        doomed.post([probe]() {});
    }
    close(probe_fds[0]);
    close(probe_fds[1]);
}
#endif

} // namespace

int main() {
    test_socket_capacity_and_thread_configuration();
    test_byte_buffer();
    test_json_depth_limit();
#ifndef _WIN32
    test_event_loop();
#endif
    return 0;
}

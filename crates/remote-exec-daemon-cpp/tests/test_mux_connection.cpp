#include "test_assert.h"

#include <cerrno>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "core/event_loop.h"
#include "core/json_value.h"
#include "core/stream.h"
#include "mux/envelope.h"
#include "mux/mux_service.h"
#include "mux/yamux.h"
#include "platform/platform.h"
#include "platform/socket.h"
#include "rpc/reactor_router.h"
#include "runtime/app_state.h"

#ifndef _WIN32

namespace {

using remote_exec::contract::MessageKind;
using remote_exec::mux::Connection;
using remote_exec::mux::Event;
using remote_exec::mux::EventType;
using remote_exec::mux::Mode;

std::vector<std::uint8_t> string_bytes(const std::string& value) {
    return std::vector<std::uint8_t>(value.begin(), value.end());
}

std::string bytes_string(const std::vector<std::uint8_t>& value) {
    return std::string(value.begin(), value.end());
}

void write_all(int fd, const std::vector<std::uint8_t>& bytes) {
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const ssize_t written = ::write(fd, bytes.data() + offset, bytes.size() - offset);
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            TEST_FAIL_MESSAGE("socket write failed");
        }
        offset += static_cast<std::size_t>(written);
    }
}

void pump(Connection& client, int fd) {
    const std::vector<std::uint8_t> output = client.take_output();
    if (!output.empty()) {
        write_all(fd, output);
    }
}

bool wait_event(
    Connection& client,
    int fd,
    EventType type,
    std::uint32_t stream_id,
    unsigned long timeout_ms,
    Event* result
) {
    const std::uint64_t deadline = platform::monotonic_ms() + timeout_ms;
    for (;;) {
        std::vector<Event> events = client.take_events();
        for (std::size_t i = 0; i < events.size(); ++i) {
            if (events[i].type == type && events[i].stream_id == stream_id) {
                *result = events[i];
                return true;
            }
        }
        const std::uint64_t now = platform::monotonic_ms();
        if (now >= deadline) {
            return false;
        }
        const unsigned long remaining = static_cast<unsigned long>(deadline - now);
        const unsigned long slice = remaining < 50UL ? remaining : 50UL;
        const int ready = wait_socket_readable(fd, slice);
        if (ready < 0) {
            return false;
        }
        if (ready == 0) {
            continue;
        }
        char buffer[4096];
        const ssize_t received = ::read(fd, buffer, sizeof(buffer));
        if (received <= 0) {
            return false;
        }
        client.on_input(
            reinterpret_cast<const std::uint8_t*>(buffer),
            static_cast<std::size_t>(received)
        );
    }
}

std::vector<std::uint8_t> request_frame(MessageKind kind, const std::string& body) {
    return remote_exec::mux::encode_envelope(kind, string_bytes(body));
}

void test_handshake_control_and_target_info() {
    DaemonConfig config;
    config.target = "cpp-mux-test";
    config.daemon_id = "cpp-mux-daemon";
    config.max_open_sessions = 8UL;
    config.allow_exec = false;
    config.allow_apply_patch = false;

    AppMetadata metadata;
    metadata.daemon_instance_id = "cpp-mux-instance";
    metadata.hostname = "cpp-mux-host";
    metadata.capabilities = DaemonCapabilities();
    metadata.capabilities.supports_pty = false;

    AppSandboxState sandbox;
    ReactorRouter router(config, metadata, sandbox);

    EventLoop loop;
    TEST_ASSERT(loop.valid());

    std::vector<EventLoop*> loops;
    loops.push_back(&loop);
    MuxService service(
        config,
        metadata,
        &router,
        nullptr,
        nullptr,
        loops,
        std::function<void(std::size_t)>()
    );

    int fds[2];
    TEST_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    TEST_ASSERT(socket_set_nonblocking(fds[0], true));

    std::shared_ptr<Stream> server_stream = make_socket_stream(UniqueSocket(fds[0]));
    service.adopt(1U, 0U, server_stream, std::string());

    std::thread loop_thread([&loop]() { loop.run(); });
    const int client_fd = fds[1];

    Connection client(Mode::Client);

    std::uint32_t control = 0U;
    TEST_ASSERT(client.open_stream(&control));
    pump(client, client_fd);

    const std::vector<std::uint8_t> hello = request_frame(
        MessageKind::Hello,
        "{\"protocol_version\":2,\"broker_id\":\"test-broker\",\"capabilities\":[\"mux\"]}"
    );
    TEST_ASSERT(client.write_stream(control, hello.data(), hello.size()));
    pump(client, client_fd);

    Event welcome_event;
    TEST_ASSERT(
        wait_event(client, client_fd, EventType::StreamData, control, 3000UL, &welcome_event)
    );
    TEST_ASSERT(client.consume_stream(control, welcome_event.data.size()));

    MessageKind welcome_kind = MessageKind::Error;
    std::vector<std::uint8_t> welcome_body;
    std::size_t consumed = 0U;
    TEST_ASSERT(
        remote_exec::mux::decode_envelope(
            welcome_event.data,
            &welcome_kind,
            &welcome_body,
            &consumed
        )
    );
    TEST_ASSERT(welcome_kind == MessageKind::Welcome);
    TEST_ASSERT(consumed == welcome_event.data.size());

    Json welcome = Json::parse(bytes_string(welcome_body), nullptr, false);
    TEST_ASSERT(!welcome.is_discarded());
    TEST_ASSERT(welcome.value("protocol_version", 0UL) == 2UL);
    TEST_ASSERT(welcome.value("daemon_id", std::string()) == "cpp-mux-daemon");
    TEST_ASSERT(welcome.value("instance_id", std::string()).size() == 32U);
    TEST_ASSERT(welcome.value("connection_id", std::string()).size() > 0U);

    const std::vector<std::uint8_t> ping = request_frame(MessageKind::Ping, "{\"sequence\":7}");
    TEST_ASSERT(client.write_stream(control, ping.data(), ping.size()));
    pump(client, client_fd);

    Event pong_event;
    TEST_ASSERT(wait_event(client, client_fd, EventType::StreamData, control, 3000UL, &pong_event));
    TEST_ASSERT(client.consume_stream(control, pong_event.data.size()));

    MessageKind pong_kind = MessageKind::Error;
    std::vector<std::uint8_t> pong_body;
    TEST_ASSERT(
        remote_exec::mux::decode_envelope(pong_event.data, &pong_kind, &pong_body, &consumed)
    );
    TEST_ASSERT(pong_kind == MessageKind::Pong);
    Json pong = Json::parse(bytes_string(pong_body), nullptr, false);
    TEST_ASSERT(!pong.is_discarded());
    TEST_ASSERT(pong.value("sequence", 0UL) == 7UL);

    std::uint32_t target_stream = 0U;
    TEST_ASSERT(client.open_stream(&target_stream));
    pump(client, client_fd);
    const std::vector<std::uint8_t> target_request =
        request_frame(MessageKind::TargetInfoRequest, "null");
    TEST_ASSERT(client.write_stream(target_stream, target_request.data(), target_request.size()));
    pump(client, client_fd);

    Event target_event;
    TEST_ASSERT(
        wait_event(client, client_fd, EventType::StreamData, target_stream, 3000UL, &target_event)
    );
    TEST_ASSERT(client.consume_stream(target_stream, target_event.data.size()));

    MessageKind target_kind = MessageKind::Error;
    std::vector<std::uint8_t> target_body;
    TEST_ASSERT(
        remote_exec::mux::decode_envelope(target_event.data, &target_kind, &target_body, &consumed)
    );
    TEST_ASSERT(target_kind == MessageKind::TargetInfoResponse);
    Json target = Json::parse(bytes_string(target_body), nullptr, false);
    TEST_ASSERT(!target.is_discarded());
    TEST_ASSERT(target.value("target", std::string()) == "cpp-mux-test");
    TEST_ASSERT(target.value("daemon_instance_id", std::string()) == "cpp-mux-instance");

    std::uint32_t bad_stream = 0U;
    TEST_ASSERT(client.open_stream(&bad_stream));
    pump(client, client_fd);
    const std::vector<std::uint8_t> invalid_frame(1U, 0x00U);
    TEST_ASSERT(client.write_stream(bad_stream, invalid_frame.data(), invalid_frame.size()));
    pump(client, client_fd);

    Event error_event;
    TEST_ASSERT(
        wait_event(client, client_fd, EventType::StreamData, bad_stream, 3000UL, &error_event)
    );
    TEST_ASSERT(client.consume_stream(bad_stream, error_event.data.size()));

    MessageKind error_kind = MessageKind::Hello;
    std::vector<std::uint8_t> error_body;
    TEST_ASSERT(
        remote_exec::mux::decode_envelope(error_event.data, &error_kind, &error_body, &consumed)
    );
    TEST_ASSERT(error_kind == MessageKind::Error);
    Json error = Json::parse(bytes_string(error_body), nullptr, false);
    TEST_ASSERT(!error.is_discarded());
    TEST_ASSERT(error.value("kind", std::string()) == "invalid_input");
    TEST_ASSERT(error.value("code", std::string()) == "bad_request");

    loop.post([&service, &loop]() {
        service.close_all();
        loop.stop();
    });
    loop_thread.join();
    ::close(client_fd);
}

} // namespace

#endif

int main() {
#ifndef _WIN32
    test_handshake_control_and_target_info();
#endif
    return 0;
}

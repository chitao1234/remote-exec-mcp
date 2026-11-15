#include "mux/mux_ownership.h"
#include "test_assert.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <future>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#include "core/blocking_pool.h"
#include "core/event_loop.h"
#include "core/json_value.h"
#include "core/stream.h"
#include "exec/exec_service.h"
#include "exec/transcript_store.h"
#include "generated/wire_codecs.h"
#include "mux/envelope.h"
#include "mux/mux_forward.h"
#include "mux/mux_service.h"
#include "mux/yamux.h"
#include "platform/platform.h"
#include "platform/socket.h"
#include "rpc/mux_rpc.h"
#include "runtime/app_state.h"
#include "runtime/route_context.h"
#include "test_commands.h"
#include "test_filesystem.h"

#ifndef _WIN32

namespace {

using remote_exec::contract::MessageKind;
using remote_exec::mux::Connection;
using remote_exec::mux::Event;
using remote_exec::mux::EventType;
using remote_exec::mux::Mode;

thread_local std::deque<Event> pending_events;

void reset_pending_events() {
    pending_events.clear();
}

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
        for (std::deque<Event>::iterator it = pending_events.begin(); it != pending_events.end();
             ++it) {
            if (it->type == type && it->stream_id == stream_id) {
                *result = *it;
                pending_events.erase(it);
                return true;
            }
        }
        std::vector<Event> events = client.take_events();
        if (!events.empty()) {
            for (std::size_t index = 0U; index < events.size(); ++index) {
                pending_events.push_back(events[index]);
            }
            continue;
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

bool read_one(
    Connection& client,
    int fd,
    std::uint32_t stream_id,
    MessageKind* kind,
    std::vector<std::uint8_t>* body
);

void send_json(
    Connection& client,
    int fd,
    std::uint32_t stream_id,
    MessageKind kind,
    const std::string& body
);

void test_handshake_control_and_target_info() {
    const test_fs::path root = test_fs::unique_test_root("cpp-mux-file-rpc");
    test_fs::create_directories(root);
    DaemonConfig config;
    config.default_workdir = root.string();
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
    MuxRpc mux_rpc(config, metadata, sandbox);

    EventLoop loop;
    TEST_ASSERT(loop.valid());

    std::vector<EventLoop*> loops;
    loops.push_back(&loop);
    BlockingPool pool(4U, 64U);
    MuxService service(
        config,
        metadata,
        nullptr,
        &pool,
        loops,
        std::function<void(std::size_t)>(),
        std::shared_ptr<TranscriptStore>(),
        &mux_rpc
    );

    int fds[2];
    TEST_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    TEST_ASSERT(socket_set_nonblocking(fds[0], true));

    std::shared_ptr<Stream> server_stream = make_socket_stream(UniqueSocket(fds[0]));
    service.adopt(1U, 0U, server_stream, std::string());

    std::thread loop_thread([&loop]() { loop.run(); });
    const int client_fd = fds[1];

    Connection client(Mode::Client);
    reset_pending_events();

    std::uint32_t control = 0U;
    TEST_ASSERT(client.open_stream(&control));
    pump(client, client_fd);

    const std::vector<std::uint8_t> hello = request_frame(
        MessageKind::Hello,
        "{\"protocol_version\":3,\"broker_id\":\"test-broker\",\"capabilities\":[\"mux\"]}"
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
    TEST_ASSERT(welcome.value("protocol_version", 0UL) == 3UL);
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

    std::uint32_t write_stream = 0U;
    TEST_ASSERT(client.open_stream(&write_stream));
    pump(client, client_fd);
    send_json(
        client,
        client_fd,
        write_stream,
        MessageKind::FileWriteRequest,
        "{\"path\":\"mux-file.txt\",\"content\":\"alpha\\nbeta\\n\","
        "\"max_bytes\":1024}"
    );
    MessageKind write_kind = MessageKind::Error;
    std::vector<std::uint8_t> write_body;
    TEST_ASSERT(read_one(client, client_fd, write_stream, &write_kind, &write_body));
    TEST_ASSERT(write_kind == MessageKind::FileWriteResponse);
    Json write = Json::parse(bytes_string(write_body), nullptr, false);
    TEST_ASSERT(!write.is_discarded());
    TEST_ASSERT(write.value("line_count", 0UL) == 2UL);

    std::uint32_t read_stream = 0U;
    TEST_ASSERT(client.open_stream(&read_stream));
    pump(client, client_fd);
    send_json(
        client,
        client_fd,
        read_stream,
        MessageKind::FileReadRequest,
        "{\"path\":\"mux-file.txt\",\"limit\":10,\"max_bytes\":1024}"
    );
    MessageKind read_kind = MessageKind::Error;
    std::vector<std::uint8_t> read_body;
    TEST_ASSERT(read_one(client, client_fd, read_stream, &read_kind, &read_body));
    TEST_ASSERT(read_kind == MessageKind::FileReadResponse);
    Json read = Json::parse(bytes_string(read_body), nullptr, false);
    TEST_ASSERT(!read.is_discarded());
    TEST_ASSERT(read.value("output", std::string()).find("alpha") != std::string::npos);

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

bool read_one(
    Connection& client,
    int fd,
    std::uint32_t stream_id,
    MessageKind* kind,
    std::vector<std::uint8_t>* body
) {
    Event event;
    if (!wait_event(client, fd, EventType::StreamData, stream_id, 3000UL, &event)) {
        return false;
    }
    TEST_ASSERT(client.consume_stream(stream_id, event.data.size()));
    std::size_t consumed = 0U;
    return remote_exec::mux::decode_envelope(event.data, kind, body, &consumed)
           && consumed == event.data.size();
}

bool read_buffered(
    Connection& client,
    int fd,
    std::uint32_t stream_id,
    std::vector<std::uint8_t>* pending,
    MessageKind* kind,
    std::vector<std::uint8_t>* body
) {
    for (;;) {
        for (std::deque<Event>::iterator it = pending_events.begin(); it != pending_events.end();) {
            if (it->type == EventType::StreamData && it->stream_id == stream_id) {
                (void)client.consume_stream(stream_id, it->data.size());
                pending->insert(pending->end(), it->data.begin(), it->data.end());
                it = pending_events.erase(it);
            } else {
                ++it;
            }
        }
        std::size_t consumed = 0U;
        const remote_exec::mux::EnvelopeStatus status =
            remote_exec::mux::decode_envelope_status(*pending, kind, body, &consumed);
        if (status == remote_exec::mux::EnvelopeStatus::Ok) {
            pending->erase(
                pending->begin(),
                pending->begin() + static_cast<std::ptrdiff_t>(consumed)
            );
            return true;
        }
        if (status == remote_exec::mux::EnvelopeStatus::Invalid) {
            return false;
        }
        const int ready = wait_socket_readable(fd, 50);
        if (ready > 0) {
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
        std::vector<Event> events = client.take_events();
        for (std::size_t i = 0U; i < events.size(); ++i) {
            if (events[i].type == EventType::StreamData && events[i].stream_id == stream_id) {
                (void)client.consume_stream(stream_id, events[i].data.size());
                pending->insert(pending->end(), events[i].data.begin(), events[i].data.end());
            } else {
                pending_events.push_back(events[i]);
            }
        }
    }
}

void send_json(
    Connection& client,
    int fd,
    std::uint32_t stream_id,
    MessageKind kind,
    const std::string& body
) {
    const std::vector<std::uint8_t> frame = request_frame(kind, body);
    TEST_ASSERT(client.write_stream(stream_id, frame.data(), frame.size()));
    pump(client, fd);
}

std::string read_text_file(const test_fs::path& path) {
    std::ifstream input(path.string().c_str(), std::ios::binary);
    TEST_ASSERT(static_cast<bool>(input));
    std::string text((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    return text;
}

void test_transcript_sink_over_mux() {
    const test_fs::path root = test_fs::unique_test_root("cpp-transcript-sink");
    test_fs::create_directory_if_missing(root.string());
    TranscriptStore::Config store_config;
    store_config.dir = root.string();
    std::shared_ptr<TranscriptStore> store(new TranscriptStore(store_config));

    DaemonConfig config;
    config.target = "cpp-sink";
    config.daemon_id = "cpp-sink-daemon";
    config.max_open_sessions = 4UL;
    config.allow_exec = false;
    config.allow_apply_patch = false;

    AppMetadata metadata;
    metadata.daemon_instance_id = "cpp-sink-instance";
    metadata.hostname = "cpp-sink-host";
    metadata.capabilities = DaemonCapabilities();
    metadata.capabilities.supports_pty = false;

    AppSandboxState sandbox;
    MuxRpc mux_rpc(config, metadata, sandbox);

    EventLoop loop;
    TEST_ASSERT(loop.valid());
    std::vector<EventLoop*> loops;
    loops.push_back(&loop);
    BlockingPool pool(4U, 64U);
    MuxService service(
        config,
        metadata,
        nullptr,
        &pool,
        loops,
        std::function<void(std::size_t)>(),
        store,
        &mux_rpc
    );

    int fds[2];
    TEST_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    TEST_ASSERT(socket_set_nonblocking(fds[0], true));
    std::shared_ptr<Stream> server_stream = make_socket_stream(UniqueSocket(fds[0]));
    service.adopt(1U, 0U, server_stream, std::string());

    std::thread loop_thread([&loop]() { loop.run(); });
    const int client_fd = fds[1];

    Connection client(Mode::Client);
    reset_pending_events();
    std::uint32_t control = 0U;
    TEST_ASSERT(client.open_stream(&control));
    pump(client, client_fd);
    send_json(
        client,
        client_fd,
        control,
        MessageKind::Hello,
        "{\"protocol_version\":3,\"broker_id\":\"test-broker\",\"capabilities\":[\"mux\"]}"
    );
    MessageKind welcome_kind = MessageKind::Error;
    std::vector<std::uint8_t> welcome_body;
    TEST_ASSERT(read_one(client, client_fd, control, &welcome_kind, &welcome_body));
    TEST_ASSERT(welcome_kind == MessageKind::Welcome);
    const Json welcome = Json::parse(bytes_string(welcome_body), nullptr, false);
    TEST_ASSERT(!welcome.is_discarded());
    bool has_sink = false;
    const Json& capabilities = welcome["capabilities"];
    if (capabilities.is_array()) {
        for (std::size_t i = 0U; i < capabilities.size(); ++i) {
            if (capabilities[i].is_string()
                && capabilities[i].get<std::string>() == "transcript_sink") {
                has_sink = true;
            }
        }
    }
    TEST_ASSERT(has_sink);

    std::uint32_t sink = 0U;
    TEST_ASSERT(client.open_stream(&sink));
    pump(client, client_fd);
    send_json(
        client,
        client_fd,
        sink,
        MessageKind::TranscriptOpen,
        "{\"public_session_id\":\"sess_cpp_sink\"}"
    );

    MessageKind kind = MessageKind::Error;
    std::vector<std::uint8_t> body;
    std::vector<std::uint8_t> pending;
    TEST_ASSERT(read_buffered(client, client_fd, sink, &pending, &kind, &body));
    if (kind == MessageKind::Error) {
        const Json error = Json::parse(bytes_string(body), nullptr, false);
        TEST_FAIL_MESSAGE(error.dump());
    }
    TEST_ASSERT(kind == MessageKind::TranscriptOpenResult);
    const Json opened = Json::parse(bytes_string(body), nullptr, false);
    TEST_ASSERT(!opened.is_discarded());
    const std::string transcript_path = opened.value("path", std::string());
    TEST_ASSERT(!transcript_path.empty());
    TEST_ASSERT(opened.value("received_offset", 1UL) == 0UL);

    send_json(
        client,
        client_fd,
        sink,
        MessageKind::TranscriptAppendHeader,
        "{\"from_offset\":0,\"length\":5}"
    );
    const std::vector<std::uint8_t> hello = string_bytes("hello");
    const std::vector<std::uint8_t> hello_frame =
        remote_exec::mux::encode_envelope(MessageKind::RawData, hello);
    TEST_ASSERT(client.write_stream(sink, hello_frame.data(), hello_frame.size()));
    pump(client, client_fd);
    TEST_ASSERT(read_buffered(client, client_fd, sink, &pending, &kind, &body));
    TEST_ASSERT(kind == MessageKind::TranscriptAck);
    Json ack = Json::parse(bytes_string(body), nullptr, false);
    TEST_ASSERT(ack.value("through_offset", 0UL) == 5UL);

    send_json(
        client,
        client_fd,
        sink,
        MessageKind::TranscriptRead,
        "{\"from_offset\":0,\"max_bytes\":64}"
    );
    TEST_ASSERT(read_buffered(client, client_fd, sink, &pending, &kind, &body));
    TEST_ASSERT(kind == MessageKind::TranscriptReadResult);
    Json read = Json::parse(bytes_string(body), nullptr, false);
    TEST_ASSERT(read.value("from_offset", 1UL) == 0UL);
    TEST_ASSERT(read.value("length", 0UL) == 5UL);
    TEST_ASSERT(read.value("total_bytes", 0UL) == 5UL);
    TEST_ASSERT(read_buffered(client, client_fd, sink, &pending, &kind, &body));
    TEST_ASSERT(kind == MessageKind::RawData);
    TEST_ASSERT(bytes_string(body) == "hello");

    send_json(
        client,
        client_fd,
        sink,
        MessageKind::TranscriptClose,
        "{\"total_bytes\":5,\"exit\":{\"code\":0,\"wall_time_ms\":1},"
        "\"terminal_reason\":\"exited\"}"
    );
    Event closed;
    TEST_ASSERT(wait_event(client, client_fd, EventType::StreamClosed, sink, 3000UL, &closed));

    TEST_ASSERT(read_text_file(test_fs::path(transcript_path)) == "hello");

    loop.post([&service, &loop]() {
        service.close_all();
        loop.stop();
    });
    loop_thread.join();
    ::close(client_fd);
}

void test_transcript_rotation_releases_quota_over_mux() {
    const test_fs::path root = test_fs::unique_test_root("cpp-transcript-rotation");
    test_fs::create_directory_if_missing(root.string());
    TranscriptStore::Config store_config;
    store_config.dir = root.string();
    store_config.per_session_bytes = 4U;
    std::shared_ptr<TranscriptStore> store(new TranscriptStore(store_config));

    DaemonConfig config;
    config.target = "cpp-rotation";
    config.daemon_id = "cpp-rotation-daemon";
    config.max_open_sessions = 4UL;
    config.max_transcript_bytes_per_broker = 4UL;
    config.allow_exec = false;
    config.allow_apply_patch = false;

    AppMetadata metadata;
    metadata.daemon_instance_id = "cpp-rotation-instance";
    metadata.hostname = "cpp-rotation-host";
    metadata.capabilities = DaemonCapabilities();

    AppSandboxState sandbox;
    MuxRpc mux_rpc(config, metadata, sandbox);
    EventLoop loop;
    TEST_ASSERT(loop.valid());
    std::vector<EventLoop*> loops;
    loops.push_back(&loop);
    BlockingPool pool(2U, 16U);
    MuxService service(
        config,
        metadata,
        nullptr,
        &pool,
        loops,
        std::function<void(std::size_t)>(),
        store,
        &mux_rpc
    );

    int fds[2];
    TEST_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    TEST_ASSERT(socket_set_nonblocking(fds[0], true));
    service.adopt(1U, 0U, make_socket_stream(UniqueSocket(fds[0])), std::string());
    std::thread loop_thread([&loop]() { loop.run(); });
    const int client_fd = fds[1];

    Connection client(Mode::Client);
    reset_pending_events();
    std::uint32_t control = 0U;
    TEST_ASSERT(client.open_stream(&control));
    pump(client, client_fd);
    send_json(
        client,
        client_fd,
        control,
        MessageKind::Hello,
        "{\"protocol_version\":3,\"broker_id\":\"broker-a\",\"capabilities\":[\"mux\"]}"
    );
    MessageKind kind = MessageKind::Error;
    std::vector<std::uint8_t> body;
    TEST_ASSERT(read_one(client, client_fd, control, &kind, &body));
    TEST_ASSERT(kind == MessageKind::Welcome);

    std::uint32_t sink = 0U;
    TEST_ASSERT(client.open_stream(&sink));
    pump(client, client_fd);
    send_json(
        client,
        client_fd,
        sink,
        MessageKind::TranscriptOpen,
        "{\"public_session_id\":\"sess_cpp_rotation\"}"
    );
    std::vector<std::uint8_t> pending;
    TEST_ASSERT(read_buffered(client, client_fd, sink, &pending, &kind, &body));
    TEST_ASSERT(kind == MessageKind::TranscriptOpenResult);
    const Json opened = Json::parse(bytes_string(body), nullptr, false);
    const std::string transcript_path = opened.value("path", std::string());
    TEST_ASSERT(!transcript_path.empty());

    send_json(
        client,
        client_fd,
        sink,
        MessageKind::TranscriptAppendHeader,
        "{\"from_offset\":0,\"length\":4}"
    );
    const std::vector<std::uint8_t> first = string_bytes("aaaa");
    const std::vector<std::uint8_t> first_frame =
        remote_exec::mux::encode_envelope(MessageKind::RawData, first);
    TEST_ASSERT(client.write_stream(sink, first_frame.data(), first_frame.size()));
    pump(client, client_fd);
    TEST_ASSERT(read_buffered(client, client_fd, sink, &pending, &kind, &body));
    TEST_ASSERT(kind == MessageKind::TranscriptAck);
    Json ack = Json::parse(bytes_string(body), nullptr, false);
    TEST_ASSERT(ack.value("through_offset", 0UL) == 4UL);

    send_json(
        client,
        client_fd,
        sink,
        MessageKind::TranscriptAppendHeader,
        "{\"from_offset\":4,\"length\":4}"
    );
    const std::vector<std::uint8_t> second = string_bytes("bbbb");
    const std::vector<std::uint8_t> second_frame =
        remote_exec::mux::encode_envelope(MessageKind::RawData, second);
    TEST_ASSERT(client.write_stream(sink, second_frame.data(), second_frame.size()));
    pump(client, client_fd);
    TEST_ASSERT(read_buffered(client, client_fd, sink, &pending, &kind, &body));
    TEST_ASSERT(kind == MessageKind::TranscriptAck);
    ack = Json::parse(bytes_string(body), nullptr, false);
    TEST_ASSERT(ack.value("through_offset", 0UL) == 8UL);

    send_json(
        client,
        client_fd,
        sink,
        MessageKind::TranscriptRead,
        "{\"from_offset\":0,\"max_bytes\":64}"
    );
    TEST_ASSERT(read_buffered(client, client_fd, sink, &pending, &kind, &body));
    TEST_ASSERT(kind == MessageKind::TranscriptReadResult);
    const Json read = Json::parse(bytes_string(body), nullptr, false);
    TEST_ASSERT(read.value("from_offset", 0UL) == 4UL);
    TEST_ASSERT(read.value("length", 0UL) == 4UL);
    TEST_ASSERT(read.value("total_bytes", 0UL) == 8UL);
    TEST_ASSERT(read_buffered(client, client_fd, sink, &pending, &kind, &body));
    TEST_ASSERT(kind == MessageKind::RawData);
    TEST_ASSERT(bytes_string(body) == "bbbb");

    send_json(
        client,
        client_fd,
        sink,
        MessageKind::TranscriptClose,
        "{\"total_bytes\":8,\"exit\":{\"code\":0,\"wall_time_ms\":1},"
        "\"terminal_reason\":\"exited\"}"
    );
    Event closed;
    TEST_ASSERT(wait_event(client, client_fd, EventType::StreamClosed, sink, 3000UL, &closed));
    TEST_ASSERT(read_text_file(test_fs::path(transcript_path)) == "bbbb");

    loop.post([&service, &loop]() {
        service.close_all();
        loop.stop();
    });
    loop_thread.join();
    ::close(client_fd);

    TranscriptStore reloaded(store_config);
    TranscriptOpenResult reopened;
    std::string reopen_error;
    TEST_ASSERT(reloaded.open_session("sess_cpp_rotation", "exited", &reopened, &reopen_error));
    TEST_ASSERT(reopened.earliest_offset == 4UL);
    TEST_ASSERT(reopened.total_bytes == 8UL);

    test_fs::remove_all(root);
}

void test_transfer_roundtrip_over_mux() {
    const test_fs::path root = test_fs::unique_test_root("cpp-mux-transfer");
    test_fs::create_directories(root);
    const test_fs::path source = root / "source";
    test_fs::create_directories(source);
    test_fs::create_directories(source / "sub");
    test_fs::write_file_bytes(source / "a.txt", "hello");
    test_fs::write_file_bytes(source / "sub" / "b.txt", "world");
    const test_fs::path destination = root / "destination";
    test_fs::create_directories(destination);

    DaemonConfig config;
    config.target = "cpp-mux-transfer";
    config.daemon_id = "cpp-mux-transfer-daemon";
    config.default_workdir = root.string();
    config.allow_exec = false;
    config.allow_apply_patch = false;

    AppMetadata metadata;
    metadata.daemon_instance_id = "cpp-mux-transfer-instance";
    metadata.hostname = "cpp-mux-transfer-host";
    metadata.capabilities = DaemonCapabilities();
    metadata.capabilities.supports_pty = false;

    AppSandboxState sandbox;
    MuxRpc mux_rpc(config, metadata, sandbox);

    EventLoop loop;
    TEST_ASSERT(loop.valid());
    std::vector<EventLoop*> loops;
    loops.push_back(&loop);
    BlockingPool pool(4U, 64U);
    MuxService service(
        config,
        metadata,
        nullptr,
        &pool,
        loops,
        std::function<void(std::size_t)>(),
        std::shared_ptr<TranscriptStore>(),
        &mux_rpc
    );

    int fds[2];
    TEST_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    TEST_ASSERT(socket_set_nonblocking(fds[0], true));
    std::shared_ptr<Stream> server_stream = make_socket_stream(UniqueSocket(fds[0]));
    service.adopt(1U, 0U, server_stream, std::string());

    std::thread loop_thread([&loop]() { loop.run(); });
    const int client_fd = fds[1];

    Connection client(Mode::Client);
    reset_pending_events();
    std::uint32_t control = 0U;
    TEST_ASSERT(client.open_stream(&control));
    pump(client, client_fd);
    send_json(
        client,
        client_fd,
        control,
        MessageKind::Hello,
        "{\"protocol_version\":3,\"broker_id\":\"transfer-broker\",\"capabilities\":[\"mux\"]}"
    );
    MessageKind welcome_kind = MessageKind::Error;
    std::vector<std::uint8_t> welcome_body;
    TEST_ASSERT(read_one(client, client_fd, control, &welcome_kind, &welcome_body));
    TEST_ASSERT(welcome_kind == MessageKind::Welcome);

    remote_exec::wire::ExportOpen export_open;
    export_open.transfer_id = "transfer-1";
    export_open.sources.push_back(source.string());
    export_open.symlink_mode = remote_exec::wire::TransferSymlinkMode::Preserve;
    export_open.compression = remote_exec::wire::TransferCompression::None;

    std::uint32_t export_stream = 0U;
    TEST_ASSERT(client.open_stream(&export_stream));
    pump(client, client_fd);
    send_json(
        client,
        client_fd,
        export_stream,
        MessageKind::ExportOpen,
        remote_exec::wire::encode(export_open).dump()
    );

    std::vector<std::uint8_t> pending;
    MessageKind kind = MessageKind::Error;
    std::vector<std::uint8_t> body;
    TEST_ASSERT(read_buffered(client, client_fd, export_stream, &pending, &kind, &body));
    TEST_ASSERT(kind == MessageKind::Roots);
    remote_exec::wire::Roots roots;
    std::string decode_error;
    TEST_ASSERT(
        remote_exec::wire::decode(
            Json::parse(bytes_string(body), nullptr, false),
            &roots,
            &decode_error
        )
    );
    TEST_ASSERT(roots.roots.size() == 1U);

    remote_exec::wire::TransferAccept accept;
    accept.compression = remote_exec::wire::TransferCompression::None;
    accept.destination_mode = remote_exec::wire::TransferMode::Exact;
    for (std::size_t i = 0; i < roots.roots.size(); ++i) {
        accept.root_plan.push_back(roots.roots[i].name);
    }
    send_json(
        client,
        client_fd,
        export_stream,
        MessageKind::TransferAccept,
        remote_exec::wire::encode(accept).dump()
    );

    std::vector<std::pair<MessageKind, std::vector<std::uint8_t>>> exported_frames;
    bool export_complete = false;
    for (int frame_index = 0; frame_index < 100 && !export_complete; ++frame_index) {
        TEST_ASSERT(read_buffered(client, client_fd, export_stream, &pending, &kind, &body));
        if (kind == MessageKind::TransferComplete) {
            export_complete = true;
        } else {
            exported_frames.push_back(std::make_pair(kind, body));
        }
    }
    TEST_ASSERT(export_complete);
    TEST_ASSERT(!exported_frames.empty());

    remote_exec::wire::ImportOpen import_open;
    import_open.transfer_id = "transfer-1";
    import_open.destination = destination.string();
    import_open.mode = remote_exec::wire::TransferMode::IntoDirectory;
    import_open.overwrite = remote_exec::wire::TransferOverwrite::Merge;
    import_open.create_parent = true;
    import_open.source_endpoint_id = roots.source_endpoint_id;
    import_open.compression = remote_exec::wire::TransferCompression::None;
    remote_exec::wire::Root root_entry;
    root_entry.name = "source";
    root_entry.kind = remote_exec::wire::RootKind::Directory;
    import_open.roots.push_back(root_entry);

    std::uint32_t import_stream = 0U;
    TEST_ASSERT(client.open_stream(&import_stream));
    pump(client, client_fd);
    send_json(
        client,
        client_fd,
        import_stream,
        MessageKind::ImportOpen,
        remote_exec::wire::encode(import_open).dump()
    );
    TEST_ASSERT(read_buffered(client, client_fd, import_stream, &pending, &kind, &body));
    TEST_ASSERT(kind == MessageKind::TransferAccept);

    for (std::size_t i = 0; i < exported_frames.size(); ++i) {
        const std::vector<std::uint8_t> frame =
            remote_exec::mux::encode_envelope(exported_frames[i].first, exported_frames[i].second);
        TEST_ASSERT(client.write_stream(import_stream, frame.data(), frame.size()));
        pump(client, client_fd);
    }
    send_json(
        client,
        client_fd,
        import_stream,
        MessageKind::TransferComplete,
        remote_exec::wire::encode(remote_exec::wire::TransferComplete()).dump()
    );

    bool import_complete = false;
    for (int frame_index = 0; frame_index < 100 && !import_complete; ++frame_index) {
        TEST_ASSERT(read_buffered(client, client_fd, import_stream, &pending, &kind, &body));
        if (kind == MessageKind::TransferComplete) {
            import_complete = true;
        }
    }
    TEST_ASSERT(import_complete);
    TEST_ASSERT(read_text_file(destination / "source" / "a.txt") == "hello");
    TEST_ASSERT(read_text_file(destination / "source" / "sub" / "b.txt") == "world");

    loop.post([&service, &loop]() {
        service.close_all();
        loop.stop();
    });
    loop_thread.join();
    ::close(client_fd);
    test_fs::remove_all(root);
}

void test_exec_rpc_over_mux() {
    const test_fs::path root = test_fs::unique_test_root("cpp-mux-exec");
    test_fs::create_directory_if_missing(root.string());

    DaemonConfig config;
    config.target = "cpp-mux-exec";
    config.daemon_id = "cpp-mux-exec-daemon";
    config.default_workdir = root.string();
    config.max_open_sessions = 4UL;
    config.allow_exec = true;
    config.allow_apply_patch = false;
    config.exec_replay.dir = (root / "exec-replay").string();

    AppMetadata metadata;
    metadata.daemon_instance_id = "cpp-mux-exec-instance";
    metadata.hostname = "cpp-mux-exec-host";
    metadata.default_shell = "/bin/sh";
    metadata.capabilities = DaemonCapabilities();
    metadata.capabilities.supports_pty = true;

    AppSandboxState sandbox;
    MuxRpc mux_rpc(config, metadata, sandbox);

    EventLoop loop;
    TEST_ASSERT(loop.valid());
    std::vector<EventLoop*> loops;
    loops.push_back(&loop);

    BlockingPool pool(1U, 8U);
    PathResolutionContext paths(
        config.default_workdir,
        config.windows_posix_root,
        sandbox.active()
    );
    ExecRequestContext exec_context(paths, metadata.capabilities, metadata.default_shell, true);
    ExecService exec(
        exec_context,
        config.target,
        metadata.daemon_instance_id,
        config.yield_time,
        config.stdin_write_timeout_ms,
        config.max_open_sessions,
        config.allow_exec,
        &loop,
        &pool,
        config.exec_replay,
        config.daemon_id
    );

    MuxService service(
        config,
        metadata,
        &exec,
        &pool,
        loops,
        std::function<void(std::size_t)>(),
        std::shared_ptr<TranscriptStore>(),
        &mux_rpc
    );

    int fds[2];
    TEST_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    TEST_ASSERT(socket_set_nonblocking(fds[0], true));
    std::shared_ptr<Stream> server_stream = make_socket_stream(UniqueSocket(fds[0]));
    service.adopt(1U, 0U, server_stream, std::string());

    std::atomic<bool> ticking(true);
    std::function<void()> tick_fn;
    tick_fn = [&loop, &exec, &ticking, &tick_fn]() {
        if (!ticking.load()) {
            return;
        }
        exec.tick();
        loop.add_timer(platform::monotonic_ms() + 10U, tick_fn);
    };
    loop.post([&tick_fn]() { tick_fn(); });

    std::thread loop_thread([&loop]() { loop.run(); });
    const int client_fd = fds[1];

    Connection client(Mode::Client);
    reset_pending_events();
    std::uint32_t control = 0U;
    TEST_ASSERT(client.open_stream(&control));
    pump(client, client_fd);
    const std::vector<std::uint8_t> hello = request_frame(
        MessageKind::Hello,
        "{\"protocol_version\":3,\"broker_id\":\"test-broker\",\"capabilities\":[\"mux\"]}"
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
    std::size_t welcome_consumed = 0U;
    TEST_ASSERT(
        remote_exec::mux::decode_envelope(
            welcome_event.data,
            &welcome_kind,
            &welcome_body,
            &welcome_consumed
        )
    );
    TEST_ASSERT(welcome_kind == MessageKind::Welcome);

    remote_exec::wire::ExecStartRequest start;
    start.cmd = "printf 'mux-exec-ok\\n'";
    start.tty = false;
    start.yield_time_ms.has = true;
    start.yield_time_ms.value = 5000UL;

    std::uint32_t start_stream = 0U;
    TEST_ASSERT(client.open_stream(&start_stream));
    pump(client, client_fd);
    send_json(
        client,
        client_fd,
        start_stream,
        MessageKind::ExecStartRequest,
        remote_exec::wire::encode(start).dump()
    );

    MessageKind kind = MessageKind::Error;
    std::vector<std::uint8_t> body;
    TEST_ASSERT(read_one(client, client_fd, start_stream, &kind, &body));
    TEST_ASSERT(kind == MessageKind::ExecStartResponse);
    remote_exec::wire::ExecResponseEnvelope envelope;
    std::string decode_error;
    TEST_ASSERT(
        remote_exec::wire::decode(
            Json::parse(bytes_string(body), nullptr, false),
            &envelope,
            &decode_error
        )
    );
    TEST_ASSERT(!envelope.output.running);
    TEST_ASSERT(envelope.output.exit_code.has);
    TEST_ASSERT(envelope.output.exit_code.value == 0);
    TEST_ASSERT(envelope.output.output.find("mux-exec-ok") != std::string::npos);

    start.cmd = test_commands::echo_after_delay(root, "mux-exec-done", 800UL);
    start.yield_time_ms.value = 100UL;
    std::uint32_t background_stream = 0U;
    TEST_ASSERT(client.open_stream(&background_stream));
    pump(client, client_fd);
    send_json(
        client,
        client_fd,
        background_stream,
        MessageKind::ExecStartRequest,
        remote_exec::wire::encode(start).dump()
    );
    TEST_ASSERT(read_one(client, client_fd, background_stream, &kind, &body));
    TEST_ASSERT(kind == MessageKind::ExecStartResponse);
    TEST_ASSERT(
        remote_exec::wire::decode(
            Json::parse(bytes_string(body), nullptr, false),
            &envelope,
            &decode_error
        )
    );
    TEST_ASSERT(envelope.output.running);
    TEST_ASSERT(envelope.daemon_session_id.has);
    TEST_ASSERT(!envelope.daemon_session_id.value.empty());
    const std::string session_id = envelope.daemon_session_id.value;

    remote_exec::wire::ExecWriteRequest write;
    write.daemon_session_id = session_id;
    write.chars = "";
    write.yield_time_ms.has = true;
    write.yield_time_ms.value = 5000UL;

    std::uint32_t poll_stream = 0U;
    TEST_ASSERT(client.open_stream(&poll_stream));
    pump(client, client_fd);
    send_json(
        client,
        client_fd,
        poll_stream,
        MessageKind::ExecWriteRequest,
        remote_exec::wire::encode(write).dump()
    );
    TEST_ASSERT(read_one(client, client_fd, poll_stream, &kind, &body));
    TEST_ASSERT(kind == MessageKind::ExecWriteResponse);
    TEST_ASSERT(
        remote_exec::wire::decode(
            Json::parse(bytes_string(body), nullptr, false),
            &envelope,
            &decode_error
        )
    );
    TEST_ASSERT(!envelope.output.running);
    TEST_ASSERT(envelope.output.exit_code.has);
    TEST_ASSERT(envelope.output.exit_code.value == 0);
    TEST_ASSERT(envelope.output.output.find("mux-exec-done") != std::string::npos);

    std::uint32_t attach_stream = 0U;
    TEST_ASSERT(client.open_stream(&attach_stream));
    pump(client, client_fd);
    send_json(
        client,
        client_fd,
        attach_stream,
        MessageKind::ExecAttach,
        "{\"daemon_session_id\":\"" + session_id + "\",\"from_offset\":0}"
    );
    std::vector<std::uint8_t> pending_attach;
    std::uint64_t total_bytes = 0U;
    bool saw_exit = false;
    while (!saw_exit) {
        TEST_ASSERT(read_buffered(client, client_fd, attach_stream, &pending_attach, &kind, &body));
        if (kind == MessageKind::ReplayInfo) {
            const Json replay = Json::parse(bytes_string(body), nullptr, false);
            TEST_ASSERT(!replay.is_discarded());
            total_bytes = replay.value("total_bytes", static_cast<std::uint64_t>(0U));
        } else if (kind == MessageKind::ExecExit) {
            saw_exit = true;
        } else {
            if (kind != MessageKind::ExecOutputChunk && kind != MessageKind::ExecGap) {
                TEST_FAIL_MESSAGE(
                    "unexpected attach frame id " + std::to_string(static_cast<unsigned int>(kind))
                    + ": " + bytes_string(body)
                );
            }
        }
    }
    send_json(
        client,
        client_fd,
        attach_stream,
        MessageKind::ExecAck,
        "{\"through_offset\":" + std::to_string(total_bytes) + ",\"terminal\":true}"
    );
    pump(client, client_fd);
    TEST_ASSERT(client.finish_stream(attach_stream));
    pump(client, client_fd);

    const std::uint64_t retirement_deadline = platform::monotonic_ms() + 3000UL;
    bool retired = false;
    while (!retired && platform::monotonic_ms() < retirement_deadline) {
        std::uint32_t retired_stream = 0U;
        TEST_ASSERT(client.open_stream(&retired_stream));
        pump(client, client_fd);
        send_json(
            client,
            client_fd,
            retired_stream,
            MessageKind::ExecAttach,
            "{\"daemon_session_id\":\"" + session_id + "\",\"from_offset\":0}"
        );
        TEST_ASSERT(read_one(client, client_fd, retired_stream, &kind, &body));
        if (kind == MessageKind::Error) {
            Json retired_error = Json::parse(bytes_string(body), nullptr, false);
            retired = retired_error.value("code", std::string()) == "unknown_session";
        } else {
            TEST_ASSERT(client.reset_stream(retired_stream));
            pump(client, client_fd);
            platform::sleep_ms(10UL);
        }
    }
    TEST_ASSERT(retired);

    write.daemon_session_id = "sess_missing";
    write.yield_time_ms.value = 0UL;
    std::uint32_t unknown_stream = 0U;
    TEST_ASSERT(client.open_stream(&unknown_stream));
    pump(client, client_fd);
    send_json(
        client,
        client_fd,
        unknown_stream,
        MessageKind::ExecWriteRequest,
        remote_exec::wire::encode(write).dump()
    );
    TEST_ASSERT(read_one(client, client_fd, unknown_stream, &kind, &body));
    TEST_ASSERT(kind == MessageKind::Error);
    Json unknown = Json::parse(bytes_string(body), nullptr, false);
    TEST_ASSERT(!unknown.is_discarded());
    TEST_ASSERT(unknown.value("kind", std::string()) == "not_found");
    TEST_ASSERT(unknown.value("code", std::string()) == "unknown_session");

    remote_exec::wire::ExecStartRequest tty_start;
    tty_start.cmd = "cat";
    tty_start.tty = true;
    tty_start.yield_time_ms.has = true;
    tty_start.yield_time_ms.value = 50UL;
    std::uint32_t tty_stream = 0U;
    TEST_ASSERT(client.open_stream(&tty_stream));
    pump(client, client_fd);
    send_json(
        client,
        client_fd,
        tty_stream,
        MessageKind::ExecStartRequest,
        remote_exec::wire::encode(tty_start).dump()
    );
    TEST_ASSERT(read_one(client, client_fd, tty_stream, &kind, &body));
    TEST_ASSERT(kind == MessageKind::ExecStartResponse);
    TEST_ASSERT(
        remote_exec::wire::decode(
            Json::parse(bytes_string(body), nullptr, false),
            &envelope,
            &decode_error
        )
    );
    TEST_ASSERT(envelope.output.running);
    TEST_ASSERT(envelope.daemon_session_id.has);

    remote_exec::wire::ExecWriteRequest tty_write;
    tty_write.daemon_session_id = envelope.daemon_session_id.value;
    tty_write.chars = "hello\n";
    tty_write.yield_time_ms.has = true;
    tty_write.yield_time_ms.value = 1000UL;
    tty_write.pty_size.has = true;
    tty_write.pty_size.value.rows = 30U;
    tty_write.pty_size.value.cols = 90U;
    std::uint32_t tty_write_stream = 0U;
    TEST_ASSERT(client.open_stream(&tty_write_stream));
    pump(client, client_fd);
    send_json(
        client,
        client_fd,
        tty_write_stream,
        MessageKind::ExecWriteRequest,
        remote_exec::wire::encode(tty_write).dump()
    );
    TEST_ASSERT(read_one(client, client_fd, tty_write_stream, &kind, &body));
    TEST_ASSERT(kind == MessageKind::ExecWriteResponse);
    TEST_ASSERT(
        remote_exec::wire::decode(
            Json::parse(bytes_string(body), nullptr, false),
            &envelope,
            &decode_error
        )
    );
    TEST_ASSERT(envelope.output.output.find("hello") != std::string::npos);

    remote_exec::wire::ExecStartRequest color_start;
    color_start.cmd = "printf '\\033[31mred\\033[0m\\n'";
    color_start.tty = true;
    color_start.yield_time_ms.has = true;
    color_start.yield_time_ms.value = 5000UL;
    std::uint32_t color_stream = 0U;
    TEST_ASSERT(client.open_stream(&color_stream));
    pump(client, client_fd);
    send_json(
        client,
        client_fd,
        color_stream,
        MessageKind::ExecStartRequest,
        remote_exec::wire::encode(color_start).dump()
    );
    TEST_ASSERT(read_one(client, client_fd, color_stream, &kind, &body));
    TEST_ASSERT(kind == MessageKind::ExecStartResponse);
    TEST_ASSERT(
        remote_exec::wire::decode(
            Json::parse(bytes_string(body), nullptr, false),
            &envelope,
            &decode_error
        )
    );
    TEST_ASSERT(!envelope.output.running);
    TEST_ASSERT(envelope.output.output.find("red") != std::string::npos);
    TEST_ASSERT(envelope.output.output.find('\x1b') == std::string::npos);

    remote_exec::wire::ExecStartRequest terminate_start;
    terminate_start.cmd = "sleep 30";
    terminate_start.tty = false;
    terminate_start.yield_time_ms.has = true;
    terminate_start.yield_time_ms.value = 100UL;
    std::uint32_t terminate_start_stream = 0U;
    TEST_ASSERT(client.open_stream(&terminate_start_stream));
    pump(client, client_fd);
    send_json(
        client,
        client_fd,
        terminate_start_stream,
        MessageKind::ExecStartRequest,
        remote_exec::wire::encode(terminate_start).dump()
    );
    TEST_ASSERT(read_one(client, client_fd, terminate_start_stream, &kind, &body));
    TEST_ASSERT(kind == MessageKind::ExecStartResponse);
    TEST_ASSERT(
        remote_exec::wire::decode(
            Json::parse(bytes_string(body), nullptr, false),
            &envelope,
            &decode_error
        )
    );
    TEST_ASSERT(envelope.output.running);

    remote_exec::wire::ExecTerminateRequest terminate;
    terminate.daemon_session_id = envelope.daemon_session_id.value;
    std::uint32_t terminate_stream = 0U;
    TEST_ASSERT(client.open_stream(&terminate_stream));
    pump(client, client_fd);
    send_json(
        client,
        client_fd,
        terminate_stream,
        MessageKind::ExecTerminateRequest,
        remote_exec::wire::encode(terminate).dump()
    );
    TEST_ASSERT(read_one(client, client_fd, terminate_stream, &kind, &body));
    TEST_ASSERT(kind == MessageKind::ExecTerminateResponse);
    remote_exec::wire::ExecTerminateResponse terminated;
    TEST_ASSERT(
        remote_exec::wire::decode(
            Json::parse(bytes_string(body), nullptr, false),
            &terminated,
            &decode_error
        )
    );
    TEST_ASSERT(terminated.terminated);

    ticking.store(false);
    loop.post([&service, &loop]() {
        service.close_all();
        loop.stop();
    });
    loop_thread.join();
    ::close(client_fd);
}

SOCKET connect_mux_client(const std::string& endpoint) {
    const std::string::size_type colon = endpoint.rfind(':');
    TEST_ASSERT(colon != std::string::npos);
    const std::string host = endpoint.substr(0U, colon);
    const int port = std::atoi(endpoint.substr(colon + 1U).c_str());
    TEST_ASSERT(port > 0);

    const SOCKET fd = create_socket_cloexec(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    TEST_ASSERT(fd != INVALID_SOCKET);
    sockaddr_in address;
    std::memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<unsigned short>(port));
    TEST_ASSERT(inet_pton(AF_INET, host.c_str(), &address.sin_addr) == 1);
    if (connect_socket(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        close_socket(fd);
        TEST_FAIL_MESSAGE("connect to mux server failed");
    }
    return fd;
}

void set_receive_timeout(SOCKET fd, unsigned long timeout_ms) {
    struct timeval timeout;
    timeout.tv_sec = static_cast<time_t>(timeout_ms / 1000UL);
    timeout.tv_usec = static_cast<suseconds_t>((timeout_ms % 1000UL) * 1000UL);
    TEST_ASSERT(
        setsockopt(
            fd,
            SOL_SOCKET,
            SO_RCVTIMEO,
            reinterpret_cast<const char*>(&timeout),
            sizeof(timeout)
        )
        == 0
    );
}

SOCKET connect_endpoint_socket(const std::string& endpoint, int type, int protocol) {
    const std::string::size_type colon = endpoint.rfind(':');
    TEST_ASSERT(colon != std::string::npos);
    const std::string host = endpoint.substr(0U, colon);
    const int port = std::atoi(endpoint.substr(colon + 1U).c_str());
    TEST_ASSERT(port > 0);

    const SOCKET fd = create_socket_cloexec(AF_INET, type, protocol);
    TEST_ASSERT(fd != INVALID_SOCKET);
    sockaddr_in address;
    std::memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<unsigned short>(port));
    TEST_ASSERT(inet_pton(AF_INET, host.c_str(), &address.sin_addr) == 1);
    if (connect_socket(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        close_socket(fd);
        TEST_FAIL_MESSAGE("connect to forwarded endpoint failed");
    }
    return fd;
}

bool next_event(
    Connection& client,
    int fd,
    std::deque<Event>* pending,
    EventType type,
    bool any_stream,
    std::uint32_t stream_id,
    unsigned long timeout_ms,
    Event* result
) {
    const std::uint64_t deadline = platform::monotonic_ms() + timeout_ms;
    for (;;) {
        for (std::deque<Event>::iterator it = pending->begin(); it != pending->end(); ++it) {
            if (it->type == type && (any_stream || it->stream_id == stream_id)) {
                *result = *it;
                pending->erase(it);
                return true;
            }
        }
        const std::vector<std::uint8_t> output = client.take_output();
        if (!output.empty()) {
            write_all(fd, output);
        }
        std::vector<Event> events = client.take_events();
        for (std::size_t index = 0U; index < events.size(); ++index) {
            pending->push_back(events[index]);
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
        char buffer[8192];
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

bool read_envelope_pending(
    Connection& client,
    int fd,
    std::deque<Event>* pending,
    std::uint32_t stream_id,
    MessageKind* kind,
    std::vector<std::uint8_t>* body,
    unsigned long timeout_ms
) {
    Event event;
    if (!next_event(
            client,
            fd,
            pending,
            EventType::StreamData,
            false,
            stream_id,
            timeout_ms,
            &event
        )) {
        return false;
    }
    TEST_ASSERT(client.consume_stream(stream_id, event.data.size()));
    std::size_t consumed = 0U;
    return remote_exec::mux::decode_envelope(event.data, kind, body, &consumed)
           && consumed == event.data.size();
}

bool register_forward(
    Connection& client,
    int fd,
    std::deque<Event>* pending,
    std::uint32_t control,
    const std::string& forward_id,
    remote_exec::wire::ForwardRole role,
    remote_exec::wire::ForwardProtocol protocol,
    const std::string& listen_endpoint,
    const std::string& connect_endpoint,
    std::string* bound_endpoint
) {
    remote_exec::wire::ForwardRegister registration;
    registration.forward_id = forward_id;
    registration.role = role;
    registration.protocol = protocol;
    registration.listen_endpoint = listen_endpoint;
    registration.connect_endpoint = connect_endpoint;
    send_json(
        client,
        fd,
        control,
        MessageKind::ForwardRegister,
        remote_exec::wire::encode(registration).dump()
    );
    MessageKind kind = MessageKind::Error;
    std::vector<std::uint8_t> body;
    if (!read_envelope_pending(client, fd, pending, control, &kind, &body, 5000UL)) {
        return false;
    }
    if (kind != MessageKind::ForwardRegisterAck) {
        return false;
    }
    remote_exec::wire::ForwardRegisterAck ack;
    std::string decode_error;
    if (!remote_exec::wire::decode(
            Json::parse(bytes_string(body), nullptr, false),
            &ack,
            &decode_error
        )) {
        return false;
    }
    if (ack.error.has) {
        std::fprintf(stderr, "forward registration failed: %s\n", ack.error.value.message.c_str());
        return false;
    }
    if (ack.listen_endpoint.has) {
        *bound_endpoint = ack.listen_endpoint.value;
    }
    return true;
}

bool relay_streams(
    Connection& client,
    int fd,
    std::deque<Event>* pending,
    std::uint32_t accepted,
    std::uint32_t dialed,
    std::atomic<bool>* stop,
    unsigned long idle_timeout_ms
) {
    bool accepted_read_open = true;
    bool accepted_write_open = true;
    bool dialed_read_open = true;
    bool dialed_write_open = true;
    std::uint64_t last_activity = platform::monotonic_ms();
    for (;;) {
        std::vector<Event> events;
        while (!pending->empty()) {
            events.push_back(pending->front());
            pending->pop_front();
        }
        std::vector<Event> fresh = client.take_events();
        for (std::size_t index = 0U; index < fresh.size(); ++index) {
            events.push_back(fresh[index]);
        }
        for (std::size_t index = 0U; index < events.size(); ++index) {
            const Event& event = events[index];
            if (event.type == EventType::StreamData) {
                last_activity = platform::monotonic_ms();
                if (event.stream_id == accepted && dialed_write_open) {
                    TEST_ASSERT(client.write_stream(dialed, event.data.data(), event.data.size()));
                    (void)client.consume_stream(accepted, event.data.size());
                } else if (event.stream_id == dialed && accepted_write_open) {
                    TEST_ASSERT(
                        client.write_stream(accepted, event.data.data(), event.data.size())
                    );
                    (void)client.consume_stream(dialed, event.data.size());
                } else {
                    (void)client.consume_stream(event.stream_id, event.data.size());
                }
            } else if (event.type == EventType::StreamClosed) {
                if (event.stream_id == accepted && accepted_read_open) {
                    accepted_read_open = false;
                    if (dialed_write_open) {
                        TEST_ASSERT(client.finish_stream(dialed));
                        dialed_write_open = false;
                    }
                } else if (event.stream_id == dialed && dialed_read_open) {
                    dialed_read_open = false;
                    if (accepted_write_open) {
                        TEST_ASSERT(client.finish_stream(accepted));
                        accepted_write_open = false;
                    }
                }
            } else if (event.type == EventType::StreamReset) {
                if (event.stream_id == accepted) {
                    accepted_read_open = false;
                    accepted_write_open = false;
                    if (dialed_write_open) {
                        client.reset_stream(dialed);
                        dialed_write_open = false;
                    }
                } else if (event.stream_id == dialed) {
                    dialed_read_open = false;
                    dialed_write_open = false;
                    if (accepted_write_open) {
                        client.reset_stream(accepted);
                        accepted_write_open = false;
                    }
                }
            } else if (event.type == EventType::ConnectionClosed
                       || event.type == EventType::Error) {
                return false;
            }
        }
        const std::vector<std::uint8_t> output = client.take_output();
        if (!output.empty()) {
            write_all(fd, output);
        }
        if (!accepted_read_open && !dialed_read_open) {
            return true;
        }
        if (stop != nullptr && stop->load()) {
            return true;
        }
        if (platform::monotonic_ms() - last_activity > idle_timeout_ms) {
            return true;
        }
        const int ready = wait_socket_readable(fd, 25);
        if (ready < 0) {
            return false;
        }
        if (ready > 0) {
            char buffer[8192];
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
}

bool run_tcp_forward_interop(
    Connection& client,
    int fd,
    std::uint32_t control,
    const std::string& echo_endpoint
) {
    std::deque<Event> pending;
    std::string bound;
    if (!register_forward(
            client,
            fd,
            &pending,
            control,
            "cpp-interop-tcp",
            remote_exec::wire::ForwardRole::Listen,
            remote_exec::wire::ForwardProtocol::Tcp,
            "127.0.0.1:0",
            echo_endpoint,
            &bound
        )) {
        return false;
    }
    if (bound.empty()) {
        return false;
    }
    if (!register_forward(
            client,
            fd,
            &pending,
            control,
            "cpp-interop-tcp",
            remote_exec::wire::ForwardRole::Connect,
            remote_exec::wire::ForwardProtocol::Tcp,
            bound,
            echo_endpoint,
            &bound
        )) {
        return false;
    }

    const SOCKET local = connect_endpoint_socket(bound, SOCK_STREAM, IPPROTO_TCP);
    set_receive_timeout(local, 5000UL);

    Event opened;
    if (!next_event(client, fd, &pending, EventType::StreamOpened, true, 0U, 5000UL, &opened)) {
        close_socket(local);
        return false;
    }
    MessageKind kind = MessageKind::Error;
    std::vector<std::uint8_t> body;
    if (!read_envelope_pending(client, fd, &pending, opened.stream_id, &kind, &body, 5000UL)
        || kind != MessageKind::ForwardAccept) {
        close_socket(local);
        return false;
    }
    remote_exec::wire::ForwardAccept accept;
    std::string decode_error;
    if (!remote_exec::wire::decode(
            Json::parse(bytes_string(body), nullptr, false),
            &accept,
            &decode_error
        )) {
        close_socket(local);
        return false;
    }

    std::uint32_t dialed = 0U;
    TEST_ASSERT(client.open_stream(&dialed));
    remote_exec::wire::ForwardDial dial;
    dial.forward_id = accept.forward_id;
    dial.stream_seq = accept.stream_seq;
    dial.peer = accept.peer;
    send_json(client, fd, dialed, MessageKind::ForwardDial, remote_exec::wire::encode(dial).dump());

    std::atomic<bool> stop(false);
    std::thread relay([&client, fd, &pending, opened, dialed, &stop]() {
        relay_streams(client, fd, &pending, opened.stream_id, dialed, &stop, 10000UL);
    });

    const char payload[] = "cpp-reverse-hello";
    TEST_ASSERT(::send(local, payload, sizeof(payload) - 1U, 0) == sizeof(payload) - 1U);
    char echoed[sizeof(payload)];
    std::size_t received = 0U;
    while (received < sizeof(payload) - 1U) {
        const ssize_t read = ::recv(local, echoed + received, sizeof(payload) - 1U - received, 0);
        TEST_ASSERT(read > 0);
        received += static_cast<std::size_t>(read);
    }
    TEST_ASSERT(std::string(echoed, received) == payload);
    TEST_ASSERT(shutdown(local, SHUT_WR) == 0);
    char summary[64];
    const ssize_t summary_read = ::recv(local, summary, sizeof(summary), 0);
    TEST_ASSERT(summary_read > 0);
    TEST_ASSERT(
        std::string(summary, static_cast<std::size_t>(summary_read))
        == std::string("bye:") + std::to_string(received)
    );
    stop.store(true);
    relay.join();
    close_socket(local);
    return true;
}

bool run_udp_forward_interop(
    Connection& client,
    int fd,
    std::uint32_t control,
    const std::string& echo_endpoint
) {
    std::deque<Event> pending;
    std::string bound;
    if (!register_forward(
            client,
            fd,
            &pending,
            control,
            "cpp-interop-udp",
            remote_exec::wire::ForwardRole::Listen,
            remote_exec::wire::ForwardProtocol::Udp,
            "127.0.0.1:0",
            echo_endpoint,
            &bound
        )) {
        return false;
    }
    if (bound.empty()) {
        return false;
    }
    if (!register_forward(
            client,
            fd,
            &pending,
            control,
            "cpp-interop-udp",
            remote_exec::wire::ForwardRole::Connect,
            remote_exec::wire::ForwardProtocol::Udp,
            bound,
            echo_endpoint,
            &bound
        )) {
        return false;
    }

    Event opened;
    if (!next_event(client, fd, &pending, EventType::StreamOpened, true, 0U, 5000UL, &opened)) {
        return false;
    }
    MessageKind kind = MessageKind::Error;
    std::vector<std::uint8_t> body;
    if (!read_envelope_pending(client, fd, &pending, opened.stream_id, &kind, &body, 5000UL)
        || kind != MessageKind::ForwardAccept) {
        return false;
    }
    remote_exec::wire::ForwardAccept accept;
    std::string decode_error;
    if (!remote_exec::wire::decode(
            Json::parse(bytes_string(body), nullptr, false),
            &accept,
            &decode_error
        )) {
        return false;
    }

    std::uint32_t dialed = 0U;
    TEST_ASSERT(client.open_stream(&dialed));
    remote_exec::wire::ForwardDial dial;
    dial.forward_id = accept.forward_id;
    dial.stream_seq = accept.stream_seq;
    dial.peer = accept.peer;
    send_json(client, fd, dialed, MessageKind::ForwardDial, remote_exec::wire::encode(dial).dump());

    std::atomic<bool> stop(false);
    std::thread relay([&client, fd, &pending, opened, dialed, &stop]() {
        relay_streams(client, fd, &pending, opened.stream_id, dialed, &stop, 10000UL);
    });

    const SOCKET first = connect_endpoint_socket(bound, SOCK_DGRAM, IPPROTO_UDP);
    const SOCKET second = connect_endpoint_socket(bound, SOCK_DGRAM, IPPROTO_UDP);
    set_receive_timeout(first, 1000UL);
    set_receive_timeout(second, 1000UL);
    const char payload_a[] = "cpp-udp-a";
    const char payload_b[] = "cpp-udp-b";
    TEST_ASSERT(::send(first, payload_a, sizeof(payload_a) - 1U, 0) == sizeof(payload_a) - 1U);
    TEST_ASSERT(::send(second, payload_b, sizeof(payload_b) - 1U, 0) == sizeof(payload_b) - 1U);

    char buffer[128];
    const ssize_t read_a = ::recv(first, buffer, sizeof(buffer), 0);
    TEST_ASSERT(read_a > 0);
    TEST_ASSERT(std::string(buffer, static_cast<std::size_t>(read_a)) == payload_a);
    const ssize_t read_b = ::recv(second, buffer, sizeof(buffer), 0);
    TEST_ASSERT(read_b > 0);
    TEST_ASSERT(std::string(buffer, static_cast<std::size_t>(read_b)) == payload_b);

    stop.store(true);
    relay.join();
    close_socket(first);
    close_socket(second);
    return true;
}

bool run_forward_interop(
    Connection& client,
    int fd,
    std::uint32_t control,
    const std::string& tcp_echo,
    const std::string& udp_echo
) {
    if (!tcp_echo.empty() && !run_tcp_forward_interop(client, fd, control, tcp_echo)) {
        return false;
    }
    if (!udp_echo.empty() && !run_udp_forward_interop(client, fd, control, udp_echo)) {
        return false;
    }
    return true;
}

int run_mux_client(
    const std::string& endpoint,
    const std::string& expected_target,
    const std::string& tcp_echo,
    const std::string& udp_echo
) {
    const int fd = connect_mux_client(endpoint);
    Connection client(Mode::Client);
    reset_pending_events();

    std::uint32_t control = 0U;
    TEST_ASSERT(client.open_stream(&control));
    pump(client, fd);

    remote_exec::wire::Hello hello;
    hello.protocol_version = 3U;
    hello.broker_id = "cpp-mux-interop-client";
    hello.capabilities.push_back("mux");
    send_json(client, fd, control, MessageKind::Hello, remote_exec::wire::encode(hello).dump());

    MessageKind kind = MessageKind::Error;
    std::vector<std::uint8_t> body;
    TEST_ASSERT(read_one(client, fd, control, &kind, &body));
    TEST_ASSERT(kind == MessageKind::Welcome);
    remote_exec::wire::Welcome welcome;
    std::string decode_error;
    TEST_ASSERT(
        remote_exec::wire::decode(
            Json::parse(bytes_string(body), nullptr, false),
            &welcome,
            &decode_error
        )
    );
    TEST_ASSERT(welcome.protocol_version == 3U);
    TEST_ASSERT(welcome.daemon_id == expected_target);

    send_json(client, fd, control, MessageKind::Ping, "{\"sequence\":7}");
    TEST_ASSERT(read_one(client, fd, control, &kind, &body));
    TEST_ASSERT(kind == MessageKind::Pong);

    std::uint32_t target_stream = 0U;
    TEST_ASSERT(client.open_stream(&target_stream));
    pump(client, fd);
    send_json(client, fd, target_stream, MessageKind::TargetInfoRequest, "null");
    TEST_ASSERT(read_one(client, fd, target_stream, &kind, &body));
    TEST_ASSERT(kind == MessageKind::TargetInfoResponse);
    remote_exec::wire::TargetInfoResponse target;
    TEST_ASSERT(
        remote_exec::wire::decode(
            Json::parse(bytes_string(body), nullptr, false),
            &target,
            &decode_error
        )
    );
    TEST_ASSERT(target.target == expected_target);

    remote_exec::wire::ExecStartRequest start;
    start.cmd = "printf cpp-mux-interop";
    start.tty = false;
    start.yield_time_ms.has = true;
    start.yield_time_ms.value = 5000UL;
    std::uint32_t exec_stream = 0U;
    TEST_ASSERT(client.open_stream(&exec_stream));
    pump(client, fd);
    send_json(
        client,
        fd,
        exec_stream,
        MessageKind::ExecStartRequest,
        remote_exec::wire::encode(start).dump()
    );
    TEST_ASSERT(read_one(client, fd, exec_stream, &kind, &body));
    TEST_ASSERT(kind == MessageKind::ExecStartResponse);
    remote_exec::wire::ExecResponseEnvelope response;
    TEST_ASSERT(
        remote_exec::wire::decode(
            Json::parse(bytes_string(body), nullptr, false),
            &response,
            &decode_error
        )
    );
    TEST_ASSERT(!response.output.running);
    TEST_ASSERT(response.output.exit_code.has);
    TEST_ASSERT(response.output.exit_code.value == 0);
    TEST_ASSERT(response.output.output.find("cpp-mux-interop") != std::string::npos);

    std::uint32_t refused_stream = 0U;
    TEST_ASSERT(client.open_stream(&refused_stream));
    pump(client, fd);
    const std::vector<std::uint8_t> partial_frame = {0x05U, 0x01U};
    TEST_ASSERT(client.write_stream(refused_stream, partial_frame.data(), partial_frame.size()));
    pump(client, fd);
    TEST_ASSERT(client.reset_stream(refused_stream));
    pump(client, fd);
    send_json(client, fd, control, MessageKind::Ping, "{\"sequence\":8}");
    TEST_ASSERT(read_one(client, fd, control, &kind, &body));
    TEST_ASSERT(kind == MessageKind::Pong);

    remote_exec::wire::ExecStartRequest attached_start;
    attached_start.cmd = "sleep 1; printf attach-done";
    attached_start.tty = false;
    attached_start.yield_time_ms.has = true;
    attached_start.yield_time_ms.value = 200UL;
    std::uint32_t attach_start_stream = 0U;
    TEST_ASSERT(client.open_stream(&attach_start_stream));
    pump(client, fd);
    send_json(
        client,
        fd,
        attach_start_stream,
        MessageKind::ExecStartRequest,
        remote_exec::wire::encode(attached_start).dump()
    );
    TEST_ASSERT(read_one(client, fd, attach_start_stream, &kind, &body));
    TEST_ASSERT(kind == MessageKind::ExecStartResponse);
    remote_exec::wire::ExecResponseEnvelope attached_response;
    TEST_ASSERT(
        remote_exec::wire::decode(
            Json::parse(bytes_string(body), nullptr, false),
            &attached_response,
            &decode_error
        )
    );
    TEST_ASSERT(attached_response.output.running);
    TEST_ASSERT(attached_response.daemon_session_id.has);

    remote_exec::wire::ExecAttach attach_request;
    attach_request.daemon_session_id = attached_response.daemon_session_id.value;
    attach_request.from_offset = 0U;
    std::uint32_t attach_stream = 0U;
    TEST_ASSERT(client.open_stream(&attach_stream));
    pump(client, fd);
    send_json(
        client,
        fd,
        attach_stream,
        MessageKind::ExecAttach,
        remote_exec::wire::encode(attach_request).dump()
    );
    std::deque<Event> attach_pending;
    std::string attached_output;
    for (;;) {
        TEST_ASSERT(
            read_envelope_pending(client, fd, &attach_pending, attach_stream, &kind, &body, 3000UL)
        );
        if (kind == MessageKind::ReplayInfo) {
            continue;
        }
        if (kind == MessageKind::ExecOutputChunk) {
            remote_exec::wire::ExecOutputChunk chunk;
            TEST_ASSERT(
                remote_exec::wire::decode(
                    Json::parse(bytes_string(body), nullptr, false),
                    &chunk,
                    &decode_error
                )
            );
            attached_output += chunk.text;
            continue;
        }
        TEST_ASSERT(kind == MessageKind::ExecExit);
        break;
    }
    TEST_ASSERT(attached_output.find("attach-done") != std::string::npos);

    TEST_ASSERT(run_forward_interop(client, fd, control, tcp_echo, udp_echo));

    close_socket(fd);
    return 0;
}

} // namespace

#endif

static void test_ownership_quotas() {
    MuxOwnership ownership(1UL, 1UL, 8U);
    std::string error;
    TEST_ASSERT(ownership.reserve_session("broker-a", &error));
    ownership.record_session("broker-a", "daemon-1");
    TEST_ASSERT(ownership.check_session("broker-a", "daemon-1"));
    TEST_ASSERT(!ownership.check_session("broker-b", "daemon-1"));

    TEST_ASSERT(!ownership.reserve_session("broker-a", &error));
    TEST_ASSERT(ownership.reserve_session("broker-b", &error));
    ownership.record_session("broker-b", "daemon-2");
    TEST_ASSERT(ownership.check_session("broker-b", "daemon-2"));

    ownership.release_session("daemon-1");
    TEST_ASSERT(!ownership.check_session("broker-a", "daemon-1"));
    TEST_ASSERT(ownership.reserve_session("broker-a", &error));

    TEST_ASSERT(ownership.reserve_forward("broker-a", &error));
    TEST_ASSERT(!ownership.reserve_forward("broker-a", &error));
    TEST_ASSERT(ownership.reserve_forward("broker-b", &error));
    ownership.release_forward("broker-a");
    TEST_ASSERT(ownership.reserve_forward("broker-a", &error));

    TEST_ASSERT(ownership.claim_transcript("broker-a", "sess_a", &error));
    TEST_ASSERT(!ownership.claim_transcript("broker-b", "sess_a", &error));
    TEST_ASSERT(ownership.add_transcript_bytes("broker-a", "sess_a", 8U, &error));
    TEST_ASSERT(!ownership.add_transcript_bytes("broker-a", "sess_a", 1U, &error));
    ownership.release_transcript("sess_a");
    TEST_ASSERT(ownership.add_transcript_bytes("broker-a", "sess_a", 8U, &error));

    std::shared_ptr<MuxOwnership> registry_ownership(new MuxOwnership(1UL, 1UL, 8U));
    std::shared_ptr<MuxForwardRegistry> registry(
        new MuxForwardRegistry(registry_ownership, nullptr, 1000U)
    );
    registry->set_self(std::weak_ptr<MuxForwardRegistry>(registry));
    int sockets[2];
    TEST_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    MuxForwardRegistry::Retained retained;
    retained.protocol = "tcp";
    retained.connect_endpoint = "127.0.0.1:9";
    retained.bound_endpoint = "127.0.0.1:40000";
    retained.broker_id = "broker-a";
    retained.socket.reset(sockets[0]);
    registry->retain("broker-a", "fwd-registry", false, std::move(retained));
    MuxForwardRegistry::Retained taken;
    TEST_ASSERT(registry->take("broker-a", "fwd-registry", false, "tcp", "127.0.0.1:9", &taken));
    TEST_ASSERT(taken.socket.valid());
    TEST_ASSERT(!registry->take("broker-a", "fwd-registry", false, "tcp", "127.0.0.1:9", &taken));

    TEST_ASSERT(registry_ownership->reserve_forward("broker-a", &error));
    int remove_sockets[2];
    TEST_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, remove_sockets) == 0);
    MuxForwardRegistry::Retained to_remove;
    to_remove.protocol = "tcp";
    to_remove.connect_endpoint = "127.0.0.1:9";
    to_remove.bound_endpoint = "127.0.0.1:40001";
    to_remove.broker_id = "broker-a";
    to_remove.socket.reset(remove_sockets[0]);
    registry->retain("broker-a", "fwd-remove", true, std::move(to_remove));
    registry->remove("broker-a", "fwd-remove", true);
    TEST_ASSERT(registry_ownership->reserve_forward("broker-a", &error));
    ::close(remove_sockets[1]);

    registry->shutdown();
    ::close(sockets[1]);
}

void test_forward_registry_sweep_expiry() {
    std::shared_ptr<MuxOwnership> ownership(new MuxOwnership(1UL, 1UL, 8U));
    EventLoop loop;
    TEST_ASSERT(loop.valid());
    std::shared_ptr<MuxForwardRegistry> registry(new MuxForwardRegistry(ownership, &loop, 50U));
    registry->set_self(std::weak_ptr<MuxForwardRegistry>(registry));
    std::thread loop_thread([&loop]() { loop.run(); });

    std::string error;
    TEST_ASSERT(ownership->reserve_forward("broker-a", &error));
    int sockets[2];
    TEST_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    MuxForwardRegistry::Retained retained;
    retained.protocol = "tcp";
    retained.connect_endpoint = "127.0.0.1:9";
    retained.bound_endpoint = "127.0.0.1:40002";
    retained.broker_id = "broker-a";
    retained.socket.reset(sockets[0]);
    registry->retain("broker-a", "fwd-sweep", false, std::move(retained));

    bool expired = false;
    const std::uint64_t deadline = platform::monotonic_ms() + 5000U;
    while (platform::monotonic_ms() < deadline) {
        if (ownership->reserve_forward("broker-a", &error)) {
            expired = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    TEST_ASSERT(expired);

    registry->shutdown();
    loop.post([&loop]() { loop.stop(); });
    loop_thread.join();
    ::close(sockets[1]);
}

void test_exec_global_cap_reports_daemon_details() {
    const test_fs::path root = test_fs::unique_test_root("cpp-exec-cap-details");
    test_fs::create_directory_if_missing(root.string());

    DaemonConfig config;
    config.target = "cpp-exec-cap";
    config.daemon_id = "cpp-exec-cap-daemon";
    config.default_workdir = root.string();
    config.max_open_sessions = 1UL;
    config.allow_exec = true;
    config.exec_replay.dir = (root / "exec-replay").string();

    AppMetadata metadata;
    metadata.daemon_instance_id = "cpp-exec-cap-instance";
    metadata.hostname = "cpp-exec-cap-host";
    metadata.default_shell = "/bin/sh";
    metadata.capabilities = DaemonCapabilities();
    metadata.capabilities.supports_pty = true;

    AppSandboxState sandbox;
    EventLoop loop;
    TEST_ASSERT(loop.valid());
    BlockingPool pool(1U, 8U);
    PathResolutionContext paths(
        config.default_workdir,
        config.windows_posix_root,
        sandbox.active()
    );
    ExecRequestContext exec_context(paths, metadata.capabilities, metadata.default_shell, true);
    ExecService exec(
        exec_context,
        config.target,
        metadata.daemon_instance_id,
        config.yield_time,
        config.stdin_write_timeout_ms,
        config.max_open_sessions,
        config.allow_exec,
        &loop,
        &pool,
        config.exec_replay,
        config.daemon_id
    );

    std::thread loop_thread([&loop]() { loop.run(); });
    std::atomic<bool> ticking(true);
    std::function<void()> tick_fn;
    tick_fn = [&loop, &exec, &ticking, &tick_fn]() {
        if (!ticking.load()) {
            return;
        }
        exec.tick();
        loop.add_timer(platform::monotonic_ms() + 10U, tick_fn);
    };
    loop.post([&tick_fn]() { tick_fn(); });

    auto start = [&exec](const std::string& command) {
        std::shared_ptr<std::promise<ExecRpcOutcome>> promise(new std::promise<ExecRpcOutcome>());
        std::future<ExecRpcOutcome> future = promise->get_future();
        remote_exec::wire::ExecStartRequest request;
        request.cmd = command;
        request.tty = false;
        request.yield_time_ms.has = true;
        request.yield_time_ms.value = 100U;
        exec.start_async(request, [promise](const ExecRpcOutcome& outcome) {
            promise->set_value(outcome);
        });
        return future.get();
    };

    const ExecRpcOutcome first = start("sleep 30");
    TEST_ASSERT(!first.has_error);
    const ExecRpcOutcome second = start("sleep 30");
    TEST_ASSERT(second.has_error);
    TEST_ASSERT(second.error.code == "exec_session_limit_exceeded");
    TEST_ASSERT(second.error.details.value("limit", std::string()) == "daemon");
    TEST_ASSERT(second.error.details.value("resource", std::string()) == "sessions");

    loop.post([&loop, &exec, &ticking]() {
        ticking.store(false);
        exec.cancel_all();
        loop.stop();
    });
    loop_thread.join();
    test_fs::remove_all(root);
}

void test_forward_quota_details_over_mux() {
    const test_fs::path root = test_fs::unique_test_root("cpp-forward-quota");
    test_fs::create_directories(root);
    DaemonConfig config;
    config.default_workdir = root.string();
    config.target = "cpp-forward-quota";
    config.daemon_id = "cpp-forward-quota-daemon";
    config.max_forward_streams_per_broker = 1UL;

    AppMetadata metadata;
    metadata.daemon_instance_id = "cpp-forward-quota-instance";
    metadata.hostname = "cpp-forward-quota-host";
    metadata.capabilities = DaemonCapabilities();

    AppSandboxState sandbox;
    MuxRpc mux_rpc(config, metadata, sandbox);
    EventLoop loop;
    TEST_ASSERT(loop.valid());
    std::vector<EventLoop*> loops;
    loops.push_back(&loop);
    BlockingPool pool(2U, 16U);
    MuxService service(
        config,
        metadata,
        nullptr,
        &pool,
        loops,
        std::function<void(std::size_t)>(),
        std::shared_ptr<TranscriptStore>(),
        &mux_rpc
    );

    int fds[2];
    TEST_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    TEST_ASSERT(socket_set_nonblocking(fds[0], true));
    service.adopt(1U, 0U, make_socket_stream(UniqueSocket(fds[0])), std::string());
    std::thread loop_thread([&loop]() { loop.run(); });
    const int client_fd = fds[1];

    Connection client(Mode::Client);
    reset_pending_events();
    std::uint32_t control = 0U;
    TEST_ASSERT(client.open_stream(&control));
    pump(client, client_fd);
    send_json(
        client,
        client_fd,
        control,
        MessageKind::Hello,
        "{\"protocol_version\":3,\"broker_id\":\"broker-a\",\"capabilities\":[\"mux\"]}"
    );
    MessageKind kind = MessageKind::Error;
    std::vector<std::uint8_t> body;
    TEST_ASSERT(read_one(client, client_fd, control, &kind, &body));
    TEST_ASSERT(kind == MessageKind::Welcome);

    send_json(
        client,
        client_fd,
        control,
        MessageKind::ForwardRegister,
        "{\"forward_id\":\"fwd-one\",\"role\":\"listen\",\"protocol\":\"tcp\","
        "\"listen_endpoint\":\"127.0.0.1:0\",\"connect_endpoint\":\"127.0.0.1:9\"}"
    );
    TEST_ASSERT(read_one(client, client_fd, control, &kind, &body));
    TEST_ASSERT(kind == MessageKind::ForwardRegisterAck);
    Json first = Json::parse(bytes_string(body), nullptr, false);
    TEST_ASSERT(first["error"].is_null());

    send_json(
        client,
        client_fd,
        control,
        MessageKind::ForwardRegister,
        "{\"forward_id\":\"fwd-two\",\"role\":\"listen\",\"protocol\":\"tcp\","
        "\"listen_endpoint\":\"127.0.0.1:0\",\"connect_endpoint\":\"127.0.0.1:9\"}"
    );
    TEST_ASSERT(read_one(client, client_fd, control, &kind, &body));
    TEST_ASSERT(kind == MessageKind::ForwardRegisterAck);
    const Json second = Json::parse(bytes_string(body), nullptr, false);
    TEST_ASSERT(second["error"]["code"] == "forward_limit_exceeded");
    TEST_ASSERT(second["error"]["details"]["limit"] == "broker");
    TEST_ASSERT(second["error"]["details"]["resource"] == "forward_streams");

    loop.post([&service, &loop]() {
        service.close_all();
        loop.stop();
    });
    loop_thread.join();
    ::close(client_fd);
    test_fs::remove_all(root);
}

void test_transcript_quota_details_over_mux() {
    const test_fs::path root = test_fs::unique_test_root("cpp-transcript-quota");
    test_fs::create_directory_if_missing(root.string());
    TranscriptStore::Config store_config;
    store_config.dir = root.string();
    std::shared_ptr<TranscriptStore> store(new TranscriptStore(store_config));

    DaemonConfig config;
    config.target = "cpp-transcript-quota";
    config.daemon_id = "cpp-transcript-quota-daemon";
    config.max_transcript_bytes_per_broker = 4U;

    AppMetadata metadata;
    metadata.daemon_instance_id = "cpp-transcript-quota-instance";
    metadata.hostname = "cpp-transcript-quota-host";
    metadata.capabilities = DaemonCapabilities();

    AppSandboxState sandbox;
    MuxRpc mux_rpc(config, metadata, sandbox);
    EventLoop loop;
    TEST_ASSERT(loop.valid());
    std::vector<EventLoop*> loops;
    loops.push_back(&loop);
    BlockingPool pool(2U, 16U);
    MuxService service(
        config,
        metadata,
        nullptr,
        &pool,
        loops,
        std::function<void(std::size_t)>(),
        store,
        &mux_rpc
    );

    int fds[2];
    TEST_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    TEST_ASSERT(socket_set_nonblocking(fds[0], true));
    service.adopt(1U, 0U, make_socket_stream(UniqueSocket(fds[0])), std::string());
    std::thread loop_thread([&loop]() { loop.run(); });
    const int client_fd = fds[1];

    Connection client(Mode::Client);
    reset_pending_events();
    std::uint32_t control = 0U;
    TEST_ASSERT(client.open_stream(&control));
    pump(client, client_fd);
    send_json(
        client,
        client_fd,
        control,
        MessageKind::Hello,
        "{\"protocol_version\":3,\"broker_id\":\"broker-a\",\"capabilities\":[\"mux\"]}"
    );
    MessageKind kind = MessageKind::Error;
    std::vector<std::uint8_t> body;
    TEST_ASSERT(read_one(client, client_fd, control, &kind, &body));
    TEST_ASSERT(kind == MessageKind::Welcome);

    std::uint32_t sink = 0U;
    TEST_ASSERT(client.open_stream(&sink));
    pump(client, client_fd);
    send_json(
        client,
        client_fd,
        sink,
        MessageKind::TranscriptOpen,
        "{\"public_session_id\":\"sess_cpp_quota\"}"
    );
    std::vector<std::uint8_t> pending;
    TEST_ASSERT(read_buffered(client, client_fd, sink, &pending, &kind, &body));
    TEST_ASSERT(kind == MessageKind::TranscriptOpenResult);

    send_json(
        client,
        client_fd,
        sink,
        MessageKind::TranscriptAppendHeader,
        "{\"from_offset\":0,\"length\":5}"
    );
    const std::vector<std::uint8_t> payload = string_bytes("hello");
    const std::vector<std::uint8_t> frame =
        remote_exec::mux::encode_envelope(MessageKind::RawData, payload);
    TEST_ASSERT(client.write_stream(sink, frame.data(), frame.size()));
    pump(client, client_fd);
    TEST_ASSERT(read_buffered(client, client_fd, sink, &pending, &kind, &body));
    TEST_ASSERT(kind == MessageKind::Error);
    const Json error = Json::parse(bytes_string(body), nullptr, false);
    TEST_ASSERT(error["code"] == "transfer_limit_exceeded");
    TEST_ASSERT(error["details"]["limit"] == "broker");
    TEST_ASSERT(error["details"]["resource"] == "transcript_bytes");

    loop.post([&service, &loop]() {
        service.close_all();
        loop.stop();
    });
    loop_thread.join();
    ::close(client_fd);
    test_fs::remove_all(root);
}

int main(int argc, char** argv) {
#ifndef _WIN32
    if ((argc == 4 || argc == 6) && std::string(argv[1]) == "--client") {
        return run_mux_client(argv[2], argv[3], argc == 6 ? argv[4] : "", argc == 6 ? argv[5] : "");
    }
#endif
    if (argc != 1) {
        std::fprintf(
            stderr,
            "usage: %s [--client <host:port> <target> [<tcp-echo> <udp-echo>]]\n",
            argv[0]
        );
        return 2;
    }
    test_ownership_quotas();
    test_forward_registry_sweep_expiry();
#ifndef _WIN32
    test_handshake_control_and_target_info();
    test_transcript_sink_over_mux();
    test_transcript_rotation_releases_quota_over_mux();
    test_transfer_roundtrip_over_mux();
    test_exec_rpc_over_mux();
    test_exec_global_cap_reports_daemon_details();
    test_forward_quota_details_over_mux();
    test_transcript_quota_details_over_mux();
#endif
    return 0;
}

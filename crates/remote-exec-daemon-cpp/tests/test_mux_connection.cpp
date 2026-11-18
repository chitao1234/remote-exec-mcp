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
#include <map>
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
#include "mux/handshake_codec.h"
#include "mux/mux_connection.h"
#include "mux/mux_forward.h"
#include "mux/mux_service.h"
#include "mux/yamux.h"
#include "platform/platform.h"
#include "platform/socket.h"
#include "port_forward/port_forward_error.h"
#include "port_forward/port_forward_socket_ops.h"
#include "rpc/mux_rpc.h"
#include "rpc/rpc_failures.h"
#include "runtime/app_state.h"
#include "runtime/route_context.h"
#include "test_commands.h"
#include "test_exec_wire.h"
#include "test_filesystem.h"
#include "test_message_traits.h"
#include "test_tls_peer_policy.h"
#include "test_tls_shared_context.h"
#include "test_wire_fixture.h"
#include "tls/features.h"
#include "tls/tls_connection_transport.h"
#include "transfer/transfer_stream.h"

void test_typed_message_binding() {
    using namespace remote_exec::contract;
    using namespace mux_session_detail;

    remote_exec::wire::ExecControlResponse response;
    response.daemon_session_id = "source";
    response.daemon_instance_id = "instance";
    const auto opened = encode_message<MessageKind::ExecOpened>(response, 0U);
    const auto written = MuxRpc::Result::success<RpcOperation::ExecWrite>(response, 0U);
    TEST_ASSERT(opened.kind() == MessageKind::ExecOpened);
    TEST_ASSERT(written.message().kind() == MessageKind::ExecWriteResponse);
    // These messages intentionally share one payload shape. Its validity must
    // not make the other message kind acceptable at this receive boundary.
    TEST_ASSERT(opened.body() == written.message().body());
    remote_exec::wire::ExecControlResponse decoded;
    std::string error;
    TEST_ASSERT(!decode_message<MessageKind::ExecOpened>(
        written.message().kind(),
        written.message().body(),
        &decoded,
        0U,
        &error
    ));
    TEST_ASSERT(
        decode_message<MessageKind::ExecOpened>(opened.kind(), opened.body(), &decoded, 0U, &error)
    );
    TEST_ASSERT(decoded.daemon_session_id == response.daemon_session_id);

    remote_exec::wire::Error failure;
    failure.kind = "invalid_input";
    failure.code = "bad_request";
    failure.message = "invalid request";
    const auto failed = MuxRpc::Result::failure(failure, 0U);
    TEST_ASSERT(failed.message().kind() == MessageKind::Error);
    remote_exec::wire::Error decoded_failure;
    TEST_ASSERT(
        decode_message<MessageKind::Error>(
            failed.message().kind(),
            failed.message().body(),
            &decoded_failure,
            0U,
            &error
        )
    );
    TEST_ASSERT(decoded_failure.code == failure.code);
}

#ifndef _WIN32

namespace {

using remote_exec::contract::MessageKind;
using remote_exec::mux::Connection;
using remote_exec::mux::Event;
using remote_exec::mux::EventType;
using remote_exec::mux::Mode;

thread_local std::deque<Event> pending_events;
thread_local std::map<std::uint32_t, std::vector<std::uint8_t>> pending_frames;
thread_local std::map<std::string, std::uint32_t> started_exec_streams;

// Exercise the real connection's short-read/short-write offsets and repeated
// WouldBlock transitions without relying on TCP packet boundaries or sleeps.
class FragmentedStream : public Stream {
public:
    explicit FragmentedStream(const std::shared_ptr<Stream>& stream)
        : inner_(stream), pause_write_(false) {}
    SOCKET native_fd() const override { return inner_->native_fd(); }
    ReadResult read(char* data, std::size_t size) override {
        return inner_->read(data, std::min<std::size_t>(size, 3U));
    }
    WriteResult write(const char* data, std::size_t size) override {
        if (pause_write_) {
            pause_write_ = false;
            return WriteResult(IoStatus::WouldBlock, 0U);
        }
        pause_write_ = true;
        return inner_->write(data, std::min<std::size_t>(size, 2U));
    }
    void close() override { inner_->close(); }

private:
    std::shared_ptr<Stream> inner_;
    bool pause_write_;
};

std::shared_ptr<Stream> fragmented_stream(int fd) {
    return std::shared_ptr<Stream>(new FragmentedStream(make_socket_stream(UniqueSocket(fd))));
}

void reset_pending_events() {
    pending_events.clear();
    pending_frames.clear();
    started_exec_streams.clear();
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
    return remote_exec::mux::encode_envelope(kind, test_wire_fixture::encode(kind, body));
}

std::string hello_body(const std::string& broker) {
    remote_exec::wire::Hello hello;
    hello.min_minor = remote_exec::contract::kMinProtocolMinor;
    hello.max_minor = remote_exec::contract::kMaxProtocolMinor;
    hello.broker_id = broker;
    return bytes_string(remote_exec::mux::handshake_codec::encode_hello(hello));
}

remote_exec::wire::Welcome decode_welcome(const std::vector<std::uint8_t>& body) {
    remote_exec::wire::Welcome welcome;
    TEST_ASSERT(remote_exec::mux::handshake_codec::decode_welcome(body, &welcome));
    return welcome;
}

template <typename T> T decode_tlv(const std::vector<std::uint8_t>& body) {
    T value;
    std::string error;
    TEST_ASSERT(
        remote_exec::id_tlv::decode(body, &value, remote_exec::contract::kMaxProtocolMinor, &error)
    );
    return value;
}

void native_ping(Connection& client, int fd, std::uint32_t value) {
    TEST_ASSERT(client.ping(value));
    pump(client, fd);
    Event pong;
    TEST_ASSERT(wait_event(client, fd, EventType::PingAck, 0U, 3000UL, &pong));
    TEST_ASSERT(pong.ping_value == value);
}

// Deterministically keep preparation queued while the event loop continues to
// receive resets/removals and native heartbeat frames.
class PoolGate {
public:
    PoolGate(BlockingPool& pool, std::size_t workers)
        : release_(), released_(release_.get_future().share()), open_(false) {
        for (std::size_t i = 0; i < workers; ++i) {
            const auto entered = std::make_shared<std::promise<void>>();
            auto ready = entered->get_future();
            const auto release = released_;
            TEST_ASSERT(pool.post([entered, release]() {
                entered->set_value();
                release.wait();
            }));
            TEST_ASSERT(ready.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
        }
    }
    ~PoolGate() { release(); }
    void release() {
        if (!open_) {
            open_ = true;
            release_.set_value();
        }
    }

private:
    std::promise<void> release_;
    std::shared_future<void> released_;
    bool open_;
};

void on_loop(EventLoop& loop, const std::function<void()>& action) {
    const auto done = std::make_shared<std::promise<void>>();
    auto ready = done->get_future();
    loop.post([action, done]() {
        action();
        done->set_value();
    });
    TEST_ASSERT(ready.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
}

bool read_buffered(
    Connection& client,
    int fd,
    std::uint32_t stream_id,
    std::vector<std::uint8_t>* pending,
    MessageKind* kind,
    std::vector<std::uint8_t>* body
);

bool read_one(
    Connection& client,
    int fd,
    std::uint32_t stream_id,
    MessageKind* kind,
    std::vector<std::uint8_t>* body
);

void send_fixture(
    Connection& client,
    int fd,
    std::uint32_t stream_id,
    MessageKind kind,
    const std::string& body
);

template <typename T>
void send_tlv(
    Connection& client,
    int fd,
    std::uint32_t stream_id,
    MessageKind kind,
    const T& value
) {
    const auto frame = remote_exec::mux::encode_envelope(
        kind,
        remote_exec::id_tlv::encode(value, remote_exec::contract::kMaxProtocolMinor)
    );
    for (std::size_t offset = 0U; offset < frame.size(); ++offset) {
        TEST_ASSERT(client.write_stream(stream_id, frame.data() + offset, 1U));
        pump(client, fd);
    }
}

void activate_candidate(
    Connection& client,
    int fd,
    std::uint32_t control,
    const std::vector<std::uint8_t>& welcome_body
) {
    remote_exec::wire::Welcome welcome;
    TEST_ASSERT(remote_exec::mux::handshake_codec::decode_welcome(welcome_body, &welcome));
    remote_exec::wire::Activate activate;
    activate.connection_id = welcome.connection_id;
    send_fixture(
        client,
        fd,
        control,
        MessageKind::Activate,
        remote_exec::wire::encode(activate).dump()
    );
    MessageKind kind;
    std::vector<std::uint8_t> body;
    TEST_ASSERT(read_one(client, fd, control, &kind, &body));
    TEST_ASSERT(kind == MessageKind::Activated);
    TEST_ASSERT(test_wire_fixture::json(kind, body).at("connection_id") == welcome.connection_id);
    TEST_ASSERT(client.finish_stream(control));
    pump(client, fd);
}

int connect_mux_service(
    MuxService& service,
    EventLoop& loop,
    std::uint64_t id,
    const std::string& principal,
    Connection& client
) {
    int sockets[2];
    TEST_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    TEST_ASSERT(socket_set_nonblocking(sockets[0], true));
    on_loop(loop, [&]() {
        TEST_ASSERT(service.adopt(id, 0U, make_socket_stream(UniqueSocket(sockets[0])), ""));
    });
    reset_pending_events();
    std::uint32_t control;
    TEST_ASSERT(client.open_stream(&control));
    send_fixture(client, sockets[1], control, MessageKind::Hello, hello_body(principal));
    MessageKind kind;
    std::vector<std::uint8_t> body;
    TEST_ASSERT(read_one(client, sockets[1], control, &kind, &body));
    TEST_ASSERT(kind == MessageKind::Welcome);
    activate_candidate(client, sockets[1], control, body);
    return sockets[1];
}

std::string read_text_file(const test_fs::path& path);

class RetryDirectionStream : public Stream {
public:
    RetryDirectionStream(const std::shared_ptr<Stream>& inner)
        : inner_(inner), waiting(false), read_cross(false), write_cross(false), writes(0U),
          retries(0U) {}
    SOCKET native_fd() const override { return inner_->native_fd(); }
    ReadResult read(char* data, std::size_t size) override {
        if (!read_cross) {
            read_cross = true;
            return ReadResult(IoStatus::WouldBlock, 0U);
        }
        return inner_->read(data, size);
    }
    WriteResult write(const char* data, std::size_t size) override {
        ++writes;
        if (!write_cross) {
            write_cross = true;
            waiting = true;
            original.assign(data, size);
            return WriteResult(IoStatus::WouldBlock, 0U);
        }
        if (waiting) {
            TEST_ASSERT(original == std::string(data, size));
            waiting = false;
            ++retries;
        }
        return inner_->write(data, size);
    }
    int read_events() const override { return waiting ? 0 : read_cross ? IO_READ : IO_WRITE; }
    int write_events() const override { return waiting ? IO_READ : IO_WRITE; }
    void close() override { inner_->close(); }
    std::shared_ptr<Stream> inner_;
    bool waiting;
    bool read_cross;
    bool write_cross;
    unsigned writes;
    unsigned retries;
    std::string original;
};

#ifdef REMOTE_EXEC_CPP_HAS_TLS
void test_tls_bidirectional_backpressure() {
    int sockets[2];
    TEST_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    int small = 4096;
    for (const auto socket : sockets) {
        TEST_ASSERT(socket_set_nonblocking(socket, true));
        TEST_ASSERT(setsockopt(socket, SOL_SOCKET, SO_SNDBUF, &small, sizeof(small)) == 0);
    }
    DaemonConfig config;
    config.tls_cert_pem = "tests/fixtures/tls/server.pem";
    config.tls_key_pem = "tests/fixtures/tls/server.key";
    config.tls_ca_pem = "tests/fixtures/tls/ca.pem";
    config.reverse_tls_cert_pem = "tests/fixtures/tls/client.pem";
    config.reverse_tls_key_pem = "tests/fixtures/tls/client.key";
    config.reverse_tls_ca_pem = "tests/fixtures/tls/ca.pem";
    const auto server =
        make_tls_server_stream(UniqueSocket(sockets[0]), make_tls_server_context(config));
    const auto client = make_tls_client_stream(
        UniqueSocket(sockets[1]),
        make_tls_client_context(config),
        "localhost"
    );
    const std::string data(256U * 1024U, 't');
    std::size_t sent[2] = {0U, 0U}, received[2] = {0U, 0U};
    std::size_t attempt[2] = {16U * 1024U, 16U * 1024U};
    const std::shared_ptr<Stream> sides[] = {client, server};
    const auto deadline = platform::monotonic_ms() + 3000U;
    char buffer[16384];
    while ((received[0] < data.size() || received[1] < data.size())
           && platform::monotonic_ms() < deadline) {
        for (unsigned side = 0U; side < 2U; ++side) {
            const auto stream = sides[side];
            if (sent[side] < data.size() && stream->write_events()) {
                const auto write = stream->write(data.data() + sent[side], attempt[side]);
                TEST_ASSERT(write.status == IoStatus::Ok || write.status == IoStatus::WouldBlock);
                if (write.status == IoStatus::Ok) {
                    sent[side] += write.bytes;
                    attempt[side] = std::min<std::size_t>(16384U, data.size() - sent[side]);
                }
            }
            if (stream->read_events() || stream->buffered_read()) {
                const auto read = stream->read(buffer, sizeof(buffer));
                TEST_ASSERT(read.status == IoStatus::Ok || read.status == IoStatus::WouldBlock);
                received[side] += read.bytes;
            }
        }
    }
    TEST_ASSERT(received[0] == data.size() && received[1] == data.size());
    const std::string suffix = "registration-tail";
    std::size_t emitted = 0U;
    std::string prefix;
    const auto tail_deadline = platform::monotonic_ms() + 3000U;
    while ((emitted < suffix.size() || prefix.empty())
           && platform::monotonic_ms() < tail_deadline) {
        if (emitted < suffix.size()) {
            const auto written = server->write(suffix.data() + emitted, suffix.size() - emitted);
            TEST_ASSERT(written.status == IoStatus::Ok || written.status == IoStatus::WouldBlock);
            emitted += written.bytes;
        }
        server->progress_transport(IO_READ | IO_WRITE);
        const auto read = client->read(buffer, 3U);
        TEST_ASSERT(read.status == IoStatus::Ok || read.status == IoStatus::WouldBlock);
        prefix.append(buffer, read.bytes);
    }
    TEST_ASSERT(prefix == suffix.substr(0U, 3U));
    TEST_ASSERT(client->buffered_read());
    const auto rest = client->read(buffer, sizeof(buffer));
    TEST_ASSERT(rest.status == IoStatus::Ok);
    TEST_ASSERT(prefix + std::string(buffer, rest.bytes) == suffix);
}
#endif

class EagerWriteStream : public Stream {
public:
    explicit EagerWriteStream(const std::shared_ptr<Stream>& inner) : inner_(inner), calls(0U) {}
    SOCKET native_fd() const override { return inner_->native_fd(); }
    ReadResult read(char* data, std::size_t size) override { return inner_->read(data, size); }
    WriteResult write(const char*, std::size_t size) override {
        ++calls;
        return WriteResult(IoStatus::Ok, size);
    }
    void close() override { inner_->close(); }
    std::shared_ptr<Stream> inner_;
    unsigned calls;
};

void test_known_fatal_stops_business_dispatch_in_the_same_batch() {
    int sockets[2];
    TEST_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    TEST_ASSERT(socket_set_nonblocking(sockets[0], true));
    EventLoop loop;
    BlockingPool pool(1U, 16U);
    DaemonConfig config;
    AppMetadata metadata;
    metadata.daemon_instance_id = "fatal-instance";
    metadata.capabilities = DaemonCapabilities();
    AppSandboxState sandbox;
    MuxRpc rpc(config, metadata, sandbox);
    MuxSession::Options options;
    options.config = &config;
    options.metadata = &metadata;
    options.mux_rpc = &rpc;
    options.pool = &pool;
    std::atomic<unsigned> dispatched(0U);
    options.dispatched_for_testing = [&]() { ++dispatched; };
    const auto connection = std::make_shared<MuxConnection>(
        9U,
        0U,
        make_socket_stream(UniqueSocket(sockets[0])),
        &loop,
        nullptr,
        options
    );
    connection->start("");
    std::thread worker([&]() { loop.run(); });
    Connection client(Mode::Client);
    reset_pending_events();
    std::uint32_t control;
    TEST_ASSERT(client.open_stream(&control));
    send_fixture(client, sockets[1], control, MessageKind::Hello, hello_body("fatal-test"));
    MessageKind kind;
    std::vector<std::uint8_t> welcome;
    TEST_ASSERT(read_one(client, sockets[1], control, &kind, &welcome));
    TEST_ASSERT(kind == MessageKind::Welcome);
    activate_candidate(client, sockets[1], control, welcome);
    std::uint32_t request;
    TEST_ASSERT(client.open_stream(&request));
    const auto frame = request_frame(MessageKind::FileReadRequest, "null");
    TEST_ASSERT(client.write_stream(request, frame.data(), frame.size()));
    auto batch = client.take_output();
    remote_exec::mux::FrameHeader fatal;
    fatal.version = 99U;
    const auto invalid = remote_exec::mux::encode_frame_header(fatal);
    batch.insert(batch.end(), invalid.begin(), invalid.end());
    // Write the request and the invalid header atomically to this socketpair;
    // the driver parses both before considering any accumulated stream event.
    TEST_ASSERT(
        ::write(sockets[1], batch.data(), batch.size()) == static_cast<ssize_t>(batch.size())
    );
    const auto deadline = platform::monotonic_ms() + 3000U;
    bool closed = false;
    while (!closed && platform::monotonic_ms() < deadline) {
        TEST_ASSERT(wait_socket_readable(sockets[1], 3000U) > 0);
        char ignored[4096];
        closed = ::read(sockets[1], ignored, sizeof(ignored)) == 0;
    }
    TEST_ASSERT(closed);
    TEST_ASSERT(dispatched.load() == 0U);
    loop.stop();
    worker.join();
    ::close(sockets[1]);
}

void test_consumed_source_chunks_release_real_storage() {
    int sockets[2];
    TEST_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    TEST_ASSERT(socket_set_nonblocking(sockets[0], true));
    EventLoop loop;
    DaemonConfig config;
    AppMetadata metadata;
    MuxSession::Options options;
    options.config = &config;
    options.metadata = &metadata;
    const auto connection = std::make_shared<MuxConnection>(
        3U,
        0U,
        make_socket_stream(UniqueSocket(sockets[0])),
        &loop,
        nullptr,
        options
    );
    connection->start("");
    const std::size_t length = 1024U * 1024U;
    const std::vector<std::uint8_t> payload(length, 'r');
    std::vector<std::uint32_t> ids;
    std::vector<std::uint8_t> credit;
    for (unsigned i = 0U; i < 16U; ++i) {
        std::uint32_t id;
        TEST_ASSERT(connection->open_stream(&id));
        ids.push_back(id);
        TEST_ASSERT(connection->send_stream(id, payload, false) == MuxSendResult::Accepted);
        remote_exec::mux::FrameHeader update;
        update.type = remote_exec::mux::FrameType::WindowUpdate;
        update.stream_id = id;
        update.length =
            static_cast<std::uint32_t>(length - remote_exec::mux::YAMUX_INITIAL_WINDOW - 1U);
        const auto frame = remote_exec::mux::encode_frame_header(update);
        credit.insert(credit.end(), frame.begin(), frame.end());
    }
    remote_exec::mux::Config peer_config;
    peer_config.initial_window = static_cast<std::uint32_t>(length);
    Connection peer(Mode::Client, peer_config);
    std::thread worker([&loop]() { loop.run(); });
    write_all(sockets[1], credit);
    auto receive = [&](std::size_t target) {
        std::size_t bytes = 0U;
        const auto deadline = platform::monotonic_ms() + 10000U;
        while (bytes < target && platform::monotonic_ms() < deadline) {
            TEST_ASSERT(wait_socket_readable(sockets[1], 3000U) > 0);
            std::uint8_t buffer[65536];
            const auto read = ::read(sockets[1], buffer, sizeof(buffer));
            TEST_ASSERT(read > 0);
            peer.on_input(buffer, static_cast<std::size_t>(read));
            TEST_ASSERT(!peer.failed());
            for (const auto& event : peer.take_events())
                if (event.type == EventType::StreamData)
                    bytes += event.data.size();
            pump(peer, sockets[1]);
        }
        TEST_ASSERT(bytes == target);
    };
    receive(16U * (length - 1U));
    on_loop(loop, [&]() {
        for (const auto id : ids) {
            // Each stream is stopped one byte before its large batch ends.
            // Storage is one actual chunk, not a megabyte vector prefix.
            TEST_ASSERT(connection->retained_for_testing(id) == 16384U);
            TEST_ASSERT(connection->queued_stream_bytes(id) == 16384U);
        }
        TEST_ASSERT(connection->buffered_for_testing() >= 16U * 16384U);
    });
    credit.clear();
    for (const auto id : ids) {
        remote_exec::mux::FrameHeader update;
        update.type = remote_exec::mux::FrameType::WindowUpdate;
        update.stream_id = id;
        update.length = 1U;
        const auto frame = remote_exec::mux::encode_frame_header(update);
        credit.insert(credit.end(), frame.begin(), frame.end());
    }
    write_all(sockets[1], credit);
    receive(16U);
    on_loop(loop, [&]() {
        for (const auto id : ids)
            TEST_ASSERT(connection->retained_for_testing(id) == 0U);
        connection->close();
        loop.stop();
    });
    worker.join();
    ::close(sockets[1]);
}

void test_driver_retry_budget_and_fair_pump() {
    int sockets[2];
    TEST_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    TEST_ASSERT(socket_set_nonblocking(sockets[0], true));
    EventLoop loop;
    DaemonConfig config;
    AppMetadata metadata;
    MuxSession::Options options;
    options.config = &config;
    options.metadata = &metadata;
    const auto transport =
        std::make_shared<RetryDirectionStream>(make_socket_stream(UniqueSocket(sockets[0])));
    const auto connection =
        std::make_shared<MuxConnection>(1U, 0U, transport, &loop, nullptr, options);
    connection->start("");
    std::uint32_t first, second;
    TEST_ASSERT(connection->open_stream(&first));
    TEST_ASSERT(connection->open_stream(&second));
    const std::vector<std::uint8_t> payload(1024U * 1024U, 'x');
    TEST_ASSERT(connection->send_stream(first, payload, false) == MuxSendResult::Accepted);
    TEST_ASSERT(connection->send_stream(second, payload, false) == MuxSendResult::Accepted);
    std::thread worker([&loop]() { loop.run(); });
    on_loop(loop, [&]() {
        TEST_ASSERT(transport->waiting);
        TEST_ASSERT(
            connection->send_stream(second, string_bytes("late"), false) == MuxSendResult::Accepted
        );
        TEST_ASSERT(connection->buffered_for_testing() < 32U * 1024U * 1024U);
    });
    Connection peer(Mode::Client);
    TEST_ASSERT(peer.ping(909U));
    pump(peer, sockets[1]); // READ now resumes the original WRITE, never SSL_read first.
    Event pong;
    TEST_ASSERT(wait_event(peer, sockets[1], EventType::PingAck, 0U, 3000U, &pong));
    std::vector<std::uint32_t> data_order;
    for (const auto& event : pending_events)
        if (event.type == EventType::StreamData) {
            data_order.push_back(event.stream_id);
            TEST_ASSERT(event.data.size() <= 16U * 1024U);
        }
    TEST_ASSERT(data_order.size() >= 2U && data_order[0] == first && data_order[1] == second);
    on_loop(loop, [&]() {
        TEST_ASSERT(transport->retries == 1U);
        TEST_ASSERT(transport->read_cross);
        TEST_ASSERT(!connection->closed());
        connection->close();
        loop.stop();
    });
    worker.join();
    ::close(sockets[1]);

    // Admission reserves the whole connection pipeline, not just core output.
    TEST_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    TEST_ASSERT(socket_set_nonblocking(sockets[0], true));
    EventLoop budget_loop;
    const auto eager =
        std::make_shared<EagerWriteStream>(make_socket_stream(UniqueSocket(sockets[0])));
    const auto budget_connection =
        std::make_shared<MuxConnection>(2U, 0U, eager, &budget_loop, nullptr, options);
    budget_connection->start("");
    unsigned accepted = 0U;
    bool backpressured = false;
    for (unsigned i = 0U; i < 40U; ++i) {
        std::uint32_t id;
        TEST_ASSERT(budget_connection->open_stream(&id));
        const auto result = budget_connection->send_stream(id, payload, false);
        if (result == MuxSendResult::Accepted)
            ++accepted;
        else {
            TEST_ASSERT(result == MuxSendResult::Backpressured);
            backpressured = true;
        }
        TEST_ASSERT(budget_connection->buffered_for_testing() <= 32U * 1024U * 1024U);
    }
    TEST_ASSERT(accepted > 1U && accepted < 40U && backpressured);
    TEST_ASSERT(!budget_connection->closed());
    std::uint32_t ending;
    TEST_ASSERT(budget_connection->open_stream(&ending));
    TEST_ASSERT(budget_connection->send_stream(ending, {}, true) == MuxSendResult::Accepted);
    TEST_ASSERT(
        budget_connection->send_stream(ending, string_bytes("after FIN"), false)
        == MuxSendResult::Closed
    );
    const auto marker = std::make_shared<std::promise<void>>();
    auto marker_ready = marker->get_future();
    budget_loop.post([&]() {
        // An always-writable socket cannot consume every stream before the
        // already-posted marker/timer gets a turn.
        TEST_ASSERT(budget_connection->buffered_for_testing() > 30U * 1024U * 1024U);
        TEST_ASSERT(eager->calls < 100U);
        budget_connection->close();
        budget_loop.stop();
        marker->set_value();
    });
    std::thread budget_worker([&]() { budget_loop.run(); });
    TEST_ASSERT(marker_ready.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
    budget_worker.join();
    ::close(sockets[1]);
}

void test_candidate_commit_fences_queued_rpc_without_renewing_owner() {
    const auto root = test_fs::unique_test_root("cpp-candidate-commit");
    test_fs::create_directories(root);
    DaemonConfig config;
    config.default_workdir = root.string();
    config.target = "candidate-test";
    config.daemon_id = "candidate-daemon";
    config.max_connections = 5U;
    AppMetadata metadata;
    metadata.daemon_instance_id = "candidate-instance";
    metadata.capabilities = DaemonCapabilities();
    AppSandboxState sandbox;
    MuxRpc rpc(config, metadata, sandbox);
    EventLoop loop;
    BlockingPool pool(1U, 32U);
    MuxService service(config, metadata, nullptr, &pool, {&loop}, [](std::size_t) {}, {}, &rpc);
    std::thread worker([&loop]() { loop.run(); });
    auto candidate = [&](std::uint64_t id, Connection& client, std::vector<std::uint8_t>* welcome) {
        int sockets[2];
        TEST_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
        TEST_ASSERT(socket_set_nonblocking(sockets[0], true));
        on_loop(loop, [&]() {
            TEST_ASSERT(service.adopt(id, 0U, make_socket_stream(UniqueSocket(sockets[0])), ""));
        });
        reset_pending_events();
        std::uint32_t control;
        TEST_ASSERT(client.open_stream(&control));
        send_fixture(client, sockets[1], control, MessageKind::Hello, hello_body("same-owner"));
        MessageKind kind;
        TEST_ASSERT(read_one(client, sockets[1], control, &kind, welcome));
        TEST_ASSERT(kind == MessageKind::Welcome && control == 1U);
        remote_exec::wire::Welcome value;
        TEST_ASSERT(remote_exec::mux::handshake_codec::decode_welcome(*welcome, &value));
        TEST_ASSERT(value.metadata.daemon_id == "candidate-daemon");
        TEST_ASSERT(value.metadata.daemon_instance_id == "candidate-instance");
        return sockets[1];
    };
    Connection old(Mode::Client);
    std::vector<std::uint8_t> welcome_old;
    const auto old_fd = candidate(1U, old, &welcome_old);
    TEST_ASSERT(!service.observe("same-owner")); // Hello installed no owner.
    activate_candidate(old, old_fd, 1U, welcome_old);
    const auto incumbent = service.observe("same-owner");
    TEST_ASSERT(incumbent && incumbent->valid.load());
    auto queue_write = [&](Connection& client, int fd, const std::string& path) {
        std::uint32_t stream;
        TEST_ASSERT(client.open_stream(&stream));
        remote_exec::wire::FileWriteRequest request;
        request.path = path;
        request.content = "obsolete";
        request.max_bytes = 1024U;
        send_tlv(client, fd, stream, MessageKind::FileWriteRequest, request);
        native_ping(client, fd, 881U); // Request was admitted while its worker is held.
        return stream;
    };
    {
        PoolGate gate(pool, 1U);
        const auto cancelled = queue_write(old, old_fd, "cancelled.txt");
        TEST_ASSERT(old.reset_stream(cancelled));
        pump(old, old_fd);
        native_ping(old, old_fd, 882U);
        gate.release();
        const auto drained = std::make_shared<std::promise<void>>();
        auto ready = drained->get_future();
        TEST_ASSERT(pool.post([drained]() { drained->set_value(); }));
        TEST_ASSERT(ready.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
        TEST_ASSERT(!test_fs::exists(root / "cancelled.txt"));
    }
    on_loop(loop, [&]() { config.request_timeout_ms = 50U; });
    {
        PoolGate gate(pool, 1U);
        const auto timed_out = queue_write(old, old_fd, "timeout.txt");
        MessageKind kind;
        std::vector<std::uint8_t> body;
        TEST_ASSERT(read_one(old, old_fd, timed_out, &kind, &body));
        TEST_ASSERT(kind == MessageKind::Error);
        TEST_ASSERT(test_wire_fixture::json(kind, body)["code"] == "request_timeout");
        gate.release();
        const auto drained = std::make_shared<std::promise<void>>();
        auto ready = drained->get_future();
        TEST_ASSERT(pool.post([drained]() { drained->set_value(); }));
        TEST_ASSERT(ready.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
        TEST_ASSERT(!test_fs::exists(root / "timeout.txt"));
    }
    on_loop(loop, [&]() { config.request_timeout_ms = 300000U; });
    Connection first(Mode::Client), stale(Mode::Client);
    std::vector<std::uint8_t> first_welcome, stale_welcome;
    const auto first_fd = candidate(2U, first, &first_welcome);
    const auto stale_fd = candidate(3U, stale, &stale_welcome);
    TEST_ASSERT(service.observe("same-owner") == incumbent && incumbent->valid.load());
    native_ping(old, old_fd, 883U); // Mere candidates did not fence the valid link.
    {
        PoolGate gate(pool, 1U);
        queue_write(old, old_fd, "fenced.txt");
        reset_pending_events();
        activate_candidate(first, first_fd, 1U, first_welcome);
        const auto replacement = service.observe("same-owner");
        TEST_ASSERT(replacement && replacement != incumbent && !incumbent->valid.load());
        TEST_ASSERT(replacement->owner == incumbent->owner && !incumbent->owner->expired.load());
        gate.release();
        const auto drained = std::make_shared<std::promise<void>>();
        auto ready = drained->get_future();
        TEST_ASSERT(pool.post([drained]() { drained->set_value(); }));
        TEST_ASSERT(ready.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
        TEST_ASSERT(!test_fs::exists(root / "fenced.txt"));
    }
    remote_exec::wire::Activate stale_activation;
    remote_exec::wire::Welcome stale_value;
    TEST_ASSERT(remote_exec::mux::handshake_codec::decode_welcome(stale_welcome, &stale_value));
    stale_activation.connection_id = stale_value.connection_id;
    send_fixture(
        stale,
        stale_fd,
        1U,
        MessageKind::Activate,
        remote_exec::wire::encode(stale_activation).dump()
    );
    TEST_ASSERT(wait_socket_readable(stale_fd, 3000U) > 0);
    char discard[4096];
    bool closed = false;
    const auto deadline = platform::monotonic_ms() + 3000U;
    while (!closed && platform::monotonic_ms() < deadline) {
        const auto count = ::recv(stale_fd, discard, sizeof(discard), MSG_DONTWAIT);
        if (count == 0)
            closed = true;
        else if (count < 0)
            platform::sleep_ms(1U);
    }
    TEST_ASSERT(closed);
    TEST_ASSERT(service.observe("same-owner")->id == 2U);
    reset_pending_events();
    native_ping(first, first_fd, 884U);
    Connection rejected(Mode::Client);
    std::vector<std::uint8_t> rejected_welcome;
    const auto rejected_fd = candidate(4U, rejected, &rejected_welcome);
    TEST_ASSERT(rejected.reset_stream(1U));
    pump(rejected, rejected_fd);
    reset_pending_events();
    native_ping(first, first_fd, 885U);
    TEST_ASSERT(service.observe("same-owner")->id == 2U);
    on_loop(loop, [&]() {
        service.close_all();
        loop.stop();
    });
    worker.join();
    for (const auto fd : {old_fd, first_fd, stale_fd, rejected_fd})
        ::close(fd);
    test_fs::remove_all(root);
}

void test_handshake_control_and_metadata() {
    const test_fs::path root = test_fs::unique_test_root("cpp-mux-file-rpc");
    test_fs::create_directories(root);
    DaemonConfig config;
    config.default_workdir = root.string();
    config.target = "cpp-mux-test";
    config.daemon_id = "cpp-mux-daemon";
    config.max_open_sessions = 8UL;
    config.max_connections = 1U;
    config.allow_exec = false;
    config.allow_apply_patch = false;
    config.yield_time.exec_command = YieldTimeOperationConfig(1234UL, 7000UL, 100UL);

    AppMetadata metadata;
    metadata.daemon_instance_id = "cpp-mux-instance";
    metadata.hostname = "cpp-mux-host";
    metadata.capabilities = detect_daemon_capabilities(config);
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

    std::shared_ptr<Stream> server_stream = fragmented_stream(fds[0]);
    service.adopt(1U, 0U, server_stream, std::string());
    int refused_fds[2];
    TEST_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, refused_fds) == 0);
    const auto refused = make_socket_stream(UniqueSocket(refused_fds[0]));
    TEST_ASSERT(!service.adopt(2U, 0U, refused, std::string()));
    bool reverse_refused = false;
    service.adopt_reverse(3U, refused, [&reverse_refused](bool hello) {
        TEST_ASSERT(!hello);
        reverse_refused = true;
    });
    TEST_ASSERT(reverse_refused);
    ::close(refused_fds[1]);

    std::thread loop_thread([&loop]() { loop.run(); });
    const int client_fd = fds[1];

    Connection client(Mode::Client);
    reset_pending_events();

    std::uint32_t control = 0U;
    TEST_ASSERT(client.open_stream(&control));
    pump(client, client_fd);

    const std::vector<std::uint8_t> hello =
        request_frame(MessageKind::Hello, hello_body("test-broker"));
    TEST_ASSERT(client.write_stream(control, hello.data(), 1U));
    pump(client, client_fd);

    const std::vector<std::uint8_t> target_request =
        request_frame(MessageKind::FileReadRequest, "null");
    std::uint32_t premature = 0U;
    TEST_ASSERT(client.open_stream(&premature));
    TEST_ASSERT(client.write_stream(premature, target_request.data(), target_request.size()));
    TEST_ASSERT(client.finish_stream(premature));
    pump(client, client_fd);
    Event premature_reset;
    TEST_ASSERT(
        wait_event(client, client_fd, EventType::StreamReset, premature, 3000UL, &premature_reset)
    );
    for (const auto& event : pending_events) {
        TEST_ASSERT(event.stream_id != premature || event.type != EventType::StreamData);
    }

    // Reject an early SYN even if its request data follows the complete Hello
    // in the same network batch. A later legitimate request and both FINs may
    // also be coalesced without closing the connection or dropping responses.
    std::uint32_t rejected = 0U;
    TEST_ASSERT(client.open_stream(&rejected));
    TEST_ASSERT(client.write_stream(control, hello.data() + 1U, hello.size() - 1U));
    TEST_ASSERT(client.write_stream(rejected, target_request.data(), target_request.size()));
    TEST_ASSERT(client.finish_stream(rejected));
    std::uint32_t target_stream = 0U;
    pump(client, client_fd);

    MessageKind welcome_kind = MessageKind::Error;
    std::vector<std::uint8_t> welcome_body;
    std::size_t consumed = 0U;
    TEST_ASSERT(read_one(client, client_fd, control, &welcome_kind, &welcome_body));
    TEST_ASSERT(welcome_kind == MessageKind::Welcome);
    activate_candidate(client, client_fd, control, welcome_body);

    remote_exec::wire::Welcome welcome;
    TEST_ASSERT(remote_exec::mux::handshake_codec::decode_welcome(welcome_body, &welcome));
    TEST_ASSERT(welcome.protocol_minor == remote_exec::contract::kMaxProtocolMinor);
    TEST_ASSERT(welcome.daemon_id == "cpp-mux-daemon");
    TEST_ASSERT(!welcome.connection_id.empty());
    TEST_ASSERT(!welcome.metadata.capabilities.supports_exec);
    TEST_ASSERT(!welcome.metadata.capabilities.supports_apply_patch);
    TEST_ASSERT(!welcome.metadata.supports_transcript_sink);

    TEST_ASSERT(
        wait_event(client, client_fd, EventType::StreamReset, rejected, 3000UL, &premature_reset)
    );
    for (const auto& event : pending_events) {
        TEST_ASSERT(event.stream_id != rejected || event.type != EventType::StreamData);
    }
    TEST_ASSERT(client.open_stream(&target_stream));
    TEST_ASSERT(client.write_stream(target_stream, target_request.data(), target_request.size()));
    TEST_ASSERT(client.finish_stream(target_stream));
    pump(client, client_fd);
    native_ping(client, client_fd, 7U);

    MessageKind target_kind = MessageKind::Error;
    std::vector<std::uint8_t> target_body;
    TEST_ASSERT(read_one(client, client_fd, target_stream, &target_kind, &target_body));
    TEST_ASSERT(target_kind == MessageKind::Error);
    const Json target = remote_exec::wire::encode(welcome.metadata);
    TEST_ASSERT(!target.is_discarded());
    TEST_ASSERT(target.value("target", std::string()) == "cpp-mux-test");
    TEST_ASSERT(target.value("daemon_instance_id", std::string()) == "cpp-mux-instance");
    const Json wait_policy = target["exec_yield_policy"]["exec_command"];
    TEST_ASSERT(wait_policy.value("default_ms", 0UL) == 1234UL);
    TEST_ASSERT(wait_policy.value("min_ms", 0UL) == 100UL);
    TEST_ASSERT(wait_policy.value("max_ms", 0UL) == 7000UL);

    std::uint32_t write_stream = 0U;
    TEST_ASSERT(client.open_stream(&write_stream));
    pump(client, client_fd);
    remote_exec::wire::FileWriteRequest write_request;
    write_request.path = "mux-file.txt";
    write_request.content = "alpha\nbeta\n";
    write_request.max_bytes = 1024U;
    send_tlv(client, client_fd, write_stream, MessageKind::FileWriteRequest, write_request);
    MessageKind write_kind = MessageKind::Error;
    std::vector<std::uint8_t> write_body;
    TEST_ASSERT(read_one(client, client_fd, write_stream, &write_kind, &write_body));
    TEST_ASSERT(write_kind == MessageKind::FileWriteResponse);
    const auto write = decode_tlv<remote_exec::wire::FileWriteResponse>(write_body);
    TEST_ASSERT(write.line_count == 2UL);

    std::uint32_t read_stream = 0U;
    TEST_ASSERT(client.open_stream(&read_stream));
    pump(client, client_fd);
    remote_exec::wire::FileReadRequest read_request;
    read_request.path = "mux-file.txt";
    read_request.limit = 10U;
    read_request.max_bytes = 1024U;
    send_tlv(client, client_fd, read_stream, MessageKind::FileReadRequest, read_request);
    MessageKind read_kind = MessageKind::Error;
    std::vector<std::uint8_t> read_body;
    TEST_ASSERT(read_one(client, client_fd, read_stream, &read_kind, &read_body));
    TEST_ASSERT(read_kind == MessageKind::FileReadResponse);
    const auto read = decode_tlv<remote_exec::wire::FileReadResponse>(read_body);
    TEST_ASSERT(read.output.find("alpha") != std::string::npos);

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
    Json error = test_wire_fixture::json(error_kind, error_body);
    TEST_ASSERT(!error.is_discarded());
    TEST_ASSERT(error.value("kind", std::string()) == "invalid_input");
    TEST_ASSERT(error.value("code", std::string()) == "bad_request");

    // The role owns its TCP children through half-close, cancellation and
    // removal. One live-slot makes a leaked FIN->RST child observable without
    // inspecting implementation maps or relying on fd-count sampling.
    on_loop(loop, [&config]() { config.port_forward_limits.max_active_tcp_streams = 1U; });
    UniqueSocket destination(bind_port_forward_socket("127.0.0.1:0", "tcp"));
    const auto destination_endpoint = socket_local_endpoint(destination.get());
    auto register_tcp = [&]() {
        std::uint32_t request = 0U;
        TEST_ASSERT(client.open_stream(&request));
        send_fixture(
            client,
            client_fd,
            request,
            MessageKind::ForwardRegister,
            Json{
                {"forward_id", "owned-tcp"},
                {"role", "connect"},
                {"protocol", "tcp"},
                {"listen_endpoint", "127.0.0.1:0"},
                {"connect_endpoint", destination_endpoint}
            }.dump()
        );
        MessageKind kind = MessageKind::Error;
        std::vector<std::uint8_t> body;
        TEST_ASSERT(read_one(client, client_fd, request, &kind, &body));
        TEST_ASSERT(kind == MessageKind::ForwardRegisterAck);
        TEST_ASSERT(test_wire_fixture::json(kind, body)["error"].is_null());
    };
    auto dial_tcp = [&]() {
        std::uint32_t stream = 0U;
        TEST_ASSERT(client.open_stream(&stream));
        send_fixture(
            client,
            client_fd,
            stream,
            MessageKind::ForwardDial,
            Json{{"forward_id", "owned-tcp"}, {"stream_seq", stream}, {"peer", "127.0.0.1:1"}}
                .dump()
        );
        return stream;
    };
    auto accept_tcp = [&]() {
        TEST_ASSERT(wait_socket_readable(destination.get(), 3000U) > 0);
        const SOCKET peer = ::accept(destination.get(), nullptr, nullptr);
        TEST_ASSERT(peer != INVALID_SOCKET);
        return UniqueSocket(peer);
    };
    auto remove_tcp = [&]() {
        std::uint32_t request = 0U;
        TEST_ASSERT(client.open_stream(&request));
        send_fixture(
            client,
            client_fd,
            request,
            MessageKind::ForwardRemove,
            "{\"forward_id\":\"owned-tcp\"}"
        );
        return request;
    };
    register_tcp();
    // A connector's identity is its destination; the listener's allocated port
    // may change from :0 to the actual bound endpoint on pair recovery.
    std::uint32_t repeated_connect = 0U;
    TEST_ASSERT(client.open_stream(&repeated_connect));
    send_fixture(
        client,
        client_fd,
        repeated_connect,
        MessageKind::ForwardRegister,
        Json{
            {"forward_id", "owned-tcp"},
            {"role", "connect"},
            {"protocol", "tcp"},
            {"listen_endpoint", "127.0.0.1:43210"},
            {"connect_endpoint", destination_endpoint}
        }.dump()
    );
    TEST_ASSERT(read_one(client, client_fd, repeated_connect, &target_kind, &target_body));
    TEST_ASSERT(target_kind == MessageKind::ForwardRegisterAck);
    TEST_ASSERT(test_wire_fixture::json(target_kind, target_body)["error"].is_null());
    const auto half_closed = dial_tcp();
    auto first_peer = accept_tcp();
    TEST_ASSERT(client.finish_stream(half_closed));
    pump(client, client_fd);
    TEST_ASSERT(wait_socket_readable(first_peer.get(), 3000U) > 0);
    char tcp_byte;
    TEST_ASSERT(::recv(first_peer.get(), &tcp_byte, 1U, 0) == 0);
    TEST_ASSERT(client.reset_stream(half_closed));
    pump(client, client_fd);
    native_ping(client, client_fd, 10U);
    const auto active_tcp = dial_tcp();
    auto second_peer = accept_tcp();
    const auto removing_tcp = remove_tcp();
    MessageKind removed_kind = MessageKind::Error;
    std::vector<std::uint8_t> removed_body;
    TEST_ASSERT(read_one(client, client_fd, removing_tcp, &removed_kind, &removed_body));
    TEST_ASSERT(removed_kind == MessageKind::ForwardRemoveAck);
    Event stopped_tcp;
    TEST_ASSERT(
        wait_event(client, client_fd, EventType::StreamReset, active_tcp, 3000U, &stopped_tcp)
    );
    TEST_ASSERT(wait_socket_readable(second_peer.get(), 3000U) > 0);
    TEST_ASSERT(::recv(second_peer.get(), &tcp_byte, 1U, 0) == 0);

    // A queued connect stays owned after removal. Its late socket must be
    // released before ACK; no fresh watcher may be installed by its callback.
    register_tcp();
    {
        PoolGate blocked(pool, 4U);
        const auto queued = dial_tcp();
        native_ping(client, client_fd, 11U);
        const auto removing = remove_tcp();
        native_ping(client, client_fd, 12U);
        Event premature_ack;
        TEST_ASSERT(
            !wait_event(client, client_fd, EventType::StreamData, removing, 20U, &premature_ack)
        );
        blocked.release();
        TEST_ASSERT(read_one(client, client_fd, removing, &removed_kind, &removed_body));
        TEST_ASSERT(removed_kind == MessageKind::ForwardRemoveAck);
        TEST_ASSERT(
            wait_event(client, client_fd, EventType::StreamReset, queued, 3000U, &stopped_tcp)
        );
        auto late_peer = accept_tcp();
        TEST_ASSERT(wait_socket_readable(late_peer.get(), 3000U) > 0);
        TEST_ASSERT(::recv(late_peer.get(), &tcp_byte, 1U, 0) == 0);
    }
    register_tcp();
    const auto final_remove = remove_tcp();
    TEST_ASSERT(read_one(client, client_fd, final_remove, &removed_kind, &removed_body));
    TEST_ASSERT(removed_kind == MessageKind::ForwardRemoveAck);

    const int udp_socket = ::socket(AF_INET, SOCK_DGRAM, 0);
    TEST_ASSERT(udp_socket >= 0);
    sockaddr_in udp_address;
    std::memset(&udp_address, 0, sizeof(udp_address));
    udp_address.sin_family = AF_INET;
    udp_address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    TEST_ASSERT(
        ::bind(udp_socket, reinterpret_cast<const sockaddr*>(&udp_address), sizeof(udp_address))
        == 0
    );
    socklen_t udp_address_len = sizeof(udp_address);
    TEST_ASSERT(
        ::getsockname(udp_socket, reinterpret_cast<sockaddr*>(&udp_address), &udp_address_len) == 0
    );
    on_loop(loop, [&config]() { config.port_forward_limits.max_udp_binds = 1U; });
    remote_exec::wire::ForwardRegister udp_registration;
    udp_registration.forward_id = "fragmented-udp";
    udp_registration.role = remote_exec::wire::ForwardRole::Connect;
    udp_registration.protocol = remote_exec::wire::ForwardProtocol::Udp;
    udp_registration.listen_endpoint = "127.0.0.1:0";
    udp_registration.connect_endpoint = "127.0.0.1:" + std::to_string(ntohs(udp_address.sin_port));
    std::uint32_t udp_register_stream = 0U;
    TEST_ASSERT(client.open_stream(&udp_register_stream));
    send_fixture(
        client,
        client_fd,
        udp_register_stream,
        MessageKind::ForwardRegister,
        remote_exec::wire::encode(udp_registration).dump()
    );
    MessageKind udp_kind = MessageKind::Error;
    std::vector<std::uint8_t> udp_body;
    TEST_ASSERT(read_one(client, client_fd, udp_register_stream, &udp_kind, &udp_body));
    TEST_ASSERT(udp_kind == MessageKind::ForwardRegisterAck);
    const auto registration_result = test_wire_fixture::json(udp_kind, udp_body);
    TEST_ASSERT(registration_result.find("error") == registration_result.end());
    auto dial_udp = [&]() {
        std::uint32_t stream_id = 0U;
        TEST_ASSERT(client.open_stream(&stream_id));
        remote_exec::wire::ForwardDial dial;
        dial.forward_id = udp_registration.forward_id;
        dial.stream_seq = stream_id;
        dial.peer = "127.0.0.1:12345";
        send_fixture(
            client,
            client_fd,
            stream_id,
            MessageKind::ForwardDial,
            remote_exec::wire::encode(dial).dump()
        );
        return stream_id;
    };
    const std::uint32_t invalid_udp = dial_udp();
    send_fixture(
        client,
        client_fd,
        invalid_udp,
        MessageKind::DatagramHeader,
        "{\"peer\":\"127.0.0.1:12345\",\"length\":2}"
    );
    const auto bad_datagram = request_frame(MessageKind::RawData, "x");
    TEST_ASSERT(client.write_stream(invalid_udp, bad_datagram.data(), bad_datagram.size()));
    pump(client, client_fd);
    Event reset;
    TEST_ASSERT(wait_event(client, client_fd, EventType::StreamReset, invalid_udp, 3000U, &reset));
    TEST_ASSERT(wait_socket_readable(udp_socket, 20U) == 0);
    // Unclassified streams have a finite first-frame wait, including a SYN
    // with no data. An established forwarding stream remains usable after
    // that deadline; native Ping and other requests stay independent.
    std::uint32_t empty_preface = 0U;
    std::uint32_t partial_preface = 0U;
    TEST_ASSERT(client.open_stream(&empty_preface));
    TEST_ASSERT(client.open_stream(&partial_preface));
    TEST_ASSERT(client.write_stream(partial_preface, target_request.data(), 1U));
    pump(client, client_fd);
    const std::uint32_t valid_udp = dial_udp();
    native_ping(client, client_fd, 8U);
    std::uint32_t independent = 0U;
    TEST_ASSERT(client.open_stream(&independent));
    send_fixture(client, client_fd, independent, MessageKind::FileReadRequest, "null");
    TEST_ASSERT(read_one(client, client_fd, independent, &target_kind, &target_body));
    TEST_ASSERT(target_kind == MessageKind::Error);
    TEST_ASSERT(
        wait_event(client, client_fd, EventType::StreamReset, empty_preface, 11000UL, &reset)
    );
    TEST_ASSERT(
        wait_event(client, client_fd, EventType::StreamReset, partial_preface, 3000UL, &reset)
    );
    native_ping(client, client_fd, 9U);
    send_fixture(
        client,
        client_fd,
        valid_udp,
        MessageKind::DatagramHeader,
        "{\"peer\":\"127.0.0.1:12345\",\"length\":0}"
    );
    const auto empty_datagram = request_frame(MessageKind::RawData, "");
    TEST_ASSERT(client.write_stream(valid_udp, empty_datagram.data(), empty_datagram.size()));
    pump(client, client_fd);
    TEST_ASSERT(wait_socket_readable(udp_socket, 3000U) > 0);
    char datagram_byte;
    TEST_ASSERT(::recv(udp_socket, &datagram_byte, 1U, 0) == 0);
    // A new source peer replaces the oldest idle peer at the local cap.
    send_fixture(
        client,
        client_fd,
        valid_udp,
        MessageKind::DatagramHeader,
        "{\"peer\":\"127.0.0.1:12346\",\"length\":1}"
    );
    const auto next_datagram = request_frame(MessageKind::RawData, "z");
    TEST_ASSERT(client.write_stream(valid_udp, next_datagram.data(), next_datagram.size()));
    pump(client, client_fd);
    TEST_ASSERT(wait_socket_readable(udp_socket, 3000U) > 0);
    TEST_ASSERT(::recv(udp_socket, &datagram_byte, 1U, 0) == 1 && datagram_byte == 'z');
    std::uint32_t remove_udp = 0U;
    TEST_ASSERT(client.open_stream(&remove_udp));
    send_fixture(
        client,
        client_fd,
        remove_udp,
        MessageKind::ForwardRemove,
        "{\"forward_id\":\"fragmented-udp\"}"
    );
    TEST_ASSERT(read_one(client, client_fd, remove_udp, &udp_kind, &udp_body));
    TEST_ASSERT(udp_kind == MessageKind::ForwardRemoveAck);
    TEST_ASSERT(wait_event(client, client_fd, EventType::StreamReset, valid_udp, 3000U, &reset));
    ::close(udp_socket);

    // Every truncated request prefix must fail without dispatching the write,
    // while the next complete request on this same connection still succeeds.
    remote_exec::wire::FileWriteRequest mutation_request;
    mutation_request.path = "uncommitted.txt";
    mutation_request.content = "value";
    mutation_request.max_bytes = 1024U;
    const auto mutation = remote_exec::mux::encode_envelope(
        MessageKind::FileWriteRequest,
        remote_exec::id_tlv::encode(mutation_request, remote_exec::contract::kMaxProtocolMinor)
    );
    for (std::size_t cut = 0U; cut < mutation.size(); ++cut) {
        std::uint32_t interrupted = 0U;
        TEST_ASSERT(client.open_stream(&interrupted));
        if (cut != 0U) {
            TEST_ASSERT(client.write_stream(interrupted, mutation.data(), cut));
        }
        TEST_ASSERT(client.finish_stream(interrupted));
        pump(client, client_fd);
        MessageKind error_kind = MessageKind::Hello;
        std::vector<std::uint8_t> error_body;
        TEST_ASSERT(read_one(client, client_fd, interrupted, &error_kind, &error_body));
        TEST_ASSERT(error_kind == MessageKind::Error);
        TEST_ASSERT(!test_fs::exists(root / "uncommitted.txt"));
    }
    std::uint32_t completed = 0U;
    TEST_ASSERT(client.open_stream(&completed));
    TEST_ASSERT(client.write_stream(completed, mutation.data(), mutation.size()));
    TEST_ASSERT(client.finish_stream(completed));
    pump(client, client_fd);
    MessageKind completion_kind = MessageKind::Error;
    std::vector<std::uint8_t> completion_body;
    TEST_ASSERT(read_one(client, client_fd, completed, &completion_kind, &completion_body));
    TEST_ASSERT(completion_kind == MessageKind::FileWriteResponse);
    TEST_ASSERT(read_text_file(root / "uncommitted.txt") == "value");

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
    return read_buffered(client, fd, stream_id, &pending_frames[stream_id], kind, body);
}

bool read_buffered(
    Connection& client,
    int fd,
    std::uint32_t stream_id,
    std::vector<std::uint8_t>* pending,
    MessageKind* kind,
    std::vector<std::uint8_t>* body
) {
    const auto deadline = platform::monotonic_ms() + 3000U;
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
        if (platform::monotonic_ms() >= deadline) {
            return false;
        }
        for (const auto& event : pending_events) {
            if (event.stream_id == stream_id
                && (event.type == EventType::StreamClosed
                    || event.type == EventType::StreamReset)) {
                return false;
            }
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

void send_fixture(
    Connection& client,
    int fd,
    std::uint32_t stream_id,
    MessageKind kind,
    const std::string& body
) {
    const std::vector<std::uint8_t> frame = request_frame(kind, body);
    for (std::size_t offset = 0U; offset < frame.size(); ++offset) {
        TEST_ASSERT(client.write_stream(stream_id, frame.data() + offset, 1U));
        pump(client, fd);
    }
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
    std::shared_ptr<Stream> server_stream = fragmented_stream(fds[0]);
    service.adopt(1U, 0U, server_stream, std::string());

    std::thread loop_thread([&loop]() { loop.run(); });
    const int client_fd = fds[1];

    Connection client(Mode::Client);
    reset_pending_events();
    std::uint32_t control = 0U;
    TEST_ASSERT(client.open_stream(&control));
    pump(client, client_fd);
    send_fixture(client, client_fd, control, MessageKind::Hello, hello_body("test-broker"));
    MessageKind welcome_kind = MessageKind::Error;
    std::vector<std::uint8_t> welcome_body;
    TEST_ASSERT(read_one(client, client_fd, control, &welcome_kind, &welcome_body));
    TEST_ASSERT(welcome_kind == MessageKind::Welcome);
    activate_candidate(client, client_fd, control, welcome_body);
    remote_exec::wire::Welcome welcome;
    TEST_ASSERT(remote_exec::mux::handshake_codec::decode_welcome(welcome_body, &welcome));
    TEST_ASSERT(welcome.metadata.supports_transcript_sink);

    std::uint32_t sink = 0U;
    TEST_ASSERT(client.open_stream(&sink));
    pump(client, client_fd);
    send_fixture(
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
        const Json error = test_wire_fixture::json(kind, body);
        TEST_FAIL_MESSAGE(error.dump());
    }
    TEST_ASSERT(kind == MessageKind::TranscriptOpenResult);
    const Json opened = test_wire_fixture::json(kind, body);
    TEST_ASSERT(!opened.is_discarded());
    const std::string transcript_path = opened.value("path", std::string());
    TEST_ASSERT(!transcript_path.empty());
    TEST_ASSERT(opened.value("received_offset", 1UL) == 0UL);

    send_fixture(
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
    Json ack = test_wire_fixture::json(kind, body);
    TEST_ASSERT(ack.value("through_offset", 0UL) == 5UL);

    send_fixture(
        client,
        client_fd,
        sink,
        MessageKind::TranscriptRead,
        "{\"from_offset\":0,\"max_bytes\":64}"
    );
    TEST_ASSERT(read_buffered(client, client_fd, sink, &pending, &kind, &body));
    TEST_ASSERT(kind == MessageKind::TranscriptReadResult);
    Json read = test_wire_fixture::json(kind, body);
    TEST_ASSERT(read.value("from_offset", 1UL) == 0UL);
    TEST_ASSERT(read.value("length", 0UL) == 5UL);
    TEST_ASSERT(read.value("total_bytes", 0UL) == 5UL);
    TEST_ASSERT(read_buffered(client, client_fd, sink, &pending, &kind, &body));
    TEST_ASSERT(kind == MessageKind::RawData);
    TEST_ASSERT(bytes_string(body) == "hello");

    std::uint32_t interrupted_sink = 0U;
    TEST_ASSERT(client.open_stream(&interrupted_sink));
    send_fixture(
        client,
        client_fd,
        interrupted_sink,
        MessageKind::TranscriptOpen,
        "{\"public_session_id\":\"sess_cpp_sink\"}"
    );
    TEST_ASSERT(read_one(client, client_fd, interrupted_sink, &kind, &body));
    TEST_ASSERT(kind == MessageKind::TranscriptOpenResult);
    send_fixture(
        client,
        client_fd,
        interrupted_sink,
        MessageKind::TranscriptAppendHeader,
        "{\"from_offset\":5,\"length\":3}"
    );
    const auto partial_payload = request_frame(MessageKind::RawData, "bad");
    TEST_ASSERT(
        client.write_stream(interrupted_sink, partial_payload.data(), partial_payload.size() - 1U)
    );
    TEST_ASSERT(client.finish_stream(interrupted_sink));
    pump(client, client_fd);
    TEST_ASSERT(read_one(client, client_fd, interrupted_sink, &kind, &body));
    TEST_ASSERT(kind == MessageKind::Error);
    TEST_ASSERT(read_text_file(test_fs::path(transcript_path)) == "hello");

    send_fixture(
        client,
        client_fd,
        sink,
        MessageKind::TranscriptSeal,
        remote_exec::wire::encode(test_exec::seal(5U)).dump()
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
    service.adopt(1U, 0U, fragmented_stream(fds[0]), std::string());
    std::thread loop_thread([&loop]() { loop.run(); });
    const int client_fd = fds[1];

    Connection client(Mode::Client);
    reset_pending_events();
    std::uint32_t control = 0U;
    TEST_ASSERT(client.open_stream(&control));
    pump(client, client_fd);
    send_fixture(client, client_fd, control, MessageKind::Hello, hello_body("broker-a"));
    MessageKind kind = MessageKind::Error;
    std::vector<std::uint8_t> body;
    TEST_ASSERT(read_one(client, client_fd, control, &kind, &body));
    TEST_ASSERT(kind == MessageKind::Welcome);
    activate_candidate(client, client_fd, control, body);

    std::uint32_t sink = 0U;
    TEST_ASSERT(client.open_stream(&sink));
    pump(client, client_fd);
    send_fixture(
        client,
        client_fd,
        sink,
        MessageKind::TranscriptOpen,
        "{\"public_session_id\":\"sess_cpp_rotation\"}"
    );
    std::vector<std::uint8_t> pending;
    TEST_ASSERT(read_buffered(client, client_fd, sink, &pending, &kind, &body));
    TEST_ASSERT(kind == MessageKind::TranscriptOpenResult);
    const Json opened = test_wire_fixture::json(kind, body);
    const std::string transcript_path = opened.value("path", std::string());
    TEST_ASSERT(!transcript_path.empty());

    send_fixture(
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
    Json ack = test_wire_fixture::json(kind, body);
    TEST_ASSERT(ack.value("through_offset", 0UL) == 4UL);

    send_fixture(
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
    ack = test_wire_fixture::json(kind, body);
    TEST_ASSERT(ack.value("through_offset", 0UL) == 8UL);

    send_fixture(
        client,
        client_fd,
        sink,
        MessageKind::TranscriptRead,
        "{\"from_offset\":0,\"max_bytes\":64}"
    );
    TEST_ASSERT(read_buffered(client, client_fd, sink, &pending, &kind, &body));
    TEST_ASSERT(kind == MessageKind::TranscriptReadResult);
    const Json read = test_wire_fixture::json(kind, body);
    TEST_ASSERT(read.value("from_offset", 0UL) == 4UL);
    TEST_ASSERT(read.value("length", 0UL) == 4UL);
    TEST_ASSERT(read.value("total_bytes", 0UL) == 8UL);
    TEST_ASSERT(read_buffered(client, client_fd, sink, &pending, &kind, &body));
    TEST_ASSERT(kind == MessageKind::RawData);
    TEST_ASSERT(bytes_string(body) == "bbbb");

    send_fixture(
        client,
        client_fd,
        sink,
        MessageKind::TranscriptSeal,
        remote_exec::wire::encode(test_exec::seal(8U)).dump()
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
    TEST_ASSERT(reloaded.open_session("sess_cpp_rotation", &reopened, &reopen_error));
    TEST_ASSERT(reopened.earliest_offset == 4UL);
    TEST_ASSERT(reopened.total_bytes == 8UL);

    test_fs::remove_all(root);
}

void test_transfer_writer_terminal_ownership() {
    const auto root = test_fs::unique_test_root("cpp-transfer-owner");
    test_fs::create_directories(root);
    const auto stop = std::make_shared<transfer_stream::StopSignal>();
    const auto plan_for = [&](const std::string& destination) {
        transfer_stream::PreparedImport plan;
        plan.overwrite = TransferOverwrite::Replace;
        plan.destination_existed = true;
        plan.root_paths.push_back(destination);
        remote_exec::wire::Root source;
        source.name = "root";
        source.kind = remote_exec::wire::RootKind::Directory;
        plan.roots.push_back(source);
        plan.accept.root_plan.push_back("root");
        plan.limits = default_transfer_limit_config();
        plan.stop = stop;
        return plan;
    };
    const auto destination = root / "destination";
    test_fs::create_directories(destination);
    test_fs::write_file_bytes(destination / "stale-a", "keep");
    test_fs::write_file_bytes(destination / "stale-b", "keep");
    auto plan = plan_for(destination.string());
    plan.authorizer = [stop](const std::string& path) {
        if (path.find("stale-") != std::string::npos)
            stop->cancel();
    };
    transfer_stream::ImportWriter writer(plan);
    writer.begin_root(0U, "root");
    remote_exec::wire::EntryStart entry;
    entry.kind = remote_exec::wire::EntryKind::File;
    entry.rel_path = "new";
    entry.size = 3U;
    writer.begin_entry(entry);
    writer.data(string_bytes("abc"));
    writer.end_entry();
    bool cancelled = false;
    try {
        (void)writer.finish();
    } catch (const TransferFailure&) {
        cancelled = true;
    }
    TEST_ASSERT(cancelled);
    const auto partial = writer.abort();
    TEST_ASSERT(partial.destination_state == remote_exec::wire::DestinationState::Partial);
    TEST_ASSERT(partial.files == 1U && partial.bytes == 3U);
    TEST_ASSERT(partial.committed_roots.empty());
    TEST_ASSERT(
        test_fs::exists(destination / "stale-a") || test_fs::exists(destination / "stale-b")
    );
    TEST_ASSERT(read_text_file(destination / "new") == "abc");
    TEST_ASSERT(
        remote_exec::wire::encode(writer.abort()).dump()
        == remote_exec::wire::encode(partial).dump()
    );

    // A delayed buffered-write error is a failed entry, with its accepted
    // bytes retained in the one terminal snapshot.
    stop->requested.store(false);
    auto full_plan = plan_for("/dev/full");
    full_plan.overwrite = TransferOverwrite::Merge;
    transfer_stream::ImportWriter full(full_plan);
    full.begin_root(0U, "root");
    entry.rel_path.clear();
    full.begin_entry(entry);
    full.data(string_bytes("abc"));
    bool close_failed = false;
    try {
        full.end_entry();
    } catch (const TransferFailure& failure) {
        close_failed = failure.code == TransferRpcCode::Internal;
    }
    TEST_ASSERT(close_failed);
    const auto failed = full.abort();
    TEST_ASSERT(failed.files == 0U && failed.bytes == 3U);
    TEST_ASSERT(failed.committed_roots.empty());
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
    test_fs::write_file_bytes(source / "empty-file", "");
    test_fs::create_directories(source / "empty-directory");
    test_fs::create_symlink("a.txt", source / "link");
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
    BlockingPool pool(1U, 64U);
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
    std::shared_ptr<Stream> server_stream = fragmented_stream(fds[0]);
    service.adopt(1U, 0U, server_stream, std::string());

    std::thread loop_thread([&loop]() { loop.run(); });
    const int client_fd = fds[1];

    Connection client(Mode::Client);
    reset_pending_events();
    std::uint32_t control = 0U;
    TEST_ASSERT(client.open_stream(&control));
    pump(client, client_fd);
    send_fixture(client, client_fd, control, MessageKind::Hello, hello_body("transfer-broker"));
    MessageKind welcome_kind = MessageKind::Error;
    std::vector<std::uint8_t> welcome_body;
    TEST_ASSERT(read_one(client, client_fd, control, &welcome_kind, &welcome_body));
    TEST_ASSERT(welcome_kind == MessageKind::Welcome);
    activate_candidate(client, client_fd, control, welcome_body);

    remote_exec::wire::ExportOpen export_open;
    export_open.transfer_id = "transfer-1";
    export_open.sources.push_back(source.string());
    export_open.symlink_mode = remote_exec::wire::TransferSymlinkMode::Preserve;
    export_open.compression = remote_exec::wire::TransferCompression::None;

    std::uint32_t export_stream = 0U;
    TEST_ASSERT(client.open_stream(&export_stream));
    pump(client, client_fd);
    send_fixture(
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
        remote_exec::wire::decode(test_wire_fixture::json(kind, body), &roots, &decode_error)
    );
    TEST_ASSERT(roots.roots.size() == 1U);

    remote_exec::wire::TransferAccept accept;
    accept.compression = remote_exec::wire::TransferCompression::None;
    accept.destination_mode = remote_exec::wire::TransferMode::Exact;
    for (std::size_t i = 0; i < roots.roots.size(); ++i) {
        accept.root_plan.push_back(roots.roots[i].name);
    }
    send_fixture(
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
    import_open.roots = roots.roots;

    std::uint32_t import_stream = 0U;
    TEST_ASSERT(client.open_stream(&import_stream));
    pump(client, client_fd);
    send_fixture(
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
    send_fixture(
        client,
        client_fd,
        import_stream,
        MessageKind::TransferComplete,
        remote_exec::wire::encode(remote_exec::wire::TransferComplete()).dump()
    );

    TEST_ASSERT(client.finish_stream(import_stream));
    pump(client, client_fd);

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
    TEST_ASSERT(read_text_file(destination / "source" / "empty-file").empty());
    TEST_ASSERT(test_fs::is_directory(destination / "source" / "empty-directory"));
    TEST_ASSERT(test_fs::read_symlink(destination / "source" / "link").string() == "a.txt");

    const auto open_import = [&](const remote_exec::wire::ImportOpen& request,
                                 remote_exec::wire::TransferAccept* accepted) {
        std::uint32_t id = 0U;
        TEST_ASSERT(client.open_stream(&id));
        send_fixture(
            client,
            client_fd,
            id,
            MessageKind::ImportOpen,
            remote_exec::wire::encode(request).dump()
        );
        std::vector<std::uint8_t> received;
        MessageKind received_kind = MessageKind::Error;
        std::vector<std::uint8_t> received_body;
        TEST_ASSERT(
            read_buffered(client, client_fd, id, &received, &received_kind, &received_body)
        );
        TEST_ASSERT(received_kind == MessageKind::TransferAccept);
        std::string error;
        TEST_ASSERT(
            remote_exec::wire::decode(
                test_wire_fixture::json(received_kind, received_body),
                accepted,
                &error
            )
        );
        return id;
    };
    const auto expect_error = [&](std::uint32_t id, const std::string& code) {
        std::vector<std::uint8_t> received;
        MessageKind received_kind = MessageKind::TransferComplete;
        std::vector<std::uint8_t> received_body;
        TEST_ASSERT(
            read_buffered(client, client_fd, id, &received, &received_kind, &received_body)
        );
        TEST_ASSERT(received_kind == MessageKind::Error);
        const Json error = test_wire_fixture::json(received_kind, received_body);
        TEST_ASSERT(error["code"] == code);
        TEST_ASSERT(error["details"].contains("partial"));
        TEST_ASSERT(error["details"]["partial"]["files"] == error["details"]["files_copied"]);
        return error;
    };
    const auto root_start = [&](std::uint32_t id, std::uint32_t index, const std::string& name) {
        remote_exec::wire::RootStart frame;
        frame.root_index = index;
        frame.name = name;
        send_fixture(
            client,
            client_fd,
            id,
            MessageKind::RootStart,
            remote_exec::wire::encode(frame).dump()
        );
    };
    const auto drain_pool = [&]() {
        const auto done = std::make_shared<std::promise<void>>();
        auto ready = done->get_future();
        TEST_ASSERT(pool.post([done]() { done->set_value(); }));
        TEST_ASSERT(ready.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
        on_loop(loop, []() {});
    };
    remote_exec::wire::ImportOpen request = import_open;
    request.destination = (root / "invalid-import").string();
    request.mode = remote_exec::wire::TransferMode::Exact;
    request.overwrite = remote_exec::wire::TransferOverwrite::Replace;
    remote_exec::wire::TransferAccept accepted;

    // Complete is a business result, not permission to omit planned roots.
    std::uint32_t id = open_import(request, &accepted);
    send_fixture(
        client,
        client_fd,
        id,
        MessageKind::TransferComplete,
        remote_exec::wire::encode(remote_exec::wire::TransferComplete()).dump()
    );
    TEST_ASSERT(
        expect_error(id, "bad_request")["details"]["partial"]["destination_state"] == "unchanged"
    );
    TEST_ASSERT(!test_fs::exists(root / "invalid-import"));

    id = open_import(request, &accepted);
    send_fixture(client, client_fd, id, MessageKind::TransferComplete, "null");
    (void)expect_error(id, "bad_request");
    id = open_import(request, &accepted);
    send_fixture(client, client_fd, id, MessageKind::Roots, "{}");
    (void)expect_error(id, "bad_request");
    id = open_import(request, &accepted);
    root_start(id, 0U, "wrong-root-name");
    (void)expect_error(id, "bad_request");
    id = open_import(request, &accepted);
    root_start(id, 0U, accepted.root_plan[0]);
    root_start(id, 0U, accepted.root_plan[0]);
    (void)expect_error(id, "bad_request");

    request.mode = remote_exec::wire::TransferMode::IntoDirectory;
    remote_exec::wire::Root second_root = request.roots[0];
    second_root.name = "second-root";
    request.roots.push_back(second_root);
    id = open_import(request, &accepted);
    root_start(id, 0U, accepted.root_plan[0]);
    send_fixture(
        client,
        client_fd,
        id,
        MessageKind::TransferComplete,
        remote_exec::wire::encode(remote_exec::wire::TransferComplete()).dump()
    );
    (void)expect_error(id, "bad_request");
    request.roots.pop_back();
    request.mode = remote_exec::wire::TransferMode::Exact;

    id = open_import(request, &accepted);
    root_start(id, 0U, accepted.root_plan[0]);
    remote_exec::wire::EntryStart entry;
    entry.root_index = 0U;
    entry.kind = remote_exec::wire::EntryKind::File;
    entry.size = 5U;
    send_fixture(
        client,
        client_fd,
        id,
        MessageKind::EntryStart,
        remote_exec::wire::encode(entry).dump()
    );
    send_fixture(client, client_fd, id, MessageKind::EntryEnd, "null");
    TEST_ASSERT(expect_error(id, "bad_request")["details"]["partial"]["files"] == 0U);

    id = open_import(request, &accepted);
    root_start(id, 0U, accepted.root_plan[0]);
    entry.size = config.transfer_limits.max_entry_bytes + 1U;
    send_fixture(
        client,
        client_fd,
        id,
        MessageKind::EntryStart,
        remote_exec::wire::encode(entry).dump()
    );
    const Json limited = expect_error(id, "transfer_limit_exceeded");
    TEST_ASSERT(limited["kind"] == "resource_exhausted");
    TEST_ASSERT(limited["details"]["partial"]["files"] == 0U);
    entry.size = 5U;

    id = open_import(request, &accepted);
    root_start(id, 0U, accepted.root_plan[0]);
    send_fixture(
        client,
        client_fd,
        id,
        MessageKind::EntryStart,
        remote_exec::wire::encode(entry).dump()
    );
    TEST_ASSERT(client.finish_stream(id));
    pump(client, client_fd);
    TEST_ASSERT(expect_error(id, "bad_request")["details"]["partial"]["files"] == 0U);

    // Preserve an upstream error and unknown details while attaching the final
    // destination snapshot; an unfinished file must not count as copied.
    request.destination = (root / "partial-import").string();
    id = open_import(request, &accepted);
    root_start(id, 0U, accepted.root_plan[0]);
    send_fixture(
        client,
        client_fd,
        id,
        MessageKind::EntryStart,
        remote_exec::wire::encode(entry).dump()
    );
    const auto data = remote_exec::mux::encode_envelope(MessageKind::RawData, string_bytes("abc"));
    TEST_ASSERT(client.write_stream(id, data.data(), data.size()));
    remote_exec::wire::Error upstream;
    upstream.kind = "unavailable";
    upstream.code = "source_test_failure";
    upstream.message = "original source failure";
    upstream.retryable = true;
    upstream.details.set("original", remote_exec::id_tlv::ExtensionValue::string("preserved"));
    send_fixture(
        client,
        client_fd,
        id,
        MessageKind::Error,
        remote_exec::wire::encode(upstream).dump()
    );
    const Json error = expect_error(id, upstream.code);
    TEST_ASSERT(error["kind"] == upstream.kind && error["message"] == upstream.message);
    TEST_ASSERT(error["retryable"] == true);
    TEST_ASSERT(error["details"]["original"] == "preserved");
    TEST_ASSERT(error["details"]["partial"]["bytes"] == 3U);
    TEST_ASSERT(error["details"]["partial"]["files"] == 0U);
    TEST_ASSERT(read_text_file(root / "partial-import") == "abc");

    request.destination = (destination / "source" / "a.txt").string();
    request.overwrite = remote_exec::wire::TransferOverwrite::Fail;
    id = open_import(request, &accepted);
    root_start(id, 0U, accepted.root_plan[0]);
    send_fixture(
        client,
        client_fd,
        id,
        MessageKind::EntryStart,
        remote_exec::wire::encode(entry).dump()
    );
    const Json collision = expect_error(id, "transfer_destination_exists");
    TEST_ASSERT(collision["kind"] == "conflict");
    TEST_ASSERT(collision["details"]["partial"]["destination_state"] == "unchanged");
    TEST_ASSERT(collision["details"]["files_copied"] == 0U);
    TEST_ASSERT(read_text_file(destination / "source" / "a.txt") == "hello");

    // A queued ImportOpen remains read-only after reset, even though the pool
    // subsequently executes its accepted task.
    request.destination = (root / "queued-parent" / "out").string();
    request.overwrite = remote_exec::wire::TransferOverwrite::Replace;
    {
        PoolGate gate(pool, 1U);
        TEST_ASSERT(client.open_stream(&id));
        send_fixture(
            client,
            client_fd,
            id,
            MessageKind::ImportOpen,
            remote_exec::wire::encode(request).dump()
        );
        native_ping(client, client_fd, 701U);
        TEST_ASSERT(client.reset_stream(id));
        pump(client, client_fd);
        native_ping(client, client_fd, 702U);
        gate.release();
        drain_pool();
    }
    TEST_ASSERT(!test_fs::exists(root / "queued-parent"));

    // RST while a complete batch (including Finish/prune) is queued must stop
    // the worker, not merely suppress its eventual response.
    request.destination = (root / "cancelled-batch").string();
    test_fs::create_directories(root / "cancelled-batch");
    test_fs::write_file_bytes(root / "cancelled-batch" / "stale.txt", "keep");
    id = open_import(request, &accepted);
    {
        PoolGate gate(pool, 1U);
        remote_exec::wire::RootStart begin;
        begin.name = accepted.root_plan[0];
        std::vector<std::uint8_t> batch =
            request_frame(MessageKind::RootStart, remote_exec::wire::encode(begin).dump());
        entry.rel_path = "late.txt";
        entry.size = 0U;
        const auto start =
            request_frame(MessageKind::EntryStart, remote_exec::wire::encode(entry).dump());
        batch.insert(batch.end(), start.begin(), start.end());
        const auto end = request_frame(
            MessageKind::EntryEnd,
            remote_exec::wire::encode(remote_exec::wire::EntryEnd()).dump()
        );
        batch.insert(batch.end(), end.begin(), end.end());
        const auto finish = request_frame(
            MessageKind::TransferComplete,
            remote_exec::wire::encode(remote_exec::wire::TransferComplete()).dump()
        );
        batch.insert(batch.end(), finish.begin(), finish.end());
        TEST_ASSERT(client.write_stream(id, batch.data(), batch.size()));
        pump(client, client_fd);
        native_ping(client, client_fd, 703U);
        TEST_ASSERT(client.reset_stream(id));
        pump(client, client_fd);
        native_ping(client, client_fd, 704U);
        gate.release();
        drain_pool();
    }
    TEST_ASSERT(!test_fs::exists(root / "cancelled-batch" / "late.txt"));
    TEST_ASSERT(read_text_file(root / "cancelled-batch" / "stale.txt") == "keep");

    loop.post([&service, &loop]() {
        service.close_all();
        loop.stop();
    });
    loop_thread.join();
    ::close(client_fd);
    test_fs::remove_all(root);
}

template <typename Request>
remote_exec::wire::ExecControlResponse exec_control(
    Connection& client,
    int fd,
    MessageKind request_kind,
    const Request& request
) {
    std::uint32_t stream = 0U;
    TEST_ASSERT(client.open_stream(&stream));
    pump(client, fd);
    const auto body_json = remote_exec::wire::encode(request);
    send_fixture(
        client,
        fd,
        stream,
        request_kind,
        (request_kind == MessageKind::ExecOpen ? Json{{"kind", "start"}, {"value", body_json}}
                                               : body_json)
            .dump()
    );
    MessageKind kind = MessageKind::Error;
    std::vector<std::uint8_t> body;
    TEST_ASSERT(read_one(client, fd, stream, &kind, &body));
    TEST_ASSERT(
        kind
        == (request_kind == MessageKind::ExecOpen ? MessageKind::ExecOpened
                                                  : MessageKind::ExecWriteResponse)
    );
    const Json value = test_wire_fixture::json(kind, body);
    TEST_ASSERT(!value.is_discarded());
    TEST_ASSERT(value.find("output") == value.end());
    TEST_ASSERT(value.find("running") == value.end());
    remote_exec::wire::ExecControlResponse response;
    std::string error;
    TEST_ASSERT(remote_exec::wire::decode(value, &response, &error));
    TEST_ASSERT(!response.daemon_session_id.empty());
    TEST_ASSERT(!response.daemon_instance_id.empty());
    if (request_kind == MessageKind::ExecOpen) {
        send_fixture(client, fd, stream, MessageKind::ExecTakeover, "{}");
        started_exec_streams[response.daemon_session_id] = stream;
    } else {
        TEST_ASSERT(client.finish_stream(stream));
        pump(client, fd);
    }
    return response;
}

struct CollectedExec {
    std::string output;
    int exit_code;
};

CollectedExec collect_exec(Connection& client, int fd, const std::string& session_id) {
    std::uint32_t stream = 0U;
    const auto initial = started_exec_streams.find(session_id);
    if (initial != started_exec_streams.end()) {
        stream = initial->second;
        started_exec_streams.erase(initial);
    } else {
        TEST_ASSERT(client.open_stream(&stream));
        pump(client, fd);
        remote_exec::wire::ExecResume resume;
        resume.daemon_session_id = session_id;
        resume.from_offset = 0U;
        send_fixture(
            client,
            fd,
            stream,
            MessageKind::ExecOpen,
            remote_exec::wire::encode(remote_exec::wire::ExecOpen::resume(resume)).dump()
        );
        MessageKind kind;
        std::vector<std::uint8_t> body;
        TEST_ASSERT(read_one(client, fd, stream, &kind, &body));
        TEST_ASSERT(kind == MessageKind::ExecOpened);
    }
    CollectedExec result;
    std::uint64_t final_offset = 0U;
    for (;;) {
        MessageKind kind = MessageKind::Error;
        std::vector<std::uint8_t> body;
        TEST_ASSERT(read_one(client, fd, stream, &kind, &body));
        const Json value = test_wire_fixture::json(kind, body);
        std::string error;
        if (kind == MessageKind::ReplayInfo || kind == MessageKind::ExecGap)
            continue;
        if (kind == MessageKind::ExecOutputChunk) {
            remote_exec::wire::ExecOutputChunk chunk;
            TEST_ASSERT(remote_exec::wire::decode(value, &chunk, &error));
            result.output += chunk.text;
            continue;
        }
        TEST_ASSERT(kind == MessageKind::ExecTerminal);
        remote_exec::wire::SourceTerminal terminal;
        TEST_ASSERT(remote_exec::wire::decode(value, &terminal, &error));
        TEST_ASSERT(terminal.outcome.as_exited());
        const auto exited = terminal.outcome.as_exited();
        result.exit_code = exited->as_code() ? *exited->as_code() : 128 + *exited->as_signal();
        final_offset = terminal.final_offset;
        break;
    }
    Event ended;
    TEST_ASSERT(wait_event(client, fd, EventType::StreamClosed, stream, 3000U, &ended));
    TEST_ASSERT(client.finish_stream(stream));
    pump(client, fd);
    // Source terminal is already authoritative: release immediately on a new
    // stream, without another completion flag or terminal ACK handshake.
    std::uint32_t release_stream;
    TEST_ASSERT(client.open_stream(&release_stream));
    remote_exec::wire::ExecRelease release;
    release.daemon_session_id = session_id;
    release.mode = remote_exec::wire::ExecReleaseMode::committed(final_offset);
    send_fixture(
        client,
        fd,
        release_stream,
        MessageKind::ExecRelease,
        remote_exec::wire::encode(release).dump()
    );
    MessageKind confirmed;
    std::vector<std::uint8_t> body;
    TEST_ASSERT(read_one(client, fd, release_stream, &confirmed, &body));
    TEST_ASSERT(confirmed == MessageKind::ExecReleased);
    TEST_ASSERT(client.finish_stream(release_stream));
    pump(client, fd);
    return result;
}

void test_exec_rpc_over_mux() {
    const test_fs::path root = test_fs::unique_test_root("cpp-mux-exec");
    test_fs::create_directory_if_missing(root.string());

    DaemonConfig config;
    config.target = "cpp-mux-exec";
    config.daemon_id = "cpp-mux-exec-daemon";
    config.default_workdir = root.string();
    config.max_open_sessions = 1UL;
    config.max_sessions_per_broker = 1UL;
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
    std::shared_ptr<Stream> server_stream = fragmented_stream(fds[0]);
    service.adopt(1U, 0U, server_stream, std::string());

    std::thread loop_thread([&loop]() { loop.run(); });
    const int client_fd = fds[1];

    Connection client(Mode::Client);
    reset_pending_events();
    std::uint32_t control = 0U;
    TEST_ASSERT(client.open_stream(&control));
    pump(client, client_fd);
    const std::vector<std::uint8_t> hello =
        request_frame(MessageKind::Hello, hello_body("test-broker"));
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
    activate_candidate(client, client_fd, control, welcome_body);

    remote_exec::wire::ExecStartRequest unpublished;
    unpublished.cmd = "sleep 30";
    unpublished.tty = false;
    const auto accept_frame = request_frame(MessageKind::ExecTakeover, "{}");
    const std::size_t cuts[] = {0U, 1U, accept_frame.size() / 2U, accept_frame.size() - 1U};
    for (std::size_t cut : cuts) {
        std::uint32_t starting = 0U;
        TEST_ASSERT(client.open_stream(&starting));
        send_fixture(
            client,
            client_fd,
            starting,
            MessageKind::ExecOpen,
            remote_exec::wire::encode(remote_exec::wire::ExecOpen::start(unpublished)).dump()
        );
        MessageKind kind = MessageKind::Error;
        std::vector<std::uint8_t> body;
        TEST_ASSERT(read_one(client, client_fd, starting, &kind, &body));
        TEST_ASSERT(kind == MessageKind::ExecOpened);
        remote_exec::wire::ExecControlResponse response;
        std::string error;
        TEST_ASSERT(
            remote_exec::wire::decode(test_wire_fixture::json(kind, body), &response, &error)
        );
        TEST_ASSERT(exec.find_output(response.daemon_session_id));
        if (cut == 0U) {
            // Another stream may reach the owner before Start's Takeover.
            // Access is authorized by the actual source, without adopting it.
            remote_exec::wire::ExecWriteRequest touch;
            touch.daemon_session_id = response.daemon_session_id;
            TEST_ASSERT(
                exec_control(client, client_fd, MessageKind::ExecWriteRequest, touch)
                    .daemon_session_id
                == response.daemon_session_id
            );
            std::uint32_t resumed = 0U;
            TEST_ASSERT(client.open_stream(&resumed));
            remote_exec::wire::ExecResume resume;
            resume.daemon_session_id = response.daemon_session_id;
            send_fixture(
                client,
                client_fd,
                resumed,
                MessageKind::ExecOpen,
                remote_exec::wire::encode(remote_exec::wire::ExecOpen::resume(resume)).dump()
            );
            TEST_ASSERT(read_one(client, client_fd, resumed, &kind, &body));
            TEST_ASSERT(kind == MessageKind::ExecOpened);
            // Resetting the original Start still owns abandonment, even with
            // a valid Resume attachment and prior activity on another stream.
            TEST_ASSERT(client.reset_stream(starting));
            pump(client, client_fd);
            Event reset;
            TEST_ASSERT(
                wait_event(client, client_fd, EventType::StreamReset, resumed, 3000U, &reset)
            );
        }
        if (cut != 0U)
            TEST_ASSERT(client.write_stream(starting, accept_frame.data(), cut));
        if (cut != 0U)
            TEST_ASSERT(client.reset_stream(starting));
        pump(client, client_fd);
        native_ping(client, client_fd, static_cast<std::uint32_t>(100U + cut));
        const auto deadline = platform::monotonic_ms() + 3000U;
        while (exec.find_output(response.daemon_session_id) && platform::monotonic_ms() < deadline)
            platform::sleep_ms(1UL);
        TEST_ASSERT(!exec.find_output(response.daemon_session_id));
    }
    {
        // Explicit abandonment on another stream must complete even while the
        // original Start remains open, waiting for its first Takeover.
        std::uint32_t starting = 0U;
        TEST_ASSERT(client.open_stream(&starting));
        send_fixture(
            client,
            client_fd,
            starting,
            MessageKind::ExecOpen,
            remote_exec::wire::encode(remote_exec::wire::ExecOpen::start(unpublished)).dump()
        );
        MessageKind kind = MessageKind::Error;
        std::vector<std::uint8_t> body;
        TEST_ASSERT(read_one(client, client_fd, starting, &kind, &body));
        TEST_ASSERT(kind == MessageKind::ExecOpened);
        remote_exec::wire::ExecControlResponse response;
        std::string error;
        TEST_ASSERT(
            remote_exec::wire::decode(test_wire_fixture::json(kind, body), &response, &error)
        );
        const auto output = exec.find_output(response.daemon_session_id);
        TEST_ASSERT(output);
        remote_exec::wire::ExecRelease release;
        release.daemon_session_id = response.daemon_session_id;
        release.mode = remote_exec::wire::ExecReleaseMode::abandon(
            remote_exec::wire::ExecCloseCause::Abandoned
        );
        std::uint32_t releasing = 0U;
        TEST_ASSERT(client.open_stream(&releasing));
        send_fixture(
            client,
            client_fd,
            releasing,
            MessageKind::ExecRelease,
            remote_exec::wire::encode(release).dump()
        );
        TEST_ASSERT(read_one(client, client_fd, releasing, &kind, &body));
        TEST_ASSERT(kind == MessageKind::ExecReleased);
        TEST_ASSERT(output->discarded() && !exec.find_output(response.daemon_session_id));
        send_fixture(client, client_fd, starting, MessageKind::ExecTakeover, "{}");
        Event reset;
        TEST_ASSERT(wait_event(client, client_fd, EventType::StreamReset, starting, 3000U, &reset));
    }
    // A fast process can exit before the broker accepts its session. The
    // original creation deadline still retires it if the first ACK never arrives.
    {
        const auto original_timeout = config.request_timeout_ms;
        on_loop(loop, [&config]() { config.request_timeout_ms = 250UL; });
        std::uint32_t starting = 0U;
        TEST_ASSERT(client.open_stream(&starting));
        auto immediate = unpublished;
        immediate.cmd = "true";
        send_fixture(
            client,
            client_fd,
            starting,
            MessageKind::ExecOpen,
            remote_exec::wire::encode(remote_exec::wire::ExecOpen::start(immediate)).dump()
        );
        MessageKind kind = MessageKind::Error;
        std::vector<std::uint8_t> body;
        TEST_ASSERT(read_one(client, client_fd, starting, &kind, &body));
        TEST_ASSERT(kind == MessageKind::ExecOpened);
        remote_exec::wire::ExecControlResponse response;
        std::string error;
        TEST_ASSERT(
            remote_exec::wire::decode(test_wire_fixture::json(kind, body), &response, &error)
        );
        TEST_ASSERT(read_one(client, client_fd, starting, &kind, &body));
        TEST_ASSERT(kind == MessageKind::Error);
        TEST_ASSERT(test_wire_fixture::json(kind, body)["code"] == "request_timeout");
        const auto deadline = platform::monotonic_ms() + 3000U;
        while (exec.find_output(response.daemon_session_id) && platform::monotonic_ms() < deadline)
            platform::sleep_ms(1UL);
        TEST_ASSERT(!exec.find_output(response.daemon_session_id));
        on_loop(loop, [&config, original_timeout]() {
            config.request_timeout_ms = original_timeout;
        });
    }
    // The request disappears while spawn is queued. A late successful spawn
    // must still be terminated, with its unpublished replay directory removed.
    {
        PoolGate blocked(pool, 1U);
        std::uint32_t starting = 0U;
        TEST_ASSERT(client.open_stream(&starting));
        send_fixture(
            client,
            client_fd,
            starting,
            MessageKind::ExecOpen,
            remote_exec::wire::encode(remote_exec::wire::ExecOpen::start(unpublished)).dump()
        );
        native_ping(client, client_fd, 200U);
        TEST_ASSERT(client.reset_stream(starting));
        pump(client, client_fd);
        native_ping(client, client_fd, 201U);
        blocked.release();
        const auto worker_done = std::make_shared<std::promise<void>>();
        auto ready = worker_done->get_future();
        TEST_ASSERT(pool.post([worker_done]() { worker_done->set_value(); }));
        TEST_ASSERT(ready.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
        const test_fs::path replay_dir =
            test_fs::path(config.exec_replay.dir) / config.daemon_id / metadata.daemon_instance_id;
        bool empty = false;
        const auto deadline = platform::monotonic_ms() + 3000U;
        do {
            test_fs::directory_iterator it(replay_dir), end;
            empty = it == end;
            if (!empty)
                platform::sleep_ms(1UL);
        } while (!empty && platform::monotonic_ms() < deadline);
        TEST_ASSERT(empty);
    }

    remote_exec::wire::ExecStartRequest start;
    start.cmd = "printf 'mux-exec-ok\\n'; exit 7";
    start.tty = false;
    const auto quick = exec_control(client, client_fd, MessageKind::ExecOpen, start);
    TEST_ASSERT(quick.daemon_instance_id == metadata.daemon_instance_id);
    const auto quick_replay = exec.find_output(quick.daemon_session_id);
    TEST_ASSERT(quick_replay);
    const std::uint64_t quick_deadline = platform::monotonic_ms() + 3000U;
    while (!quick_replay->terminal() && platform::monotonic_ms() < quick_deadline) {
        platform::sleep_ms(1UL);
    }
    TEST_ASSERT(quick_replay->terminal());
    remote_exec::wire::ExecWriteRequest completed_touch;
    completed_touch.daemon_session_id = quick.daemon_session_id;
    const auto completed_ack =
        exec_control(client, client_fd, MessageKind::ExecWriteRequest, completed_touch);
    TEST_ASSERT(completed_ack.daemon_session_id == quick.daemon_session_id);
    const CollectedExec quick_output = collect_exec(client, client_fd, quick.daemon_session_id);
    TEST_ASSERT(quick_output.exit_code == 7);
    TEST_ASSERT(quick_output.output.find("mux-exec-ok") != std::string::npos);

    // Release must cover the exact final offset. A mismatched request cannot
    // retire replay or free source capacity.
    remote_exec::wire::ExecStartRequest terminal_request;
    terminal_request.cmd = "printf END";
    terminal_request.tty = false;
    const auto terminal_session =
        exec_control(client, client_fd, MessageKind::ExecOpen, terminal_request);
    const auto terminal_stream = started_exec_streams.at(terminal_session.daemon_session_id);
    started_exec_streams.erase(terminal_session.daemon_session_id);
    MessageKind terminal_kind = MessageKind::Error;
    std::vector<std::uint8_t> terminal_body;
    do {
        TEST_ASSERT(read_one(client, client_fd, terminal_stream, &terminal_kind, &terminal_body));
    } while (terminal_kind != MessageKind::ExecTerminal);
    std::uint32_t incomplete_stream;
    TEST_ASSERT(client.open_stream(&incomplete_stream));
    remote_exec::wire::ExecRelease incomplete;
    incomplete.daemon_session_id = terminal_session.daemon_session_id;
    incomplete.mode = remote_exec::wire::ExecReleaseMode::committed(2U);
    send_fixture(
        client,
        client_fd,
        incomplete_stream,
        MessageKind::ExecRelease,
        remote_exec::wire::encode(incomplete).dump()
    );
    TEST_ASSERT(read_one(client, client_fd, incomplete_stream, &terminal_kind, &terminal_body));
    TEST_ASSERT(terminal_kind == MessageKind::Error);
    TEST_ASSERT(test_wire_fixture::json(terminal_kind, terminal_body)["code"] == "bad_request");
    TEST_ASSERT(exec.find_output(terminal_session.daemon_session_id));
    const auto terminal_recovered =
        collect_exec(client, client_fd, terminal_session.daemon_session_id);
    TEST_ASSERT(terminal_recovered.output == "END");

    // The gate opens only after both control acknowledgements arrive. A daemon
    // that waits for process output in either RPC cannot pass this sequence.
    const test_fs::path gate = root / "release-exec";
    start.cmd = "while [ ! -f " + test_commands::quote_shell_path(gate)
                + " ]; do sleep 0.01; done; printf 'mux-exec-done\\n'";
    const auto background = exec_control(client, client_fd, MessageKind::ExecOpen, start);
    TEST_ASSERT(!exec.find_output(background.daemon_session_id)->terminal());
    remote_exec::wire::ExecWriteRequest write;
    write.daemon_session_id = background.daemon_session_id;
    write.chars = "";
    const auto empty_write = exec_control(client, client_fd, MessageKind::ExecWriteRequest, write);
    TEST_ASSERT(empty_write.daemon_session_id == background.daemon_session_id);
    TEST_ASSERT(!exec.find_output(background.daemon_session_id)->terminal());

    // An input failure must preserve the session and its eventual output.
    write.chars = "not accepted";
    std::uint32_t closed_stdin_stream = 0U;
    TEST_ASSERT(client.open_stream(&closed_stdin_stream));
    pump(client, client_fd);
    send_fixture(
        client,
        client_fd,
        closed_stdin_stream,
        MessageKind::ExecWriteRequest,
        remote_exec::wire::encode(write).dump()
    );
    MessageKind kind = MessageKind::Error;
    std::vector<std::uint8_t> body;
    TEST_ASSERT(read_one(client, client_fd, closed_stdin_stream, &kind, &body));
    TEST_ASSERT(kind == MessageKind::Error);
    TEST_ASSERT(test_wire_fixture::json(kind, body).value("code", std::string()) == "stdin_closed");
    {
        std::ofstream released(gate.string().c_str());
        released << "ready";
    }
    const auto background_stream = started_exec_streams.at(background.daemon_session_id);
    TEST_ASSERT(read_one(client, client_fd, background_stream, &kind, &body));
    TEST_ASSERT(kind == MessageKind::ReplayInfo);
    TEST_ASSERT(client.reset_stream(background_stream));
    pump(client, client_fd);
    started_exec_streams.erase(background.daemon_session_id);
    const CollectedExec background_output =
        collect_exec(client, client_fd, background.daemon_session_id);
    TEST_ASSERT(background_output.exit_code == 0);
    TEST_ASSERT(background_output.output.find("mux-exec-done") != std::string::npos);

    const std::uint64_t retirement_deadline = platform::monotonic_ms() + 3000UL;
    bool retired = false;
    while (!retired && platform::monotonic_ms() < retirement_deadline) {
        std::uint32_t retired_stream = 0U;
        TEST_ASSERT(client.open_stream(&retired_stream));
        pump(client, client_fd);
        remote_exec::wire::ExecResume attach;
        attach.daemon_session_id = background.daemon_session_id;
        attach.from_offset = 0U;
        send_fixture(
            client,
            client_fd,
            retired_stream,
            MessageKind::ExecOpen,
            remote_exec::wire::encode(remote_exec::wire::ExecOpen::resume(attach)).dump()
        );
        TEST_ASSERT(read_one(client, client_fd, retired_stream, &kind, &body));
        if (kind == MessageKind::Error) {
            retired = test_wire_fixture::json(kind, body).value("code", std::string())
                      == "unknown_session";
        } else {
            TEST_ASSERT(client.reset_stream(retired_stream));
            pump(client, client_fd);
            platform::sleep_ms(10UL);
        }
    }
    TEST_ASSERT(retired);

    write.daemon_session_id = "sess_missing";
    write.chars.clear();
    std::uint32_t unknown_stream = 0U;
    TEST_ASSERT(client.open_stream(&unknown_stream));
    pump(client, client_fd);
    send_fixture(
        client,
        client_fd,
        unknown_stream,
        MessageKind::ExecWriteRequest,
        remote_exec::wire::encode(write).dump()
    );
    TEST_ASSERT(read_one(client, client_fd, unknown_stream, &kind, &body));
    TEST_ASSERT(kind == MessageKind::Error);
    const Json unknown = test_wire_fixture::json(kind, body);
    TEST_ASSERT(unknown.value("kind", std::string()) == "not_found");
    TEST_ASSERT(unknown.value("code", std::string()) == "unknown_session");

    remote_exec::wire::ExecStartRequest tty_start;
    tty_start.cmd =
        "printf 'TTY-READY\\n'; IFS= read -r line; printf 'LINE:%s\\n' \"$line\"; stty size";
    tty_start.tty = true;
    const auto tty = exec_control(client, client_fd, MessageKind::ExecOpen, tty_start);
    // The child sets initial PTY attributes before entering its shell. Resize
    // only after the shell is ready, rather than racing that startup setup.
    const auto tty_log = exec.find_output(tty.daemon_session_id);
    bool tty_ready = false;
    const auto tty_deadline = platform::monotonic_ms() + 3000U;
    do {
        tty_ready = tty_log->read(0U, 4096U).bytes.find("TTY-READY") != std::string::npos;
        if (!tty_ready)
            platform::sleep_ms(1UL);
    } while (!tty_ready && platform::monotonic_ms() < tty_deadline);
    TEST_ASSERT(tty_ready);
    remote_exec::wire::ExecWriteRequest tty_write;
    tty_write.daemon_session_id = tty.daemon_session_id;
    tty_write.chars = "";
    tty_write.pty_size.has = true;
    tty_write.pty_size.value.rows = 30U;
    tty_write.pty_size.value.cols = 90U;
    // Resize with empty input is a control operation in its own right.
    const auto resized = exec_control(client, client_fd, MessageKind::ExecWriteRequest, tty_write);
    TEST_ASSERT(resized.daemon_session_id == tty.daemon_session_id);
    tty_write.pty_size.has = false;
    tty_write.chars = "hello\n";
    exec_control(client, client_fd, MessageKind::ExecWriteRequest, tty_write);
    const CollectedExec tty_output = collect_exec(client, client_fd, tty.daemon_session_id);
    TEST_ASSERT(tty_output.exit_code == 0);
    TEST_ASSERT(tty_output.output.find("LINE:hello") != std::string::npos);
    TEST_ASSERT(tty_output.output.find("30 90") != std::string::npos);

    remote_exec::wire::ExecStartRequest color_start;
    color_start.cmd = "printf '\\033[31mred\\033[0m\\n'";
    color_start.tty = true;
    const auto color = exec_control(client, client_fd, MessageKind::ExecOpen, color_start);
    const CollectedExec color_output = collect_exec(client, client_fd, color.daemon_session_id);
    TEST_ASSERT(color_output.exit_code == 0);
    TEST_ASSERT(color_output.output.find("red") != std::string::npos);
    TEST_ASSERT(color_output.output.find('\x1b') == std::string::npos);

    remote_exec::wire::ExecStartRequest terminate_start;
    terminate_start.cmd = "sleep 30";
    terminate_start.tty = false;
    const auto terminate_session =
        exec_control(client, client_fd, MessageKind::ExecOpen, terminate_start);
    remote_exec::wire::ExecStop terminate;
    terminate.cause = remote_exec::wire::ExecCloseCause::Stopped;
    terminate.daemon_session_id = terminate_session.daemon_session_id;
    std::uint32_t terminate_stream = 0U;
    TEST_ASSERT(client.open_stream(&terminate_stream));
    pump(client, client_fd);
    send_fixture(
        client,
        client_fd,
        terminate_stream,
        MessageKind::ExecStop,
        remote_exec::wire::encode(terminate).dump()
    );
    TEST_ASSERT(read_one(client, client_fd, terminate_stream, &kind, &body));
    TEST_ASSERT(kind == MessageKind::ExecStopped);
    remote_exec::wire::ExecStopped terminated;
    std::string decode_error;
    TEST_ASSERT(
        remote_exec::wire::decode(test_wire_fixture::json(kind, body), &terminated, &decode_error)
    );
    // Termination acknowledgement preserves replay until the stream terminal ACK.
    collect_exec(client, client_fd, terminate.daemon_session_id);

    // Completion publishes one typed source terminal. A foreign nonempty
    // directory keeps physical cleanup owned until a later release retry.
    const auto capture_gate = root / "capture-release";
    remote_exec::wire::ExecStartRequest capture_request;
    capture_request.cmd = "while [ ! -f capture-release ]; do sleep 0.01; done";
    capture_request.tty = false;
    const auto capture_session =
        exec_control(client, client_fd, MessageKind::ExecOpen, capture_request);
    const auto capture_stream = started_exec_streams.at(capture_session.daemon_session_id);
    started_exec_streams.erase(capture_session.daemon_session_id);
    TEST_ASSERT(read_one(client, client_fd, capture_stream, &kind, &body));
    TEST_ASSERT(kind == MessageKind::ReplayInfo);
    const auto capture_output = exec.find_output(capture_session.daemon_session_id);
    const test_fs::path capture_path(capture_output->session_dir());
    test_fs::create_directories(capture_path / "cleanup-blocker");
    test_fs::write_file_bytes(capture_path / "cleanup-blocker" / "blocker", "keep");
    test_fs::write_file_bytes(capture_gate, "ready");
    TEST_ASSERT(read_one(client, client_fd, capture_stream, &kind, &body));
    TEST_ASSERT(kind == MessageKind::ExecTerminal);
    remote_exec::wire::SourceTerminal failed_terminal;
    TEST_ASSERT(
        remote_exec::wire::decode(
            test_wire_fixture::json(kind, body),
            &failed_terminal,
            &decode_error
        )
    );
    const auto capture_exit = failed_terminal.outcome.as_exited();
    TEST_ASSERT(capture_exit && capture_exit->as_code() && *capture_exit->as_code() == 0);
    native_ping(client, client_fd, 401U);
    std::uint32_t sibling = 0U;
    TEST_ASSERT(client.open_stream(&sibling));
    send_fixture(client, client_fd, sibling, MessageKind::FileReadRequest, "null");
    TEST_ASSERT(read_one(client, client_fd, sibling, &kind, &body));
    TEST_ASSERT(kind == MessageKind::Error);
    TEST_ASSERT(pending_frames[capture_stream].empty());
    // Release is source-owned once accepted. Its waiter can reset while file
    // removal retries; retrying the business request joins the same work.
    remote_exec::wire::ExecRelease abandoned;
    abandoned.daemon_session_id = capture_session.daemon_session_id;
    abandoned.mode =
        remote_exec::wire::ExecReleaseMode::abandon(remote_exec::wire::ExecCloseCause::Abandoned);
    std::uint32_t cancelled_release;
    TEST_ASSERT(client.open_stream(&cancelled_release));
    send_fixture(
        client,
        client_fd,
        cancelled_release,
        MessageKind::ExecRelease,
        remote_exec::wire::encode(abandoned).dump()
    );
    const auto attempt = platform::monotonic_ms() + 3000U;
    while (test_fs::exists(capture_path / "output.log") && platform::monotonic_ms() < attempt)
        platform::sleep_ms(1UL);
    TEST_ASSERT(!test_fs::exists(capture_path / "output.log"));
    TEST_ASSERT(exec.find_output(capture_session.daemon_session_id));
    TEST_ASSERT(client.reset_stream(cancelled_release));
    pump(client, client_fd);
    native_ping(client, client_fd, 402U);
    std::uint32_t resumed_release;
    TEST_ASSERT(client.open_stream(&resumed_release));
    send_fixture(
        client,
        client_fd,
        resumed_release,
        MessageKind::ExecRelease,
        remote_exec::wire::encode(abandoned).dump()
    );
    test_fs::remove_all(capture_path / "cleanup-blocker");
    TEST_ASSERT(read_one(client, client_fd, resumed_release, &kind, &body));
    TEST_ASSERT(kind == MessageKind::ExecReleased);
    TEST_ASSERT(!exec.find_output(capture_session.daemon_session_id));
    TEST_ASSERT(!test_fs::exists(capture_path));

    // A later replay read failure carries the already committed exit unchanged.
    // It does not create a competing source failure or block Abandon cleanup.
    remote_exec::wire::ExecStartRequest read_request;
    read_request.cmd = "printf replay; exit 7";
    read_request.tty = false;
    const auto read_session = exec_control(client, client_fd, MessageKind::ExecOpen, read_request);
    const auto original_stream = started_exec_streams.at(read_session.daemon_session_id);
    started_exec_streams.erase(read_session.daemon_session_id);
    do {
        TEST_ASSERT(read_one(client, client_fd, original_stream, &kind, &body));
    } while (kind != MessageKind::ExecTerminal);
    const auto read_output = exec.find_output(read_session.daemon_session_id);
    const auto original_terminal = read_output->terminal();
    TEST_ASSERT(original_terminal && *original_terminal->outcome.as_exited()->as_code() == 7);
    const auto damaged = std::make_shared<std::promise<void>>();
    auto damaged_ready = damaged->get_future();
    read_output->enqueue_io([read_output, damaged]() {
        TEST_ASSERT(read_output->discard_files());
        damaged->set_value();
    });
    TEST_ASSERT(damaged_ready.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
    remote_exec::wire::ExecResume resume;
    resume.daemon_session_id = read_session.daemon_session_id;
    resume.from_offset = 0U;
    std::uint32_t broken_reader;
    TEST_ASSERT(client.open_stream(&broken_reader));
    send_fixture(
        client,
        client_fd,
        broken_reader,
        MessageKind::ExecOpen,
        remote_exec::wire::encode(remote_exec::wire::ExecOpen::resume(resume)).dump()
    );
    TEST_ASSERT(read_one(client, client_fd, broken_reader, &kind, &body));
    TEST_ASSERT(kind == MessageKind::ExecOpened);
    TEST_ASSERT(read_one(client, client_fd, broken_reader, &kind, &body));
    TEST_ASSERT(kind == MessageKind::ExecReadFailure);
    remote_exec::wire::ExecReadFailure read_failure;
    TEST_ASSERT(
        remote_exec::wire::decode(test_wire_fixture::json(kind, body), &read_failure, &decode_error)
    );
    TEST_ASSERT(read_failure.known_terminal.has);
    TEST_ASSERT(
        remote_exec::wire::encode(read_failure.known_terminal.value)
        == remote_exec::wire::encode(*original_terminal)
    );
    TEST_ASSERT(read_output->terminal() == original_terminal);
    abandoned.daemon_session_id = read_session.daemon_session_id;
    std::uint32_t failed_read_release;
    TEST_ASSERT(client.open_stream(&failed_read_release));
    send_fixture(
        client,
        client_fd,
        failed_read_release,
        MessageKind::ExecRelease,
        remote_exec::wire::encode(abandoned).dump()
    );
    TEST_ASSERT(read_one(client, client_fd, failed_read_release, &kind, &body));
    TEST_ASSERT(kind == MessageKind::ExecReleased);
    TEST_ASSERT(!exec.find_output(read_session.daemon_session_id));
    const auto after_capture_error =
        exec_control(client, client_fd, MessageKind::ExecOpen, color_start);
    TEST_ASSERT(
        collect_exec(client, client_fd, after_capture_error.daemon_session_id).exit_code == 0
    );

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
    (void)control;
    std::uint32_t management = 0U;
    TEST_ASSERT(client.open_stream(&management));
    remote_exec::wire::ForwardRegister registration;
    registration.forward_id = forward_id;
    registration.role = role;
    registration.protocol = protocol;
    registration.listen_endpoint = listen_endpoint;
    registration.connect_endpoint = connect_endpoint;
    send_fixture(
        client,
        fd,
        management,
        MessageKind::ForwardRegister,
        remote_exec::wire::encode(registration).dump()
    );
    MessageKind kind = MessageKind::Error;
    std::vector<std::uint8_t> body;
    if (!read_envelope_pending(client, fd, pending, management, &kind, &body, 5000UL)) {
        return false;
    }
    if (kind != MessageKind::ForwardRegisterAck) {
        return false;
    }
    remote_exec::wire::ForwardRegisterAck ack;
    std::string decode_error;
    if (!remote_exec::wire::decode(test_wire_fixture::json(kind, body), &ack, &decode_error)) {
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
    if (!remote_exec::wire::decode(test_wire_fixture::json(kind, body), &accept, &decode_error)) {
        close_socket(local);
        return false;
    }

    std::uint32_t dialed = 0U;
    TEST_ASSERT(client.open_stream(&dialed));
    remote_exec::wire::ForwardDial dial;
    dial.forward_id = accept.forward_id;
    dial.stream_seq = accept.stream_seq;
    dial.peer = accept.peer;
    send_fixture(
        client,
        fd,
        dialed,
        MessageKind::ForwardDial,
        remote_exec::wire::encode(dial).dump()
    );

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
    if (!remote_exec::wire::decode(test_wire_fixture::json(kind, body), &accept, &decode_error)) {
        return false;
    }

    std::uint32_t dialed = 0U;
    TEST_ASSERT(client.open_stream(&dialed));
    remote_exec::wire::ForwardDial dial;
    dial.forward_id = accept.forward_id;
    dial.stream_seq = accept.stream_seq;
    dial.peer = accept.peer;
    send_fixture(
        client,
        fd,
        dialed,
        MessageKind::ForwardDial,
        remote_exec::wire::encode(dial).dump()
    );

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
    hello.min_minor = remote_exec::contract::kMinProtocolMinor;
    hello.max_minor = remote_exec::contract::kMaxProtocolMinor;
    hello.broker_id = "cpp-mux-interop-client";
    send_fixture(
        client,
        fd,
        control,
        MessageKind::Hello,
        bytes_string(remote_exec::mux::handshake_codec::encode_hello(hello))
    );

    MessageKind kind = MessageKind::Error;
    std::vector<std::uint8_t> body;
    TEST_ASSERT(read_one(client, fd, control, &kind, &body));
    TEST_ASSERT(kind == MessageKind::Welcome);
    activate_candidate(client, fd, control, body);
    remote_exec::wire::Welcome welcome;
    std::string decode_error;
    TEST_ASSERT(remote_exec::mux::handshake_codec::decode_welcome(body, &welcome));
    TEST_ASSERT(welcome.protocol_minor == remote_exec::contract::kMaxProtocolMinor);
    TEST_ASSERT(welcome.daemon_id == expected_target);

    native_ping(client, fd, 7U);

    TEST_ASSERT(welcome.metadata.target == expected_target);

    remote_exec::wire::ExecStartRequest start;
    start.cmd = "printf cpp-mux-interop";
    start.tty = false;
    const auto response = exec_control(client, fd, MessageKind::ExecOpen, start);
    const CollectedExec output = collect_exec(client, fd, response.daemon_session_id);
    TEST_ASSERT(output.exit_code == 0);
    TEST_ASSERT(output.output.find("cpp-mux-interop") != std::string::npos);

    std::uint32_t refused_stream = 0U;
    TEST_ASSERT(client.open_stream(&refused_stream));
    pump(client, fd);
    const std::vector<std::uint8_t> partial_frame = {0x05U, 0x01U};
    TEST_ASSERT(client.write_stream(refused_stream, partial_frame.data(), partial_frame.size()));
    pump(client, fd);
    TEST_ASSERT(client.reset_stream(refused_stream));
    pump(client, fd);
    native_ping(client, fd, 8U);

    remote_exec::wire::ExecStartRequest attached_start;
    attached_start.cmd = "sleep 1; printf attach-done";
    attached_start.tty = false;
    const auto attached_response = exec_control(client, fd, MessageKind::ExecOpen, attached_start);
    const CollectedExec attached_output =
        collect_exec(client, fd, attached_response.daemon_session_id);
    TEST_ASSERT(attached_output.exit_code == 0);
    TEST_ASSERT(attached_output.output.find("attach-done") != std::string::npos);

    TEST_ASSERT(run_forward_interop(client, fd, control, tcp_echo, udp_echo));

    close_socket(fd);
    return 0;
}

} // namespace

#endif

static void test_ownership_quotas() {
    MuxOwnership ownership(1UL, 8U);
    std::string error;
    const auto owner_b = std::make_shared<MuxBrokerOwner>("broker-b");

    TEST_ASSERT(ownership.reserve_forward("broker-a", &error));
    TEST_ASSERT(!ownership.reserve_forward("broker-a", &error));
    TEST_ASSERT(ownership.reserve_forward("broker-b", &error));
    ownership.release_forward("broker-a");
    TEST_ASSERT(ownership.reserve_forward("broker-a", &error));

    const auto transcript_owner = std::make_shared<MuxBrokerOwner>("broker-a");
    TEST_ASSERT(ownership.claim_transcript(transcript_owner, "sess_a", &error));
    TEST_ASSERT(!ownership.claim_transcript(owner_b, "sess_a", &error));
    TEST_ASSERT(ownership.add_transcript_bytes(transcript_owner, "sess_a", 8U, &error));
    TEST_ASSERT(!ownership.add_transcript_bytes(transcript_owner, "sess_a", 1U, &error));
    ownership.expire_owner(transcript_owner);
    TEST_ASSERT(!ownership.claim_transcript(transcript_owner, "late", &error));
    TEST_ASSERT(!ownership.add_transcript_bytes(transcript_owner, "sess_a", 1U, &error));
    // Archive authorization survives runtime expiry; knowing its opaque ID
    // does not let another principal adopt retained output or charge bytes.
    TEST_ASSERT(!ownership.claim_transcript(owner_b, "sess_a", &error));
    TEST_ASSERT(!ownership.add_transcript_bytes(owner_b, "sess_a", 1U, &error));
    const auto reconnected = std::make_shared<MuxBrokerOwner>("broker-a");
    TEST_ASSERT(ownership.claim_transcript(reconnected, "sess_a", &error));
    TEST_ASSERT(ownership.add_transcript_bytes(reconnected, "sess_a", 8U, &error));
    // A late completion from the expired runtime cannot subtract the newly
    // reclaimed archive's quota or its logical per-session charge.
    ownership.subtract_transcript_bytes(transcript_owner->token, "sess_a", 8U);
    TEST_ASSERT(ownership.transcript_bytes_for_session("sess_a") == 8U);
    TEST_ASSERT(!ownership.add_transcript_bytes(reconnected, "sess_a", 1U, &error));
    ownership.subtract_transcript_bytes(reconnected->token, "sess_a", 3U);
    TEST_ASSERT(ownership.transcript_bytes_for_session("sess_a") == 5U);
    TEST_ASSERT(ownership.add_transcript_bytes(reconnected, "sess_a", 3U, &error));
    ownership.release_transcript("sess_a");
    TEST_ASSERT(ownership.claim_transcript(owner_b, "sess_a", &error));
    TEST_ASSERT(ownership.add_transcript_bytes(owner_b, "sess_a", 8U, &error));

    std::shared_ptr<MuxOwnership> registry_ownership(new MuxOwnership(1UL, 8U));
    std::shared_ptr<MuxForwardRegistry> registry(
        new MuxForwardRegistry(registry_ownership, nullptr, 1000U)
    );
    registry->set_self(std::weak_ptr<MuxForwardRegistry>(registry));
    remote_exec::wire::ForwardRegister registration;
    registration.forward_id = "fwd-registry";
    registration.role = remote_exec::wire::ForwardRole::Listen;
    registration.protocol = remote_exec::wire::ForwardProtocol::Tcp;
    registration.listen_endpoint = "127.0.0.1:0";
    registration.connect_endpoint = "127.0.0.1:9";
    bool quota = false;
    const auto role = registry->acquire("broker-a", registration, &error, &quota);
    TEST_ASSERT(role);
    TEST_ASSERT(!registry->acquire("broker-a", registration, &error, &quota));
    registry->detached(role);
    TEST_ASSERT(registry->acquire("broker-a", registration, &error, &quota) == role);
    TEST_ASSERT(!registry_ownership->reserve_forward("broker-a", &error));
    registry->erase(role);
    TEST_ASSERT(registry_ownership->reserve_forward("broker-a", &error));
    registry_ownership->release_forward("broker-a");
    const auto removed = registry->acquire("broker-a", registration, &error, &quota);
    TEST_ASSERT(removed);
    registry->detached(removed);
    registry->remove("broker-a", registration.forward_id, []() {});
    TEST_ASSERT(registry_ownership->reserve_forward("broker-a", &error));
    registry_ownership->release_forward("broker-a");
    registry->shutdown();
}

void test_forward_registry_sweep_expiry() {
    std::shared_ptr<MuxOwnership> ownership(new MuxOwnership(1UL, 8U));
    EventLoop loop;
    TEST_ASSERT(loop.valid());
    std::shared_ptr<MuxForwardRegistry> registry(new MuxForwardRegistry(ownership, &loop, 50U));
    registry->set_self(std::weak_ptr<MuxForwardRegistry>(registry));
    std::thread loop_thread([&loop]() { loop.run(); });

    std::string error;
    remote_exec::wire::ForwardRegister registration;
    registration.forward_id = "fwd-sweep";
    registration.role = remote_exec::wire::ForwardRole::Listen;
    registration.protocol = remote_exec::wire::ForwardProtocol::Tcp;
    registration.listen_endpoint = "127.0.0.1:0";
    registration.connect_endpoint = "127.0.0.1:9";
    bool quota = false;
    const auto role = registry->acquire("broker-a", registration, &error, &quota);
    TEST_ASSERT(role);
    registry->detached(role);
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
}

void test_forward_role_retirement_across_loops() {
    EventLoop first_loop, second_loop;
    BlockingPool pool(1U, 8U);
    auto ownership = std::make_shared<MuxOwnership>(1UL, 8U);
    auto registry = std::make_shared<MuxForwardRegistry>(ownership, &first_loop, 10000U);
    registry->set_self(registry);
    MuxForwardManager::Options first_options;
    first_options.loop = &first_loop;
    first_options.pool = &pool;
    first_options.registry = registry;
    auto second_options = first_options;
    second_options.loop = &second_loop;
    auto first = std::make_shared<MuxForwardManager>(first_options);
    auto second = std::make_shared<MuxForwardManager>(second_options);
    first->set_owner("same-broker", ownership, remote_exec::contract::kMaxProtocolMinor);
    second->set_owner("same-broker", ownership, remote_exec::contract::kMaxProtocolMinor);
    std::thread first_thread([&]() { first_loop.run(); });
    std::thread second_thread([&]() { second_loop.run(); });
    remote_exec::wire::ForwardRegister request;
    request.forward_id = "moving-listener";
    request.role = remote_exec::wire::ForwardRole::Listen;
    request.protocol = remote_exec::wire::ForwardProtocol::Tcp;
    request.listen_endpoint = "127.0.0.1:0";
    request.connect_endpoint = "127.0.0.1:9";
    const auto abandoned = std::make_shared<std::promise<void>>();
    auto abandoned_ready = abandoned->get_future();
    {
        PoolGate blocked(pool, 1U);
        on_loop(first_loop, [&]() {
            first->register_forward_async(
                request,
                [abandoned](const remote_exec::wire::ForwardRegisterAck& ack) {
                    TEST_ASSERT(ack.error.has);
                    abandoned->set_value();
                }
            );
            first->close();
        });
        const auto removed = std::make_shared<std::promise<void>>();
        auto removed_ready = removed->get_future();
        on_loop(second_loop, [&]() {
            second->remove_forward_async(request.forward_id, [removed]() { removed->set_value(); });
        });
        TEST_ASSERT(
            removed_ready.wait_for(std::chrono::milliseconds(20)) == std::future_status::timeout
        );
        blocked.release();
        TEST_ASSERT(abandoned_ready.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
        TEST_ASSERT(removed_ready.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
    }
    // A fully attached listener moves as the same role/quota resource to the
    // new loop, retaining its exact ephemeral port after the old watcher ends.
    auto attached = std::make_shared<MuxForwardManager>(first_options);
    attached->set_owner("same-broker", ownership, remote_exec::contract::kMaxProtocolMinor);
    const auto bound = std::make_shared<std::promise<std::string>>();
    auto bound_ready = bound->get_future();
    on_loop(first_loop, [&]() {
        attached->register_forward_async(
            request,
            [bound](const remote_exec::wire::ForwardRegisterAck& ack) {
                TEST_ASSERT(!ack.error.has && ack.listen_endpoint.has);
                bound->set_value(ack.listen_endpoint.value);
            }
        );
    });
    TEST_ASSERT(bound_ready.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
    const auto endpoint = bound_ready.get();
    // An unaffected listen role is registered again after only the opposite
    // endpoint reconnects. The broker now sends the bound port, not :0.
    auto bound_request = request;
    bound_request.listen_endpoint = endpoint;
    const auto same_listener = std::make_shared<std::promise<std::string>>();
    auto same_listener_ready = same_listener->get_future();
    on_loop(first_loop, [&]() {
        attached->register_forward_async(
            bound_request,
            [same_listener](const remote_exec::wire::ForwardRegisterAck& ack) {
                TEST_ASSERT(!ack.error.has && ack.listen_endpoint.has);
                same_listener->set_value(ack.listen_endpoint.value);
            }
        );
    });
    TEST_ASSERT(same_listener_ready.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
    TEST_ASSERT(same_listener_ready.get() == endpoint);
    on_loop(first_loop, [&]() { attached->close(); });
    const auto rebound = std::make_shared<std::promise<std::string>>();
    auto rebound_ready = rebound->get_future();
    on_loop(second_loop, [&]() {
        second->register_forward_async(
            request,
            [rebound](const remote_exec::wire::ForwardRegisterAck& ack) {
                TEST_ASSERT(!ack.error.has && ack.listen_endpoint.has);
                rebound->set_value(ack.listen_endpoint.value);
            }
        );
    });
    TEST_ASSERT(rebound_ready.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
    TEST_ASSERT(rebound_ready.get() == endpoint);
    const auto removed = std::make_shared<std::promise<void>>();
    auto removed_ready = removed->get_future();
    on_loop(first_loop, [&]() {
        first->remove_forward_async(request.forward_id, [removed]() { removed->set_value(); });
    });
    TEST_ASSERT(removed_ready.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
    UniqueSocket replacement(bind_port_forward_socket(endpoint, "tcp"));
    std::string error;
    TEST_ASSERT(ownership->reserve_forward("same-broker", &error));
    ownership->release_forward("same-broker");
    on_loop(second_loop, [&]() { second->close(); });
    registry->shutdown();
    first_loop.stop();
    second_loop.stop();
    first_thread.join();
    second_thread.join();
}

void test_forward_listeners_follow_configured_retention() {
    const DaemonConfig defaults{};
    for (const auto ttl_seconds : {defaults.broker_disconnect_ttl_seconds, 20UL}) {
        DaemonConfig config;
        config.target = "forward-retention";
        config.broker_disconnect_ttl_seconds = ttl_seconds;
        config.max_forward_streams_per_broker = 1UL;
        AppMetadata metadata;
        metadata.daemon_instance_id = "forward-retention-instance";
        EventLoop loop;
        BlockingPool pool(1U, 8U);
        MuxService service(config, metadata, nullptr, &pool, {&loop}, [](std::size_t) {});
        std::thread worker([&]() { loop.run(); });
        const auto expect_bound = [](const std::string& endpoint) {
            bool occupied = false;
            try {
                UniqueSocket unexpected(bind_port_forward_socket(endpoint, "tcp"));
            } catch (const PortForwardError& error) {
                TEST_ASSERT(error.code() == "port_in_use");
                TEST_ASSERT(error.system().has);
                TEST_ASSERT(error.system().value.kind == "address_in_use");
                TEST_ASSERT(error.system().value.os_code.has);
                TEST_ASSERT(error.system().value.endpoint.has);
                TEST_ASSERT(error.system().value.endpoint.value == endpoint);
                occupied = true;
            }
            TEST_ASSERT(occupied);
        };

        Connection first(Mode::Client);
        const auto first_fd = connect_mux_service(service, loop, 1U, "same-owner", first);
        const auto owner = service.observe("same-owner")->owner;
        std::deque<Event> pending;
        std::string endpoint;
        TEST_ASSERT(register_forward(
            first,
            first_fd,
            &pending,
            1U,
            "retained-listener",
            remote_exec::wire::ForwardRole::Listen,
            remote_exec::wire::ForwardProtocol::Tcp,
            "127.0.0.1:0",
            "127.0.0.1:9",
            &endpoint
        ));
        on_loop(loop, [&]() { service.close_shard(0U); });
        ::close(first_fd);
        const auto detached = platform::monotonic_ms();
        // Exercise the former ten-second expiry using the real service's
        // registry and bound socket, without waiting for wall-clock time.
        on_loop(loop, [&]() { service.expire_detached_forwards_for_testing(detached + 11000U); });
        expect_bound(endpoint);
        Connection resumed(Mode::Client);
        const auto resumed_fd = connect_mux_service(service, loop, 2U, "same-owner", resumed);
        TEST_ASSERT(service.observe("same-owner")->owner == owner);
        pending.clear();
        std::string recovered;
        TEST_ASSERT(register_forward(
            resumed,
            resumed_fd,
            &pending,
            1U,
            "retained-listener",
            remote_exec::wire::ForwardRole::Listen,
            remote_exec::wire::ForwardProtocol::Tcp,
            endpoint,
            "127.0.0.1:9",
            &recovered
        ));
        TEST_ASSERT(recovered == endpoint);

        on_loop(loop, [&]() { service.close_shard(0U); });
        ::close(resumed_fd);
        const auto orphaned = platform::monotonic_ms();
        Connection unclaimed(Mode::Client);
        const auto unclaimed_fd = connect_mux_service(service, loop, 3U, "same-owner", unclaimed);
        TEST_ASSERT(service.observe("same-owner")->owner == owner);
        const auto ttl_ms = static_cast<std::uint64_t>(ttl_seconds) * 1000U;
        on_loop(loop, [&]() {
            service.expire_detached_forwards_for_testing(orphaned + ttl_ms - 1000U);
        });
        expect_bound(endpoint);
        // Reconnecting the owner cancels its disconnect deadline but does not
        // renew a listener whose forward ID was never registered again.
        on_loop(loop, [&]() {
            service.expire_owners_for_testing(orphaned + ttl_ms + 1U);
            TEST_ASSERT(!owner->expired.load());
            service.expire_detached_forwards_for_testing(orphaned + ttl_ms + 1U);
        });
        UniqueSocket released(bind_port_forward_socket(endpoint, "tcp"));
        released.reset();
        pending.clear();
        TEST_ASSERT(register_forward(
            unclaimed,
            unclaimed_fd,
            &pending,
            1U,
            "replacement-listener",
            remote_exec::wire::ForwardRole::Listen,
            remote_exec::wire::ForwardProtocol::Tcp,
            endpoint,
            "127.0.0.1:9",
            &recovered
        ));
        TEST_ASSERT(recovered == endpoint); // Expiry also released the one-role quota.
        native_ping(unclaimed, unclaimed_fd, 701U);
        on_loop(loop, [&]() {
            service.close_all();
            loop.stop();
        });
        worker.join();
        ::close(unclaimed_fd);
    }
}

void test_broker_liveness_and_disconnected_owner_deadlines() {
    DaemonConfig config;
    config.target = "liveness-test";
    config.default_workdir = ".";
    config.liveness_interval_ms = 20UL;
    config.liveness_timeout_ms = 20UL;
    config.liveness_missed_pongs = 2UL;
    config.broker_disconnect_ttl_seconds = 1UL;
    AppMetadata metadata;
    metadata.daemon_instance_id = "liveness-instance";
    metadata.capabilities = DaemonCapabilities();
    EventLoop loop;
    BlockingPool pool(1U, 8U);
    std::vector<EventLoop*> loops{&loop};
    MuxService service(config, metadata, nullptr, &pool, loops, [](std::size_t) {});
    std::thread worker([&]() { loop.run(); });
    Connection blackhole(Mode::Client);
    const auto silent_fd = connect_mux_service(service, loop, 1U, "blackhole", blackhole);
    std::shared_ptr<MuxBrokerOwner> silent_owner;
    on_loop(loop, [&]() { silent_owner = service.observe("blackhole")->owner; });
    // Stop servicing the transport while it stays open: daemon probes must
    // produce a real close and only then begin the independent TTL.
    const auto deadline = platform::monotonic_ms() + 3000U;
    while (!silent_owner->expired.load() && platform::monotonic_ms() < deadline)
        platform::sleep_ms(2U);
    TEST_ASSERT(silent_owner->expired.load());
    ::close(silent_fd);
    Connection responsive(Mode::Client);
    const auto responsive_fd = connect_mux_service(service, loop, 2U, "responsive", responsive);
    std::shared_ptr<MuxBrokerOwner> responsive_owner;
    on_loop(loop, [&]() { responsive_owner = service.observe("responsive")->owner; });
    // Client processing answers native Ping even with no business output.
    const auto pong_until = platform::monotonic_ms() + 1100U;
    while (platform::monotonic_ms() < pong_until) {
        native_ping(responsive, responsive_fd, 123U);
        platform::sleep_ms(5U);
    }
    TEST_ASSERT(!responsive_owner->expired.load());
    on_loop(loop, [&]() {
        service.close_all();
        loop.stop();
    });
    worker.join();
    ::close(responsive_fd);

    // Synthetic monotonic deadlines exercise the full default hour, plus
    // connection replacement fencing, without sleeping for that duration.
    EventLoop clock_loop;
    config.broker_disconnect_ttl_seconds = 3600UL;
    std::vector<EventLoop*> clock_loops{&clock_loop};
    MuxService clock(config, metadata, nullptr, &pool, clock_loops, [](std::size_t) {});
    auto install = [&](std::uint64_t id) {
        int pair[2];
        TEST_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
        TEST_ASSERT(socket_set_nonblocking(pair[0], true));
        TEST_ASSERT(clock.adopt(id, 0U, make_socket_stream(UniqueSocket(pair[0])), ""));
        const auto committed = clock.activate(id, "owner", clock.observe("owner"));
        TEST_ASSERT(committed);
        ::close(pair[1]);
        return committed->owner;
    };
    const auto old = install(10U);
    clock.on_closed(10U);
    const auto after = platform::monotonic_ms();
    clock.expire_owners_for_testing(after + 3599000U);
    TEST_ASSERT(!old->expired.load());
    TEST_ASSERT(install(11U) == old);
    clock.on_closed(10U); // Late closure of replaced connection has no authority.
    clock.expire_owners_for_testing(after + 3600001U);
    TEST_ASSERT(!old->expired.load());
    clock.on_closed(11U);
    clock.expire_owners_for_testing(platform::monotonic_ms() + 3600001U);
    TEST_ASSERT(old->expired.load());
    const auto replacement = install(12U);
    TEST_ASSERT(replacement != old && !replacement->expired.load());
    clock.on_closed(11U);
    TEST_ASSERT(!replacement->expired.load());
    clock.close_all();
}

void test_exec_global_cap_reports_daemon_details() {
    const test_fs::path root = test_fs::unique_test_root("cpp-exec-cap-details");
    test_fs::create_directory_if_missing(root.string());

    DaemonConfig config;
    config.target = "cpp-exec-cap";
    config.daemon_id = "cpp-exec-cap-daemon";
    config.default_workdir = root.string();
    config.max_open_sessions = 1UL;
    config.stdin_write_timeout_ms = 100UL;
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
        config.stdin_write_timeout_ms,
        config.max_open_sessions,
        config.allow_exec,
        &loop,
        &pool,
        config.exec_replay,
        config.daemon_id
    );

    std::thread loop_thread([&loop]() { loop.run(); });

    const auto owner_a = std::make_shared<MuxBrokerOwner>("owner-a");
    const auto owner_b = std::make_shared<MuxBrokerOwner>("owner-b");
    auto start = [&exec](const std::string& command, const ExecOwner& owner, bool tty = false) {
        const auto promise = std::make_shared<std::promise<ExecRpcOutcome>>();
        auto future = promise->get_future();
        remote_exec::wire::ExecStartRequest request;
        request.cmd = command;
        request.tty = tty;
        exec.start_async(request, owner, [promise](const ExecRpcOutcome& outcome) {
            promise->set_value(outcome);
        });
        TEST_ASSERT(future.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
        const auto result = future.get();
        if (!result.has_error)
            TEST_ASSERT(exec.adopt_session(result.response.daemon_session_id, owner));
        return result;
    };
    auto touch = [&exec](const std::string& id, const ExecOwner& owner) {
        remote_exec::wire::ExecWriteRequest request;
        request.daemon_session_id = id;
        const auto promise = std::make_shared<std::promise<ExecRpcOutcome>>();
        auto future = promise->get_future();
        exec.write_async(request, owner, [promise](const ExecRpcOutcome& outcome) {
            promise->set_value(outcome);
        });
        TEST_ASSERT(future.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
        return future.get();
    };
    const auto control_result = [](const std::function<void(const ExecCallback&)>& submit) {
        const auto promise = std::make_shared<std::promise<ExecRpcOutcome>>();
        auto future = promise->get_future();
        submit([promise](const ExecRpcOutcome& result) { promise->set_value(result); });
        TEST_ASSERT(future.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
        return future.get();
    };
    {
        const auto lease = std::make_shared<MuxConnectionLease>(75U, owner_a);
        const auto provisional = control_result([&](const ExecCallback& done) {
            remote_exec::wire::ExecStartRequest request;
            request.cmd = "sleep 30";
            exec.start_async(request, owner_a, done, lease);
        });
        TEST_ASSERT(!provisional.has_error);
        remote_exec::wire::Error error;
        const auto output =
            exec.authorized_output(provisional.response.daemon_session_id, owner_a, &error);
        TEST_ASSERT(output);
        TEST_ASSERT(!touch(provisional.response.daemon_session_id, owner_a).has_error);
        lease->valid.store(false);
        TEST_ASSERT(!exec.adopt_session(provisional.response.daemon_session_id, owner_a, lease));
        const auto abandoned = std::make_shared<std::promise<void>>();
        auto finished = abandoned->get_future();
        exec.abandon_async(provisional.response.daemon_session_id, [abandoned]() {
            abandoned->set_value();
        });
        TEST_ASSERT(finished.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
        TEST_ASSERT(
            output->discarded() && !exec.find_output(provisional.response.daemon_session_id)
        );
    }
    {
        PoolGate blocked(pool, 1U);
        const auto lease = std::make_shared<MuxConnectionLease>(76U, owner_a);
        const auto reply = std::make_shared<std::promise<ExecRpcOutcome>>();
        auto outcome = reply->get_future();
        remote_exec::wire::ExecStartRequest request;
        request.cmd = "touch replaced-pool-job-started";
        exec.start_async(
            request,
            owner_a,
            [reply](const ExecRpcOutcome& result) { reply->set_value(result); },
            lease
        );
        on_loop(loop, [&]() { lease->valid.store(false); });
        blocked.release();
        TEST_ASSERT(outcome.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
        const auto result = outcome.get();
        TEST_ASSERT(result.has_error && result.error.code == "unavailable");
        TEST_ASSERT(!test_fs::exists(root / "replaced-pool-job-started"));
    }
    const auto first = start("sleep 30", owner_a);
    TEST_ASSERT(!first.has_error);
    remote_exec::wire::Error auth_error;
    TEST_ASSERT(exec.authorized_output(first.response.daemon_session_id, owner_a, &auth_error));
    TEST_ASSERT(!exec.authorized_output(first.response.daemon_session_id, owner_b, &auth_error));
    TEST_ASSERT(auth_error.code == "unauthorized");
    const auto other_generation = std::make_shared<MuxBrokerOwner>(owner_a->principal);
    TEST_ASSERT(
        !exec.authorized_output(first.response.daemon_session_id, other_generation, &auth_error)
    );
    TEST_ASSERT(auth_error.code == "unauthorized");
    const auto wrong_generation_touch = touch(first.response.daemon_session_id, other_generation);
    TEST_ASSERT(
        wrong_generation_touch.has_error && wrong_generation_touch.error.code == "unauthorized"
    );
    TEST_ASSERT(!exec.authorized_output("missing", owner_a, &auth_error));
    TEST_ASSERT(auth_error.code == "unknown_session");
    const auto unauthorized_touch = touch(first.response.daemon_session_id, owner_b);
    TEST_ASSERT(unauthorized_touch.has_error && unauthorized_touch.error.code == "unauthorized");
    const auto unauthorized_stop = control_result([&](const ExecCallback& done) {
        exec.stop_async(
            first.response.daemon_session_id,
            owner_b,
            remote_exec::wire::ExecCloseCause::Cancelled,
            done
        );
    });
    TEST_ASSERT(unauthorized_stop.has_error && unauthorized_stop.error.code == "unauthorized");
    const auto unauthorized_release = control_result([&](const ExecCallback& done) {
        exec.release_async(
            first.response.daemon_session_id,
            owner_b,
            remote_exec::wire::ExecReleaseMode::abandon(
                remote_exec::wire::ExecCloseCause::Abandoned
            ),
            done
        );
    });
    TEST_ASSERT(
        unauthorized_release.has_error && unauthorized_release.error.code == "unauthorized"
    );
    {
        // Each operation is admitted on the connection loop but has not run on
        // the source loop when replacement invalidates the captured lease.
        const auto lease = std::make_shared<MuxConnectionLease>(77U, owner_a);
        std::vector<std::shared_ptr<std::promise<ExecRpcOutcome>>> replies;
        std::vector<std::future<ExecRpcOutcome>> outcomes;
        for (unsigned i = 0U; i < 4U; ++i) {
            replies.push_back(std::make_shared<std::promise<ExecRpcOutcome>>());
            outcomes.push_back(replies.back()->get_future());
        }
        on_loop(loop, [&]() {
            remote_exec::wire::ExecStartRequest request;
            request.cmd = "touch replaced-lease-started";
            exec.start_async(
                request,
                owner_a,
                [replies](const ExecRpcOutcome& result) { replies[0]->set_value(result); },
                lease
            );
            remote_exec::wire::ExecWriteRequest write;
            write.daemon_session_id = first.response.daemon_session_id;
            exec.write_async(
                write,
                owner_a,
                [replies](const ExecRpcOutcome& result) { replies[1]->set_value(result); },
                DEFAULT_REQUEST_TIMEOUT_MS,
                lease
            );
            exec.stop_async(
                first.response.daemon_session_id,
                owner_a,
                remote_exec::wire::ExecCloseCause::Cancelled,
                [replies](const ExecRpcOutcome& result) { replies[2]->set_value(result); },
                lease
            );
            exec.release_async(
                first.response.daemon_session_id,
                owner_a,
                remote_exec::wire::ExecReleaseMode::abandon(
                    remote_exec::wire::ExecCloseCause::Abandoned
                ),
                [replies](const ExecRpcOutcome& result) { replies[3]->set_value(result); },
                lease
            );
            lease->valid.store(false);
        });
        for (auto& outcome : outcomes) {
            TEST_ASSERT(outcome.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
            const auto result = outcome.get();
            TEST_ASSERT(result.has_error && result.error.code == "unavailable");
        }
        TEST_ASSERT(!test_fs::exists(root / "replaced-lease-started"));
        TEST_ASSERT(!exec.find_output(first.response.daemon_session_id)->terminal());
        TEST_ASSERT(!touch(first.response.daemon_session_id, owner_a).has_error);
    }
    const auto other = start("sleep 30", owner_b);
    TEST_ASSERT(other.has_error && other.error.code == "exec_session_limit_exceeded");
    TEST_ASSERT(other.error.quota.has);
    TEST_ASSERT(other.error.quota.value.scope == "daemon");
    TEST_ASSERT(other.error.quota.value.resource == "sessions");
    TEST_ASSERT(other.error.details.get("limit") == nullptr);
    // Mapping loss on a connected owner can no longer strand its own daemon
    // capacity: daemon admission retires the unattached LRU source itself.
    const auto replacement = start("sleep 30", owner_a);
    TEST_ASSERT(!replacement.has_error);
    TEST_ASSERT(!exec.find_output(first.response.daemon_session_id));
    owner_a->expired.store(true);
    const auto evicted = std::make_shared<std::promise<void>>();
    auto evicted_ready = evicted->get_future();
    exec.evict_owner_async(owner_a, [evicted]() { evicted->set_value(); });
    TEST_ASSERT(evicted_ready.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
    TEST_ASSERT(!exec.find_output(replacement.response.daemon_session_id));
    const auto recovered = start("true", owner_b);
    TEST_ASSERT(!recovered.has_error);
    const auto completed_replay = exec.find_output(recovered.response.daemon_session_id);
    const auto completed_deadline = platform::monotonic_ms() + 3000U;
    while (!completed_replay->terminal() && platform::monotonic_ms() < completed_deadline)
        platform::sleep_ms(1UL);
    TEST_ASSERT(completed_replay->terminal());
    TEST_ASSERT(!touch(recovered.response.daemon_session_id, owner_b).has_error);
    // A blocked PTY write never holds a fetch/activity ACK behind stdin or
    // occupies shared workers. The backend deadline ends the physical write.
    const auto ready_file = root / "stdin-ready";
    const auto tty = start("stty raw -echo; touch stdin-ready; exec sleep 30", owner_b, true);
    TEST_ASSERT(!tty.has_error);
    const auto ready_deadline = platform::monotonic_ms() + 3000U;
    while (!test_fs::exists(ready_file) && platform::monotonic_ms() < ready_deadline)
        platform::sleep_ms(1UL);
    TEST_ASSERT(test_fs::exists(ready_file));
    remote_exec::wire::ExecWriteRequest write;
    write.daemon_session_id = tty.response.daemon_session_id;
    write.chars = std::string(1024U * 1024U, 'x');
    const auto written = std::make_shared<std::promise<ExecRpcOutcome>>();
    auto written_ready = written->get_future();
    exec.write_async(write, owner_b, [written](const ExecRpcOutcome& outcome) {
        written->set_value(outcome);
    });
    write.chars.clear();
    const auto queued = std::make_shared<std::promise<ExecRpcOutcome>>();
    auto queued_ready = queued->get_future();
    exec.write_async(write, owner_b, [queued](const ExecRpcOutcome& outcome) {
        queued->set_value(outcome);
    });
    const auto unrelated = std::make_shared<std::promise<void>>();
    auto unrelated_ready = unrelated->get_future();
    TEST_ASSERT(pool.post([unrelated]() { unrelated->set_value(); }));
    TEST_ASSERT(unrelated_ready.wait_for(std::chrono::seconds(1)) == std::future_status::ready);
    TEST_ASSERT(queued_ready.wait_for(std::chrono::seconds(1)) == std::future_status::ready);
    TEST_ASSERT(!queued_ready.get().has_error);
    TEST_ASSERT(written_ready.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    TEST_ASSERT(written_ready.get().has_error);
    TEST_ASSERT(!touch(tty.response.daemon_session_id, owner_b).has_error);
    const auto old_owner = owner_b;
    old_owner->expired.store(true);
    const auto expired_touch = touch(tty.response.daemon_session_id, old_owner);
    TEST_ASSERT(expired_touch.has_error && expired_touch.error.code == "unavailable");
    TEST_ASSERT(!exec.authorized_output(tty.response.daemon_session_id, old_owner, &auth_error));
    TEST_ASSERT(auth_error.code == "unavailable");
    const auto expired_stop = control_result([&](const ExecCallback& done) {
        exec.stop_async(
            tty.response.daemon_session_id,
            old_owner,
            remote_exec::wire::ExecCloseCause::Cancelled,
            done
        );
    });
    TEST_ASSERT(expired_stop.has_error && expired_stop.error.code == "unavailable");
    const auto expired_release = control_result([&](const ExecCallback& done) {
        exec.release_async(
            tty.response.daemon_session_id,
            old_owner,
            remote_exec::wire::ExecReleaseMode::abandon(
                remote_exec::wire::ExecCloseCause::Abandoned
            ),
            done
        );
    });
    TEST_ASSERT(expired_release.has_error && expired_release.error.code == "unavailable");
    const auto fresh_epoch = std::make_shared<MuxBrokerOwner>(old_owner->principal);
    const auto old_source_touch = touch(tty.response.daemon_session_id, fresh_epoch);
    TEST_ASSERT(old_source_touch.has_error && old_source_touch.error.code == "unauthorized");
    const auto ttl_done = std::make_shared<std::promise<void>>();
    auto ttl_ready = ttl_done->get_future();
    exec.evict_owner_async(old_owner, [ttl_done]() { ttl_done->set_value(); });
    TEST_ASSERT(ttl_ready.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
    TEST_ASSERT(!exec.find_output(tty.response.daemon_session_id));
    const auto new_owner = std::make_shared<MuxBrokerOwner>("owner-b");
    const auto cleanup_source = start("true", new_owner);
    TEST_ASSERT(!cleanup_source.has_error);
    const auto replaced_touch = touch(cleanup_source.response.daemon_session_id, old_owner);
    TEST_ASSERT(replaced_touch.has_error && replaced_touch.error.code == "unavailable");
    const auto cleanup_replay = exec.find_output(cleanup_source.response.daemon_session_id);
    const auto cleanup_deadline = platform::monotonic_ms() + 3000U;
    while (!cleanup_replay->terminal() && platform::monotonic_ms() < cleanup_deadline)
        platform::sleep_ms(1UL);
    TEST_ASSERT(cleanup_replay->terminal());
    const test_fs::path replay_path(cleanup_replay->session_dir());
    test_fs::remove_all(replay_path / "cleanup-blocker");
    test_fs::create_directories(replay_path / "cleanup-blocker");
    test_fs::write_file_bytes(replay_path / "cleanup-blocker" / "blocker", "keep");
    const auto retirement = std::make_shared<std::promise<bool>>();
    auto retirement_ready = retirement->get_future();
    const auto cleanup_lease = std::make_shared<MuxConnectionLease>(78U, new_owner);
    exec.release_async(
        cleanup_source.response.daemon_session_id,
        new_owner,
        remote_exec::wire::ExecReleaseMode::committed(cleanup_replay->terminal()->final_offset),
        [retirement](const ExecRpcOutcome& result) { retirement->set_value(!result.has_error); },
        cleanup_lease
    );
    const auto attempt_deadline = platform::monotonic_ms() + 3000U;
    while (test_fs::exists(replay_path / "output.log")
           && platform::monotonic_ms() < attempt_deadline)
        platform::sleep_ms(1UL);
    TEST_ASSERT(!test_fs::exists(replay_path / "output.log"));
    TEST_ASSERT(
        retirement_ready.wait_for(std::chrono::milliseconds(20)) == std::future_status::timeout
    );
    TEST_ASSERT(exec.find_output(cleanup_source.response.daemon_session_id));
    // Release has been accepted: replacing the caller's connection cannot
    // revoke cleanup or publish success before actual deletion completes.
    cleanup_lease->valid.store(false);
    const auto retiring_touch = touch(cleanup_source.response.daemon_session_id, new_owner);
    TEST_ASSERT(retiring_touch.has_error && retiring_touch.error.code == "unknown_session");
    const auto unrelated_owner = std::make_shared<MuxBrokerOwner>("owner-c");
    const auto still_full = start("true", unrelated_owner);
    TEST_ASSERT(still_full.has_error && still_full.error.code == "exec_session_limit_exceeded");
    test_fs::remove_all(replay_path / "cleanup-blocker");
    TEST_ASSERT(retirement_ready.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
    TEST_ASSERT(retirement_ready.get());
    TEST_ASSERT(!test_fs::exists(replay_path));
    TEST_ASSERT(!exec.find_output(cleanup_source.response.daemon_session_id));
    const auto missing_release = control_result([&](const ExecCallback& done) {
        exec.release_async(
            cleanup_source.response.daemon_session_id,
            new_owner,
            remote_exec::wire::ExecReleaseMode::abandon(
                remote_exec::wire::ExecCloseCause::Abandoned
            ),
            done
        );
    });
    TEST_ASSERT(!missing_release.has_error);
    TEST_ASSERT(!start("true", unrelated_owner).has_error);

    loop.post([&loop, &exec]() {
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
    service.adopt(1U, 0U, fragmented_stream(fds[0]), std::string());
    std::thread loop_thread([&loop]() { loop.run(); });
    const int client_fd = fds[1];

    Connection client(Mode::Client);
    reset_pending_events();
    std::uint32_t control = 0U;
    TEST_ASSERT(client.open_stream(&control));
    pump(client, client_fd);
    send_fixture(client, client_fd, control, MessageKind::Hello, hello_body("broker-a"));
    MessageKind kind = MessageKind::Error;
    std::vector<std::uint8_t> body;
    TEST_ASSERT(read_one(client, client_fd, control, &kind, &body));
    TEST_ASSERT(kind == MessageKind::Welcome);
    activate_candidate(client, client_fd, control, body);

    {
        PoolGate blocked(pool, 2U);
        std::uint32_t pending = 0U, removing = 0U;
        TEST_ASSERT(client.open_stream(&pending));
        send_fixture(
            client,
            client_fd,
            pending,
            MessageKind::ForwardRegister,
            "{\"forward_id\":\"fwd-pending\",\"role\":\"listen\",\"protocol\":\"tcp\","
            "\"listen_endpoint\":\"127.0.0.1:0\",\"connect_endpoint\":\"127.0.0.1:9\"}"
        );
        native_ping(client, client_fd, 301U);
        TEST_ASSERT(client.open_stream(&removing));
        send_fixture(
            client,
            client_fd,
            removing,
            MessageKind::ForwardRemove,
            "{\"forward_id\":\"fwd-pending\"}"
        );
        native_ping(client, client_fd, 302U);
        blocked.release();
        TEST_ASSERT(read_one(client, client_fd, pending, &kind, &body));
        TEST_ASSERT(kind == MessageKind::ForwardRegisterAck);
        TEST_ASSERT(test_wire_fixture::json(kind, body)["error"]["code"] == "unavailable");
        TEST_ASSERT(read_one(client, client_fd, removing, &kind, &body));
        TEST_ASSERT(kind == MessageKind::ForwardRemoveAck);
    }

    std::uint32_t register_one = 0U;
    TEST_ASSERT(client.open_stream(&register_one));
    send_fixture(
        client,
        client_fd,
        register_one,
        MessageKind::ForwardRegister,
        "{\"forward_id\":\"fwd-one\",\"role\":\"listen\",\"protocol\":\"tcp\","
        "\"listen_endpoint\":\"127.0.0.1:0\",\"connect_endpoint\":\"127.0.0.1:9\"}"
    );
    TEST_ASSERT(client.finish_stream(register_one));
    pump(client, client_fd);
    TEST_ASSERT(read_one(client, client_fd, register_one, &kind, &body));
    TEST_ASSERT(kind == MessageKind::ForwardRegisterAck);
    Json first = test_wire_fixture::json(kind, body);
    TEST_ASSERT(first["error"].is_null());

    std::uint32_t register_two = 0U;
    TEST_ASSERT(client.open_stream(&register_two));
    send_fixture(
        client,
        client_fd,
        register_two,
        MessageKind::ForwardRegister,
        "{\"forward_id\":\"fwd-two\",\"role\":\"listen\",\"protocol\":\"tcp\","
        "\"listen_endpoint\":\"127.0.0.1:0\",\"connect_endpoint\":\"127.0.0.1:9\"}"
    );
    TEST_ASSERT(client.finish_stream(register_two));
    pump(client, client_fd);
    TEST_ASSERT(read_one(client, client_fd, register_two, &kind, &body));
    TEST_ASSERT(kind == MessageKind::ForwardRegisterAck);
    const Json second = test_wire_fixture::json(kind, body);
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
    service.adopt(1U, 0U, fragmented_stream(fds[0]), std::string());
    std::thread loop_thread([&loop]() { loop.run(); });
    const int client_fd = fds[1];

    Connection client(Mode::Client);
    reset_pending_events();
    std::uint32_t control = 0U;
    TEST_ASSERT(client.open_stream(&control));
    pump(client, client_fd);
    send_fixture(client, client_fd, control, MessageKind::Hello, hello_body("broker-a"));
    MessageKind kind = MessageKind::Error;
    std::vector<std::uint8_t> body;
    TEST_ASSERT(read_one(client, client_fd, control, &kind, &body));
    TEST_ASSERT(kind == MessageKind::Welcome);
    activate_candidate(client, client_fd, control, body);

    std::uint32_t sink = 0U;
    TEST_ASSERT(client.open_stream(&sink));
    pump(client, client_fd);
    send_fixture(
        client,
        client_fd,
        sink,
        MessageKind::TranscriptOpen,
        "{\"public_session_id\":\"sess_cpp_quota\"}"
    );
    std::vector<std::uint8_t> pending;
    TEST_ASSERT(read_buffered(client, client_fd, sink, &pending, &kind, &body));
    TEST_ASSERT(kind == MessageKind::TranscriptOpenResult);

    send_fixture(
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
    const Json error = test_wire_fixture::json(kind, body);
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

#ifndef _WIN32
#include "test_exec_abandon.h"
#include "test_mux_session_lifecycle.h"
#include "test_mux_transcript_lifecycle.h"
#include "test_transfer_lifecycle.h"
#endif

int main(int argc, char** argv) {
#ifndef _WIN32
    if (run_exec_escape_fixture(argc, argv))
        return 0;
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
    test_typed_message_binding();
    run_tls_peer_policy_tests();
    test_ownership_quotas();
    test_forward_registry_sweep_expiry();
    test_forward_role_retirement_across_loops();
#ifndef _WIN32
#ifdef REMOTE_EXEC_CPP_HAS_TLS
    test_tls_bidirectional_backpressure();
    test_tls_context_shared_across_connection_threads();
#endif
    test_known_fatal_stops_business_dispatch_in_the_same_batch();
    test_session_dies_on_its_loop_while_a_cancelled_rpc_remains_queued();
    test_pool_preserves_admitted_cleanup_when_full_and_stopping();
    test_mux_transcript_lifecycle();
    run_transfer_lifecycle_tests();
    test_consumed_source_chunks_release_real_storage();
    test_driver_retry_budget_and_fair_pump();
    test_candidate_commit_fences_queued_rpc_without_renewing_owner();
    test_handshake_control_and_metadata();
    test_transcript_sink_over_mux();
    test_transcript_rotation_releases_quota_over_mux();
    test_transfer_writer_terminal_ownership();
    test_transfer_roundtrip_over_mux();
    test_exec_rpc_over_mux();
    test_exec_abandon_lifecycle(argv[0]);
    test_forward_listeners_follow_configured_retention();
    test_broker_liveness_and_disconnected_owner_deadlines();
    test_exec_global_cap_reports_daemon_details();
    test_forward_quota_details_over_mux();
    test_transcript_quota_details_over_mux();
#endif
    return 0;
}

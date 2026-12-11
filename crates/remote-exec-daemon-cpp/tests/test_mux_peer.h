#pragma once

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <deque>
#include <fstream>
#include <future>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "core/blocking_pool.h"
#include "core/event_loop.h"
#include "core/stream.h"
#include "core/uuid.h"
#include "exec/exec_service.h"
#include "generated/wire_tlv.h"
#include "mux/envelope.h"
#include "mux/handshake_codec.h"
#include "mux/mux_service.h"
#include "mux/mux_session.h"
#include "mux/yamux.h"
#include "platform/platform.h"
#include "port_forward/port_forward_socket_ops.h"
#include "test_assert.h"
#include "test_filesystem.h"
#include "test_socket.h"

// Fault injection at the real completion boundary, without replacing the codec,
// event loop, pending queue or transport ownership rules.
struct MuxSessionTestAccess {
    static void send_error(
        MuxSession& session,
        std::uint32_t stream_id,
        const remote_exec::wire::ErrorReply& error
    ) {
        session.send_wire_error(stream_id, error);
    }
    static void produce(
        MuxSession& session,
        std::uint32_t stream_id,
        std::shared_ptr<MuxRpc::Result::Producer> source
    ) {
        session.replies_[stream_id].source = std::move(source);
        session.flush_replies(stream_id);
    }
};

// Protocol peers and loop/pool rendezvous are shared by native business tests.
// Production code retains ownership of every real session, worker and socket.
namespace test_mux_peer {

inline std::string test_identity_id(const std::string& label) {
    if (is_canonical_uuid(label))
        return label;
    if (label.size() == 36U && label[8] == '-' && label[13] == '-' && label[18] == '-'
        && label[23] == '-')
        return label;
    static std::mutex mutex;
    static std::map<std::string, std::string> identities;
    std::lock_guard<std::mutex> lock(mutex);
    const auto found = identities.find(label);
    if (found != identities.end())
        return found->second;
    const auto id = generate_uuid();
    identities[label] = id;
    return id;
}

inline PathResolutionContext path_context(
    const DaemonConfig& config,
    const AppSandboxState& sandbox
) {
    return PathResolutionContext(
        config.default_workdir,
        config.windows_posix_root,
        sandbox.active(),
        config.posix_filename_encoding
    );
}

inline std::shared_ptr<MuxConnectionLease> connection_lease(const ExecOwner& owner) {
    return std::make_shared<MuxConnectionLease>(1U, owner);
}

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

std::shared_ptr<Stream> fragmented_stream(SOCKET fd) {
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

const char* event_type_name(EventType type) {
    switch (type) {
    case EventType::StreamOpened:
        return "StreamOpened";
    case EventType::StreamData:
        return "StreamData";
    case EventType::StreamClosed:
        return "StreamClosed";
    case EventType::StreamReset:
        return "StreamReset";
    case EventType::StreamWritable:
        return "StreamWritable";
    case EventType::PingAck:
        return "PingAck";
    case EventType::ConnectionClosed:
        return "ConnectionClosed";
    case EventType::Error:
        return "Error";
    }
    return "Unknown";
}

void write_all(SOCKET fd, const std::vector<std::uint8_t>& bytes) {
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const int written = send_bounded(
            fd,
            reinterpret_cast<const char*>(bytes.data()) + offset,
            bytes.size() - offset,
            0
        );
        if (written < 0) {
            const int error = last_socket_error();
            if (test_net::interrupted(error)) {
                continue;
            }
            test_assert::DiagnosticContext context;
            context.field("socket_operation", "send")
                .field("socket", fd)
                .field("socket_error", error)
                .field("socket_error_message", socket_error_message("send", error))
                .field("bytes_written", offset)
                .field("bytes_expected", bytes.size());
            TEST_RECORD_CONTEXT(context);
            TEST_FAIL_MESSAGE("test peer socket write failed");
        }
        if (written == 0) {
            test_assert::DiagnosticContext context;
            context.field("socket_operation", "send")
                .field("socket", fd)
                .field("result", "send returned zero")
                .field("bytes_written", offset)
                .field("bytes_expected", bytes.size());
            TEST_RECORD_CONTEXT(context);
            TEST_FAIL_MESSAGE("test peer socket write made no progress");
        }
        offset += static_cast<std::size_t>(written);
    }
}

void pump(Connection& client, SOCKET fd) {
    const std::vector<std::uint8_t> output = client.take_output();
    if (!output.empty()) {
        write_all(fd, output);
    }
}

bool wait_event(
    Connection& client,
    SOCKET fd,
    EventType type,
    std::uint32_t stream_id,
    unsigned long timeout_ms,
    Event* result
) {
    const auto effective_timeout_ms = test_assert::timeout_ms(timeout_ms);
    const std::uint64_t started = platform::monotonic_ms();
    const std::uint64_t deadline = started + effective_timeout_ms;
    std::size_t bytes_received = 0U;
    std::size_t events_seen = 0U;
    unsigned long readiness_timeouts = 0UL;
    std::string observed_events;
    test_assert::DiagnosticContext context;
    context.field("wait_event", event_type_name(type))
        .field("stream_id", stream_id)
        .field("socket", fd)
        .field("requested_timeout_ms", timeout_ms)
        .field("effective_timeout_ms", effective_timeout_ms);
    for (;;) {
        for (std::deque<Event>::iterator it = pending_events.begin(); it != pending_events.end();
             ++it) {
            if (it->type == type && it->stream_id == stream_id) {
                *result = std::move(*it);
                pending_events.erase(it);
                (void)test_assert::take_diagnostic_context();
                return true;
            }
        }
        std::vector<Event> events = client.take_events();
        if (!events.empty()) {
            events_seen += events.size();
            for (std::size_t index = 0U; index < events.size(); ++index) {
                if (observed_events.size() < 256U) {
                    if (!observed_events.empty())
                        observed_events += ", ";
                    observed_events += event_type_name(events[index].type);
                    observed_events += "(" + std::to_string(events[index].stream_id) + ")";
                }
                pending_events.push_back(std::move(events[index]));
            }
            continue;
        }
        if (client.failed()) {
            context.field("result", "mux connection failed")
                .field("connection_error", client.last_error())
                .field("bytes_received", bytes_received)
                .field("events_seen", events_seen)
                .field("observed_events", observed_events)
                .field("elapsed_ms", platform::monotonic_ms() - started);
            test_assert::record_diagnostic_context(context);
            return false;
        }
        const std::uint64_t now = platform::monotonic_ms();
        if (now >= deadline) {
            context.field("result", "timed out")
                .field("bytes_received", bytes_received)
                .field("events_seen", events_seen)
                .field("observed_events", observed_events)
                .field("pending_event_count", pending_events.size())
                .field("readiness_timeouts", readiness_timeouts)
                .field("elapsed_ms", platform::monotonic_ms() - started);
            test_assert::record_diagnostic_context(context);
            return false;
        }
        const unsigned long remaining = static_cast<unsigned long>(deadline - now);
        const unsigned long slice = remaining < 50UL ? remaining : 50UL;
        const int ready = wait_socket_readable(fd, slice);
        if (ready < 0) {
            const int error = last_socket_error();
            context.field("result", "socket readiness failed")
                .field("socket_error", error)
                .field("socket_error_message", socket_error_message("wait_socket_readable", error))
                .field("elapsed_ms", platform::monotonic_ms() - started);
            test_assert::record_diagnostic_context(context);
            return false;
        }
        if (ready == 0) {
            ++readiness_timeouts;
            continue;
        }
        char buffer[4096];
        const int received = recv_bounded(fd, reinterpret_cast<char*>(buffer), sizeof(buffer), 0);
        if (received <= 0) {
            const int error = received < 0 ? last_socket_error() : 0;
            context.field("result", received == 0 ? "peer closed" : "receive failed")
                .field("recv_result", received)
                .field("socket_error", error)
                .field("socket_error_message", socket_error_message("recv", error))
                .field("elapsed_ms", platform::monotonic_ms() - started);
            test_assert::record_diagnostic_context(context);
            return false;
        }
        bytes_received += static_cast<std::size_t>(received);
        client.on_input(
            reinterpret_cast<const std::uint8_t*>(buffer),
            static_cast<std::size_t>(received)
        );
        pump(client, fd);
    }
}

// Ordinary peers negotiate the current maximum; decode_welcome checks that
// assumption before business frames use this fixture version.
template <typename T> std::vector<std::uint8_t> request_frame(MessageKind kind, const T& value) {
    return remote_exec::mux::encode_envelope(
        kind,
        remote_exec::id_tlv::encode(value, remote_exec::contract::kMaxProtocolMinor)
    );
}

inline std::vector<std::uint8_t> request_frame(
    MessageKind kind,
    const remote_exec::wire::Hello& hello
) {
    TEST_ASSERT_EQ((kind), (MessageKind::Hello));
    return remote_exec::mux::encode_envelope(
        kind,
        remote_exec::mux::handshake_codec::encode_hello(hello)
    );
}

// Raw vectors are explicit protocol bytes, including deliberately malformed TLV.
inline std::vector<std::uint8_t> request_frame(
    MessageKind kind,
    const std::vector<std::uint8_t>& body
) {
    return remote_exec::mux::encode_envelope(kind, body);
}

inline std::vector<std::uint8_t> request_frame(MessageKind kind, const std::string& body) {
    TEST_ASSERT_EQ((kind), (MessageKind::RawData));
    return request_frame(kind, string_bytes(body));
}

template <std::size_t N>
std::vector<std::uint8_t> request_frame(MessageKind kind, const char (&body)[N]) {
    return request_frame(kind, std::string(body, N - 1U));
}

remote_exec::wire::Hello hello_body(const std::string& broker) {
    remote_exec::wire::Hello hello;
    hello.min_minor = remote_exec::contract::kMinProtocolMinor;
    hello.max_minor = remote_exec::contract::kMaxProtocolMinor;
    hello.broker_id = test_identity_id(broker);
    return hello;
}

remote_exec::wire::Welcome decode_welcome(const std::vector<std::uint8_t>& body) {
    remote_exec::wire::Welcome welcome;
    TEST_ASSERT(remote_exec::mux::handshake_codec::decode_welcome(body, &welcome));
    TEST_ASSERT_EQ((welcome.protocol_minor), (remote_exec::contract::kMaxProtocolMinor));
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

inline std::string extension_string(
    const remote_exec::id_tlv::Extensions& details,
    const std::string& key
) {
    const auto value = details.get(key);
    TEST_ASSERT(value);
    std::string text;
    TEST_ASSERT(value->get(remote_exec::id_tlv::ExtensionKind::String, &text));
    return text;
}

void native_ping(Connection& client, SOCKET fd, std::uint32_t value) {
    TEST_ASSERT(client.ping(value));
    pump(client, fd);
    Event pong;
    TEST_ASSERT(wait_event(client, fd, EventType::PingAck, 0U, 3000UL, &pong));
    TEST_ASSERT_EQ((pong.ping_value), (value));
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
            TEST_ASSERT_EQ(
                (ready.wait_for(std::chrono::milliseconds(test_assert::timeout_ms(3000UL)))),
                (std::future_status::ready)
            );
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

void on_loop_at(
    EventLoop& loop,
    const std::function<void()>& action,
    const char* caller_file,
    int caller_line
) {
    const auto done = std::make_shared<std::promise<void>>();
    auto ready = done->get_future();
    loop.post([action, done]() {
        action();
        done->set_value();
    });
    const auto timeout_ms = test_assert::timeout_ms(3000UL);
    if (ready.wait_for(std::chrono::milliseconds(timeout_ms)) != std::future_status::ready) {
        TEST_FAIL_MESSAGE(
            std::string("event-loop handoff from ") + caller_file + ":"
            + std::to_string(caller_line) + " timed out after " + std::to_string(timeout_ms)
            + " ms; set REMOTE_EXEC_CPP_TEST_TIMEOUT_MS "
              "to increase ordinary test timeouts"
        );
    }
}

#define on_loop(loop, ...) on_loop_at((loop), (__VA_ARGS__), __FILE__, __LINE__)

void drain_pool_work(BlockingPool& pool, EventLoop& loop) {
    // Flush owner-loop work first: a queued loop callback may submit its pool
    // job only after the worker fence has already been placed.
    on_loop(loop, []() {});
    const auto fence = [&pool]() {
        const auto done = std::make_shared<std::promise<void>>();
        auto ready = done->get_future();
        // Cleanup fences bypass ordinary queue capacity, so the test does not
        // need to reserve a slot just to observe earlier admitted work.
        TEST_ASSERT(pool.post_cleanup([done]() { done->set_value(); }));
        TEST_ASSERT_EQ(
            (ready.wait_for(std::chrono::milliseconds(test_assert::timeout_ms(3000UL)))),
            (std::future_status::ready)
        );
    };
    // Worker completions can make loop callbacks release a final resource
    // owner, whose destructor queues cleanup after the first fence. Fence the
    // worker queue again after those loop callbacks have run.
    fence();
    on_loop(loop, []() {});
    fence();
    on_loop(loop, []() {});
}

bool read_buffered(
    Connection& client,
    SOCKET fd,
    std::uint32_t stream_id,
    std::vector<std::uint8_t>* pending,
    MessageKind* kind,
    std::vector<std::uint8_t>* body
);

bool read_one(
    Connection& client,
    SOCKET fd,
    std::uint32_t stream_id,
    MessageKind* kind,
    std::vector<std::uint8_t>* body
);

// Shared large-message sender: the receiver must release real yamux credit
// while parsing/consuming input; application frames may exceed one window.
inline void send_windowed_frame(
    Connection& client,
    SOCKET fd,
    std::uint32_t stream,
    const std::vector<std::uint8_t>& frame
) {
    for (std::size_t sent = 0U; sent < frame.size();) {
        const auto available = client.send_window(stream);
        if (!available) {
            Event writable;
            TEST_ASSERT(
                wait_event(client, fd, EventType::StreamWritable, stream, 3000U, &writable)
            );
            continue;
        }
        const auto take = std::min<std::size_t>(available, frame.size() - sent);
        TEST_ASSERT(client.write_stream(stream, frame.data() + sent, take));
        sent += take;
        pump(client, fd);
    }
}

template <typename T>
void send_tlv(
    Connection& client,
    SOCKET fd,
    std::uint32_t stream_id,
    MessageKind kind,
    const T& value
) {
    const auto frame = request_frame(kind, value);
    for (std::size_t offset = 0U; offset < frame.size(); ++offset) {
        TEST_ASSERT(client.write_stream(stream_id, frame.data() + offset, 1U));
        pump(client, fd);
    }
}

// File writes have no intermediate acknowledgement: metadata and data flow
// under yamux credit, and request FIN commits the declared input range.
inline void send_file_write(
    Connection& client,
    SOCKET fd,
    std::uint32_t stream_id,
    const std::string& path,
    const std::string& content
) {
    remote_exec::wire::FileWriteStart start;
    start.path = path;
    start.content_bytes = content.size();
    send_tlv(client, fd, stream_id, MessageKind::FileWriteStart, start);
    for (std::size_t offset = 0U; offset < content.size();) {
        const auto count = std::min<std::size_t>(64U * 1024U, content.size() - offset);
        const auto frame = remote_exec::mux::encode_envelope(
            MessageKind::RawData,
            std::vector<std::uint8_t>(content.begin() + offset, content.begin() + offset + count)
        );
        send_windowed_frame(client, fd, stream_id, frame);
        offset += count;
    }
    TEST_ASSERT(client.finish_stream(stream_id));
    pump(client, fd);
}

void activate_candidate(
    Connection& client,
    SOCKET fd,
    std::uint32_t control,
    const std::vector<std::uint8_t>& welcome_body
) {
    const auto welcome = decode_welcome(welcome_body);
    remote_exec::wire::Activate activate;
    activate.connection_id = welcome.connection_id;
    send_tlv(client, fd, control, MessageKind::Activate, activate);
    MessageKind kind;
    std::vector<std::uint8_t> body;
    TEST_ASSERT(read_one(client, fd, control, &kind, &body));
    TEST_ASSERT_EQ((kind), (MessageKind::Activated));
    TEST_ASSERT_EQ(
        (decode_tlv<remote_exec::wire::Activated>(body).connection_id),
        (welcome.connection_id)
    );
    TEST_ASSERT(client.finish_stream(control));
    pump(client, fd);
}

SOCKET connect_mux_service(
    MuxService& service,
    EventLoop& loop,
    std::uint64_t id,
    const std::string& principal,
    Connection& client,
    std::size_t shard = 0U
) {
    SOCKET sockets[2];
    test_net::connected_pair(sockets);
    TEST_ASSERT(socket_set_nonblocking(sockets[0], true));
    on_loop(loop, [&]() {
        TEST_ASSERT(service.adopt(id, shard, make_socket_stream(UniqueSocket(sockets[0])), ""));
    });
    reset_pending_events();
    std::uint32_t control;
    TEST_ASSERT(client.open_stream(&control));
    send_tlv(client, sockets[1], control, MessageKind::Hello, hello_body(principal));
    MessageKind kind;
    std::vector<std::uint8_t> body;
    TEST_ASSERT(read_one(client, sockets[1], control, &kind, &body));
    TEST_ASSERT_EQ((kind), (MessageKind::Welcome));
    activate_candidate(client, sockets[1], control, body);
    return sockets[1];
}

std::string read_text_file(const test_fs::path& path);

bool read_one(
    Connection& client,
    SOCKET fd,
    std::uint32_t stream_id,
    MessageKind* kind,
    std::vector<std::uint8_t>* body
) {
    return read_buffered(client, fd, stream_id, &pending_frames[stream_id], kind, body);
}

bool read_buffered(
    Connection& client,
    SOCKET fd,
    std::uint32_t stream_id,
    std::vector<std::uint8_t>* pending,
    MessageKind* kind,
    std::vector<std::uint8_t>* body
) {
    const auto timeout_ms = test_assert::timeout_ms(3000UL);
    const std::uint64_t started = platform::monotonic_ms();
    const auto deadline = started + timeout_ms;
    std::size_t bytes_received = 0U;
    std::size_t events_seen = 0U;
    unsigned long readiness_timeouts = 0UL;
    std::string observed_events;
    test_assert::DiagnosticContext context;
    context.field("operation", "read mux envelope")
        .field("stream_id", stream_id)
        .field("socket", fd)
        .field("requested_timeout_ms", 3000UL)
        .field("timeout_ms", timeout_ms);
    for (;;) {
        for (std::deque<Event>::iterator it = pending_events.begin(); it != pending_events.end();) {
            if (it->type == EventType::StreamData && it->stream_id == stream_id) {
                (void)client.consume_stream(stream_id, it->data.size());
                it->data.for_each([&](ByteView bytes) {
                    pending->insert(pending->end(), bytes.data, bytes.data + bytes.size);
                });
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
            (void)test_assert::take_diagnostic_context();
            return true;
        }
        if (status == remote_exec::mux::EnvelopeStatus::Invalid) {
            context.field("result", "invalid envelope")
                .field("pending_bytes", pending->size())
                .field("observed_events", observed_events)
                .field("bytes_received", bytes_received)
                .field("events_seen", events_seen)
                .field("elapsed_ms", platform::monotonic_ms() - started);
            TEST_RECORD_CONTEXT(context);
            return false;
        }
        if (platform::monotonic_ms() >= deadline) {
            context.field("result", "timed out reading envelope")
                .field("pending_bytes", pending->size())
                .field("observed_events", observed_events)
                .field("bytes_received", bytes_received)
                .field("events_seen", events_seen)
                .field("readiness_timeouts", readiness_timeouts)
                .field("elapsed_ms", platform::monotonic_ms() - started);
            TEST_RECORD_CONTEXT(context);
            return false;
        }
        for (const auto& event : pending_events) {
            if (event.stream_id == stream_id
                && (event.type == EventType::StreamClosed
                    || event.type == EventType::StreamReset)) {
                context
                    .field(
                        "result",
                        event.type == EventType::StreamClosed ? "stream closed before envelope"
                                                              : "stream reset before envelope"
                    )
                    .field("pending_bytes", pending->size())
                    .field("event_stream_id", event.stream_id)
                    .field("observed_events", observed_events)
                    .field("bytes_received", bytes_received)
                    .field("events_seen", events_seen)
                    .field("elapsed_ms", platform::monotonic_ms() - started);
                TEST_RECORD_CONTEXT(context);
                return false;
            }
        }
        if (client.failed()) {
            context.field("result", "mux connection failed")
                .field("connection_error", client.last_error())
                .field("pending_bytes", pending->size())
                .field("observed_events", observed_events)
                .field("bytes_received", bytes_received)
                .field("events_seen", events_seen)
                .field("elapsed_ms", platform::monotonic_ms() - started);
            TEST_RECORD_CONTEXT(context);
            return false;
        }
        const int ready = wait_socket_readable(fd, 50);
        if (ready < 0) {
            const int error = last_socket_error();
            context.field("result", "socket readiness failed")
                .field("socket_error", error)
                .field("socket_error_message", socket_error_message("wait_socket_readable", error))
                .field("elapsed_ms", platform::monotonic_ms() - started);
            TEST_RECORD_CONTEXT(context);
            return false;
        }
        if (ready == 0)
            ++readiness_timeouts;
        if (ready > 0) {
            char buffer[4096];
            const int received =
                recv_bounded(fd, reinterpret_cast<char*>(buffer), sizeof(buffer), 0);
            if (received <= 0) {
                const int error = received < 0 ? last_socket_error() : 0;
                context.field("result", received == 0 ? "peer closed" : "receive failed")
                    .field("recv_result", received)
                    .field("socket_error", error)
                    .field("socket_error_message", socket_error_message("recv", error))
                    .field("elapsed_ms", platform::monotonic_ms() - started);
                TEST_RECORD_CONTEXT(context);
                return false;
            }
            bytes_received += static_cast<std::size_t>(received);
            client.on_input(
                reinterpret_cast<const std::uint8_t*>(buffer),
                static_cast<std::size_t>(received)
            );
            pump(client, fd);
        }
        std::vector<Event> events = client.take_events();
        events_seen += events.size();
        for (std::size_t i = 0U; i < events.size(); ++i) {
            if (observed_events.size() < 256U) {
                if (!observed_events.empty())
                    observed_events += ", ";
                observed_events += event_type_name(events[i].type);
                observed_events += "(" + std::to_string(events[i].stream_id) + ")";
            }
            if (events[i].type == EventType::StreamData && events[i].stream_id == stream_id) {
                (void)client.consume_stream(stream_id, events[i].data.size());
                events[i].data.for_each([&](ByteView bytes) {
                    pending->insert(pending->end(), bytes.data, bytes.data + bytes.size);
                });
            } else {
                pending_events.push_back(std::move(events[i]));
            }
        }
    }
}

std::string read_text_file(const test_fs::path& path) {
    std::ifstream input(path.string().c_str(), std::ios::binary);
    TEST_ASSERT(static_cast<bool>(input));
    std::string text((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    return text;
}

// Internal test input is separate from the streamed wire metadata.
struct ExecInputRequest : remote_exec::wire::ExecWriteStart {
    std::string chars;
};

inline void send_exec_write(
    Connection& client,
    SOCKET fd,
    std::uint32_t stream,
    const ExecInputRequest& request
) {
    remote_exec::wire::ExecWriteStart start = request;
    start.content_bytes = request.chars.size();
    send_tlv(client, fd, stream, MessageKind::ExecWriteStart, start);
    for (std::size_t at = 0U; at < request.chars.size();) {
        const auto size = std::min<std::size_t>(65536U, request.chars.size() - at);
        const auto frame = remote_exec::mux::encode_envelope(
            MessageKind::RawData,
            std::vector<std::uint8_t>(request.chars.begin() + at, request.chars.begin() + at + size)
        );
        send_windowed_frame(client, fd, stream, frame);
        at += size;
    }
    TEST_ASSERT(client.finish_stream(stream));
    pump(client, fd);
}

inline void send_exec_control(
    Connection& client,
    SOCKET fd,
    std::uint32_t stream,
    MessageKind kind,
    const remote_exec::wire::ExecStartRequest& request
) {
    TEST_ASSERT_EQ((kind), (MessageKind::ExecOpen));
    send_tlv(client, fd, stream, kind, remote_exec::wire::ExecOpen::start(request));
}
inline void send_exec_control(
    Connection& client,
    SOCKET fd,
    std::uint32_t stream,
    MessageKind kind,
    const ExecInputRequest& request
) {
    TEST_ASSERT_EQ((kind), (MessageKind::ExecWriteStart));
    send_exec_write(client, fd, stream, request);
}
inline void send_exec_control(
    Connection& client,
    SOCKET fd,
    std::uint32_t stream,
    MessageKind kind,
    const remote_exec::wire::ExecInterruptRequest& request
) {
    TEST_ASSERT_EQ((kind), (MessageKind::ExecInterruptRequest));
    send_tlv(client, fd, stream, kind, request);
}

// Physical service tests can feed one request block without inventing a wire
// message containing chars. The source owns completion until its real write ends.
inline std::shared_ptr<ExecRequestInterest> write_exec_service(
    ExecService& exec,
    const ExecInputRequest& request,
    const std::shared_ptr<MuxConnectionLease>& lease,
    const ExecCallback& done,
    unsigned long timeout = DEFAULT_REQUEST_TIMEOUT_MS
) {
    remote_exec::wire::ExecWriteStart start = request;
    start.content_bytes = request.chars.size();
    const auto bytes = std::make_shared<const std::string>(request.chars);
    return exec.open_input_async(
        start,
        lease,
        [&exec, bytes](const std::shared_ptr<ExecControlWork>& input) {
            if (bytes->empty())
                exec.finish_input_async(input);
            else
                exec.write_input_async(input, *bytes, [&exec, input](const ExecRpcOutcome& result) {
                    if (!result.has_error)
                        exec.finish_input_async(input);
                });
        },
        done,
        timeout,
        nullptr,
        true
    );
}

template <typename Request>
remote_exec::wire::ExecControlResponse exec_control(
    Connection& client,
    SOCKET fd,
    MessageKind request_kind,
    const Request& request
) {
    std::uint32_t stream = 0U;
    TEST_ASSERT(client.open_stream(&stream));
    pump(client, fd);
    send_exec_control(client, fd, stream, request_kind, request);
    MessageKind kind = MessageKind::Error;
    std::vector<std::uint8_t> body;
    TEST_ASSERT(read_one(client, fd, stream, &kind, &body));
    TEST_ASSERT_EQ(
        (kind),
        ((request_kind == MessageKind::ExecOpen               ? MessageKind::ExecOpened
          : request_kind == MessageKind::ExecInterruptRequest ? MessageKind::ExecInterruptResponse
                                                              : MessageKind::ExecWriteResponse))
    );
    const auto response = decode_tlv<remote_exec::wire::ExecControlResponse>(body);
    TEST_ASSERT(!response.daemon_session_id.empty());
    TEST_ASSERT(!response.daemon_instance_id.empty());
    if (request_kind == MessageKind::ExecOpen) {
        send_tlv(client, fd, stream, MessageKind::ExecTakeover, remote_exec::wire::ExecTakeover{});
        started_exec_streams[response.daemon_session_id] = stream;
    }
    return response;
}

struct CollectedExec {
    std::string output;
    int exit_code;
};

CollectedExec collect_exec(Connection& client, SOCKET fd, const std::string& session_id) {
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
        send_tlv(
            client,
            fd,
            stream,
            MessageKind::ExecOpen,
            remote_exec::wire::ExecOpen::resume(resume)
        );
        MessageKind kind;
        std::vector<std::uint8_t> body;
        TEST_ASSERT(read_one(client, fd, stream, &kind, &body));
        TEST_ASSERT_EQ((kind), (MessageKind::ExecOpened));
    }
    CollectedExec result;
    std::uint64_t final_offset = 0U;
    for (;;) {
        MessageKind kind = MessageKind::Error;
        std::vector<std::uint8_t> body;
        TEST_ASSERT(read_one(client, fd, stream, &kind, &body));
        if (kind == MessageKind::ReplayInfo || kind == MessageKind::ExecGap)
            continue;
        if (kind == MessageKind::ExecOutputChunk) {
            const auto chunk = decode_tlv<remote_exec::wire::ExecOutputChunk>(body);
            result.output += chunk.text;
            continue;
        }
        TEST_ASSERT_EQ((kind), (MessageKind::ExecTerminal));
        const auto terminal = decode_tlv<remote_exec::wire::SourceTerminal>(body);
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
    send_tlv(client, fd, release_stream, MessageKind::ExecRelease, release);
    MessageKind confirmed;
    std::vector<std::uint8_t> body;
    TEST_ASSERT(read_one(client, fd, release_stream, &confirmed, &body));
    TEST_ASSERT_EQ((confirmed), (MessageKind::ExecReleased));
    TEST_ASSERT(client.finish_stream(release_stream));
    pump(client, fd);
    return result;
}

SOCKET connect_mux_client(const std::string& endpoint) {
    const std::string::size_type colon = endpoint.rfind(':');
    TEST_ASSERT_NE((colon), (std::string::npos));
    const std::string host = endpoint.substr(0U, colon);
    const int port = std::atoi(endpoint.substr(colon + 1U).c_str());
    TEST_ASSERT(port > 0);

    const SOCKET fd = create_socket_cloexec(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    TEST_ASSERT_NE((fd), (INVALID_SOCKET));
    sockaddr_in address;
    std::memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<unsigned short>(port));
    address.sin_addr.s_addr = inet_addr(host.c_str());
    TEST_ASSERT_NE((address.sin_addr.s_addr), (INADDR_NONE));
    if (connect_socket(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        const int error = last_socket_error();
        close_socket(fd);
        test_assert::DiagnosticContext context;
        context.field("socket_operation", "connect")
            .field("endpoint", endpoint)
            .field("socket_error", error)
            .field("socket_error_message", socket_error_message("connect", error));
        TEST_RECORD_CONTEXT(context);
        TEST_FAIL_MESSAGE("test peer could not connect to mux server");
    }
    return fd;
}

void set_receive_timeout(SOCKET fd, unsigned long timeout_ms) {
    set_socket_timeout_ms(fd, timeout_ms);
}

SOCKET connect_endpoint_socket(const std::string& endpoint, int type, int protocol) {
    const std::string::size_type colon = endpoint.rfind(':');
    TEST_ASSERT_NE((colon), (std::string::npos));
    const std::string host = endpoint.substr(0U, colon);
    const int port = std::atoi(endpoint.substr(colon + 1U).c_str());
    TEST_ASSERT(port > 0);

    const SOCKET fd = create_socket_cloexec(AF_INET, type, protocol);
    TEST_ASSERT_NE((fd), (INVALID_SOCKET));
    sockaddr_in address;
    std::memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<unsigned short>(port));
    address.sin_addr.s_addr = inet_addr(host.c_str());
    TEST_ASSERT_NE((address.sin_addr.s_addr), (INADDR_NONE));
    if (connect_socket(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        const int error = last_socket_error();
        close_socket(fd);
        test_assert::DiagnosticContext context;
        context.field("socket_operation", "connect")
            .field("endpoint", endpoint)
            .field("socket_error", error)
            .field("socket_error_message", socket_error_message("connect", error));
        TEST_RECORD_CONTEXT(context);
        TEST_FAIL_MESSAGE("test peer could not connect to forwarded endpoint");
    }
    return fd;
}

bool next_event(
    Connection& client,
    SOCKET fd,
    std::deque<Event>* pending,
    EventType type,
    bool any_stream,
    std::uint32_t stream_id,
    unsigned long timeout_ms,
    Event* result
) {
    const auto effective_timeout_ms = test_assert::timeout_ms(timeout_ms);
    const std::uint64_t started = platform::monotonic_ms();
    const std::uint64_t deadline = started + effective_timeout_ms;
    test_assert::DiagnosticContext context;
    context.field("operation", "wait for mux event")
        .field("event", event_type_name(type))
        .field("any_stream", any_stream)
        .field("stream_id", stream_id)
        .field("socket", fd)
        .field("timeout_ms", effective_timeout_ms);
    for (;;) {
        for (std::deque<Event>::iterator it = pending->begin(); it != pending->end(); ++it) {
            if (it->type == type && (any_stream || it->stream_id == stream_id)) {
                *result = std::move(*it);
                pending->erase(it);
                (void)test_assert::take_diagnostic_context();
                return true;
            }
        }
        const std::vector<std::uint8_t> output = client.take_output();
        if (!output.empty()) {
            write_all(fd, output);
        }
        std::vector<Event> events = client.take_events();
        for (std::size_t index = 0U; index < events.size(); ++index) {
            pending->push_back(std::move(events[index]));
        }
        const std::uint64_t now = platform::monotonic_ms();
        if (now >= deadline) {
            context.field("result", "timed out")
                .field("elapsed_ms", platform::monotonic_ms() - started)
                .field("pending_event_count", pending->size());
            TEST_RECORD_CONTEXT(context);
            return false;
        }
        const unsigned long remaining = static_cast<unsigned long>(deadline - now);
        const unsigned long slice = remaining < 50UL ? remaining : 50UL;
        const int ready = wait_socket_readable(fd, slice);
        if (ready < 0) {
            const int error = last_socket_error();
            context.field("result", "socket readiness failed")
                .field("socket_error", error)
                .field("socket_error_message", socket_error_message("wait_socket_readable", error))
                .field("elapsed_ms", platform::monotonic_ms() - started);
            TEST_RECORD_CONTEXT(context);
            return false;
        }
        if (ready == 0) {
            continue;
        }
        char buffer[8192];
        const int received = recv_bounded(fd, reinterpret_cast<char*>(buffer), sizeof(buffer), 0);
        if (received <= 0) {
            const int error = received < 0 ? last_socket_error() : 0;
            context.field("result", received == 0 ? "peer closed" : "receive failed")
                .field("recv_result", received)
                .field("socket_error", error)
                .field("socket_error_message", socket_error_message("recv", error))
                .field("elapsed_ms", platform::monotonic_ms() - started);
            TEST_RECORD_CONTEXT(context);
            return false;
        }
        client.on_input(
            reinterpret_cast<const std::uint8_t*>(buffer),
            static_cast<std::size_t>(received)
        );
        pump(client, fd);
    }
}

bool read_envelope_pending(
    Connection& client,
    SOCKET fd,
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
    const bool decoded = remote_exec::mux::decode_envelope(event.data, kind, body, &consumed);
    if (!decoded || consumed != event.data.size()) {
        test_assert::DiagnosticContext context;
        context.field("operation", "decode mux envelope")
            .field("socket", fd)
            .field("stream_id", stream_id)
            .field("event_bytes", event.data.size())
            .field("decoded", decoded)
            .field("consumed_bytes", consumed);
        TEST_RECORD_CONTEXT(context);
        return false;
    }
    return true;
}

bool register_forward(
    Connection& client,
    SOCKET fd,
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
    send_tlv(client, fd, management, MessageKind::ForwardRegister, registration);
    MessageKind kind = MessageKind::Error;
    std::vector<std::uint8_t> body;
    if (!read_envelope_pending(client, fd, pending, management, &kind, &body, 5000UL)) {
        return false;
    }
    if (kind != MessageKind::ForwardRegisterAck) {
        test_assert::DiagnosticContext context;
        context.field("operation", "register forward")
            .field("expected_message_kind", MessageKind::ForwardRegisterAck)
            .field("actual_message_kind", kind)
            .field("forward_id", forward_id)
            .field("socket", fd);
        TEST_RECORD_CONTEXT(context);
        return false;
    }
    remote_exec::wire::ForwardRegisterAck ack;
    std::string decode_error;
    if (!remote_exec::id_tlv::decode(
            body,
            &ack,
            remote_exec::contract::kMaxProtocolMinor,
            &decode_error
        )) {
        test_assert::DiagnosticContext context;
        context.field("operation", "decode forward registration acknowledgement")
            .field("message_kind", kind)
            .field("decode_error", decode_error)
            .field("body_bytes", body.size());
        TEST_RECORD_CONTEXT(context);
        return false;
    }
    if (ack.error.has) {
        test_assert::DiagnosticContext context;
        context.field("operation", "register forward")
            .field("error_code", ack.error.value.code)
            .field("error_message", ack.error.value.message)
            .field("forward_id", forward_id)
            .field("role", role)
            .field("protocol", protocol);
        TEST_RECORD_CONTEXT(context);
        return false;
    }
    if (ack.listen_endpoint.has) {
        *bound_endpoint = ack.listen_endpoint.value;
    }
    return true;
}

} // namespace test_mux_peer

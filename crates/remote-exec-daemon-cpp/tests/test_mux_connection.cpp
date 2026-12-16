#include "mux/mux_ownership.h"
#include "platform/platform_macro.h"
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
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#if defined(REMOTE_EXEC_CPP_PLATFORM_LINUX) || defined(REMOTE_EXEC_CPP_PLATFORM_ANDROID)
#include <sys/prctl.h>
#endif
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "core/blocking_pool.h"
#include "core/event_loop.h"
#include "core/state_lock.h"
#include "core/stream.h"
#include "exec/exec_service.h"
#ifdef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
#include "exec/transcript_store.h"
#endif
#include "generated/wire_tlv.h"
#include "mux/envelope.h"
#include "mux/handshake_codec.h"
#include "mux/mux_connection.h"
#include "mux/mux_forward.h"
#include "mux/mux_service.h"
#include "mux/yamux.h"
#include "platform/path_utils.h"
#include "platform/platform.h"
#include "platform/scoped_file.h"
#include "platform/socket.h"
#include "policy/path_compare.h"
#include "port_forward/port_forward_endpoint.h"
#include "port_forward/port_forward_error.h"
#include "port_forward/port_forward_socket_ops.h"
#include "rpc/error_context.h"
#include "rpc/mux_rpc.h"
#include "rpc/rpc_failures.h"
#include "runtime/app_state.h"
#include "runtime/reactor_server.h"
#include "runtime/route_context.h"
#include "test_commands.h"
#include "test_exec_wire.h"
#include "test_filesystem.h"
#include "test_message_traits.h"
#include "test_mux_peer.h"
#include "test_tls_handshake_timeout.h"
#include "test_tls_mux_principal.h"
#include "test_tls_peer_policy.h"
#include "test_tls_shared_context.h"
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
    const auto written = encode_message<MessageKind::ExecWriteResponse>(response, 0U);
    TEST_ASSERT_EQ((opened.kind()), (MessageKind::ExecOpened));
    TEST_ASSERT_EQ((written.kind()), (MessageKind::ExecWriteResponse));
    // These messages intentionally share one payload shape. Its validity must
    // not make the other message kind acceptable at this receive boundary.
    TEST_ASSERT_EQ((opened.body()), (written.body()));
    remote_exec::wire::ExecControlResponse decoded;
    std::string error;
    TEST_ASSERT(!decode_message<
                MessageKind::ExecOpened>(written.kind(), written.body(), &decoded, 0U, &error));
    TEST_ASSERT(
        decode_message<MessageKind::ExecOpened>(opened.kind(), opened.body(), &decoded, 0U, &error)
    );
    TEST_ASSERT_EQ((decoded.daemon_session_id), (response.daemon_session_id));

    RpcFailure failure(remote_exec::contract::RpcErrorCode::BadRequest);
    failure.message = "invalid request";
    const auto failed = MuxRpc::Result::failure(failure, 0U);
    TEST_ASSERT(failed.error() && failed.error()->code == failure.code);
    TEST_ASSERT_EQ((failed.error()->message), (failure.message));
    const auto error_message = encode_message<MessageKind::Error>(to_wire_error(failure), 0U);
    const auto decoded_error =
        test_mux_peer::decode_tlv<remote_exec::wire::ErrorReply>(error_message.body());
    TEST_ASSERT_EQ((decoded_error.message), (failure.message));
    TEST_ASSERT(!decoded_error.transfer_result.has);
    remote_exec::wire::ErrorReply not_directory;
    attach_errno(not_directory, ENOTDIR);
    TEST_ASSERT(not_directory.system.has);
    TEST_ASSERT_EQ((not_directory.system.value.kind), ("not_a_directory"));
    try {
        try {
            throw std::runtime_error("native read failed with errno 5");
        } catch (...) {
            std::throw_with_nested(FileFailure(
                remote_exec::contract::RpcErrorCode::FileReadFailed,
                "reading selected range",
                "test.txt",
                EIO
            ));
        }
    } catch (...) {
        const auto nested = rpc_failure(std::current_exception());
        TEST_ASSERT_EQ((nested.code), (remote_exec::contract::RpcErrorCode::FileReadFailed));
        TEST_ASSERT_NE((nested.message.find("selected range")), (std::string::npos));
        TEST_ASSERT(nested.details.get("path") && nested.details.get("native_error_domain"));
        TEST_ASSERT(nested.system.has && nested.system.value.os_code.has);
        TEST_ASSERT_EQ((nested.system.value.os_code.value), (EIO));
        std::string phase;
        TEST_ASSERT(
            nested.details.get("phase")->get(remote_exec::id_tlv::ExtensionKind::String, &phase)
        );
        TEST_ASSERT_EQ((phase), (std::string("read")));
    }
    try {
        throw ImageFailure(
            remote_exec::contract::RpcErrorCode::ImageLimitExceeded,
            "image exceeds pixel limit",
            "image.png"
        )
            .with_fact("phase", "decode")
            .with_fact("limit_resource", "max_dimension")
            .with_fact("limit", std::uint64_t(8000U))
            .with_fact("width", std::uint64_t(8001U));
    } catch (...) {
        const auto structured = rpc_failure(std::current_exception());
        TEST_ASSERT_EQ(
            (structured.code),
            (remote_exec::contract::RpcErrorCode::ImageLimitExceeded)
        );
        TEST_ASSERT(structured.details.get("path"));
        TEST_ASSERT(structured.details.get("phase"));
        TEST_ASSERT(structured.details.get("limit_resource"));
        std::uint64_t limit = 0U;
        std::uint64_t width = 0U;
        TEST_ASSERT(
            structured.details.get("limit")->get(remote_exec::id_tlv::ExtensionKind::UInt, &limit)
        );
        TEST_ASSERT(
            structured.details.get("width")->get(remote_exec::id_tlv::ExtensionKind::UInt, &width)
        );
        TEST_ASSERT_EQ((limit), (8000U));
        TEST_ASSERT_EQ((width), (8001U));
    }
    try {
        throw 17;
    } catch (...) {
        const auto unknown = rpc_failure(std::current_exception());
        TEST_ASSERT_EQ((unknown.code), (remote_exec::contract::RpcErrorCode::Internal));
        TEST_ASSERT_NE((unknown.message.find("non-standard")), (std::string::npos));
    }
    try {
        throw TransferFailure(
            remote_exec::contract::RpcErrorCode::Internal,
            "destination write failed"
        )
            .with_path("/tmp/target.bin")
            .with_fact("phase", "destination_write")
            .with_errno(EIO);
    } catch (...) {
        const auto structured = rpc_failure(std::current_exception());
        TEST_ASSERT_EQ((structured.code), (remote_exec::contract::RpcErrorCode::Internal));
        TEST_ASSERT_EQ((structured.message), ("destination write failed"));
        TEST_ASSERT(structured.details.get("path") && structured.details.get("phase"));
        TEST_ASSERT(structured.system.has && structured.system.value.os_code.has);
        TEST_ASSERT_EQ((structured.system.value.os_code.value), (EIO));
    }
    try {
        throw SandboxError(
            "read access denied",
            "read",
            "/tmp/private.txt",
            "/tmp/public",
            "denied_by_rule"
        );
    } catch (...) {
        const auto structured = rpc_failure(std::current_exception());
        TEST_ASSERT_EQ((structured.code), (remote_exec::contract::RpcErrorCode::SandboxDenied));
        TEST_ASSERT(structured.details.get("path"));
        TEST_ASSERT(structured.details.get("access"));
        TEST_ASSERT(structured.details.get("sandbox_rule"));
        TEST_ASSERT(structured.details.get("reason"));
    }
    // Error context contains native bytes even though protocol strings are
    // UTF-8. Keep errno and the domain code while escaping only display text.
    const std::string native_path = std::string("/tmp/raw-") + char(0xff);
    try {
        throw TransferFailure(
            remote_exec::contract::RpcErrorCode::TransferSourceMissing,
            "missing `" + native_path + "`"
        )
            .with_path(native_path)
            .with_errno(ENOENT);
    } catch (...) {
        const auto structured = rpc_failure(std::current_exception());
        TEST_ASSERT_EQ(
            (structured.code),
            (remote_exec::contract::RpcErrorCode::TransferSourceMissing)
        );
        TEST_ASSERT_EQ((structured.message), ("missing `/tmp/raw-\\xFF`"));
        TEST_ASSERT_EQ((structured.system.value.os_code.value), (ENOENT));
        std::string path;
        TEST_ASSERT(
            structured.details.get("path")->get(remote_exec::id_tlv::ExtensionKind::String, &path)
        );
        TEST_ASSERT_EQ((path), ("/tmp/raw-\\xFF"));
        const auto encoded = remote_exec::id_tlv::encode(to_wire_error(structured), 0U);
        TEST_ASSERT(!encoded.empty());
    }
    try {
        throw SandboxError(
            "denied " + native_path,
            "read",
            native_path,
            native_path,
            "denied_by_rule"
        );
    } catch (...) {
        const auto structured = rpc_failure(std::current_exception());
        TEST_ASSERT_EQ((structured.code), (remote_exec::contract::RpcErrorCode::SandboxDenied));
        TEST_ASSERT(!remote_exec::id_tlv::encode(to_wire_error(structured), 0U).empty());
    }
}

void test_message_factories_reject_unsendable_payloads() {
    using namespace remote_exec::contract;
    using namespace mux_session_detail;
    const auto limit = static_cast<std::size_t>(limits::kMaxEnvelopeBytes);
    {
        remote_exec::wire::ExecOutputChunk chunk;
        chunk.text.assign(limit, 'x');
        bool rejected = false;
        try {
            (void)EncodedMessage::typed<MessageKind::ExecOutputChunk>(chunk, 0U);
        } catch (const std::length_error&) {
            rejected = true;
        }
        TEST_ASSERT(rejected);
    }
    {
        bool rejected = false;
        try {
            (void)EncodedMessage::raw_data(std::vector<std::uint8_t>(limit, 0xa5U));
        } catch (const std::length_error&) {
            rejected = true;
        }
        TEST_ASSERT(rejected);
    }
    auto largest = EncodedMessage::raw_data(std::vector<std::uint8_t>(limit - 1U, 0xa5U));
    TEST_ASSERT(largest.take_envelope(0U).size() > limit);
    auto empty = EncodedMessage::raw_data(std::vector<std::uint8_t>());
    TEST_ASSERT(!empty.take_envelope(0U).empty());
    bool consumed = false;
    try {
        (void)empty.take_envelope(0U);
    } catch (const std::logic_error&) {
        consumed = true;
    }
    TEST_ASSERT(consumed);
}

using namespace test_mux_peer;

namespace {

class AuthenticatedPrincipalStream : public Stream {
public:
    AuthenticatedPrincipalStream(const std::shared_ptr<Stream>& inner, std::string principal)
        : inner_(inner), principal_(std::move(principal)) {}
    SOCKET native_fd() const override { return inner_->native_fd(); }
    IoStatus handshake() override { return inner_->handshake(); }
    ReadResult read(char* data, std::size_t size) override { return inner_->read(data, size); }
    WriteResult write(const char* data, std::size_t size) override {
        return inner_->write(data, size);
    }
    void close() override { inner_->close(); }
    int wanted_events() const override { return inner_->wanted_events(); }
    int read_events() const override { return inner_->read_events(); }
    int write_events() const override { return inner_->write_events(); }
    bool buffered_read() const override { return inner_->buffered_read(); }
    int transport_events() const override { return inner_->transport_events(); }
    WriteResult progress_transport(int events) override {
        return inner_->progress_transport(events);
    }
    const std::string& authenticated_broker_id() const override { return principal_; }

private:
    std::shared_ptr<Stream> inner_;
    std::string principal_;
};

bool mux_hello_is_accepted(
    const DaemonConfig& config,
    const std::string& authenticated_broker_id,
    const std::vector<std::string>& allowed_brokers,
    const std::string& hello_broker_id
) {
    SOCKET sockets[2];
    test_net::connected_pair(sockets);
    TEST_ASSERT(socket_set_nonblocking(sockets[0], true));

    EventLoop loop;
    AppMetadata metadata;
    metadata.daemon_instance_id = "tls-policy-instance";
    MuxSession::Options options;
    options.config = &config;
    options.metadata = &metadata;
    for (const auto& allowed : allowed_brokers)
        options.allowed_brokers.push_back(test_mux_peer::test_identity_id(allowed));
    const std::string authenticated_id =
        authenticated_broker_id.empty() ? std::string()
                                        : test_mux_peer::test_identity_id(authenticated_broker_id);
    const auto authenticated_stream = std::make_shared<AuthenticatedPrincipalStream>(
        make_socket_stream(UniqueSocket(sockets[0])),
        authenticated_id
    );
    const auto connection =
        std::make_shared<MuxConnection>(1U, 0U, authenticated_stream, loop, nullptr, options);
    connection->start("");
    std::thread loop_thread([&loop]() { loop.run(); });

    Connection client(Mode::Client);
    reset_pending_events();
    std::uint32_t control = 0U;
    TEST_ASSERT(client.open_stream(&control));
    pump(client, sockets[1]);
    send_tlv(client, sockets[1], control, MessageKind::Hello, hello_body(hello_broker_id));
    MessageKind response_kind = MessageKind::Error;
    std::vector<std::uint8_t> response_body;
    const bool accepted = read_one(client, sockets[1], control, &response_kind, &response_body);
    if (accepted)
        TEST_ASSERT_EQ((response_kind), (MessageKind::Welcome));

    on_loop(loop, [&]() {
        connection->close();
        loop.stop();
    });
    loop_thread.join();
    close_socket(sockets[1]);
    return accepted;
}

void test_mux_hello_enforces_authenticated_broker_policy() {
    DaemonConfig config;
    TEST_ASSERT(!mux_hello_is_accepted(config, "broker-a", {}, "broker-b"));
    TEST_ASSERT(mux_hello_is_accepted(config, "broker-a", {"broker-a"}, "broker-a"));
    TEST_ASSERT(!mux_hello_is_accepted(config, "", {"broker-a"}, "broker-b"));
    TEST_ASSERT(!mux_hello_is_accepted(config, "", {}, "00000000-0000-4000-8000-00000000000A"));

    config.connection_mode = ConnectionMode::Reverse;
    config.expected_broker_id = test_mux_peer::test_identity_id("broker-a");
    TEST_ASSERT(!mux_hello_is_accepted(config, "", {}, "broker-b"));
}

MuxSendResult send_owned(
    const std::shared_ptr<MuxConnection>& connection,
    std::uint32_t id,
    std::vector<std::uint8_t> bytes,
    bool finish
) {
    OwnedBytes owned(std::move(bytes));
    const auto before = owned.front().data;
    const auto size = owned.size();
    const auto result = connection->send_stream(id, owned, finish);
    if (result == MuxSendResult::Accepted)
        TEST_ASSERT(owned.empty());
    else {
        TEST_ASSERT_EQ((owned.size()), (size));
        TEST_ASSERT_EQ((owned.front().data), (before));
    }
    return result;
}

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
            original_pointer = data;
            original_length = size;
            return WriteResult(IoStatus::WouldBlock, 0U);
        }
        if (waiting) {
            TEST_ASSERT(data == original_pointer && size == original_length);
            TEST_ASSERT_EQ((original), (std::string(data, size)));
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
    const char* original_pointer = nullptr;
    std::size_t original_length = 0U;
};

#ifdef REMOTE_EXEC_CPP_HAS_TLS
struct TlsPinExchangeResult {
    std::string server_failure;
    std::string client_failure;
};

TlsPinExchangeResult run_tls_pinned_client_certificate_case(const std::string& pinned_cert) {
    SOCKET sockets[2];
    test_net::connected_pair(sockets);
    for (const auto socket : sockets)
        TEST_ASSERT(socket_set_nonblocking(socket, true));

    DaemonConfig config = tls_shared_test::configuration();
    config.tls_pinned_client_cert_pem = pinned_cert;
    const auto server =
        make_tls_server_stream(UniqueSocket(sockets[0]), make_tls_server_context(config));
    const auto client = make_tls_client_stream(
        UniqueSocket(sockets[1]),
        make_tls_test_broker_client_context(config),
        "localhost"
    );
    auto server_exchange = std::async(std::launch::async, [server]() {
        const auto failure = tls_shared_test::exchange(server, 's', 'c');
        server->close();
        return failure;
    });
    const auto client_failure = tls_shared_test::exchange(client, 'c', 's');
    client->close();
    return TlsPinExchangeResult{server_exchange.get(), client_failure};
}

void test_tls_pinned_client_certificate() {
    const auto matching = run_tls_pinned_client_certificate_case(
        test_fs::bundle_fixture("tests/fixtures/tls/client.pem").string()
    );
    TEST_ASSERT(matching.server_failure.empty());
    TEST_ASSERT(matching.client_failure.empty());

    const auto mismatching = run_tls_pinned_client_certificate_case(
        test_fs::bundle_fixture("tests/fixtures/tls/other-client.pem").string()
    );
    TEST_ASSERT_NE(
        (mismatching.server_failure.find("pinned TLS peer certificate mismatch")),
        (std::string::npos)
    );
}

void test_tls_bidirectional_backpressure() {
    SOCKET sockets[2];
    test_net::connected_pair(sockets);
    int small = 4096;
    for (const auto socket : sockets) {
        TEST_ASSERT(socket_set_nonblocking(socket, true));
        TEST_ASSERT_EQ(
            (setsockopt(
                socket,
                SOL_SOCKET,
                SO_SNDBUF,
                reinterpret_cast<const char*>(&small),
                sizeof(small)
            )),
            (0)
        );
    }
    DaemonConfig config = tls_shared_test::configuration();
    config.tls_cert_pem = test_fs::bundle_fixture("tests/fixtures/tls/server.pem").string();
    config.tls_key_pem = test_fs::bundle_fixture("tests/fixtures/tls/server.key").string();
    config.tls_ca_pem = test_fs::bundle_fixture("tests/fixtures/tls/ca.pem").string();
    config.reverse_tls_cert_pem = test_fs::bundle_fixture("tests/fixtures/tls/client.pem").string();
    config.reverse_tls_key_pem = test_fs::bundle_fixture("tests/fixtures/tls/client.key").string();
    config.reverse_tls_ca_pem = test_fs::bundle_fixture("tests/fixtures/tls/ca.pem").string();
    const auto server =
        make_tls_server_stream(UniqueSocket(sockets[0]), make_tls_server_context(config));
    const auto client = make_tls_client_stream(
        UniqueSocket(sockets[1]),
        make_tls_test_broker_client_context(config),
        "localhost"
    );
    const std::string data(256U * 1024U, 't');
    std::size_t sent[2] = {0U, 0U}, received[2] = {0U, 0U};
    std::size_t attempt[2] = {16U * 1024U, 16U * 1024U};
    const std::shared_ptr<Stream> sides[] = {client, server};
    const auto deadline = platform::monotonic_ms() + test_assert::timeout_ms(3000UL);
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
    const auto tail_deadline = platform::monotonic_ms() + test_assert::timeout_ms(3000UL);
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
    TEST_ASSERT_EQ((prefix), (suffix.substr(0U, 3U)));
    TEST_ASSERT(client->buffered_read());
    const auto rest = client->read(buffer, sizeof(buffer));
    TEST_ASSERT_EQ((rest.status), (IoStatus::Ok));
    TEST_ASSERT_EQ((prefix + std::string(buffer, rest.bytes)), (suffix));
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
    SOCKET sockets[2];
    test_net::connected_pair(sockets);
    TEST_ASSERT(socket_set_nonblocking(sockets[0], true));
    EventLoop loop;
    BlockingPool pool(1U, 16U);
    DaemonConfig config;
    AppMetadata metadata;
    metadata.daemon_instance_id = "fatal-instance";
    metadata.capabilities = DaemonCapabilities();
    AppSandboxState sandbox;
    MuxRpc rpc(config, metadata, test_mux_peer::path_context(config, sandbox));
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
        loop,
        nullptr,
        options
    );
    connection->start("");
    std::thread worker([&]() { loop.run(); });
    Connection client(Mode::Client);
    reset_pending_events();
    std::uint32_t control;
    TEST_ASSERT(client.open_stream(&control));
    send_tlv(client, sockets[1], control, MessageKind::Hello, hello_body("fatal-test"));
    MessageKind kind;
    std::vector<std::uint8_t> welcome;
    TEST_ASSERT(read_one(client, sockets[1], control, &kind, &welcome));
    TEST_ASSERT_EQ((kind), (MessageKind::Welcome));
    activate_candidate(client, sockets[1], control, welcome);
    std::uint32_t request;
    TEST_ASSERT(client.open_stream(&request));
    const auto frame = request_frame(MessageKind::FileReadRequest, std::vector<std::uint8_t>{0U});
    TEST_ASSERT(client.write_stream(request, frame.data(), frame.size()));
    auto batch = client.take_output();
    remote_exec::mux::FrameHeader fatal;
    fatal.version = 99U;
    const auto invalid = remote_exec::mux::encode_frame_header(fatal);
    batch.insert(batch.end(), invalid.begin(), invalid.end());
    // Write the request and the invalid header atomically to this socketpair;
    // the driver parses both before considering any accumulated stream event.
    TEST_ASSERT_EQ(
        (send_bounded(sockets[1], reinterpret_cast<const char*>(batch.data()), batch.size(), 0)),
        (static_cast<int>(batch.size()))
    );
    const auto deadline = platform::monotonic_ms() + test_assert::timeout_ms(3000UL);
    bool closed = false;
    while (!closed && platform::monotonic_ms() < deadline) {
        TEST_ASSERT_SOCKET_READABLE((sockets[1]), (test_assert::timeout_ms(3000UL)));
        char ignored[4096];
        closed = recv_bounded(sockets[1], ignored, sizeof(ignored), 0) == 0;
    }
    TEST_ASSERT(closed);
    TEST_ASSERT_EQ((dispatched.load()), (0U));
    loop.stop();
    worker.join();
    close_socket(sockets[1]);
}

void test_consumed_source_chunks_release_real_storage() {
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
        3U,
        0U,
        make_socket_stream(UniqueSocket(sockets[0])),
        loop,
        nullptr,
        options
    );
    // Retain sixteen independent large allocations with space for their
    // framing under connection admission. Stop each one a byte before release.
    const std::size_t length = 960U * 1024U;
    std::vector<OwnedBytes> payloads;
    for (unsigned i = 0U; i < 16U; ++i)
        payloads.emplace_back(std::vector<std::uint8_t>(length, 'r'));
    remote_exec::mux::Config peer_config;
    peer_config.initial_window = static_cast<std::uint32_t>(length);
    Connection peer(Mode::Client, peer_config);
    connection->start("");
    std::thread worker([&loop]() { loop.run(); });
    reset_pending_events();
    std::uint32_t control;
    TEST_ASSERT(peer.open_stream(&control));
    send_tlv(peer, sockets[1], control, MessageKind::Hello, hello_body("source-storage"));
    MessageKind kind;
    std::vector<std::uint8_t> welcome;
    TEST_ASSERT(read_one(peer, sockets[1], control, &kind, &welcome));
    TEST_ASSERT_EQ((kind), (MessageKind::Welcome));
    activate_candidate(peer, sockets[1], control, welcome);
    on_loop(loop, [&]() { TEST_ASSERT(connection->hello_complete()); });

    std::vector<std::uint32_t> ids;
    std::vector<std::uint8_t> credit;
    on_loop(loop, [&]() {
        for (auto& payload : payloads) {
            std::uint32_t id;
            TEST_ASSERT(connection->open_stream(&id));
            ids.push_back(id);
            TEST_ASSERT_EQ(
                (connection->send_stream(id, payload, false)),
                (MuxSendResult::Accepted)
            );
            TEST_ASSERT(payload.empty());
            remote_exec::mux::FrameHeader update;
            update.type = remote_exec::mux::FrameType::WindowUpdate;
            update.stream_id = id;
            update.length =
                static_cast<std::uint32_t>(length - remote_exec::mux::YAMUX_INITIAL_WINDOW - 1U);
            const auto frame = remote_exec::mux::encode_frame_header(update);
            credit.insert(credit.end(), frame.begin(), frame.end());
        }
    });
    write_all(sockets[1], credit);
    auto receive = [&](std::size_t target) {
        std::size_t bytes = 0U;
        const std::uint64_t started = platform::monotonic_ms();
        const unsigned long timeout_ms = test_assert::timeout_ms(120000UL);
        const auto deadline = started + timeout_ms;
        while (bytes < target) {
            const std::uint64_t now = platform::monotonic_ms();
            if (now >= deadline)
                break;
            const auto remaining = static_cast<unsigned long>(deadline - now);
            const int ready = wait_socket_readable(sockets[1], remaining);
            if (ready <= 0)
                TEST_FAIL_MESSAGE(
                    "source storage receive readiness failed after " + std::to_string(bytes) + "/"
                    + std::to_string(target) + " bytes after "
                    + std::to_string(platform::monotonic_ms() - started) + "/"
                    + std::to_string(timeout_ms)
                    + " ms: " + (ready == 0 ? "timed out" : socket_error_message("select"))
                );
            std::uint8_t buffer[65536];
            const auto read =
                recv_bounded(sockets[1], reinterpret_cast<char*>(buffer), sizeof(buffer), 0);
            if (read <= 0)
                TEST_FAIL_MESSAGE(
                    "source storage receive ended after " + std::to_string(bytes) + "/"
                    + std::to_string(target)
                    + " bytes: " + (read == 0 ? "EOF" : socket_error_message("recv"))
                );
            peer.on_input(buffer, static_cast<std::size_t>(read));
            TEST_ASSERT(!peer.failed());
            for (const auto& event : peer.take_events())
                if (event.type == EventType::StreamData)
                    bytes += event.data.size();
            pump(peer, sockets[1]);
        }
        if (bytes != target)
            TEST_FAIL_MESSAGE(
                "source storage receive expected " + std::to_string(target) + " bytes, received "
                + std::to_string(bytes) + " after "
                + std::to_string(platform::monotonic_ms() - started) + "/"
                + std::to_string(timeout_ms) + " ms"
            );
    };
    receive(16U * (length - 1U));
    on_loop(loop, [&]() {
        for (const auto id : ids) {
            // Each stream is stopped one byte before its large batch ends.
            // The final byte shares the original allocation until it is sent.
            TEST_ASSERT_EQ((connection->retained_for_testing(id)), (length));
            TEST_ASSERT_EQ((connection->queued_stream_bytes(id)), (1U));
        }
        TEST_ASSERT(connection->buffered_for_testing() >= 16U * length);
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
            TEST_ASSERT_EQ((connection->retained_for_testing(id)), (0U));
        connection->close();
        loop.stop();
    });
    worker.join();
    close_socket(sockets[1]);
}

void test_driver_retry_budget_and_fair_pump() {
    SOCKET sockets[2];
    test_net::connected_pair(sockets);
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
        std::make_shared<MuxConnection>(1U, 0U, transport, loop, nullptr, options);
    connection->start("");
    std::uint32_t first, second;
    TEST_ASSERT(connection->open_stream(&first));
    TEST_ASSERT(connection->open_stream(&second));
    const std::vector<std::uint8_t> payload(1024U * 1024U, 'x');
    TEST_ASSERT_EQ((send_owned(connection, first, payload, false)), (MuxSendResult::Accepted));
    TEST_ASSERT_EQ((send_owned(connection, second, payload, false)), (MuxSendResult::Accepted));
    std::thread worker([&loop]() { loop.run(); });
    on_loop(loop, [&]() {
        TEST_ASSERT(transport->waiting);
        TEST_ASSERT_EQ(
            (send_owned(connection, second, string_bytes("late"), false)),
            (MuxSendResult::Accepted)
        );
        TEST_ASSERT(connection->buffered_for_testing() < MuxConnection::budget_for_testing());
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
        TEST_ASSERT_EQ((transport->retries), (1U));
        TEST_ASSERT(transport->read_cross);
        TEST_ASSERT(!connection->closed());
        connection->close();
        loop.stop();
    });
    worker.join();
    close_socket(sockets[1]);

    // Admission reserves the whole connection pipeline, not just core output.
    test_net::connected_pair(sockets);
    TEST_ASSERT(socket_set_nonblocking(sockets[0], true));
    EventLoop budget_loop;
    const auto eager =
        std::make_shared<EagerWriteStream>(make_socket_stream(UniqueSocket(sockets[0])));
    const auto budget_connection =
        std::make_shared<MuxConnection>(2U, 0U, eager, budget_loop, nullptr, options);
    budget_connection->start("");
    unsigned accepted = 0U;
    bool backpressured = false;
    const bool reduced_profile = test_assert::reduced_mux_profile_enabled();
    const std::size_t budget_payload_bytes = reduced_profile ? 512U * 1024U : payload.size();
    const std::vector<std::uint8_t> budget_payload(budget_payload_bytes, 'b');
    const unsigned budget_streams = 40U;
    for (unsigned i = 0U; i < budget_streams; ++i) {
        std::uint32_t id;
        TEST_ASSERT(budget_connection->open_stream(&id));
        const auto result = send_owned(budget_connection, id, budget_payload, false);
        if (result == MuxSendResult::Accepted)
            ++accepted;
        else {
            TEST_ASSERT_EQ((result), (MuxSendResult::Backpressured));
            backpressured = true;
        }
        TEST_ASSERT(
            budget_connection->buffered_for_testing() <= MuxConnection::budget_for_testing()
        );
    }
    TEST_ASSERT(accepted > 1U && accepted < budget_streams && backpressured);
    TEST_ASSERT(!budget_connection->closed());
    std::uint32_t ending;
    TEST_ASSERT(budget_connection->open_stream(&ending));
    TEST_ASSERT_EQ((send_owned(budget_connection, ending, {}, true)), (MuxSendResult::Accepted));
    TEST_ASSERT_EQ(
        (send_owned(budget_connection, ending, string_bytes("after FIN"), false)),
        (MuxSendResult::Closed)
    );
    const auto marker = std::make_shared<std::promise<void>>();
    auto marker_ready = marker->get_future();
    budget_loop.post([&]() {
        // An always-writable socket cannot consume every stream before the
        // already-posted marker/timer gets a turn.
        test_assert::DiagnosticContext context;
        context.field("accepted_streams", accepted)
            .field("requested_streams", budget_streams)
            .field("payload_bytes_per_stream", budget_payload_bytes)
            .field("buffered_bytes", budget_connection->buffered_for_testing())
            .field("data_budget_bytes", MuxConnection::data_budget_for_testing())
            .field("write_callbacks_before_marker", eager->calls);
        if (!reduced_profile) {
            TEST_ASSERT_WITH(
                context,
                budget_connection->buffered_for_testing()
                    > MuxConnection::data_budget_for_testing() - 2U * 1024U * 1024U
            );
        } else {
            std::fprintf(
                stderr,
                "[ SKIPPED ] full connection-occupancy lower bound in REDUCED profile\n"
            );
        }
        TEST_ASSERT_WITH(context, eager->calls < 100U);
        budget_connection->close();
        budget_loop.stop();
        marker->set_value();
    });
    std::thread budget_worker([&]() { budget_loop.run(); });
    TEST_ASSERT_EQ(
        (marker_ready.wait_for(std::chrono::milliseconds(test_assert::timeout_ms(3000UL)))),
        (std::future_status::ready)
    );
    budget_worker.join();
    close_socket(sockets[1]);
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
    MuxRpc rpc(config, metadata, test_mux_peer::path_context(config, sandbox));
    EventLoop loop;
    BlockingPool pool(1U, 32U);
    MuxService service(config, metadata, nullptr, &pool, {&loop}, [](std::size_t) {}, &rpc);
    std::thread worker([&loop]() { loop.run(); });
    auto candidate = [&](std::uint64_t id, Connection& client, std::vector<std::uint8_t>* welcome) {
        SOCKET sockets[2];
        test_net::connected_pair(sockets);
        TEST_ASSERT(socket_set_nonblocking(sockets[0], true));
        on_loop(loop, [&]() {
            TEST_ASSERT(service.adopt(id, 0U, make_socket_stream(UniqueSocket(sockets[0])), ""));
        });
        reset_pending_events();
        std::uint32_t control;
        TEST_ASSERT(client.open_stream(&control));
        send_tlv(client, sockets[1], control, MessageKind::Hello, hello_body("same-owner"));
        MessageKind kind;
        TEST_ASSERT(read_one(client, sockets[1], control, &kind, welcome));
        TEST_ASSERT(kind == MessageKind::Welcome && control == 1U);
        remote_exec::wire::Welcome value;
        TEST_ASSERT(remote_exec::mux::handshake_codec::decode_welcome(*welcome, &value));
        TEST_ASSERT_EQ((value.metadata.daemon_id), ("candidate-daemon"));
        TEST_ASSERT_EQ((value.metadata.daemon_instance_id), ("candidate-instance"));
        return sockets[1];
    };
    Connection old(Mode::Client);
    std::vector<std::uint8_t> welcome_old;
    const auto old_fd = candidate(1U, old, &welcome_old);
    const auto owner_id = test_mux_peer::test_identity_id("same-owner");
    TEST_ASSERT(!service.observe(owner_id)); // Hello installed no owner.
    activate_candidate(old, old_fd, 1U, welcome_old);
    const auto incumbent = service.observe(owner_id);
    TEST_ASSERT(incumbent && incumbent->available());
    auto queue_write = [&](Connection& client, SOCKET fd, const std::string& path) {
        std::uint32_t stream;
        TEST_ASSERT(client.open_stream(&stream));
        send_file_write(client, fd, stream, test_fs::name_string(path), "obsolete");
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
        TEST_ASSERT_EQ(
            (ready.wait_for(std::chrono::milliseconds(test_assert::timeout_ms(3000UL)))),
            (std::future_status::ready)
        );
        TEST_ASSERT(!test_fs::exists(root / "cancelled.txt"));
    }
    on_loop(loop, [&]() { config.request_timeout_ms = 50U; });
    {
        PoolGate gate(pool, 1U);
        const auto timed_out = queue_write(old, old_fd, "timeout.txt");
        MessageKind kind;
        std::vector<std::uint8_t> body;
        TEST_ASSERT(read_one(old, old_fd, timed_out, &kind, &body));
        TEST_ASSERT_EQ((kind), (MessageKind::Error));
        TEST_ASSERT_EQ((decode_tlv<remote_exec::wire::ErrorReply>(body).code), ("request_timeout"));
        gate.release();
        const auto drained = std::make_shared<std::promise<void>>();
        auto ready = drained->get_future();
        TEST_ASSERT(pool.post([drained]() { drained->set_value(); }));
        TEST_ASSERT_EQ(
            (ready.wait_for(std::chrono::milliseconds(test_assert::timeout_ms(3000UL)))),
            (std::future_status::ready)
        );
        TEST_ASSERT(!test_fs::exists(root / "timeout.txt"));
    }
    on_loop(loop, [&]() { config.request_timeout_ms = 300000U; });
    Connection first(Mode::Client), stale(Mode::Client);
    std::vector<std::uint8_t> first_welcome, stale_welcome;
    const auto first_fd = candidate(2U, first, &first_welcome);
    const auto stale_fd = candidate(3U, stale, &stale_welcome);
    TEST_ASSERT(service.observe(owner_id) == incumbent && incumbent->available());
    native_ping(old, old_fd, 883U); // Mere candidates did not fence the valid link.
    {
        PoolGate gate(pool, 1U);
        queue_write(old, old_fd, "fenced.txt");
        reset_pending_events();
        activate_candidate(first, first_fd, 1U, first_welcome);
        const auto replacement = service.observe(owner_id);
        TEST_ASSERT(replacement && replacement != incumbent && !incumbent->available());
        TEST_ASSERT(replacement->owner == incumbent->owner && !incumbent->owner->is_expired());
        gate.release();
        const auto drained = std::make_shared<std::promise<void>>();
        auto ready = drained->get_future();
        TEST_ASSERT(pool.post([drained]() { drained->set_value(); }));
        TEST_ASSERT_EQ(
            (ready.wait_for(std::chrono::milliseconds(test_assert::timeout_ms(3000UL)))),
            (std::future_status::ready)
        );
        TEST_ASSERT(!test_fs::exists(root / "fenced.txt"));
    }
    remote_exec::wire::Activate stale_activation;
    remote_exec::wire::Welcome stale_value;
    TEST_ASSERT(remote_exec::mux::handshake_codec::decode_welcome(stale_welcome, &stale_value));
    stale_activation.connection_id = stale_value.connection_id;
    send_tlv(stale, stale_fd, 1U, MessageKind::Activate, stale_activation);
    TEST_ASSERT_SOCKET_READABLE((stale_fd), (test_assert::timeout_ms(3000UL)));
    char discard[4096];
    bool closed = false;
    const auto deadline = platform::monotonic_ms() + test_assert::timeout_ms(3000UL);
    TEST_ASSERT(socket_set_nonblocking(stale_fd, true));
    while (!closed && platform::monotonic_ms() < deadline) {
        const auto count = recv_bounded(stale_fd, discard, sizeof(discard), 0);
        if (count == 0 || (count < 0 && peer_disconnected_send_error(last_socket_error())))
            closed = true;
        else if (count < 0)
            platform::sleep_ms(1U);
    }
    TEST_ASSERT(closed);
    TEST_ASSERT_EQ((service.observe(owner_id)->id), (2U));
    reset_pending_events();
    native_ping(first, first_fd, 884U);
    Connection rejected(Mode::Client);
    std::vector<std::uint8_t> rejected_welcome;
    const auto rejected_fd = candidate(4U, rejected, &rejected_welcome);
    TEST_ASSERT(rejected.reset_stream(1U));
    pump(rejected, rejected_fd);
    reset_pending_events();
    native_ping(first, first_fd, 885U);
    TEST_ASSERT_EQ((service.observe(owner_id)->id), (2U));
    on_loop(loop, [&]() {
        service.close_all();
        loop.stop();
    });
    worker.join();
    for (const auto fd : {old_fd, first_fd, stale_fd, rejected_fd})
        close_socket(fd);
    test_fs::remove_all(root);
}

void test_unique_test_roots_do_not_reuse_existing_files() {
    const auto first = test_fs::unique_test_root("cpp-unique-test-root");
    const auto existing = first / "EXIST.TXT";
    test_fs::write_file_bytes(existing, "previous test output");
    const auto second = test_fs::unique_test_root("cpp-unique-test-root");
    TEST_ASSERT_NE((first), (second));
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    TEST_ASSERT(first.filename().string().size() <= 8U);
    TEST_ASSERT(second.filename().string().size() <= 8U);
#endif
    TEST_ASSERT(test_fs::is_directory(first));
    TEST_ASSERT(test_fs::is_directory(second));
    TEST_ASSERT_EQ((test_fs::read_file_bytes(existing)), ("previous test output"));
    TEST_ASSERT(!test_fs::exists(second / existing.filename()));
    test_fs::remove_all(first);
    test_fs::remove_all(second);
}

void test_reverse_activation_uses_alternative_after_registration_failure(bool reject_registration) {
    UniqueSocket primary(bind_port_forward_socket("127.0.0.1:0", "tcp"));
    UniqueSocket alternative(bind_port_forward_socket("127.0.0.1:0", "tcp"));
    DaemonConfig config;
    config.target = "reverse-fallback";
    config.daemon_id = config.target;
    config.default_workdir = ".";
    config.allow_exec = false;
    config.connection_mode = ConnectionMode::Reverse;
    config.reverse_transport = Transport::Http;
    config.reverse_allow_insecure_http = true;
    config.reverse_broker_host = "127.0.0.1";
    config.reverse_broker_port = socket_bound_port_or_zero(primary.get());
    config.reverse_broker_alternative_addresses = {
        "missing-port",
        "127.0.0.1:" + std::to_string(socket_bound_port_or_zero(alternative.get())),
    };
    if (!reject_registration) {
        config.reverse_registration_timeout_ms = 750UL;
    }
    config.reverse_reconnect_ms = 5U;
    config.blocking_workers = 1U;
    ReactorServer server(config);
    std::string error;
    TEST_ASSERT(server.start(&error));
    std::thread owner([&]() { server.run(); });
    const auto prefix = remote_exec::mux::handshake_codec::with_preface({});
    const auto registration_peer = [&](SOCKET listener) {
        TEST_ASSERT_SOCKET_READABLE((listener), (test_assert::timeout_ms(3000UL)));
        UniqueSocket peer(accept_port_forward_peer(listener, nullptr, nullptr));
        TEST_ASSERT(peer.valid());
        const auto read_exact = [&](std::size_t size) {
            std::vector<std::uint8_t> bytes(size);
            for (std::size_t offset = 0U; offset < size;) {
                TEST_ASSERT_SOCKET_READABLE((peer.get()), (test_assert::timeout_ms(3000UL)));
                const auto count = recv_bounded(
                    peer.get(),
                    reinterpret_cast<char*>(bytes.data() + offset),
                    size - offset,
                    0
                );
                TEST_ASSERT(count > 0);
                offset += static_cast<std::size_t>(count);
            }
            return bytes;
        };
        const auto header = read_exact(prefix.size() + 4U);
        TEST_ASSERT(std::equal(prefix.begin(), prefix.end(), header.begin()));
        std::size_t length = 0U;
        for (std::size_t i = prefix.size(); i < header.size(); ++i)
            length = (length << 8U) | header[i];
        TEST_ASSERT(length > 0U && length <= 16384U);
        const auto registration =
            decode_tlv<remote_exec::wire::ReverseRegistration>(read_exact(length));
        TEST_ASSERT_EQ((registration.target), (config.target));
        TEST_ASSERT_EQ((registration.daemon_instance_id), (server.metadata().daemon_instance_id));
        return peer;
    };
    const auto acknowledge = [&](SOCKET fd, bool accepted) {
        remote_exec::wire::ReverseRegistrationAck ack;
        ack.accepted = accepted;
        ack.message = accepted ? "accepted" : "rejected";
        const auto body = remote_exec::id_tlv::encode(ack, 0U);
        auto bytes = prefix;
        for (unsigned shift = 32U; shift != 0U; shift -= 8U)
            bytes.push_back(static_cast<std::uint8_t>(body.size() >> (shift - 8U)));
        bytes.insert(bytes.end(), body.begin(), body.end());
        write_all(fd, bytes);
    };
    const auto primary_peer = registration_peer(primary.get());
    if (reject_registration) {
        acknowledge(primary_peer.get(), false);
    } else {
        // Withhold the ACK and require closure well before the default deadline.
        TEST_ASSERT(wait_socket_readable(primary_peer.get(), 5000UL) > 0);
        char byte;
        TEST_ASSERT_EQ((recv_bounded(primary_peer.get(), &byte, 1U, 0)), (0));
    }
    {
        const auto peer = registration_peer(alternative.get());
        acknowledge(peer.get(), true);
        Connection client(Mode::Client);
        reset_pending_events();
        std::uint32_t control;
        TEST_ASSERT(client.open_stream(&control));
        send_tlv(client, peer.get(), control, MessageKind::Hello, hello_body("reverse-owner"));
        MessageKind kind;
        std::vector<std::uint8_t> welcome;
        TEST_ASSERT(read_one(client, peer.get(), control, &kind, &welcome));
        TEST_ASSERT_EQ((kind), (MessageKind::Welcome));
        TEST_ASSERT_EQ((decode_welcome(welcome).metadata.target), (config.target));
        activate_candidate(client, peer.get(), control, welcome);
        native_ping(client, peer.get(), 716U);
    }
    const auto awaiting_ack = registration_peer(primary.get());
    server.request_stop();
    owner.join();
    TEST_ASSERT_SOCKET_READABLE((awaiting_ack.get()), (test_assert::timeout_ms(3000UL)));
    char byte;
    TEST_ASSERT_EQ((recv_bounded(awaiting_ack.get(), &byte, 1U, 0)), (0));
}

void test_test_name_profile_codec() {
    const std::string logical = "codec-long-file.txt";
    const std::string mapped = test_fs::name_string(logical);
    TEST_ASSERT_EQ((test_fs::name_string(mapped)), (mapped));
    if (test_fs::current_name_profile() == test_fs::name_profile::dos83) {
        TEST_ASSERT_NE((mapped), (logical));
        TEST_ASSERT(mapped.size() <= 12U);
        TEST_ASSERT_NE((mapped.find('.')), (std::string::npos));
    } else {
        TEST_ASSERT_EQ((mapped), (logical));
    }
    const std::string directory = test_fs::name_string("child-dir");
    if (test_fs::current_name_profile() == test_fs::name_profile::dos83)
        TEST_ASSERT(directory.size() <= 8U);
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
    metadata.daemon_instance_id = "inst_0123456789abcdef0123456789abcdef";
    metadata.hostname = "cpp-mux-host";
    metadata.capabilities = detect_daemon_capabilities(config);
    metadata.capabilities.supports_pty = false;

    AppSandboxState sandbox;
    MuxRpc mux_rpc(config, metadata, test_mux_peer::path_context(config, sandbox));

    EventLoop loop;
    TEST_ASSERT(loop.valid());

    std::vector<EventLoop*> loops;
    loops.push_back(&loop);
    BlockingPool pool(4U, 64U);
    PathResolutionContext paths(config.default_workdir, config.windows_posix_root, nullptr);
    ExecRequestContext exec_context(paths, metadata.capabilities, metadata.default_shell, false);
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
        &mux_rpc
    );

    SOCKET fds[2];
    test_net::connected_pair(fds);
    TEST_ASSERT(socket_set_nonblocking(fds[0], true));

    std::shared_ptr<Stream> server_stream = fragmented_stream(fds[0]);
    service.adopt(1U, 0U, server_stream, std::string());
    SOCKET refused_fds[2];
    test_net::connected_pair(refused_fds);
    const auto refused = make_socket_stream(UniqueSocket(refused_fds[0]));
    TEST_ASSERT(!service.adopt(2U, 0U, refused, std::string()));
    bool reverse_refused = false;
    service.adopt_reverse(3U, refused, [&reverse_refused](bool hello, const std::string& failure) {
        TEST_ASSERT(!hello);
        TEST_ASSERT_NE((failure.find("adopt")), (std::string::npos));
        reverse_refused = true;
    });
    TEST_ASSERT(reverse_refused);
    close_socket(refused_fds[1]);

    std::thread loop_thread([&loop]() { loop.run(); });
    const SOCKET client_fd = fds[1];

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
        request_frame(MessageKind::FileReadRequest, std::vector<std::uint8_t>{0U});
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
    TEST_ASSERT_EQ((welcome_kind), (MessageKind::Welcome));
    activate_candidate(client, client_fd, control, welcome_body);
    {
        remote_exec::wire::ExecStartRequest start;
        start.cmd = "echo disabled";
        std::uint32_t stream;
        TEST_ASSERT(client.open_stream(&stream));
        send_tlv(
            client,
            client_fd,
            stream,
            MessageKind::ExecOpen,
            remote_exec::wire::ExecOpen::start(start)
        );
        MessageKind kind;
        std::vector<std::uint8_t> body;
        TEST_ASSERT(read_one(client, client_fd, stream, &kind, &body));
        TEST_ASSERT_EQ((kind), (MessageKind::Error));
        TEST_ASSERT_EQ((decode_tlv<remote_exec::wire::ErrorReply>(body).code), ("exec_disabled"));
    }

    remote_exec::wire::Welcome welcome;
    TEST_ASSERT(remote_exec::mux::handshake_codec::decode_welcome(welcome_body, &welcome));
    TEST_ASSERT_EQ((welcome.protocol_minor), (remote_exec::contract::kMaxProtocolMinor));
    TEST_ASSERT_EQ((welcome.daemon_id), ("cpp-mux-daemon"));
    const std::uint8_t expected_instance_id[16] = {
        0x01U,
        0x23U,
        0x45U,
        0x67U,
        0x89U,
        0xabU,
        0xcdU,
        0xefU,
        0x01U,
        0x23U,
        0x45U,
        0x67U,
        0x89U,
        0xabU,
        0xcdU,
        0xefU,
    };
    for (std::size_t index = 0U; index < 16U; ++index) {
        TEST_ASSERT_EQ((welcome.instance_id.value[index]), (expected_instance_id[index]));
    }
    TEST_ASSERT(!welcome.connection_id.empty());
    TEST_ASSERT(!welcome.metadata.capabilities.supports_exec);
    TEST_ASSERT(!welcome.metadata.capabilities.supports_apply_patch);
    TEST_ASSERT(welcome.metadata.capabilities.supports_transfer.has);
    TEST_ASSERT(welcome.metadata.capabilities.supports_transfer.value);
    TEST_ASSERT(!welcome.metadata.supports_transcript_sink);

#ifndef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
    // Even a peer which ignores the capability gets a terminal error on its
    // own stream, without resetting the mux or blocking later file requests.
    {
        std::uint32_t stream;
        TEST_ASSERT(client.open_stream(&stream));
        const auto request =
            request_frame(MessageKind::TranscriptOpen, std::vector<std::uint8_t>{0xffU});
        TEST_ASSERT(client.write_stream(stream, request.data(), request.size()));
        TEST_ASSERT(client.finish_stream(stream));
        pump(client, client_fd);
        MessageKind kind;
        std::vector<std::uint8_t> body;
        TEST_ASSERT(read_one(client, client_fd, stream, &kind, &body));
        TEST_ASSERT_EQ((kind), (MessageKind::Error));
        const auto error = decode_tlv<remote_exec::wire::ErrorReply>(body);
        TEST_ASSERT_EQ((error.code), ("transcript_sink_disabled"));
        TEST_ASSERT_EQ((error.kind), ("unsupported"));
        Event closed;
        TEST_ASSERT(
            wait_event(client, client_fd, EventType::StreamClosed, stream, 3000UL, &closed)
        );
        native_ping(client, client_fd, 6U);
    }
#endif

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
    TEST_ASSERT_EQ((target_kind), (MessageKind::Error));
    const auto target = welcome.metadata;

    TEST_ASSERT_EQ((target.target), ("cpp-mux-test"));
    TEST_ASSERT_EQ((target.daemon_instance_id), ("inst_0123456789abcdef0123456789abcdef"));
    const auto wait_policy = target.exec_yield_policy.exec_command;
    TEST_ASSERT_EQ((wait_policy.default_ms), (1234UL));
    TEST_ASSERT_EQ((wait_policy.min_ms), (100UL));
    TEST_ASSERT_EQ((wait_policy.max_ms), (7000UL));

    std::uint32_t write_stream = 0U;
    TEST_ASSERT(client.open_stream(&write_stream));
    pump(client, client_fd);
    send_file_write(
        client,
        client_fd,
        write_stream,
        test_fs::name_string("mux-file.txt"),
        "alpha\nbeta\n"
    );
    MessageKind write_kind = MessageKind::Error;
    std::vector<std::uint8_t> write_body;
    TEST_ASSERT(read_one(client, client_fd, write_stream, &write_kind, &write_body));
    TEST_ASSERT_EQ((write_kind), (MessageKind::FileWriteResponse));
    const auto write = decode_tlv<remote_exec::wire::FileWriteResponse>(write_body);
    TEST_ASSERT_EQ((write.line_count), (2UL));

    std::uint32_t read_stream = 0U;
    TEST_ASSERT(client.open_stream(&read_stream));
    pump(client, client_fd);
    remote_exec::wire::FileReadRequest read_request;
    read_request.path = test_fs::name_string("mux-file.txt");
    read_request.limit = 10U;
    send_tlv(client, client_fd, read_stream, MessageKind::FileReadRequest, read_request);
    MessageKind read_kind = MessageKind::Error;
    std::vector<std::uint8_t> read_body;
    TEST_ASSERT(read_one(client, client_fd, read_stream, &read_kind, &read_body));
    std::string read_text;
    for (;;) {
        if (read_kind != MessageKind::RawData)
            break;
        read_text.append(read_body.begin(), read_body.end());
        TEST_ASSERT(read_one(client, client_fd, read_stream, &read_kind, &read_body));
    }
    TEST_ASSERT_EQ((read_kind), (MessageKind::FileReadComplete));
    const auto read = decode_tlv<remote_exec::wire::FileReadComplete>(read_body);
    TEST_ASSERT(read.eof && read_text.find("alpha") != std::string::npos);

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
    TEST_ASSERT_EQ((error_kind), (MessageKind::Error));
    auto error = decode_tlv<remote_exec::wire::ErrorReply>(error_body);

    TEST_ASSERT_EQ((error.kind), ("invalid_input"));
    TEST_ASSERT_EQ((error.code), ("bad_request"));

    // The role owns its TCP children through half-close, cancellation and
    // removal. One live-slot makes a leaked FIN->RST child observable without
    // inspecting implementation maps or relying on fd-count sampling.
    on_loop(loop, [&config]() { config.port_forward_limits.max_active_tcp_streams = 1U; });
    UniqueSocket destination(bind_port_forward_socket("127.0.0.1:0", "tcp"));
    const auto destination_endpoint = socket_local_endpoint(destination.get());
    auto register_tcp = [&]() {
        std::uint32_t request = 0U;
        TEST_ASSERT(client.open_stream(&request));
        send_tlv(client, client_fd, request, MessageKind::ForwardRegister, [&]() {
            remote_exec::wire::ForwardRegister request;
            request.forward_id = "owned-tcp";
            request.role = remote_exec::wire::ForwardRole::Connect;
            request.protocol = remote_exec::wire::ForwardProtocol::Tcp;
            request.listen_endpoint = "127.0.0.1:0";
            request.connect_endpoint = destination_endpoint;
            return request;
        }());
        MessageKind kind = MessageKind::Error;
        std::vector<std::uint8_t> body;
        TEST_ASSERT(read_one(client, client_fd, request, &kind, &body));
        TEST_ASSERT_EQ((kind), (MessageKind::ForwardRegisterAck));
        TEST_ASSERT(!decode_tlv<remote_exec::wire::ForwardRegisterAck>(body).error.has);
    };
    auto dial_tcp = [&]() {
        std::uint32_t stream = 0U;
        TEST_ASSERT(client.open_stream(&stream));
        send_tlv(client, client_fd, stream, MessageKind::ForwardDial, [&]() {
            remote_exec::wire::ForwardDial request;
            request.forward_id = "owned-tcp";
            request.stream_seq = stream;
            request.peer = "127.0.0.1:1";
            return request;
        }());
        return stream;
    };
    auto accept_tcp = [&]() {
        TEST_ASSERT_SOCKET_READABLE((destination.get()), (test_assert::timeout_ms(3000UL)));
        const SOCKET peer = accept_socket(destination.get(), nullptr, nullptr);
        TEST_ASSERT_NE((peer), (INVALID_SOCKET));
        return UniqueSocket(peer);
    };
    auto remove_tcp = [&]() {
        std::uint32_t request = 0U;
        TEST_ASSERT(client.open_stream(&request));
        send_tlv(client, client_fd, request, MessageKind::ForwardRemove, [&]() {
            remote_exec::wire::ForwardRemove request;
            request.forward_id = "owned-tcp";
            return request;
        }());
        return request;
    };
    register_tcp();
    // A connector's identity is its destination; the listener's allocated port
    // may change from :0 to the actual bound endpoint on pair recovery.
    std::uint32_t repeated_connect = 0U;
    TEST_ASSERT(client.open_stream(&repeated_connect));
    const auto repeated_registration = request_frame(MessageKind::ForwardRegister, [&]() {
        remote_exec::wire::ForwardRegister request;
        request.forward_id = "owned-tcp";
        request.role = remote_exec::wire::ForwardRole::Connect;
        request.protocol = remote_exec::wire::ForwardProtocol::Tcp;
        request.listen_endpoint = "127.0.0.1:43210";
        request.connect_endpoint = destination_endpoint;
        return request;
    }());
    // This case verifies idempotent registration, not byte-at-a-time request
    // assembly. The service's short preface deadline should not measure the
    // cost of a slow target making one send syscall per frame byte.
    TEST_ASSERT(client.write_stream(
        repeated_connect,
        repeated_registration.data(),
        repeated_registration.size()
    ));
    pump(client, client_fd);
    test_assert::DiagnosticContext repeated_registration_context;
    repeated_registration_context.field("operation", "idempotent TCP forward registration")
        .field("forward_id", "owned-tcp")
        .field("destination_endpoint", destination_endpoint)
        .field("stream_id", repeated_connect)
        .field("request_bytes", repeated_registration.size());
    TEST_ASSERT_WITH(
        repeated_registration_context,
        read_one(client, client_fd, repeated_connect, &target_kind, &target_body)
    );
    TEST_ASSERT_EQ((target_kind), (MessageKind::ForwardRegisterAck));
    TEST_ASSERT(!decode_tlv<remote_exec::wire::ForwardRegisterAck>(target_body).error.has);
    const auto half_closed = dial_tcp();
    auto first_peer = accept_tcp();
    // Let native async connect completion settle before testing half-close.
    platform::sleep_ms(10UL);
    TEST_ASSERT(client.finish_stream(half_closed));
    pump(client, client_fd);
    TEST_ASSERT_SOCKET_READABLE((first_peer.get()), (test_assert::timeout_ms(3000UL)));
    char tcp_byte;
    TEST_ASSERT_EQ((::recv(first_peer.get(), &tcp_byte, 1U, 0)), (0));
    TEST_ASSERT(client.reset_stream(half_closed));
    pump(client, client_fd);
    native_ping(client, client_fd, 10U);
    const auto active_tcp = dial_tcp();
    auto second_peer = accept_tcp();
    const auto removing_tcp = remove_tcp();
    MessageKind removed_kind = MessageKind::Error;
    std::vector<std::uint8_t> removed_body;
    TEST_ASSERT(read_one(client, client_fd, removing_tcp, &removed_kind, &removed_body));
    TEST_ASSERT_EQ((removed_kind), (MessageKind::ForwardRemoveAck));
    Event stopped_tcp;
    TEST_ASSERT(
        wait_event(client, client_fd, EventType::StreamReset, active_tcp, 3000U, &stopped_tcp)
    );
    TEST_ASSERT_SOCKET_READABLE((second_peer.get()), (test_assert::timeout_ms(3000UL)));
    TEST_ASSERT_EQ((::recv(second_peer.get(), &tcp_byte, 1U, 0)), (0));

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
        TEST_ASSERT_EQ((removed_kind), (MessageKind::ForwardRemoveAck));
        TEST_ASSERT(
            wait_event(client, client_fd, EventType::StreamReset, queued, 3000U, &stopped_tcp)
        );
        auto late_peer = accept_tcp();
        TEST_ASSERT_SOCKET_READABLE((late_peer.get()), (test_assert::timeout_ms(3000UL)));
        TEST_ASSERT_EQ((::recv(late_peer.get(), &tcp_byte, 1U, 0)), (0));
    }
    register_tcp();
    const auto final_remove = remove_tcp();
    TEST_ASSERT(read_one(client, client_fd, final_remove, &removed_kind, &removed_body));
    TEST_ASSERT_EQ((removed_kind), (MessageKind::ForwardRemoveAck));

    const SOCKET udp_socket = create_socket_cloexec(AF_INET, SOCK_DGRAM, 0);
    TEST_ASSERT_NE((udp_socket), (INVALID_SOCKET));
    sockaddr_in udp_address;
    std::memset(&udp_address, 0, sizeof(udp_address));
    udp_address.sin_family = AF_INET;
    udp_address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    TEST_ASSERT_EQ(
        (bind_socket(
            udp_socket,
            reinterpret_cast<const sockaddr*>(&udp_address),
            sizeof(udp_address)
        )),
        (0)
    );
    socklen_t udp_address_len = sizeof(udp_address);
    TEST_ASSERT_EQ(
        (socket_name(udp_socket, reinterpret_cast<sockaddr*>(&udp_address), &udp_address_len)),
        (0)
    );
    const unsigned long udp_queue_limit = 256U;
    on_loop(loop, [&]() {
        config.port_forward_limits.max_udp_binds = 1U;
        config.port_forward_limits.max_tunnel_queued_bytes = udp_queue_limit;
    });
    remote_exec::wire::ForwardRegister udp_registration;
    udp_registration.forward_id = "fragmented-udp";
    udp_registration.role = remote_exec::wire::ForwardRole::Connect;
    udp_registration.protocol = remote_exec::wire::ForwardProtocol::Udp;
    udp_registration.listen_endpoint = "127.0.0.1:0";
    udp_registration.connect_endpoint = "127.0.0.1:" + std::to_string(ntohs(udp_address.sin_port));
    std::uint32_t udp_register_stream = 0U;
    TEST_ASSERT(client.open_stream(&udp_register_stream));
    send_tlv(
        client,
        client_fd,
        udp_register_stream,
        MessageKind::ForwardRegister,
        udp_registration
    );
    MessageKind udp_kind = MessageKind::Error;
    std::vector<std::uint8_t> udp_body;
    TEST_ASSERT(read_one(client, client_fd, udp_register_stream, &udp_kind, &udp_body));
    TEST_ASSERT_EQ((udp_kind), (MessageKind::ForwardRegisterAck));
    const auto registration_result = decode_tlv<remote_exec::wire::ForwardRegisterAck>(udp_body);
    TEST_ASSERT(!registration_result.error.has);
    auto dial_udp = [&]() {
        std::uint32_t stream_id = 0U;
        TEST_ASSERT(client.open_stream(&stream_id));
        remote_exec::wire::ForwardDial dial;
        dial.forward_id = udp_registration.forward_id;
        dial.stream_seq = stream_id;
        dial.peer = "127.0.0.1:12345";
        send_tlv(client, client_fd, stream_id, MessageKind::ForwardDial, dial);
        return stream_id;
    };
    {
        const auto send_datagram = [&](std::uint32_t stream, const std::string& payload) {
            remote_exec::wire::DatagramHeader header;
            header.peer = "127.0.0.1:12345";
            header.length = payload.size();
            send_tlv(client, client_fd, stream, MessageKind::DatagramHeader, header);
            const auto data = request_frame(MessageKind::RawData, payload);
            TEST_ASSERT(client.write_stream(stream, data.data(), data.size()));
            pump(client, client_fd);
        };

        const std::string queued_payload = "queued before UDP resolution";
        PoolGate gate(pool, 4U);
        const auto queued = dial_udp();
        send_datagram(queued, queued_payload);
        const auto cancelled = dial_udp();
        send_datagram(cancelled, "cancel before UDP resolution");
        TEST_ASSERT(client.reset_stream(cancelled));
        const std::string second_payload = "another packet before UDP resolution";
        send_datagram(queued, second_payload);
        native_ping(client, client_fd, 13U);
        TEST_ASSERT_EQ((wait_socket_readable(udp_socket, 0U)), (0));

        gate.release();
        drain_pool_work(pool, loop);
        TEST_ASSERT_SOCKET_READABLE((udp_socket), (test_assert::timeout_ms(3000UL)));
        char received[256];
        sockaddr_storage sender = {};
        socklen_t sender_size = sizeof(sender);
        for (const auto& payload : {queued_payload, second_payload}) {
            TEST_ASSERT_SOCKET_READABLE((udp_socket), (test_assert::timeout_ms(3000UL)));
            const int count = recv_port_forward_datagram(
                udp_socket,
                received,
                sizeof(received),
                reinterpret_cast<sockaddr*>(&sender),
                &sender_size
            );
            TEST_ASSERT_EQ((count), (static_cast<int>(payload.size())));
            TEST_ASSERT_EQ((std::string(received, count)), (payload));
        }
        TEST_ASSERT_EQ((wait_socket_readable(udp_socket, 20U)), (0));
        TEST_ASSERT(client.reset_stream(queued));
        pump(client, client_fd);
    }
    const std::uint32_t invalid_udp = dial_udp();
    send_tlv(client, client_fd, invalid_udp, MessageKind::DatagramHeader, [&]() {
        remote_exec::wire::DatagramHeader request;
        request.peer = "127.0.0.1:12345";
        request.length = 2;
        return request;
    }());
    const auto bad_datagram = request_frame(MessageKind::RawData, "x");
    TEST_ASSERT(client.write_stream(invalid_udp, bad_datagram.data(), bad_datagram.size()));
    pump(client, client_fd);
    Event reset;
    TEST_ASSERT(wait_event(client, client_fd, EventType::StreamReset, invalid_udp, 3000U, &reset));
    TEST_ASSERT_EQ((wait_socket_readable(udp_socket, 20U)), (0));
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
    send_tlv(
        client,
        client_fd,
        independent,
        MessageKind::FileReadRequest,
        std::vector<std::uint8_t>{0U}
    );
    TEST_ASSERT(read_one(client, client_fd, independent, &target_kind, &target_body));
    TEST_ASSERT_EQ((target_kind), (MessageKind::Error));
    TEST_ASSERT(
        wait_event(client, client_fd, EventType::StreamReset, empty_preface, 11000UL, &reset)
    );
    TEST_ASSERT(
        wait_event(client, client_fd, EventType::StreamReset, partial_preface, 3000UL, &reset)
    );
    native_ping(client, client_fd, 9U);
    char datagram_byte;
    sockaddr_storage datagram_peer;
    socklen_t datagram_peer_len = sizeof(datagram_peer);
    const char* skip_zero_length_udp = std::getenv("REMOTE_EXEC_CPP_SKIP_UDP_ZERO_DATAGRAM_TEST");
    if (skip_zero_length_udp != nullptr && std::string(skip_zero_length_udp) == "1") {
        std::fprintf(
            stderr,
            "[ SKIPPED ] forwarded zero-length UDP datagram by "
            "REMOTE_EXEC_CPP_SKIP_UDP_ZERO_DATAGRAM_TEST=1\n"
        );
    } else {
        send_tlv(client, client_fd, valid_udp, MessageKind::DatagramHeader, [&]() {
            remote_exec::wire::DatagramHeader request;
            request.peer = "127.0.0.1:12345";
            request.length = 0;
            return request;
        }());
        const auto empty_datagram = request_frame(MessageKind::RawData, "");
        TEST_ASSERT(client.write_stream(valid_udp, empty_datagram.data(), empty_datagram.size()));
        pump(client, client_fd);
        TEST_ASSERT_SOCKET_READABLE((udp_socket), (test_assert::timeout_ms(3000UL)));
        // This receiver is bound, not connected. NT 3.1 requires recvfrom even
        // for a zero-length datagram; recv reports WSAENOTCONN on this socket.
        const auto empty_received = recv_port_forward_datagram(
            udp_socket,
            &datagram_byte,
            1U,
            reinterpret_cast<sockaddr*>(&datagram_peer),
            &datagram_peer_len
        );
        if (empty_received != 0)
            TEST_FAIL_MESSAGE(
                "empty forwarded UDP datagram: recv returned " + std::to_string(empty_received)
                + (empty_received < 0
                       ? ": " + socket_error_message("recvfrom")
                       : ", first byte="
                             + std::to_string(static_cast<unsigned char>(datagram_byte)))
            );
    }
    // A new source peer replaces the oldest idle peer at the local cap.
    send_tlv(client, client_fd, valid_udp, MessageKind::DatagramHeader, [&]() {
        remote_exec::wire::DatagramHeader request;
        request.peer = "127.0.0.1:12346";
        request.length = 1;
        return request;
    }());
    const auto next_datagram = request_frame(MessageKind::RawData, "z");
    TEST_ASSERT(client.write_stream(valid_udp, next_datagram.data(), next_datagram.size()));
    pump(client, client_fd);
    TEST_ASSERT_SOCKET_READABLE((udp_socket), (test_assert::timeout_ms(3000UL)));
    datagram_peer_len = sizeof(datagram_peer);
    TEST_ASSERT(
        recv_port_forward_datagram(
            udp_socket,
            &datagram_byte,
            1U,
            reinterpret_cast<sockaddr*>(&datagram_peer),
            &datagram_peer_len
        ) == 1
        && datagram_byte == 'z'
    );
    std::uint32_t remove_udp = 0U;
    TEST_ASSERT(client.open_stream(&remove_udp));
    send_tlv(client, client_fd, remove_udp, MessageKind::ForwardRemove, [&]() {
        remote_exec::wire::ForwardRemove request;
        request.forward_id = "fragmented-udp";
        return request;
    }());
    TEST_ASSERT(read_one(client, client_fd, remove_udp, &udp_kind, &udp_body));
    TEST_ASSERT_EQ((udp_kind), (MessageKind::ForwardRemoveAck));
    TEST_ASSERT(wait_event(client, client_fd, EventType::StreamReset, valid_udp, 3000U, &reset));
    close_socket(udp_socket);

    // Every truncated request prefix must fail without dispatching the write,
    // while the next complete request on this same connection still succeeds.
    remote_exec::wire::FileWriteStart mutation_request;
    mutation_request.path = test_fs::name_string("uncommitted.txt");
    mutation_request.content_bytes = 5U;
    const auto mutation = remote_exec::mux::encode_envelope(
        MessageKind::FileWriteStart,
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
        TEST_ASSERT_EQ((error_kind), (MessageKind::Error));
        TEST_ASSERT(!test_fs::exists(root / "uncommitted.txt"));
    }
    std::uint32_t completed = 0U;
    TEST_ASSERT(client.open_stream(&completed));
    TEST_ASSERT(client.write_stream(completed, mutation.data(), mutation.size()));
    const auto mutation_data = request_frame(MessageKind::RawData, "value");
    TEST_ASSERT(client.write_stream(completed, mutation_data.data(), mutation_data.size()));
    TEST_ASSERT(client.finish_stream(completed));
    pump(client, client_fd);
    MessageKind completion_kind = MessageKind::Error;
    std::vector<std::uint8_t> completion_body;
    TEST_ASSERT(read_one(client, client_fd, completed, &completion_kind, &completion_body));
    TEST_ASSERT_EQ((completion_kind), (MessageKind::FileWriteResponse));
    TEST_ASSERT_EQ((read_text_file(root / "uncommitted.txt")), ("value"));

    loop.post([&service, &loop]() {
        service.close_all();
        loop.stop();
    });
    loop_thread.join();
    close_socket(client_fd);
}

#if defined(REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK)                                                   \
    && !defined(REMOTE_EXEC_CPP_TEST_EXCLUDE_TRANSCRIPT_STORE)
void test_transcript_maintenance_over_mux() {
    const auto root = test_fs::unique_test_root("cpp-transcript-maintenance");
    {
        DaemonConfig config;
        config.target = "transcript-maintenance";
        config.daemon_id = config.target;
        config.default_workdir = root.string();
        config.listen_host = "127.0.0.1";
        config.listen_port = 0;
        config.allow_exec = false;
        config.exec_output_dir = (root / "transcript").string();
        config.exec_output_ttl_seconds = 1U;
        ReactorServer server(config);
        std::string error;
        TEST_ASSERT(server.start(&error));
        std::thread owner([&]() { server.run(); });
        {
            UniqueSocket peer(
                connect_mux_client("127.0.0.1:" + std::to_string(server.bound_port()))
            );
            Connection client(Mode::Client);
            reset_pending_events();
            std::uint32_t control;
            TEST_ASSERT(client.open_stream(&control));
            send_tlv(client, peer.get(), control, MessageKind::Hello, hello_body("ttl-owner"));
            MessageKind kind;
            std::vector<std::uint8_t> body;
            TEST_ASSERT(read_one(client, peer.get(), control, &kind, &body));
            TEST_ASSERT_EQ((kind), (MessageKind::Welcome));
            activate_candidate(client, peer.get(), control, body);
            for (const auto id : {"first", "second"}) {
                std::uint32_t stream;
                TEST_ASSERT(client.open_stream(&stream));
                send_tlv(client, peer.get(), stream, MessageKind::TranscriptOpen, [&]() {
                    remote_exec::wire::TranscriptOpen request;
                    request.public_session_id = id;
                    request.mode = remote_exec::wire::TranscriptOpenMode::CreateNew;
                    return request;
                }());
                TEST_ASSERT(read_one(client, peer.get(), stream, &kind, &body));
                TEST_ASSERT_EQ((kind), (MessageKind::TranscriptOpenResult));
                const auto path = decode_tlv<remote_exec::wire::TranscriptOpenResult>(body).path;
                TEST_ASSERT(test_fs::exists(test_fs::path(path)));
                TEST_ASSERT(client.finish_stream(stream));
                pump(client, peer.get());
                const auto deadline = platform::monotonic_ms() + 6000U;
                while (test_fs::exists(test_fs::path(path)) && platform::monotonic_ms() < deadline)
                    platform::sleep_ms(20U);
                TEST_ASSERT(!test_fs::exists(test_fs::path(path)));
            }
            native_ping(client, peer.get(), 715U);
        }
        server.request_stop();
        owner.join();
    }
    test_fs::remove_all(root);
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
    MuxRpc mux_rpc(config, metadata, test_mux_peer::path_context(config, sandbox));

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
        &mux_rpc,
        store
    );

    SOCKET fds[2];
    test_net::connected_pair(fds);
    TEST_ASSERT(socket_set_nonblocking(fds[0], true));
    std::shared_ptr<Stream> server_stream = fragmented_stream(fds[0]);
    service.adopt(1U, 0U, server_stream, std::string());

    std::thread loop_thread([&loop]() { loop.run(); });
    const SOCKET client_fd = fds[1];

    Connection client(Mode::Client);
    reset_pending_events();
    std::uint32_t control = 0U;
    TEST_ASSERT(client.open_stream(&control));
    pump(client, client_fd);
    send_tlv(client, client_fd, control, MessageKind::Hello, hello_body("test-broker"));
    MessageKind welcome_kind = MessageKind::Error;
    std::vector<std::uint8_t> welcome_body;
    TEST_ASSERT(read_one(client, client_fd, control, &welcome_kind, &welcome_body));
    TEST_ASSERT_EQ((welcome_kind), (MessageKind::Welcome));
    activate_candidate(client, client_fd, control, welcome_body);
    remote_exec::wire::Welcome welcome;
    TEST_ASSERT(remote_exec::mux::handshake_codec::decode_welcome(welcome_body, &welcome));
    TEST_ASSERT(welcome.metadata.supports_transcript_sink);

    std::uint32_t sink = 0U;
    TEST_ASSERT(client.open_stream(&sink));
    pump(client, client_fd);
    send_tlv(client, client_fd, sink, MessageKind::TranscriptOpen, [&]() {
        remote_exec::wire::TranscriptOpen request;
        request.public_session_id = "sess_cpp_sink";
        request.mode = remote_exec::wire::TranscriptOpenMode::CreateNew;
        return request;
    }());

    MessageKind kind = MessageKind::Error;
    std::vector<std::uint8_t> body;
    std::vector<std::uint8_t> pending;
    TEST_ASSERT(read_buffered(client, client_fd, sink, &pending, &kind, &body));
    if (kind == MessageKind::Error) {
        const auto error = decode_tlv<remote_exec::wire::ErrorReply>(body);
        TEST_FAIL_MESSAGE(error.code + ": " + error.message);
    }
    TEST_ASSERT_EQ((kind), (MessageKind::TranscriptOpenResult));
    const auto opened = decode_tlv<remote_exec::wire::TranscriptOpenResult>(body);

    const std::string transcript_path = opened.path;
    TEST_ASSERT(!transcript_path.empty());
    TEST_ASSERT_EQ((opened.received_offset), (0UL));

    send_tlv(client, client_fd, sink, MessageKind::TranscriptAppendHeader, [&]() {
        remote_exec::wire::TranscriptAppendHeader request;
        request.from_offset = 0;
        request.length = 5;
        return request;
    }());
    const std::vector<std::uint8_t> hello = string_bytes("hello");
    const std::vector<std::uint8_t> hello_frame =
        remote_exec::mux::encode_envelope(MessageKind::RawData, hello);
    TEST_ASSERT(client.write_stream(sink, hello_frame.data(), hello_frame.size()));
    pump(client, client_fd);
    TEST_ASSERT(read_buffered(client, client_fd, sink, &pending, &kind, &body));
    TEST_ASSERT_EQ((kind), (MessageKind::TranscriptAck));
    auto ack = decode_tlv<remote_exec::wire::TranscriptAck>(body);
    TEST_ASSERT_EQ((ack.through_offset), (5UL));

    send_tlv(client, client_fd, sink, MessageKind::TranscriptRead, [&]() {
        remote_exec::wire::TranscriptRead request;
        request.from_offset = 0;
        request.max_bytes = 64;
        return request;
    }());
    TEST_ASSERT(read_buffered(client, client_fd, sink, &pending, &kind, &body));
    TEST_ASSERT_EQ((kind), (MessageKind::TranscriptReadResult));
    auto read = decode_tlv<remote_exec::wire::TranscriptReadResult>(body);
    TEST_ASSERT_EQ((read.from_offset), (0UL));
    TEST_ASSERT_EQ((read.length), (5UL));
    TEST_ASSERT_EQ((read.total_bytes), (5UL));
    TEST_ASSERT(read_buffered(client, client_fd, sink, &pending, &kind, &body));
    TEST_ASSERT_EQ((kind), (MessageKind::RawData));
    TEST_ASSERT_EQ((bytes_string(body)), ("hello"));

    std::uint32_t interrupted_sink = 0U;
    TEST_ASSERT(client.open_stream(&interrupted_sink));
    send_tlv(client, client_fd, interrupted_sink, MessageKind::TranscriptOpen, [&]() {
        remote_exec::wire::TranscriptOpen request;
        request.public_session_id = "sess_cpp_sink";
        request.mode = remote_exec::wire::TranscriptOpenMode::Resume;
        return request;
    }());
    TEST_ASSERT(read_one(client, client_fd, interrupted_sink, &kind, &body));
    TEST_ASSERT_EQ((kind), (MessageKind::TranscriptOpenResult));
    send_tlv(client, client_fd, interrupted_sink, MessageKind::TranscriptAppendHeader, [&]() {
        remote_exec::wire::TranscriptAppendHeader request;
        request.from_offset = 5;
        request.length = 3;
        return request;
    }());
    const auto partial_payload = request_frame(MessageKind::RawData, "bad");
    TEST_ASSERT(
        client.write_stream(interrupted_sink, partial_payload.data(), partial_payload.size() - 1U)
    );
    TEST_ASSERT(client.finish_stream(interrupted_sink));
    pump(client, client_fd);
    TEST_ASSERT(read_one(client, client_fd, interrupted_sink, &kind, &body));
    TEST_ASSERT_EQ((kind), (MessageKind::Error));
    TEST_ASSERT_EQ((read_text_file(test_fs::path(transcript_path))), ("hello"));

    // A complete append is one atomic store operation even when its body is
    // larger than native credit. Assembly must not wait for a final worker to
    // release the first window, or publish a partial append while assembling.
    const std::string large(1024U * 1024U + 11U, 'a');
    remote_exec::wire::TranscriptAppendHeader append;
    append.from_offset = 5U;
    append.length = large.size();
    send_tlv(client, client_fd, sink, MessageKind::TranscriptAppendHeader, append);
    send_windowed_frame(client, client_fd, sink, request_frame(MessageKind::RawData, large));
    TEST_ASSERT(read_buffered(client, client_fd, sink, &pending, &kind, &body));
    TEST_ASSERT_EQ((kind), (MessageKind::TranscriptAck));
    TEST_ASSERT_EQ(
        (decode_tlv<remote_exec::wire::TranscriptAck>(body).through_offset),
        (5U + large.size())
    );
    TEST_ASSERT_EQ((read_text_file(test_fs::path(transcript_path))), ("hello" + large));

    // A large finite metadata request uses the same assembly admission, while
    // its ordinary typed error remains isolated from the live sink stream.
    std::uint32_t large_metadata = 0U;
    TEST_ASSERT(client.open_stream(&large_metadata));
    remote_exec::wire::FileEditRequest missing;
    missing.path = "missing-large-metadata";
    missing.old_string = std::string(512U * 1024U, 'z');
    missing.new_string = "replacement";
    send_windowed_frame(
        client,
        client_fd,
        large_metadata,
        remote_exec::mux::encode_envelope(
            MessageKind::FileEditRequest,
            remote_exec::id_tlv::encode(missing, 0U)
        )
    );
    TEST_ASSERT(client.finish_stream(large_metadata));
    pump(client, client_fd);
    TEST_ASSERT(read_one(client, client_fd, large_metadata, &kind, &body));
    TEST_ASSERT_EQ((kind), (MessageKind::Error));
    native_ping(client, client_fd, 88U);

    send_tlv(
        client,
        client_fd,
        sink,
        MessageKind::TranscriptSeal,
        test_exec::seal(5U + large.size())
    );
    Event closed;
    TEST_ASSERT(wait_event(client, client_fd, EventType::StreamClosed, sink, 3000UL, &closed));

    TEST_ASSERT_EQ((read_text_file(test_fs::path(transcript_path))), ("hello" + large));

    loop.post([&service, &loop]() {
        service.close_all();
        loop.stop();
    });
    loop_thread.join();
    close_socket(client_fd);
}

void test_transcript_rotation_releases_quota_over_mux() {
    const test_fs::path root = test_fs::unique_test_root("cpp-transcript-rotation");
    test_fs::create_directory_if_missing(root.string());
    TranscriptStore::Config store_config;
    store_config.dir = root.string();
    store_config.per_session_bytes = 4U;
    store_config.max_transcript_bytes_per_broker = 4U;
    std::shared_ptr<TranscriptStore> store(new TranscriptStore(store_config));
    {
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
        MuxRpc mux_rpc(config, metadata, test_mux_peer::path_context(config, sandbox));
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
            &mux_rpc,
            store
        );

        SOCKET fds[2];
        test_net::connected_pair(fds);
        TEST_ASSERT(socket_set_nonblocking(fds[0], true));
        service.adopt(1U, 0U, fragmented_stream(fds[0]), std::string());
        std::thread loop_thread([&loop]() { loop.run(); });
        const SOCKET client_fd = fds[1];

        Connection client(Mode::Client);
        reset_pending_events();
        std::uint32_t control = 0U;
        TEST_ASSERT(client.open_stream(&control));
        pump(client, client_fd);
        send_tlv(client, client_fd, control, MessageKind::Hello, hello_body("broker-a"));
        MessageKind kind = MessageKind::Error;
        std::vector<std::uint8_t> body;
        TEST_ASSERT(read_one(client, client_fd, control, &kind, &body));
        TEST_ASSERT_EQ((kind), (MessageKind::Welcome));
        activate_candidate(client, client_fd, control, body);

        std::uint32_t sink = 0U;
        TEST_ASSERT(client.open_stream(&sink));
        pump(client, client_fd);
        send_tlv(client, client_fd, sink, MessageKind::TranscriptOpen, [&]() {
            remote_exec::wire::TranscriptOpen request;
            request.public_session_id = "sess_cpp_rotation";
            request.mode = remote_exec::wire::TranscriptOpenMode::CreateNew;
            return request;
        }());
        std::vector<std::uint8_t> pending;
        TEST_ASSERT(read_buffered(client, client_fd, sink, &pending, &kind, &body));
        TEST_ASSERT_EQ((kind), (MessageKind::TranscriptOpenResult));
        const auto opened = decode_tlv<remote_exec::wire::TranscriptOpenResult>(body);
        const std::string transcript_path = opened.path;
        TEST_ASSERT(!transcript_path.empty());

        send_tlv(client, client_fd, sink, MessageKind::TranscriptAppendHeader, [&]() {
            remote_exec::wire::TranscriptAppendHeader request;
            request.from_offset = 0;
            request.length = 4;
            return request;
        }());
        const std::vector<std::uint8_t> first = string_bytes("aaaa");
        const std::vector<std::uint8_t> first_frame =
            remote_exec::mux::encode_envelope(MessageKind::RawData, first);
        TEST_ASSERT(client.write_stream(sink, first_frame.data(), first_frame.size()));
        pump(client, client_fd);
        TEST_ASSERT(read_buffered(client, client_fd, sink, &pending, &kind, &body));
        TEST_ASSERT_EQ((kind), (MessageKind::TranscriptAck));
        auto ack = decode_tlv<remote_exec::wire::TranscriptAck>(body);
        TEST_ASSERT_EQ((ack.through_offset), (4UL));

        send_tlv(client, client_fd, sink, MessageKind::TranscriptAppendHeader, [&]() {
            remote_exec::wire::TranscriptAppendHeader request;
            request.from_offset = 4;
            request.length = 4;
            return request;
        }());
        const std::vector<std::uint8_t> second = string_bytes("bbbb");
        const std::vector<std::uint8_t> second_frame =
            remote_exec::mux::encode_envelope(MessageKind::RawData, second);
        TEST_ASSERT(client.write_stream(sink, second_frame.data(), second_frame.size()));
        pump(client, client_fd);
        TEST_ASSERT(read_buffered(client, client_fd, sink, &pending, &kind, &body));
        TEST_ASSERT_EQ((kind), (MessageKind::TranscriptAck));
        ack = decode_tlv<remote_exec::wire::TranscriptAck>(body);
        TEST_ASSERT_EQ((ack.through_offset), (8UL));

        send_tlv(client, client_fd, sink, MessageKind::TranscriptRead, [&]() {
            remote_exec::wire::TranscriptRead request;
            request.from_offset = 0;
            request.max_bytes = 64;
            return request;
        }());
        TEST_ASSERT(read_buffered(client, client_fd, sink, &pending, &kind, &body));
        TEST_ASSERT_EQ((kind), (MessageKind::TranscriptReadResult));
        const auto read = decode_tlv<remote_exec::wire::TranscriptReadResult>(body);
        TEST_ASSERT_EQ((read.from_offset), (5UL));
        TEST_ASSERT_EQ((read.length), (3UL));
        TEST_ASSERT_EQ((read.total_bytes), (8UL));
        TEST_ASSERT(read_buffered(client, client_fd, sink, &pending, &kind, &body));
        TEST_ASSERT_EQ((kind), (MessageKind::RawData));
        TEST_ASSERT_EQ((bytes_string(body)), ("bbb"));

        send_tlv(client, client_fd, sink, MessageKind::TranscriptSeal, test_exec::seal(8U));
        Event closed;
        TEST_ASSERT(wait_event(client, client_fd, EventType::StreamClosed, sink, 3000UL, &closed));
        TEST_ASSERT_EQ((read_text_file(test_fs::path(transcript_path))), ("bbb"));

        loop.post([&service, &loop]() {
            service.close_all();
            loop.stop();
        });
        loop_thread.join();
        close_socket(client_fd);
    }
    store.reset();
    {
        TranscriptStore reloaded(store_config);
        TranscriptOpenResult reopened;
        std::string reopen_error;
        TEST_ASSERT(reloaded.open_session(
            test_mux_peer::test_identity_id("broker-a"),
            "sess_cpp_rotation",
            &reopened,
            &reopen_error
        ));
        TEST_ASSERT_EQ((reopened.earliest_offset), (5UL));
        TEST_ASSERT_EQ((reopened.total_bytes), (8UL));
    }
    test_fs::remove_all(root);
}

#endif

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
    const auto stale_a = destination / "stale-a";
    const auto stale_b = destination / "stale-b";
    test_fs::write_file_bytes(stale_a, "keep");
    test_fs::write_file_bytes(stale_b, "keep");
    auto plan = plan_for(destination.string());
    bool cancellation_reached = false;
    plan.authorizer = [&](const std::string& path) {
        // Enumeration may return a different native spelling, including FAT's
        // uppercase names. Match the actual target paths, not logical labels.
        if (host_path_equal(path, stale_a.string()) || host_path_equal(path, stale_b.string())) {
            cancellation_reached = true;
            stop->cancel();
        }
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
    } catch (const TransferFailure& failure) {
        cancelled = failure.code == remote_exec::contract::RpcErrorCode::TransferFailed;
    }
    TEST_ASSERT(cancellation_reached);
    TEST_ASSERT(cancelled);
    const auto partial = writer.abort();
    TEST_ASSERT_EQ((partial.destination_state), (remote_exec::wire::DestinationState::Partial));
    TEST_ASSERT(partial.files == 1U && partial.bytes == 3U);
    TEST_ASSERT(partial.committed_roots.empty());
    TEST_ASSERT(test_fs::exists(stale_a) || test_fs::exists(stale_b));
    TEST_ASSERT_EQ((read_text_file(destination / "new")), ("abc"));
    TEST_ASSERT_EQ(
        (remote_exec::id_tlv::encode(writer.abort(), 0U)),
        (remote_exec::id_tlv::encode(partial, 0U))
    );

    stop->requested.store(false);
    {
        // A successful replacement keeps newly created native entry names and
        // their children while removing only stale entries from enumeration.
        transfer_stream::ImportWriter replacement(plan_for(destination.string()));
        replacement.begin_root(0U, "root");
        entry.kind = remote_exec::wire::EntryKind::Directory;
        entry.rel_path = "nest";
        entry.size = 0U;
        replacement.begin_entry(entry);
        replacement.end_entry();
        entry.kind = remote_exec::wire::EntryKind::File;
        entry.rel_path = "nest/fresh";
        entry.size = 3U;
        replacement.begin_entry(entry);
        replacement.data(string_bytes("new"));
        replacement.end_entry();
        const auto complete = replacement.finish();
        TEST_ASSERT_EQ(
            (complete.destination_state),
            (remote_exec::wire::DestinationState::Replaced)
        );
        TEST_ASSERT(complete.files == 1U && complete.directories == 1U && complete.bytes == 3U);
        TEST_ASSERT_EQ(
            (complete.committed_roots),
            (std::vector<std::string>{destination.string()})
        );
        TEST_ASSERT_EQ((read_text_file(destination / "nest" / "fresh")), ("new"));
        TEST_ASSERT(!test_fs::exists(stale_a) && !test_fs::exists(stale_b));
        TEST_ASSERT(!test_fs::exists(destination / "new"));
    }
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
    // A delayed buffered-write error is a failed entry, with its accepted
    // bytes retained in the one terminal snapshot.
    if (test_fs::exists(test_fs::path("/dev/full"))) {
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
            close_failed = failure.code == remote_exec::contract::RpcErrorCode::FileWriteFailed;
            TEST_ASSERT_EQ((failure.native_code), (ENOSPC));
            TEST_ASSERT_EQ((extension_string(failure.details, "phase")), ("destination_flush"));
        }
        TEST_ASSERT(close_failed);
        const auto failed = full.abort();
        TEST_ASSERT(failed.files == 0U && failed.bytes == 3U);
        TEST_ASSERT(failed.committed_roots.empty());
    }
#endif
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
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
    test_fs::create_symlink("a.txt", source / "link");
#endif
    const test_fs::path destination = root / "destination";
    test_fs::create_directories(destination);

    DaemonConfig config;
    config.target = "cpp-mux-transfer";
    config.daemon_id = "cpp-mux-transfer-daemon";
    config.default_workdir = root.string();
    config.allow_exec = false;
    config.allow_apply_patch = false;
    config.transfer_limits.max_entry_bytes = 16U;

    AppMetadata metadata;
    metadata.daemon_instance_id = "cpp-mux-transfer-instance";
    metadata.hostname = "cpp-mux-transfer-host";
    metadata.capabilities = DaemonCapabilities();
    metadata.capabilities.supports_pty = false;

    AppSandboxState sandbox;
    MuxRpc mux_rpc(config, metadata, test_mux_peer::path_context(config, sandbox));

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
        &mux_rpc
    );

    SOCKET fds[2];
    test_net::connected_pair(fds);
    TEST_ASSERT(socket_set_nonblocking(fds[0], true));
    std::shared_ptr<Stream> server_stream = fragmented_stream(fds[0]);
    service.adopt(1U, 0U, server_stream, std::string());

    std::thread loop_thread([&loop]() { loop.run(); });
    const SOCKET client_fd = fds[1];

    Connection client(Mode::Client);
    reset_pending_events();
    std::uint32_t control = 0U;
    TEST_ASSERT(client.open_stream(&control));
    pump(client, client_fd);
    send_tlv(client, client_fd, control, MessageKind::Hello, hello_body("transfer-broker"));
    MessageKind welcome_kind = MessageKind::Error;
    std::vector<std::uint8_t> welcome_body;
    TEST_ASSERT(read_one(client, client_fd, control, &welcome_kind, &welcome_body));
    TEST_ASSERT_EQ((welcome_kind), (MessageKind::Welcome));
    activate_candidate(client, client_fd, control, welcome_body);

    remote_exec::wire::ExportOpen export_open;
    export_open.transfer_id = "transfer-1";
    export_open.sources.push_back(source.string());
    export_open.symlink_mode = remote_exec::wire::TransferSymlinkMode::Preserve;
    export_open.compression = remote_exec::wire::TransferCompression::None;

    const auto open_export = [&](const remote_exec::wire::ExportOpen& request,
                                 remote_exec::wire::Roots* roots) {
        std::uint32_t stream = 0U;
        TEST_ASSERT(client.open_stream(&stream));
        send_tlv(client, client_fd, stream, MessageKind::ExportOpen, request);

        MessageKind kind;
        std::vector<std::uint8_t> body;
        TEST_ASSERT(read_one(client, client_fd, stream, &kind, &body));
        TEST_ASSERT_EQ((kind), (MessageKind::Roots));
        *roots = decode_tlv<remote_exec::wire::Roots>(body);
        TEST_ASSERT_EQ((roots->roots.size()), (1U));

        remote_exec::wire::TransferAccept accept;
        accept.compression = remote_exec::wire::TransferCompression::None;
        accept.destination_mode = remote_exec::wire::TransferMode::Exact;
        accept.root_plan.push_back(roots->roots.front().name);
        send_tlv(client, client_fd, stream, MessageKind::TransferAccept, accept);
        return stream;
    };
    remote_exec::wire::Roots roots;
    const auto export_stream = open_export(export_open, &roots);
    std::vector<std::uint8_t> pending;
    MessageKind kind = MessageKind::Error;
    std::vector<std::uint8_t> body;

    std::vector<std::pair<MessageKind, std::vector<std::uint8_t>>> exported_frames;
    bool export_complete = false;
    for (int frame_index = 0; frame_index < 100 && !export_complete; ++frame_index) {
        TEST_ASSERT(read_one(client, client_fd, export_stream, &kind, &body));
        if (kind == MessageKind::TransferComplete) {
            export_complete = true;
        } else {
            if (kind == MessageKind::EntryStart) {
                const auto entry = decode_tlv<remote_exec::wire::EntryStart>(body);
                if (entry.kind != remote_exec::wire::EntryKind::Symlink) {
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
                    // A Windows-to-Windows roundtrip would hide bogus 0666
                    // directory modes. Check what a POSIX importer receives.
                    TEST_ASSERT(!entry.mode.has);
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
                    TEST_ASSERT(entry.mode.has);
#endif
                }
            }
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
    send_tlv(client, client_fd, import_stream, MessageKind::ImportOpen, import_open);
    TEST_ASSERT(read_buffered(client, client_fd, import_stream, &pending, &kind, &body));
    TEST_ASSERT_EQ((kind), (MessageKind::TransferAccept));

    for (std::size_t i = 0; i < exported_frames.size(); ++i) {
        const std::vector<std::uint8_t> frame =
            remote_exec::mux::encode_envelope(exported_frames[i].first, exported_frames[i].second);
        TEST_ASSERT(client.write_stream(import_stream, frame.data(), frame.size()));
        pump(client, client_fd);
    }
    send_tlv(
        client,
        client_fd,
        import_stream,
        MessageKind::TransferComplete,
        remote_exec::wire::TransferComplete()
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
    TEST_ASSERT_EQ((read_text_file(destination / "source" / "a.txt")), ("hello"));
    TEST_ASSERT_EQ((read_text_file(destination / "source" / "sub" / "b.txt")), ("world"));
    TEST_ASSERT(read_text_file(destination / "source" / "empty-file").empty());
    TEST_ASSERT(test_fs::is_directory(destination / "source" / "empty-directory"));
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
    TEST_ASSERT_EQ((test_fs::read_symlink(destination / "source" / "link").string()), ("a.txt"));

    const auto fifo = source / "skip-fifo";
    TEST_ASSERT_EQ((::mkfifo(fifo.c_str(), 0600)), (0));
    export_open.transfer_id = "transfer-skip";
    export_open.symlink_mode = remote_exec::wire::TransferSymlinkMode::Skip;
    remote_exec::wire::Roots skip_roots;
    const auto skip_stream = open_export(export_open, &skip_roots);
    const auto link_name = (source / "link").filename().string();
    const auto fifo_name = fifo.filename().string();
    bool found_file = false;
    for (unsigned frame = 0U; frame < 100U; ++frame) {
        TEST_ASSERT(read_one(client, client_fd, skip_stream, &kind, &body));
        TEST_ASSERT_NE((kind), (MessageKind::Error));
        if (kind == MessageKind::TransferComplete)
            break;
        if (kind == MessageKind::EntryStart) {
            const auto entry = decode_tlv<remote_exec::wire::EntryStart>(body);
            TEST_ASSERT(entry.rel_path != link_name && entry.rel_path != fifo_name);
            if (entry.rel_path == "a.txt" && entry.kind == remote_exec::wire::EntryKind::File)
                found_file = true;
        }
    }
    TEST_ASSERT(found_file && kind == MessageKind::TransferComplete);
    const auto skipped = decode_tlv<remote_exec::wire::TransferComplete>(body);
    TEST_ASSERT_EQ((skipped.warnings.size()), (2U));
    std::map<std::string, std::string> warnings;
    for (const auto& warning : skipped.warnings)
        TEST_ASSERT(warnings.emplace(warning.code, warning.message).second);
    TEST_ASSERT_NE((warnings.at("transfer_skipped_symlink").find(link_name)), (std::string::npos));
    TEST_ASSERT_NE(
        (warnings.at("transfer_skipped_unsupported_entry").find(fifo_name)),
        (std::string::npos)
    );
#endif

    const auto open_import = [&](const remote_exec::wire::ImportOpen& request,
                                 remote_exec::wire::TransferAccept* accepted) {
        std::uint32_t id = 0U;
        TEST_ASSERT(client.open_stream(&id));
        send_tlv(client, client_fd, id, MessageKind::ImportOpen, request);
        std::vector<std::uint8_t> received;
        MessageKind received_kind = MessageKind::Error;
        std::vector<std::uint8_t> received_body;
        TEST_ASSERT(
            read_buffered(client, client_fd, id, &received, &received_kind, &received_body)
        );
        TEST_ASSERT_EQ((received_kind), (MessageKind::TransferAccept));
        std::string error;
        TEST_ASSERT(
            remote_exec::id_tlv::decode(
                received_body,
                accepted,
                remote_exec::contract::kMaxProtocolMinor,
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
        TEST_ASSERT_EQ((received_kind), (MessageKind::Error));
        const auto error = decode_tlv<remote_exec::wire::ErrorReply>(received_body);
        TEST_ASSERT_EQ((error.code), (code));
        TEST_ASSERT(error.transfer_result.has && error.transfer_result.value.outcome.as_snapshot());

        return error;
    };
    const auto root_start = [&](std::uint32_t id, std::uint32_t index, const std::string& name) {
        remote_exec::wire::RootStart frame;
        frame.root_index = index;
        frame.name = name;
        send_tlv(client, client_fd, id, MessageKind::RootStart, frame);
    };
    const auto drain_pool = [&]() {
        const auto done = std::make_shared<std::promise<void>>();
        auto ready = done->get_future();
        TEST_ASSERT(pool.post([done]() { done->set_value(); }));
        TEST_ASSERT_EQ(
            (ready.wait_for(std::chrono::milliseconds(test_assert::timeout_ms(3000UL)))),
            (std::future_status::ready)
        );
        on_loop(loop, []() {});
    };
    remote_exec::wire::ImportOpen request = import_open;
    request.destination = (root / "invalid-import").string();
    request.mode = remote_exec::wire::TransferMode::Exact;
    request.overwrite = remote_exec::wire::TransferOverwrite::Replace;
    remote_exec::wire::TransferAccept accepted;

    // Complete is a business result, not permission to omit planned roots.
    std::uint32_t id = open_import(request, &accepted);
    send_tlv(
        client,
        client_fd,
        id,
        MessageKind::TransferComplete,
        remote_exec::wire::TransferComplete()
    );
    TEST_ASSERT_EQ(
        (expect_error(id, "bad_request")
             .transfer_result.value.outcome.as_snapshot()
             ->destination_state),
        (remote_exec::wire::DestinationState::Unchanged)
    );
    TEST_ASSERT(!test_fs::exists(root / "invalid-import"));

    id = open_import(request, &accepted);
    send_tlv(client, client_fd, id, MessageKind::TransferComplete, std::vector<std::uint8_t>{0U});
    (void)expect_error(id, "bad_request");
    id = open_import(request, &accepted);
    send_tlv(client, client_fd, id, MessageKind::Roots, std::vector<std::uint8_t>{0U});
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
    send_tlv(
        client,
        client_fd,
        id,
        MessageKind::TransferComplete,
        remote_exec::wire::TransferComplete()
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
    send_tlv(client, client_fd, id, MessageKind::EntryStart, entry);
    send_tlv(client, client_fd, id, MessageKind::EntryEnd, std::vector<std::uint8_t>{0U});
    TEST_ASSERT_EQ(
        (expect_error(id, "bad_request").transfer_result.value.outcome.as_snapshot()->files),
        (0U)
    );

    id = open_import(request, &accepted);
    root_start(id, 0U, accepted.root_plan[0]);
    entry.size = config.transfer_limits.max_entry_bytes + 1U;
    send_tlv(client, client_fd, id, MessageKind::EntryStart, entry);
    send_tlv(client, client_fd, id, MessageKind::EntryEnd, remote_exec::wire::EntryEnd());
    send_tlv(
        client,
        client_fd,
        id,
        MessageKind::TransferComplete,
        remote_exec::wire::TransferComplete()
    );
    std::vector<std::uint8_t> size_hint_received;
    MessageKind size_hint_kind = MessageKind::Error;
    std::vector<std::uint8_t> size_hint_body;
    TEST_ASSERT(
        read_buffered(client, client_fd, id, &size_hint_received, &size_hint_kind, &size_hint_body)
    );
    TEST_ASSERT_EQ((size_hint_kind), (MessageKind::TransferComplete));
    TEST_ASSERT_EQ((decode_tlv<remote_exec::wire::TransferComplete>(size_hint_body).bytes), (0U));

    id = open_import(request, &accepted);
    root_start(id, 0U, accepted.root_plan[0]);
    entry.size = 0U;
    send_tlv(client, client_fd, id, MessageKind::EntryStart, entry);
    const auto excess = remote_exec::mux::encode_envelope(
        MessageKind::RawData,
        string_bytes(std::string(config.transfer_limits.max_entry_bytes + 1U, 'x'))
    );
    TEST_ASSERT(client.write_stream(id, excess.data(), excess.size()));
    const auto limited = expect_error(id, "transfer_limit_exceeded");
    TEST_ASSERT_EQ((limited.kind), ("resource_exhausted"));
    TEST_ASSERT_EQ((limited.transfer_result.value.outcome.as_snapshot()->bytes), (0U));
    entry.size = 5U;

    id = open_import(request, &accepted);
    root_start(id, 0U, accepted.root_plan[0]);
    send_tlv(client, client_fd, id, MessageKind::EntryStart, entry);
    TEST_ASSERT(client.finish_stream(id));
    pump(client, client_fd);
    TEST_ASSERT_EQ(
        (expect_error(id, "bad_request").transfer_result.value.outcome.as_snapshot()->files),
        (0U)
    );

    // Preserve an upstream error and unknown details while attaching the final
    // destination snapshot; an unfinished file must not count as copied.
    request.destination = (root / "partial-import").string();
    id = open_import(request, &accepted);
    root_start(id, 0U, accepted.root_plan[0]);
    send_tlv(client, client_fd, id, MessageKind::EntryStart, entry);
    const auto data = remote_exec::mux::encode_envelope(MessageKind::RawData, string_bytes("abc"));
    TEST_ASSERT(client.write_stream(id, data.data(), data.size()));
    remote_exec::wire::ErrorReply upstream;
    upstream.kind = "unavailable";
    upstream.code = "source_test_failure";
    upstream.message = "original source failure";
    upstream.retryable = true;
    upstream.details.set("original", remote_exec::id_tlv::ExtensionValue::string("preserved"));
    upstream.details.set(
        "partial",
        remote_exec::id_tlv::ExtensionValue::string("upstream extension")
    );
    send_tlv(client, client_fd, id, MessageKind::Error, upstream);
    const auto error = expect_error(id, upstream.code);
    TEST_ASSERT_EQ((error.kind), (upstream.kind));
    TEST_ASSERT_EQ((error.message), (upstream.message));
    TEST_ASSERT_EQ((error.retryable), (true));
    TEST_ASSERT_EQ((extension_string(error.details, "original")), ("preserved"));
    TEST_ASSERT_EQ((extension_string(error.details, "partial")), ("upstream extension"));
    TEST_ASSERT_EQ((error.transfer_result.value.outcome.as_snapshot()->bytes), (3U));
    TEST_ASSERT_EQ((error.transfer_result.value.outcome.as_snapshot()->files), (0U));
    TEST_ASSERT_EQ((read_text_file(root / "partial-import")), ("abc"));

    request.destination = (destination / "source" / "a.txt").string();
    request.overwrite = remote_exec::wire::TransferOverwrite::Fail;
    id = open_import(request, &accepted);
    root_start(id, 0U, accepted.root_plan[0]);
    send_tlv(client, client_fd, id, MessageKind::EntryStart, entry);
    const auto collision = expect_error(id, "transfer_destination_exists");
    TEST_ASSERT_EQ((collision.kind), ("conflict"));
    TEST_ASSERT_EQ(
        (collision.transfer_result.value.outcome.as_snapshot()->destination_state),
        (remote_exec::wire::DestinationState::Unchanged)
    );
    TEST_ASSERT_EQ((collision.transfer_result.value.outcome.as_snapshot()->files), (0U));
    TEST_ASSERT_EQ((read_text_file(destination / "source" / "a.txt")), ("hello"));

    // A queued ImportOpen remains read-only after reset, even though the pool
    // subsequently executes its accepted task.
    request.destination = (root / "queued-parent" / "out").string();
    request.overwrite = remote_exec::wire::TransferOverwrite::Replace;
    {
        PoolGate gate(pool, 1U);
        TEST_ASSERT(client.open_stream(&id));
        send_tlv(client, client_fd, id, MessageKind::ImportOpen, request);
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
        std::vector<std::uint8_t> batch = request_frame(MessageKind::RootStart, begin);
        entry.rel_path = "late.txt";
        entry.size = 0U;
        const auto start = request_frame(MessageKind::EntryStart, entry);
        batch.insert(batch.end(), start.begin(), start.end());
        const auto end = request_frame(MessageKind::EntryEnd, remote_exec::wire::EntryEnd());
        batch.insert(batch.end(), end.begin(), end.end());
        const auto finish =
            request_frame(MessageKind::TransferComplete, remote_exec::wire::TransferComplete());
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
    TEST_ASSERT_EQ((read_text_file(root / "cancelled-batch" / "stale.txt")), ("keep"));

    loop.post([&service, &loop]() {
        service.close_all();
        loop.stop();
    });
    loop_thread.join();
    close_socket(client_fd);
    test_fs::remove_all(root);
}

#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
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
    MuxRpc mux_rpc(config, metadata, test_mux_peer::path_context(config, sandbox));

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
        &mux_rpc
    );

    SOCKET fds[2];
    test_net::connected_pair(fds);
    TEST_ASSERT(socket_set_nonblocking(fds[0], true));
    std::shared_ptr<Stream> server_stream = fragmented_stream(fds[0]);
    service.adopt(1U, 0U, server_stream, std::string());

    std::thread loop_thread([&loop]() { loop.run(); });
    const SOCKET client_fd = fds[1];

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
    TEST_ASSERT_EQ((welcome_kind), (MessageKind::Welcome));
    activate_candidate(client, client_fd, control, welcome_body);

    {
        remote_exec::wire::ExecStartRequest invalid_workdir;
        invalid_workdir.cmd = "true";
        invalid_workdir.workdir.has = true;
        invalid_workdir.workdir.value = (root / "missing-workdir").string();
        std::uint32_t stream = 0U;
        TEST_ASSERT(client.open_stream(&stream));
        send_tlv(
            client,
            client_fd,
            stream,
            MessageKind::ExecOpen,
            remote_exec::wire::ExecOpen::start(invalid_workdir)
        );
        MessageKind kind = MessageKind::Error;
        std::vector<std::uint8_t> body;
        TEST_ASSERT(read_one(client, client_fd, stream, &kind, &body));
        TEST_ASSERT_EQ((kind), (MessageKind::Error));
        const auto error = decode_tlv<remote_exec::wire::ErrorReply>(body);
        TEST_ASSERT_EQ((error.code), ("invalid_workdir"));
        TEST_ASSERT(error.system.has);
        TEST_ASSERT_EQ((error.system.value.kind), ("not_found"));
        const auto reason = error.details.get("reason");
        const auto workdir = error.details.get("workdir");
        TEST_ASSERT(reason && workdir);
        std::string decoded_reason;
        std::string decoded_workdir;
        TEST_ASSERT(reason->get(remote_exec::id_tlv::ExtensionKind::String, &decoded_reason));
        TEST_ASSERT(workdir->get(remote_exec::id_tlv::ExtensionKind::String, &decoded_workdir));
        TEST_ASSERT_EQ((decoded_reason), ("not_found"));
        TEST_ASSERT_EQ((decoded_workdir), ((root / "missing-workdir").string()));
    }

    remote_exec::wire::ExecStartRequest unpublished;
    unpublished.cmd = "sleep 30";
    unpublished.tty = false;
    const auto accept_frame =
        request_frame(MessageKind::ExecTakeover, remote_exec::wire::ExecTakeover{});
    const std::size_t cuts[] = {0U, 1U, accept_frame.size() / 2U, accept_frame.size() - 1U};
    for (std::size_t cut : cuts) {
        std::uint32_t starting = 0U;
        TEST_ASSERT(client.open_stream(&starting));
        send_tlv(
            client,
            client_fd,
            starting,
            MessageKind::ExecOpen,
            remote_exec::wire::ExecOpen::start(unpublished)
        );
        MessageKind kind = MessageKind::Error;
        std::vector<std::uint8_t> body;
        TEST_ASSERT(read_one(client, client_fd, starting, &kind, &body));
        TEST_ASSERT_EQ((kind), (MessageKind::ExecOpened));
        remote_exec::wire::ExecControlResponse response;
        std::string error;
        TEST_ASSERT(
            remote_exec::id_tlv::decode(
                body,
                &response,
                remote_exec::contract::kMaxProtocolMinor,
                &error
            )
        );
        TEST_ASSERT(exec.find_output(response.daemon_session_id));
        if (cut == 0U) {
            // Another stream may reach the owner before Start's Takeover.
            // Access is authorized by the actual source, without adopting it.
            ExecInputRequest touch;
            touch.daemon_session_id = response.daemon_session_id;
            TEST_ASSERT_EQ(
                (exec_control(client, client_fd, MessageKind::ExecWriteStart, touch)
                     .daemon_session_id),
                (response.daemon_session_id)
            );
            std::uint32_t resumed = 0U;
            TEST_ASSERT(client.open_stream(&resumed));
            remote_exec::wire::ExecResume resume;
            resume.daemon_session_id = response.daemon_session_id;
            send_tlv(
                client,
                client_fd,
                resumed,
                MessageKind::ExecOpen,
                remote_exec::wire::ExecOpen::resume(resume)
            );
            TEST_ASSERT(read_one(client, client_fd, resumed, &kind, &body));
            TEST_ASSERT_EQ((kind), (MessageKind::ExecOpened));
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
        const auto deadline = platform::monotonic_ms() + test_assert::timeout_ms(3000UL);
        while (exec.find_output(response.daemon_session_id) && platform::monotonic_ms() < deadline)
            platform::sleep_ms(1UL);
        TEST_ASSERT(!exec.find_output(response.daemon_session_id));
    }
    {
        // Explicit abandonment on another stream must complete even while the
        // original Start remains open, waiting for its first Takeover.
        std::uint32_t starting = 0U;
        TEST_ASSERT(client.open_stream(&starting));
        send_tlv(
            client,
            client_fd,
            starting,
            MessageKind::ExecOpen,
            remote_exec::wire::ExecOpen::start(unpublished)
        );
        MessageKind kind = MessageKind::Error;
        std::vector<std::uint8_t> body;
        TEST_ASSERT(read_one(client, client_fd, starting, &kind, &body));
        TEST_ASSERT_EQ((kind), (MessageKind::ExecOpened));
        remote_exec::wire::ExecControlResponse response;
        std::string error;
        TEST_ASSERT(
            remote_exec::id_tlv::decode(
                body,
                &response,
                remote_exec::contract::kMaxProtocolMinor,
                &error
            )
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
        send_tlv(client, client_fd, releasing, MessageKind::ExecRelease, release);
        TEST_ASSERT(read_one(client, client_fd, releasing, &kind, &body));
        TEST_ASSERT_EQ((kind), (MessageKind::ExecReleased));
        TEST_ASSERT(output->discarded() && !exec.find_output(response.daemon_session_id));
        send_tlv(
            client,
            client_fd,
            starting,
            MessageKind::ExecTakeover,
            remote_exec::wire::ExecTakeover{}
        );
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
        send_tlv(
            client,
            client_fd,
            starting,
            MessageKind::ExecOpen,
            remote_exec::wire::ExecOpen::start(immediate)
        );
        MessageKind kind = MessageKind::Error;
        std::vector<std::uint8_t> body;
        TEST_ASSERT(read_one(client, client_fd, starting, &kind, &body));
        TEST_ASSERT_EQ((kind), (MessageKind::ExecOpened));
        remote_exec::wire::ExecControlResponse response;
        std::string error;
        TEST_ASSERT(
            remote_exec::id_tlv::decode(
                body,
                &response,
                remote_exec::contract::kMaxProtocolMinor,
                &error
            )
        );
        TEST_ASSERT(read_one(client, client_fd, starting, &kind, &body));
        TEST_ASSERT_EQ((kind), (MessageKind::Error));
        TEST_ASSERT_EQ((decode_tlv<remote_exec::wire::ErrorReply>(body).code), ("request_timeout"));
        const auto deadline = platform::monotonic_ms() + test_assert::timeout_ms(3000UL);
        while (exec.find_output(response.daemon_session_id) && platform::monotonic_ms() < deadline)
            platform::sleep_ms(1UL);
        TEST_ASSERT(!exec.find_output(response.daemon_session_id));
        on_loop(loop, [&config, original_timeout]() {
            config.request_timeout_ms = original_timeout;
        });
    }
    // The request disappears while spawn is queued. A late successful spawn
    // must still be terminated, with its unpublished replay file removed.
    {
        PoolGate blocked(pool, 1U);
        std::uint32_t starting = 0U;
        TEST_ASSERT(client.open_stream(&starting));
        send_tlv(
            client,
            client_fd,
            starting,
            MessageKind::ExecOpen,
            remote_exec::wire::ExecOpen::start(unpublished)
        );
        native_ping(client, client_fd, 200U);
        TEST_ASSERT(client.reset_stream(starting));
        pump(client, client_fd);
        native_ping(client, client_fd, 201U);
        blocked.release();
        const auto worker_done = std::make_shared<std::promise<void>>();
        auto ready = worker_done->get_future();
        TEST_ASSERT(pool.post([worker_done]() { worker_done->set_value(); }));
        TEST_ASSERT_EQ(
            (ready.wait_for(std::chrono::milliseconds(test_assert::timeout_ms(3000UL)))),
            (std::future_status::ready)
        );
        bool empty = false;
        const auto deadline = platform::monotonic_ms() + test_assert::timeout_ms(3000UL);
        do {
            empty = test_fs::files_with_extension(test_fs::path(config.exec_replay.dir), ".bin")
                        .empty();
            if (!empty)
                platform::sleep_ms(1UL);
        } while (!empty && platform::monotonic_ms() < deadline);
        TEST_ASSERT(empty);
    }

    remote_exec::wire::ExecStartRequest start;
    start.cmd = "printf 'mux-exec-ok\\n'; exit 7";
    start.tty = false;
    const auto quick = exec_control(client, client_fd, MessageKind::ExecOpen, start);
    TEST_ASSERT_EQ((quick.daemon_instance_id), (metadata.daemon_instance_id));
    const auto quick_replay = exec.find_output(quick.daemon_session_id);
    TEST_ASSERT(quick_replay);
    const std::uint64_t quick_deadline = platform::monotonic_ms() + test_assert::timeout_ms(3000UL);
    while (!quick_replay->terminal() && platform::monotonic_ms() < quick_deadline) {
        platform::sleep_ms(1UL);
    }
    TEST_ASSERT(quick_replay->terminal());
    ExecInputRequest completed_touch;
    completed_touch.daemon_session_id = quick.daemon_session_id;
    const auto completed_ack =
        exec_control(client, client_fd, MessageKind::ExecWriteStart, completed_touch);
    TEST_ASSERT_EQ((completed_ack.daemon_session_id), (quick.daemon_session_id));
    const CollectedExec quick_output = collect_exec(client, client_fd, quick.daemon_session_id);
    TEST_ASSERT_EQ((quick_output.exit_code), (7));
    TEST_ASSERT_NE((quick_output.output.find("mux-exec-ok")), (std::string::npos));

    const std::string progress_text(131072U, '0');
    remote_exec::wire::ExecStartRequest progress_request;
    progress_request.cmd = "printf '%0131072d' 0; exec sleep 30";
    progress_request.tty = false;
    const auto progress_session =
        exec_control(client, client_fd, MessageKind::ExecOpen, progress_request);
    const auto progress_output = exec.find_output(progress_session.daemon_session_id);
    TEST_ASSERT(progress_output);
    const std::uint64_t output_deadline =
        platform::monotonic_ms() + test_assert::timeout_ms(3000UL);
    while (progress_output->total_bytes() != progress_text.size()
           && platform::monotonic_ms() < output_deadline)
        platform::sleep_ms(1UL);
    TEST_ASSERT_EQ((progress_output->total_bytes()), (progress_text.size()));
    TEST_ASSERT(!progress_output->terminal());

    const auto progress_stream = started_exec_streams.at(progress_session.daemon_session_id);
    started_exec_streams.erase(progress_session.daemon_session_id);
    MessageKind progress_kind = MessageKind::Error;
    std::vector<std::uint8_t> progress_body;
    TEST_ASSERT(read_one(client, client_fd, progress_stream, &progress_kind, &progress_body));
    TEST_ASSERT_EQ((progress_kind), (MessageKind::ReplayInfo));
    // Takeover can happen before the child has written all of its output, so
    // the initial replay may arrive as several bounded chunks. Consume the
    // complete prefix before sending acknowledgements.
    std::string attached_text;
    std::uint64_t attached_offset = 0U;
    while (attached_text.size() < progress_text.size()) {
        TEST_ASSERT(read_one(client, client_fd, progress_stream, &progress_kind, &progress_body));
        TEST_ASSERT_EQ((progress_kind), (MessageKind::ExecOutputChunk));
        remote_exec::wire::ExecOutputChunk chunk;
        std::string progress_error;
        TEST_ASSERT(
            remote_exec::id_tlv::decode(
                progress_body,
                &chunk,
                remote_exec::contract::kMaxProtocolMinor,
                &progress_error
            )
        );
        TEST_ASSERT_EQ((chunk.from_offset), (attached_offset));
        attached_text += chunk.text;
        attached_offset = chunk.from_offset + chunk.text.size();
    }
    TEST_ASSERT_EQ((attached_text), (progress_text));

    const auto send_progress = [&](std::uint64_t through_offset) {
        remote_exec::wire::ExecProgress progress;
        progress.through_offset = through_offset;
        send_tlv(client, client_fd, progress_stream, MessageKind::ExecProgress, progress);
    };
    const auto wait_for_earliest = [&](std::uint64_t expected) {
        const std::uint64_t deadline = platform::monotonic_ms() + test_assert::timeout_ms(3000UL);
        while (progress_output->earliest_offset() < expected && platform::monotonic_ms() < deadline)
            platform::sleep_ms(1UL);
        TEST_ASSERT_EQ((progress_output->earliest_offset()), (expected));
    };

    send_progress(2048U);
    native_ping(client, client_fd, 501U);
    wait_for_earliest(2048U);
    const auto after_first_trim = progress_output->read(0U, 64U);
    TEST_ASSERT_EQ((after_first_trim.from_offset), (2048U));
    TEST_ASSERT_EQ((after_first_trim.bytes), (std::string(64U, '0')));

    {
        PoolGate blocked(pool, 1U);
        send_progress(4096U);
        send_progress(8192U);
        send_progress(6144U);
        native_ping(client, client_fd, 502U);
        TEST_ASSERT_EQ((progress_output->earliest_offset()), (2048U));
        blocked.release();
        wait_for_earliest(8192U);
    }
    const auto after_coalesced_trim = progress_output->read(0U, 64U);
    TEST_ASSERT_EQ((after_coalesced_trim.from_offset), (8192U));
    TEST_ASSERT_EQ((after_coalesced_trim.bytes), (std::string(64U, '0')));

    progress_output->fail_next_trim_for_testing();
    send_progress(10240U);
    native_ping(client, client_fd, 503U);
    const auto trim_barrier = std::make_shared<std::promise<void>>();
    auto trim_attempted = trim_barrier->get_future();
    progress_output->enqueue_io(
        []() {},
        [trim_barrier](std::exception_ptr failure) {
            TEST_ASSERT(!failure);
            trim_barrier->set_value();
        }
    );
    TEST_ASSERT_EQ(
        (trim_attempted.wait_for(std::chrono::milliseconds(test_assert::timeout_ms(3000UL)))),
        (std::future_status::ready)
    );
    TEST_ASSERT_EQ((progress_output->earliest_offset()), (8192U));

    send_progress(10240U);
    native_ping(client, client_fd, 504U);
    wait_for_earliest(10240U);
    const auto after_recovered_trim = progress_output->read(0U, 64U);
    TEST_ASSERT_EQ((after_recovered_trim.from_offset), (10240U));
    TEST_ASSERT_EQ((after_recovered_trim.bytes), (std::string(64U, '0')));

    std::uint32_t invalid_progress_stream = 0U;
    TEST_ASSERT(client.open_stream(&invalid_progress_stream));
    pump(client, client_fd);
    remote_exec::wire::ExecResume progress_resume;
    progress_resume.daemon_session_id = progress_session.daemon_session_id;
    progress_resume.from_offset = 10240U;
    send_tlv(
        client,
        client_fd,
        invalid_progress_stream,
        MessageKind::ExecOpen,
        remote_exec::wire::ExecOpen::resume(progress_resume)
    );
    TEST_ASSERT(
        read_one(client, client_fd, invalid_progress_stream, &progress_kind, &progress_body)
    );
    TEST_ASSERT_EQ((progress_kind), (MessageKind::ExecOpened));
    remote_exec::wire::ExecProgress invalid_progress;
    invalid_progress.through_offset = progress_output->total_bytes() + 1U;
    send_tlv(
        client,
        client_fd,
        invalid_progress_stream,
        MessageKind::ExecProgress,
        invalid_progress
    );
    Event invalid_progress_reset;
    TEST_ASSERT(wait_event(
        client,
        client_fd,
        EventType::StreamReset,
        invalid_progress_stream,
        3000U,
        &invalid_progress_reset
    ));
    native_ping(client, client_fd, 505U);
    TEST_ASSERT(exec.find_output(progress_session.daemon_session_id));

    remote_exec::wire::ExecStop stop_progress;
    stop_progress.cause = remote_exec::wire::ExecCloseCause::Stopped;
    stop_progress.daemon_session_id = progress_session.daemon_session_id;
    std::uint32_t stop_progress_stream = 0U;
    TEST_ASSERT(client.open_stream(&stop_progress_stream));
    send_tlv(client, client_fd, stop_progress_stream, MessageKind::ExecStop, stop_progress);
    TEST_ASSERT(read_one(client, client_fd, stop_progress_stream, &progress_kind, &progress_body));
    TEST_ASSERT_EQ((progress_kind), (MessageKind::ExecStopped));
    const CollectedExec remaining_progress_output =
        collect_exec(client, client_fd, progress_session.daemon_session_id);
    TEST_ASSERT_EQ((remaining_progress_output.output.size()), (progress_text.size() - 10240U));
    TEST_ASSERT_EQ(
        (remaining_progress_output.output),
        (std::string(progress_text.size() - 10240U, '0'))
    );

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
    send_tlv(client, client_fd, incomplete_stream, MessageKind::ExecRelease, incomplete);
    TEST_ASSERT(read_one(client, client_fd, incomplete_stream, &terminal_kind, &terminal_body));
    TEST_ASSERT_EQ((terminal_kind), (MessageKind::Error));
    TEST_ASSERT_EQ(
        (decode_tlv<remote_exec::wire::ErrorReply>(terminal_body).code),
        ("bad_request")
    );
    TEST_ASSERT(exec.find_output(terminal_session.daemon_session_id));
    const auto terminal_recovered =
        collect_exec(client, client_fd, terminal_session.daemon_session_id);
    TEST_ASSERT_EQ((terminal_recovered.output), ("END"));

    // The gate opens only after both control acknowledgements arrive. A daemon
    // that waits for process output in either RPC cannot pass this sequence.
    const test_fs::path gate = root / "release-exec";
    start.cmd = "while [ ! -f " + test_commands::quote_shell_path(gate)
                + " ]; do sleep 0.01; done; printf 'mux-exec-done\\n'";
    const auto background = exec_control(client, client_fd, MessageKind::ExecOpen, start);
    TEST_ASSERT(!exec.find_output(background.daemon_session_id)->terminal());
    ExecInputRequest write;
    write.daemon_session_id = background.daemon_session_id;
    write.chars = "";
    const auto empty_write = exec_control(client, client_fd, MessageKind::ExecWriteStart, write);
    TEST_ASSERT_EQ((empty_write.daemon_session_id), (background.daemon_session_id));
    TEST_ASSERT(!exec.find_output(background.daemon_session_id)->terminal());

    // An input failure must preserve the session and its eventual output.
    write.chars = "not accepted";
    std::uint32_t closed_stdin_stream = 0U;
    TEST_ASSERT(client.open_stream(&closed_stdin_stream));
    pump(client, client_fd);
    send_exec_write(client, client_fd, closed_stdin_stream, write);
    MessageKind kind = MessageKind::Error;
    std::vector<std::uint8_t> body;
    TEST_ASSERT(read_one(client, client_fd, closed_stdin_stream, &kind, &body));
    TEST_ASSERT_EQ((kind), (MessageKind::Error));
    TEST_ASSERT_EQ(
        (decode_tlv<remote_exec::wire::ErrorReply>(body).code),
        ("invalid_non_pty_input")
    );
    {
        std::ofstream released(gate.string().c_str());
        released << "ready";
    }
    const auto background_stream = started_exec_streams.at(background.daemon_session_id);
    TEST_ASSERT(read_one(client, client_fd, background_stream, &kind, &body));
    TEST_ASSERT_EQ((kind), (MessageKind::ReplayInfo));
    TEST_ASSERT(client.reset_stream(background_stream));
    pump(client, client_fd);
    started_exec_streams.erase(background.daemon_session_id);
    const CollectedExec background_output =
        collect_exec(client, client_fd, background.daemon_session_id);
    TEST_ASSERT_EQ((background_output.exit_code), (0));
    TEST_ASSERT_NE((background_output.output.find("mux-exec-done")), (std::string::npos));

    const std::uint64_t retirement_deadline =
        platform::monotonic_ms() + test_assert::timeout_ms(3000UL);
    bool retired = false;
    while (!retired && platform::monotonic_ms() < retirement_deadline) {
        std::uint32_t retired_stream = 0U;
        TEST_ASSERT(client.open_stream(&retired_stream));
        pump(client, client_fd);
        remote_exec::wire::ExecResume attach;
        attach.daemon_session_id = background.daemon_session_id;
        attach.from_offset = 0U;
        send_tlv(
            client,
            client_fd,
            retired_stream,
            MessageKind::ExecOpen,
            remote_exec::wire::ExecOpen::resume(attach)
        );
        TEST_ASSERT(read_one(client, client_fd, retired_stream, &kind, &body));
        if (kind == MessageKind::Error) {
            retired = decode_tlv<remote_exec::wire::ErrorReply>(body).code == "unknown_session";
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
    send_exec_write(client, client_fd, unknown_stream, write);
    TEST_ASSERT(read_one(client, client_fd, unknown_stream, &kind, &body));
    TEST_ASSERT_EQ((kind), (MessageKind::Error));
    const auto unknown = decode_tlv<remote_exec::wire::ErrorReply>(body);
    TEST_ASSERT_EQ((unknown.kind), ("not_found"));
    TEST_ASSERT_EQ((unknown.code), ("unknown_session"));

    remote_exec::wire::ExecStartRequest tty_start;
    tty_start.cmd = "printf 'TTY-READY\\n'; IFS= read -r line; printf 'LINE:%s\\n' \"$line\"";
#if REMOTE_EXEC_CPP_HAVE_PTY_WINDOW_SIZE
    tty_start.cmd += "; stty size";
#endif
    tty_start.tty = true;
    const auto tty = exec_control(client, client_fd, MessageKind::ExecOpen, tty_start);
    // The child sets initial PTY attributes before entering its shell. Resize
    // only after the shell is ready, rather than racing that startup setup.
    const auto tty_log = exec.find_output(tty.daemon_session_id);
    bool tty_ready = false;
    const auto tty_deadline = platform::monotonic_ms() + test_assert::timeout_ms(3000UL);
    do {
        tty_ready = tty_log->read(0U, 4096U).bytes.find("TTY-READY") != std::string::npos;
        if (!tty_ready)
            platform::sleep_ms(1UL);
    } while (!tty_ready && platform::monotonic_ms() < tty_deadline);
    TEST_ASSERT(tty_ready);
    ExecInputRequest tty_write;
    tty_write.daemon_session_id = tty.daemon_session_id;
    tty_write.chars = "";
    tty_write.pty_size.has = true;
    tty_write.pty_size.value.rows = 30U;
    tty_write.pty_size.value.cols = 90U;
#if REMOTE_EXEC_CPP_HAVE_PTY_WINDOW_SIZE
    // Resize with empty input is a control operation in its own right.
    const auto resized = exec_control(client, client_fd, MessageKind::ExecWriteStart, tty_write);
    TEST_ASSERT_EQ((resized.daemon_session_id), (tty.daemon_session_id));
#else
    tty_write.chars = "this input must not reach the PTY\n";
    std::uint32_t resize_stream = 0U;
    TEST_ASSERT(client.open_stream(&resize_stream));
    pump(client, client_fd);
    send_exec_write(client, client_fd, resize_stream, tty_write);
    TEST_ASSERT(read_one(client, client_fd, resize_stream, &kind, &body));
    TEST_ASSERT_EQ((kind), (MessageKind::Error));
    const auto resize_error = decode_tlv<remote_exec::wire::ErrorReply>(body);
    TEST_ASSERT_EQ((resize_error.code), ("tty_unsupported"));
#endif
    tty_write.pty_size.has = false;
    tty_write.chars = "hello\n";
    exec_control(client, client_fd, MessageKind::ExecWriteStart, tty_write);
    const CollectedExec tty_output = collect_exec(client, client_fd, tty.daemon_session_id);
    TEST_ASSERT_EQ((tty_output.exit_code), (0));
    TEST_ASSERT_NE((tty_output.output.find("LINE:hello")), (std::string::npos));
#if REMOTE_EXEC_CPP_HAVE_PTY_WINDOW_SIZE
    TEST_ASSERT_NE((tty_output.output.find("30 90")), (std::string::npos));
#else
    TEST_ASSERT_EQ(
        (tty_output.output.find("this input must not reach the PTY")),
        (std::string::npos)
    );
#endif

    remote_exec::wire::ExecStartRequest color_start;
    color_start.cmd = "printf '\\033[31mred\\033[0m\\n'";
    color_start.tty = true;
    const auto color = exec_control(client, client_fd, MessageKind::ExecOpen, color_start);
    const CollectedExec color_output = collect_exec(client, client_fd, color.daemon_session_id);
    TEST_ASSERT_EQ((color_output.exit_code), (0));
    TEST_ASSERT_NE((color_output.output.find("red")), (std::string::npos));
    TEST_ASSERT_EQ((color_output.output.find('\x1b')), (std::string::npos));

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
    send_tlv(client, client_fd, terminate_stream, MessageKind::ExecStop, terminate);
    TEST_ASSERT(read_one(client, client_fd, terminate_stream, &kind, &body));
    TEST_ASSERT_EQ((kind), (MessageKind::ExecStopped));
    remote_exec::wire::ExecStopped terminated;
    std::string decode_error;
    TEST_ASSERT(
        remote_exec::id_tlv::decode(
            body,
            &terminated,
            remote_exec::contract::kMaxProtocolMinor,
            &decode_error
        )
    );
    // Termination acknowledgement preserves replay until the stream terminal ACK.
    collect_exec(client, client_fd, terminate.daemon_session_id);

    // A replay deletion failure must leave the published terminal intact.
    const auto capture_gate = root / "capture-release";
    remote_exec::wire::ExecStartRequest capture_request;
    capture_request.cmd =
        "while [ ! -f " + test_fs::name_string("capture-release") + " ]; do sleep 0.01; done";
    capture_request.tty = false;
    const auto capture_session =
        exec_control(client, client_fd, MessageKind::ExecOpen, capture_request);
    const auto capture_stream = started_exec_streams.at(capture_session.daemon_session_id);
    started_exec_streams.erase(capture_session.daemon_session_id);
    TEST_ASSERT(read_one(client, client_fd, capture_stream, &kind, &body));
    TEST_ASSERT_EQ((kind), (MessageKind::ReplayInfo));
    const auto capture_output = exec.find_output(capture_session.daemon_session_id);
    const test_fs::path capture_path(capture_output->path());
    test_fs::FileCleanupFault capture_fault(capture_path);
    test_fs::write_file_bytes(capture_gate, "ready");
    TEST_ASSERT(read_one(client, client_fd, capture_stream, &kind, &body));
    TEST_ASSERT_EQ((kind), (MessageKind::ExecTerminal));
    remote_exec::wire::SourceTerminal failed_terminal;
    TEST_ASSERT(
        remote_exec::id_tlv::decode(
            body,
            &failed_terminal,
            remote_exec::contract::kMaxProtocolMinor,
            &decode_error
        )
    );
    const auto capture_exit = failed_terminal.outcome.as_exited();
    TEST_ASSERT(capture_exit && capture_exit->as_code() && *capture_exit->as_code() == 0);
    native_ping(client, client_fd, 401U);
    std::uint32_t sibling = 0U;
    TEST_ASSERT(client.open_stream(&sibling));
    send_tlv(
        client,
        client_fd,
        sibling,
        MessageKind::FileReadRequest,
        std::vector<std::uint8_t>{0U}
    );
    TEST_ASSERT(read_one(client, client_fd, sibling, &kind, &body));
    TEST_ASSERT_EQ((kind), (MessageKind::Error));
    TEST_ASSERT(pending_frames[capture_stream].empty());
    remote_exec::wire::ExecRelease abandoned;
    abandoned.daemon_session_id = capture_session.daemon_session_id;
    abandoned.mode =
        remote_exec::wire::ExecReleaseMode::abandon(remote_exec::wire::ExecCloseCause::Abandoned);
    std::uint32_t release_stream;
    TEST_ASSERT(client.open_stream(&release_stream));
    send_tlv(client, client_fd, release_stream, MessageKind::ExecRelease, abandoned);
    TEST_ASSERT(read_one(client, client_fd, release_stream, &kind, &body));
    TEST_ASSERT_EQ(kind, MessageKind::Error);
    remote_exec::wire::ErrorReply cleanup_error;
    TEST_ASSERT(
        remote_exec::id_tlv::decode(
            body,
            &cleanup_error,
            remote_exec::contract::kMaxProtocolMinor,
            &decode_error
        )
    );
    TEST_ASSERT_EQ(cleanup_error.code, "internal_error");
    TEST_ASSERT(cleanup_error.operation.has);
    TEST_ASSERT_EQ(cleanup_error.operation.value, "exec_cleanup");
    TEST_ASSERT(!cleanup_error.retryable);
    TEST_ASSERT(!exec.find_output(capture_session.daemon_session_id));
    TEST_ASSERT(test_fs::is_directory(capture_path));
    capture_fault.restore();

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
    read_output->enqueue_io(
        [read_output]() { TEST_ASSERT(read_output->discard_files()); },
        [damaged](std::exception_ptr failure) {
            TEST_ASSERT(!failure);
            damaged->set_value();
        }
    );
    TEST_ASSERT_EQ(
        (damaged_ready.wait_for(std::chrono::milliseconds(test_assert::timeout_ms(3000UL)))),
        (std::future_status::ready)
    );
    remote_exec::wire::ExecResume resume;
    resume.daemon_session_id = read_session.daemon_session_id;
    resume.from_offset = 0U;
    std::uint32_t broken_reader;
    TEST_ASSERT(client.open_stream(&broken_reader));
    send_tlv(
        client,
        client_fd,
        broken_reader,
        MessageKind::ExecOpen,
        remote_exec::wire::ExecOpen::resume(resume)
    );
    TEST_ASSERT(read_one(client, client_fd, broken_reader, &kind, &body));
    TEST_ASSERT_EQ((kind), (MessageKind::ExecOpened));
    TEST_ASSERT(read_one(client, client_fd, broken_reader, &kind, &body));
    TEST_ASSERT_EQ((kind), (MessageKind::ExecReadFailure));
    remote_exec::wire::ExecReadFailure read_failure;
    TEST_ASSERT(
        remote_exec::id_tlv::decode(
            body,
            &read_failure,
            remote_exec::contract::kMaxProtocolMinor,
            &decode_error
        )
    );
    std::string replay_phase;
    const auto phase = read_failure.error.details.get("phase");
    TEST_ASSERT(phase != nullptr);
    TEST_ASSERT(phase->get(remote_exec::id_tlv::ExtensionKind::String, &replay_phase));
    TEST_ASSERT_EQ((replay_phase), ("replay_read"));
    TEST_ASSERT(read_failure.known_terminal.has);
    TEST_ASSERT_EQ(
        (remote_exec::id_tlv::encode(read_failure.known_terminal.value, 0U)),
        (remote_exec::id_tlv::encode(*original_terminal, 0U))
    );
    TEST_ASSERT_EQ((read_output->terminal()), (original_terminal));
    abandoned.daemon_session_id = read_session.daemon_session_id;
    std::uint32_t failed_read_release;
    TEST_ASSERT(client.open_stream(&failed_read_release));
    send_tlv(client, client_fd, failed_read_release, MessageKind::ExecRelease, abandoned);
    TEST_ASSERT(read_one(client, client_fd, failed_read_release, &kind, &body));
    TEST_ASSERT_EQ((kind), (MessageKind::ExecReleased));
    TEST_ASSERT(!exec.find_output(read_session.daemon_session_id));
    const auto after_capture_error =
        exec_control(client, client_fd, MessageKind::ExecOpen, color_start);
    TEST_ASSERT_EQ(
        (collect_exec(client, client_fd, after_capture_error.daemon_session_id).exit_code),
        (0)
    );

    loop.post([&service, &loop]() {
        service.close_all();
        loop.stop();
    });
    loop_thread.join();
    close_socket(client_fd);
}

void test_exec_session_can_run_on_a_different_loop_than_its_mux_connection() {
    const test_fs::path root = test_fs::unique_test_root("cpp-exec-session-shard");
    test_fs::create_directory_if_missing(root.string());

    DaemonConfig config;
    config.target = "cpp-exec-session-shard";
    config.daemon_id = "cpp-exec-session-shard-daemon";
    config.default_workdir = root.string();
    config.max_open_sessions = 2UL;
    config.max_sessions_per_broker = 2UL;
    config.allow_exec = true;
    config.exec_replay.dir = (root / "exec-replay").string();

    AppMetadata metadata;
    metadata.daemon_instance_id = "cpp-exec-session-shard-instance";
    metadata.hostname = "cpp-exec-session-shard-host";
    metadata.default_shell = "/bin/sh";
    metadata.capabilities = DaemonCapabilities();
    metadata.capabilities.supports_pty = true;

    AppSandboxState sandbox;
    MuxRpc mux_rpc(config, metadata, test_mux_peer::path_context(config, sandbox));
    EventLoop session_loop;
    EventLoop connection_loop;
    TEST_ASSERT(session_loop.valid());
    TEST_ASSERT(connection_loop.valid());
    BlockingPool pool(2U, 16U);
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
        &session_loop,
        &pool,
        config.exec_replay,
        config.daemon_id,
        config.max_sessions_per_broker,
        {&session_loop, &connection_loop}
    );
    MuxService service(
        config,
        metadata,
        &exec,
        &pool,
        {&session_loop, &connection_loop},
        std::function<void(std::size_t)>(),
        &mux_rpc
    );

    std::thread session_thread([&session_loop]() { session_loop.run(); });
    std::thread connection_thread([&connection_loop]() { connection_loop.run(); });
    Connection client(Mode::Client);
    reset_pending_events();
    const SOCKET client_fd =
        connect_mux_service(service, connection_loop, 1U, "cross-loop-broker", client, 1U);

    remote_exec::wire::ExecStartRequest start;
    start.cmd = "printf cross-loop-output; sleep 30";
    start.tty = false;
    const auto response = exec_control(client, client_fd, MessageKind::ExecOpen, start);
    TEST_ASSERT_EQ((exec.session_loop_for_testing(response.daemon_session_id)), (&session_loop));
    const auto output = exec.find_output(response.daemon_session_id);
    TEST_ASSERT(output);

    const auto stream_entry = started_exec_streams.find(response.daemon_session_id);
    TEST_ASSERT(stream_entry != started_exec_streams.end());
    const std::uint32_t output_stream = stream_entry->second;
    started_exec_streams.erase(stream_entry);

    MessageKind kind = MessageKind::Error;
    std::vector<std::uint8_t> body;
    TEST_ASSERT(read_one(client, client_fd, output_stream, &kind, &body));
    TEST_ASSERT_EQ((kind), (MessageKind::ReplayInfo));
    std::string attached_output;
    std::uint64_t through_offset = 0U;
    const std::uint64_t output_deadline =
        platform::monotonic_ms() + test_assert::timeout_ms(3000UL);
    while (attached_output.size() < std::string("cross-loop-output").size()
           && platform::monotonic_ms() < output_deadline) {
        TEST_ASSERT(read_one(client, client_fd, output_stream, &kind, &body));
        TEST_ASSERT_EQ((kind), (MessageKind::ExecOutputChunk));
        const auto chunk = decode_tlv<remote_exec::wire::ExecOutputChunk>(body);
        TEST_ASSERT_EQ((chunk.from_offset), (through_offset));
        attached_output += chunk.text;
        through_offset += chunk.text.size();
    }
    TEST_ASSERT_EQ((attached_output), ("cross-loop-output"));

    remote_exec::wire::ExecProgress progress;
    progress.through_offset = through_offset;
    send_tlv(client, client_fd, output_stream, MessageKind::ExecProgress, progress);
    native_ping(client, client_fd, 506U);
    const std::uint64_t trim_deadline = platform::monotonic_ms() + test_assert::timeout_ms(3000UL);
    while (output->earliest_offset() < through_offset && platform::monotonic_ms() < trim_deadline)
        platform::sleep_ms(1UL);
    TEST_ASSERT_EQ((output->earliest_offset()), (through_offset));

    remote_exec::wire::ExecInterruptRequest interrupt;
    interrupt.daemon_session_id = response.daemon_session_id;
    const auto input_response =
        exec_control(client, client_fd, MessageKind::ExecInterruptRequest, interrupt);
    TEST_ASSERT_EQ((input_response.daemon_session_id), (response.daemon_session_id));
    const std::uint64_t exit_deadline = platform::monotonic_ms() + test_assert::timeout_ms(3000UL);
    while (!output->terminal() && platform::monotonic_ms() < exit_deadline)
        platform::sleep_ms(1UL);
    TEST_ASSERT(output->terminal());

    TEST_ASSERT(client.reset_stream(output_stream));
    pump(client, client_fd);
    remote_exec::wire::ExecRelease release;
    release.daemon_session_id = response.daemon_session_id;
    release.mode =
        remote_exec::wire::ExecReleaseMode::abandon(remote_exec::wire::ExecCloseCause::Abandoned);
    std::uint32_t release_stream = 0U;
    TEST_ASSERT(client.open_stream(&release_stream));
    send_tlv(client, client_fd, release_stream, MessageKind::ExecRelease, release);
    TEST_ASSERT(read_one(client, client_fd, release_stream, &kind, &body));
    TEST_ASSERT_EQ((kind), (MessageKind::ExecReleased));

    close_socket(client_fd);
    on_loop(connection_loop, [&]() {
        service.close_all();
        connection_loop.stop();
    });
    on_loop(session_loop, [&]() { session_loop.stop(); });
    connection_thread.join();
    session_thread.join();
    exec.cancel_all();
    test_fs::remove_all(root);
}

#endif

#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
bool relay_streams(
    Connection& client,
    SOCKET fd,
    std::deque<Event>* pending,
    std::uint32_t accepted,
    std::uint32_t dialed,
    std::atomic<bool>* stop,
    unsigned long idle_timeout_ms,
    std::string* failure_reason
) {
    failure_reason->clear();
    const auto fail = [failure_reason](const std::string& reason) {
        *failure_reason = reason;
        return false;
    };
    bool accepted_read_open = true;
    bool accepted_write_open = true;
    bool dialed_read_open = true;
    bool dialed_write_open = true;
    std::uint64_t last_activity = platform::monotonic_ms();
    for (;;) {
        std::vector<Event> events;
        while (!pending->empty()) {
            events.push_back(std::move(pending->front()));
            pending->pop_front();
        }
        std::vector<Event> fresh = client.take_events();
        for (std::size_t index = 0U; index < fresh.size(); ++index) {
            events.push_back(std::move(fresh[index]));
        }
        for (std::size_t index = 0U; index < events.size(); ++index) {
            Event& event = events[index];
            if (event.type == EventType::StreamData) {
                last_activity = platform::monotonic_ms();
                const auto received_bytes = event.data.size();
                if (event.stream_id == accepted && dialed_write_open) {
                    TEST_ASSERT(client.write_stream(dialed, event.data, event.data.size()));
                    (void)client.consume_stream(accepted, received_bytes);
                } else if (event.stream_id == dialed && accepted_write_open) {
                    TEST_ASSERT(client.write_stream(accepted, event.data, event.data.size()));
                    (void)client.consume_stream(dialed, received_bytes);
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
                return fail(
                    "event=" + std::string(event_type_name(event.type)) + ", stream_id="
                    + std::to_string(event.stream_id) + ", connection_error=" + client.last_error()
                );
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
            const int error = last_socket_error();
            return fail(
                "operation=wait_socket_readable, result=" + std::to_string(ready)
                + ", socket_error=" + std::to_string(error)
                + ", socket_error_message=" + socket_error_message("wait_socket_readable", error)
            );
        }
        if (ready > 0) {
            char buffer[8192];
            const int received =
                recv_bounded(fd, reinterpret_cast<char*>(buffer), sizeof(buffer), 0);
            if (received <= 0) {
                const int error = received < 0 ? last_socket_error() : 0;
                return fail(
                    "operation=recv, result=" + std::to_string(received)
                    + ", socket_error=" + std::to_string(error)
                    + ", socket_error_message=" + socket_error_message("recv", error)
                );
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
    SOCKET fd,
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
        test_assert::DiagnosticContext context;
        context.field("operation", "TCP forward registration")
            .field("result", "listen acknowledgement omitted bound endpoint")
            .field("forward_id", "cpp-interop-tcp")
            .field("socket", fd);
        TEST_RECORD_CONTEXT(context);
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
        if (kind != MessageKind::ForwardAccept) {
            test_assert::DiagnosticContext context;
            context.field("operation", "read TCP ForwardAccept")
                .field("expected_message_kind", MessageKind::ForwardAccept)
                .field("actual_message_kind", kind)
                .field("accepted_stream", opened.stream_id)
                .field("socket", fd);
            TEST_RECORD_CONTEXT(context);
        }
        close_socket(local);
        return false;
    }
    remote_exec::wire::ForwardAccept accept;
    std::string decode_error;
    if (!remote_exec::id_tlv::decode(
            body,
            &accept,
            remote_exec::contract::kMaxProtocolMinor,
            &decode_error
        )) {
        test_assert::DiagnosticContext context;
        context.field("operation", "decode TCP ForwardAccept")
            .field("message_kind", kind)
            .field("body_bytes", body.size())
            .field("decode_error", decode_error)
            .field("socket", fd);
        TEST_RECORD_CONTEXT(context);
        close_socket(local);
        return false;
    }

    std::uint32_t dialed = 0U;
    TEST_ASSERT(client.open_stream(&dialed));
    remote_exec::wire::ForwardDial dial;
    dial.forward_id = accept.forward_id;
    dial.stream_seq = accept.stream_seq;
    dial.peer = accept.peer;
    send_tlv(client, fd, dialed, MessageKind::ForwardDial, dial);

    std::atomic<bool> stop(false);
    const auto accepted_stream = opened.stream_id;
    bool relay_succeeded = false;
    std::string relay_failure;
    std::thread relay([&client,
                       fd,
                       &pending,
                       accepted_stream,
                       dialed,
                       &stop,
                       &relay_succeeded,
                       &relay_failure]() {
        relay_succeeded = relay_streams(
            client,
            fd,
            &pending,
            accepted_stream,
            dialed,
            &stop,
            10000UL,
            &relay_failure
        );
    });

    const char payload[] = "cpp-reverse-hello";
    TEST_ASSERT_EQ((::send(local, payload, sizeof(payload) - 1U, 0)), (sizeof(payload) - 1U));
    char echoed[sizeof(payload)];
    std::size_t received = 0U;
    while (received < sizeof(payload) - 1U) {
        const int read = ::recv(local, echoed + received, sizeof(payload) - 1U - received, 0);
        TEST_ASSERT(read > 0);
        received += static_cast<std::size_t>(read);
    }
    TEST_ASSERT_EQ((std::string(echoed, received)), (payload));
    TEST_ASSERT_EQ((shutdown(local, SHUT_WR)), (0));
    char summary[64];
    const int summary_read = ::recv(local, summary, sizeof(summary), 0);
    TEST_ASSERT(summary_read > 0);
    TEST_ASSERT_EQ(
        (std::string(summary, static_cast<std::size_t>(summary_read))),
        (std::string("bye:") + std::to_string(received))
    );
    stop.store(true);
    relay.join();
    test_assert::DiagnosticContext relay_context;
    relay_context.field("operation", "TCP mux stream relay")
        .field("socket", fd)
        .field("accepted_stream", accepted_stream)
        .field("dialed_stream", dialed)
        .field("failure_reason", relay_failure);
    TEST_ASSERT_WITH(relay_context, relay_succeeded);
    close_socket(local);
    return true;
}

bool run_udp_forward_interop(
    Connection& client,
    SOCKET fd,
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
        test_assert::DiagnosticContext context;
        context.field("operation", "UDP forward registration")
            .field("result", "listen acknowledgement omitted bound endpoint")
            .field("forward_id", "cpp-interop-udp")
            .field("socket", fd);
        TEST_RECORD_CONTEXT(context);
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
        if (kind != MessageKind::ForwardAccept) {
            test_assert::DiagnosticContext context;
            context.field("operation", "read UDP ForwardAccept")
                .field("expected_message_kind", MessageKind::ForwardAccept)
                .field("actual_message_kind", kind)
                .field("accepted_stream", opened.stream_id)
                .field("socket", fd);
            TEST_RECORD_CONTEXT(context);
        }
        return false;
    }
    remote_exec::wire::ForwardAccept accept;
    std::string decode_error;
    if (!remote_exec::id_tlv::decode(
            body,
            &accept,
            remote_exec::contract::kMaxProtocolMinor,
            &decode_error
        )) {
        test_assert::DiagnosticContext context;
        context.field("operation", "decode UDP ForwardAccept")
            .field("message_kind", kind)
            .field("body_bytes", body.size())
            .field("decode_error", decode_error)
            .field("socket", fd);
        TEST_RECORD_CONTEXT(context);
        return false;
    }

    std::uint32_t dialed = 0U;
    TEST_ASSERT(client.open_stream(&dialed));
    remote_exec::wire::ForwardDial dial;
    dial.forward_id = accept.forward_id;
    dial.stream_seq = accept.stream_seq;
    dial.peer = accept.peer;
    send_tlv(client, fd, dialed, MessageKind::ForwardDial, dial);

    std::atomic<bool> stop(false);
    const auto accepted_stream = opened.stream_id;
    bool relay_succeeded = false;
    std::string relay_failure;
    std::thread relay([&client,
                       fd,
                       &pending,
                       accepted_stream,
                       dialed,
                       &stop,
                       &relay_succeeded,
                       &relay_failure]() {
        relay_succeeded = relay_streams(
            client,
            fd,
            &pending,
            accepted_stream,
            dialed,
            &stop,
            10000UL,
            &relay_failure
        );
    });

    const SOCKET first = connect_endpoint_socket(bound, SOCK_DGRAM, IPPROTO_UDP);
    const SOCKET second = connect_endpoint_socket(bound, SOCK_DGRAM, IPPROTO_UDP);
    set_receive_timeout(first, 1000UL);
    set_receive_timeout(second, 1000UL);
    const char payload_a[] = "cpp-udp-a";
    const char payload_b[] = "cpp-udp-b";
    TEST_ASSERT_EQ((::send(first, payload_a, sizeof(payload_a) - 1U, 0)), (sizeof(payload_a) - 1U));
    TEST_ASSERT_EQ(
        (::send(second, payload_b, sizeof(payload_b) - 1U, 0)),
        (sizeof(payload_b) - 1U)
    );

    char buffer[128];
    const int read_a = ::recv(first, buffer, sizeof(buffer), 0);
    TEST_ASSERT(read_a > 0);
    TEST_ASSERT_EQ((std::string(buffer, static_cast<std::size_t>(read_a))), (payload_a));
    const int read_b = ::recv(second, buffer, sizeof(buffer), 0);
    TEST_ASSERT(read_b > 0);
    TEST_ASSERT_EQ((std::string(buffer, static_cast<std::size_t>(read_b))), (payload_b));

    stop.store(true);
    relay.join();
    test_assert::DiagnosticContext relay_context;
    relay_context.field("operation", "UDP mux stream relay")
        .field("socket", fd)
        .field("accepted_stream", accepted_stream)
        .field("dialed_stream", dialed)
        .field("failure_reason", relay_failure);
    TEST_ASSERT_WITH(relay_context, relay_succeeded);
    close_socket(first);
    close_socket(second);
    return true;
}

bool run_forward_interop(
    Connection& client,
    SOCKET fd,
    std::uint32_t control,
    const std::string& tcp_echo,
    const std::string& udp_echo
) {
    if (!tcp_echo.empty() && !run_tcp_forward_interop(client, fd, control, tcp_echo)) {
        test_assert::DiagnosticContext context;
        context.field("operation", "TCP forward interoperability")
            .field("socket", fd)
            .field("control_stream", control)
            .field("echo_endpoint", tcp_echo);
        TEST_RECORD_CONTEXT(context);
        return false;
    }
    if (!udp_echo.empty() && !run_udp_forward_interop(client, fd, control, udp_echo)) {
        test_assert::DiagnosticContext context;
        context.field("operation", "UDP forward interoperability")
            .field("socket", fd)
            .field("control_stream", control)
            .field("echo_endpoint", udp_echo);
        TEST_RECORD_CONTEXT(context);
        return false;
    }
    return true;
}

int run_mux_client(
    const std::string& endpoint,
    const std::string& expected_target,
    const std::string& expected_daemon_id,
    const std::string& tcp_echo,
    const std::string& udp_echo
) {
    const SOCKET fd = connect_mux_client(endpoint);
    Connection client(Mode::Client);
    reset_pending_events();

    std::uint32_t control = 0U;
    TEST_ASSERT(client.open_stream(&control));
    pump(client, fd);

    remote_exec::wire::Hello hello;
    hello.min_minor = remote_exec::contract::kMinProtocolMinor;
    hello.max_minor = remote_exec::contract::kMaxProtocolMinor;
    hello.broker_id = test_mux_peer::test_identity_id("cpp-mux-interop-client");
    send_tlv(client, fd, control, MessageKind::Hello, hello);

    MessageKind kind = MessageKind::Error;
    std::vector<std::uint8_t> body;
    TEST_ASSERT(read_one(client, fd, control, &kind, &body));
    TEST_ASSERT_EQ((kind), (MessageKind::Welcome));
    activate_candidate(client, fd, control, body);
    remote_exec::wire::Welcome welcome;
    std::string decode_error;
    TEST_ASSERT(remote_exec::mux::handshake_codec::decode_welcome(body, &welcome));
    TEST_ASSERT_EQ((welcome.protocol_minor), (remote_exec::contract::kMaxProtocolMinor));
    TEST_ASSERT_EQ((welcome.daemon_id), (expected_daemon_id));

    native_ping(client, fd, 7U);

    TEST_ASSERT_EQ((welcome.metadata.target), (expected_target));

    remote_exec::wire::ExecStartRequest start;
    start.cmd = "printf cpp-mux-interop";
    start.tty = false;
    const auto response = exec_control(client, fd, MessageKind::ExecOpen, start);
    const CollectedExec output = collect_exec(client, fd, response.daemon_session_id);
    TEST_ASSERT_EQ((output.exit_code), (0));
    TEST_ASSERT_NE((output.output.find("cpp-mux-interop")), (std::string::npos));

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
    TEST_ASSERT_EQ((attached_output.exit_code), (0));
    TEST_ASSERT_NE((attached_output.output.find("attach-done")), (std::string::npos));

    TEST_ASSERT(run_forward_interop(client, fd, control, tcp_echo, udp_echo));

    close_socket(fd);
    return 0;
}

std::string daemon_sibling_path(const char* test_program) {
    const std::string executable = test_program == nullptr ? "" : test_program;
    const std::string::size_type separator = executable.find_last_of('/');
    const std::string directory =
        separator == std::string::npos ? std::string() : executable.substr(0U, separator + 1U);
    const std::string short_daemon = directory + "DAEMON";
    if (test_fs::bundle_profile_enabled()
        && test_fs::exists(test_fs::path::physical(short_daemon))) {
        return short_daemon;
    }
    return directory + "remote-exec-daemon-cpp";
}

bool read_bound_endpoint(const test_fs::path& path, std::string* endpoint) {
    try {
        const std::string contents = test_fs::read_file_bytes(path);
        const std::string::size_type newline = contents.find('\n');
        if (newline == std::string::npos || newline == 0U)
            return false;
        *endpoint = contents.substr(0U, newline);
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

bool wait_for_child_exit(pid_t child, unsigned long timeout_ms, int* status) {
    const std::uint64_t deadline = platform::monotonic_ms() + timeout_ms;
    for (;;) {
        const pid_t waited = ::waitpid(child, status, WNOHANG);
        if (waited == child)
            return true;
        if (waited < 0 && errno != EINTR)
            return false;
        if (platform::monotonic_ms() >= deadline)
            return false;
        platform::sleep_ms(10UL);
    }
}

void stop_child_for_cleanup(pid_t child) {
    if (child <= 0)
        return;
    (void)::kill(child, SIGTERM);
    int status = 0;
    if (wait_for_child_exit(child, 3000UL, &status))
        return;
    (void)::kill(child, SIGKILL);
    while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {
    }
}

pid_t launch_test_daemon(const std::string& daemon, const std::string& config, int stderr_fd = -1) {
    const pid_t child = ::fork();
    TEST_ASSERT(child >= 0);
    if (child == 0) {
#if defined(REMOTE_EXEC_CPP_PLATFORM_LINUX) || defined(REMOTE_EXEC_CPP_PLATFORM_ANDROID)
        const pid_t parent = ::getppid();
        if (::prctl(PR_SET_PDEATHSIG, SIGTERM) != 0 || ::getppid() != parent)
            _exit(127);
#endif
        if (stderr_fd >= 0 && ::dup2(stderr_fd, STDERR_FILENO) < 0)
            _exit(127);
        if (stderr_fd >= 0 && stderr_fd != STDERR_FILENO)
            ::close(stderr_fd);
        ::execl(daemon.c_str(), daemon.c_str(), config.c_str(), (char*)nullptr);
        _exit(127);
    }

    return child;
}

void test_daemon_process_lifecycle(const char* test_program) {
    const test_fs::path root = test_fs::unique_test_root("cpp-daemon-lifecycle");
    test_fs::create_directories(root);
    const test_fs::path state_dir = root / "state";
    const test_fs::path output_dir = root / "output";
    const test_fs::path config_path = root / "daemon.ini";
    const test_fs::path bound_path = root / "bound.addr";
    const auto quoted = [](const std::string& value) { return "\"" + value + "\""; };
    std::string config = "target = cpp-daemon-lifecycle\n"
                         "daemon_id = 00000000-0000-4000-8000-0000000000c2\n"
                         "listen_host = 127.0.0.1\n"
                         "listen_port = 0\n"
                         "test_bound_addr_file = "
                         + quoted(bound_path.string()) + "\n"
                         + "default_workdir = " + quoted(root.string()) + "\n"
                         + "state_dir = " + quoted(state_dir.string()) + "\n";
#ifdef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
    config += "exec_output_dir = " + quoted(output_dir.string()) + "\n";
#endif
    const std::string daemon = daemon_sibling_path(test_program);
    const auto stderr_path = root / "stderr.log";
    test_fs::write_file_bytes(config_path, config + "exec_replay_storage = invalid\n");
    {
        ScopedFile diagnostic(path_utils::open_file(stderr_path.string(), "wb"));
        TEST_ASSERT(diagnostic.valid());
        const int descriptor = fileno(diagnostic.get());
        TEST_ASSERT(descriptor >= 0);
        const auto invalid = launch_test_daemon(daemon, config_path.string(), descriptor);
        int status = 0;
        if (!wait_for_child_exit(invalid, 10000UL, &status)) {
            stop_child_for_cleanup(invalid);
            TEST_FAIL_MESSAGE("daemon did not exit after rejecting its config");
        }
        TEST_ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == 1);
    }
    const auto diagnostic = test_fs::read_file_bytes(stderr_path);
    TEST_ASSERT_NE((diagnostic.find("exec_replay_storage must be")), (std::string::npos));
    TEST_ASSERT(!test_fs::exists(bound_path));
    TEST_ASSERT(!test_fs::exists(state_dir));

    test_fs::write_file_bytes(config_path, config);
    const auto child = launch_test_daemon(daemon, config_path.string());
    pid_t daemon_pid = child;
    int child_status = 0;
    std::string endpoint;
    bool ready = false;
    const std::uint64_t startup_deadline =
        platform::monotonic_ms() + test_assert::timeout_ms(10000UL);
    while (!ready && platform::monotonic_ms() < startup_deadline) {
        const pid_t waited = ::waitpid(daemon_pid, &child_status, WNOHANG);
        if (waited == daemon_pid) {
            daemon_pid = -1;
            break;
        }
        if (waited < 0 && errno != EINTR)
            break;
        ready = read_bound_endpoint(bound_path, &endpoint);
        if (!ready)
            platform::sleep_ms(10UL);
    }
    if (!ready) {
        stop_child_for_cleanup(daemon_pid);
        TEST_FAIL_MESSAGE("daemon did not publish its bound listener address");
    }
    TEST_ASSERT_EQ((test_fs::exists(root / "identity.lck")), (file_locks_enabled()));
    TEST_ASSERT_EQ((test_fs::exists(state_dir / "state.lck")), (file_locks_enabled()));
#ifdef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
    TEST_ASSERT_EQ((test_fs::exists(output_dir / "transcr.lck")), (file_locks_enabled()));
#else
    TEST_ASSERT(!test_fs::exists(output_dir));
#endif

    const SOCKET client_fd = connect_mux_client(endpoint);
    Connection client(Mode::Client);
    reset_pending_events();
    std::uint32_t control = 0U;
    TEST_ASSERT(client.open_stream(&control));
    pump(client, client_fd);
    send_tlv(client, client_fd, control, MessageKind::Hello, hello_body("lifecycle-broker"));
    MessageKind kind = MessageKind::Error;
    std::vector<std::uint8_t> body;
    TEST_ASSERT(read_one(client, client_fd, control, &kind, &body));
    TEST_ASSERT_EQ((kind), (MessageKind::Welcome));
    const remote_exec::wire::Welcome welcome = decode_welcome(body);
    TEST_ASSERT_EQ((welcome.metadata.target), ("cpp-daemon-lifecycle"));
    activate_candidate(client, client_fd, control, body);
    native_ping(client, client_fd, 901U);
    close_socket(client_fd);

    bool lock_held = false;
    try {
        StateLock duplicate(state_dir.string());
    } catch (const std::runtime_error& error) {
        lock_held = std::string(error.what()).find("already in use") != std::string::npos;
    }
    TEST_ASSERT_EQ((lock_held), (file_locks_enabled()));

    TEST_ASSERT_EQ((::kill(daemon_pid, SIGTERM)), (0));
    const bool exited = wait_for_child_exit(daemon_pid, 10000UL, &child_status);
    if (!exited) {
        stop_child_for_cleanup(daemon_pid);
        TEST_FAIL_MESSAGE("daemon did not exit after SIGTERM");
    }
    daemon_pid = -1;
    TEST_ASSERT(WIFEXITED(child_status));
    TEST_ASSERT_EQ((WEXITSTATUS(child_status)), (0));

    {
        StateLock reacquired(state_dir.string());
    }
    test_fs::remove_all(root);
}

#endif

} // namespace

static void test_ownership_quotas() {
    MuxOwnership ownership(1UL);
    std::string error;
    const auto owner_b = std::make_shared<MuxBrokerOwner>("broker-b");

    TEST_ASSERT(ownership.reserve_forward("broker-a", &error));
    TEST_ASSERT(!ownership.reserve_forward("broker-a", &error));
    TEST_ASSERT(ownership.reserve_forward("broker-b", &error));
    ownership.release_forward("broker-a");
    TEST_ASSERT(ownership.reserve_forward("broker-a", &error));

    const auto transcript_owner = std::make_shared<MuxBrokerOwner>("broker-a");
    ownership.expire_owner(transcript_owner);
    TEST_ASSERT(transcript_owner->is_expired());

    std::shared_ptr<MuxOwnership> registry_ownership(new MuxOwnership(1UL));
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
    TEST_ASSERT_EQ((registry->acquire("broker-a", registration, &error, &quota)), (role));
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
    std::shared_ptr<MuxOwnership> ownership(new MuxOwnership(1UL));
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
    auto ownership = std::make_shared<MuxOwnership>(1UL);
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
        TEST_ASSERT_EQ(
            (removed_ready.wait_for(std::chrono::milliseconds(20))),
            (std::future_status::timeout)
        );
        blocked.release();
        TEST_ASSERT_EQ(
            (abandoned_ready.wait_for(std::chrono::milliseconds(test_assert::timeout_ms(3000UL)))),
            (std::future_status::ready)
        );
        TEST_ASSERT_EQ(
            (removed_ready.wait_for(std::chrono::milliseconds(test_assert::timeout_ms(3000UL)))),
            (std::future_status::ready)
        );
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
    TEST_ASSERT_EQ(
        (bound_ready.wait_for(std::chrono::milliseconds(test_assert::timeout_ms(3000UL)))),
        (std::future_status::ready)
    );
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
    TEST_ASSERT_EQ(
        (same_listener_ready.wait_for(std::chrono::milliseconds(test_assert::timeout_ms(3000UL)))),
        (std::future_status::ready)
    );
    TEST_ASSERT_EQ((same_listener_ready.get()), (endpoint));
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
    TEST_ASSERT_EQ(
        (rebound_ready.wait_for(std::chrono::milliseconds(test_assert::timeout_ms(3000UL)))),
        (std::future_status::ready)
    );
    TEST_ASSERT_EQ((rebound_ready.get()), (endpoint));
    const auto removed = std::make_shared<std::promise<void>>();
    auto removed_ready = removed->get_future();
    on_loop(first_loop, [&]() {
        first->remove_forward_async(request.forward_id, [removed]() { removed->set_value(); });
    });
    TEST_ASSERT_EQ(
        (removed_ready.wait_for(std::chrono::milliseconds(test_assert::timeout_ms(3000UL)))),
        (std::future_status::ready)
    );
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
                TEST_ASSERT_EQ((error.code()), (remote_exec::contract::RpcErrorCode::PortInUse));
                TEST_ASSERT(error.system().has);
                TEST_ASSERT_EQ((error.system().value.kind), ("address_in_use"));
                TEST_ASSERT(error.system().value.os_code.has);
                TEST_ASSERT(error.system().value.endpoint.has);
                TEST_ASSERT_EQ((error.system().value.endpoint.value), (endpoint));
                occupied = true;
            }
            TEST_ASSERT(occupied);
        };

        Connection first(Mode::Client);
        const auto first_fd = connect_mux_service(service, loop, 1U, "same-owner", first);
        const auto owner = service.observe(test_mux_peer::test_identity_id("same-owner"))->owner;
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
        close_socket(first_fd);
        const auto detached = platform::monotonic_ms();
        // Exercise the former ten-second expiry using the real service's
        // registry and bound socket, without waiting for wall-clock time.
        on_loop(loop, [&]() { service.expire_detached_forwards_for_testing(detached + 11000U); });
        expect_bound(endpoint);
        Connection resumed(Mode::Client);
        const auto resumed_fd = connect_mux_service(service, loop, 2U, "same-owner", resumed);
        TEST_ASSERT_EQ(
            (service.observe(test_mux_peer::test_identity_id("same-owner"))->owner),
            (owner)
        );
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
        TEST_ASSERT_EQ((recovered), (endpoint));

        on_loop(loop, [&]() { service.close_shard(0U); });
        close_socket(resumed_fd);
        const auto orphaned = platform::monotonic_ms();
        Connection unclaimed(Mode::Client);
        const auto unclaimed_fd = connect_mux_service(service, loop, 3U, "same-owner", unclaimed);
        TEST_ASSERT_EQ(
            (service.observe(test_mux_peer::test_identity_id("same-owner"))->owner),
            (owner)
        );
        const auto ttl_ms = static_cast<std::uint64_t>(ttl_seconds) * 1000U;
        on_loop(loop, [&]() {
            service.expire_detached_forwards_for_testing(orphaned + ttl_ms - 1000U);
        });
        expect_bound(endpoint);
        // Reconnecting the owner cancels its disconnect deadline but does not
        // renew a listener whose forward ID was never registered again.
        on_loop(loop, [&]() {
            service.expire_owners_for_testing(orphaned + ttl_ms + 1U);
            TEST_ASSERT(!owner->is_expired());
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
        TEST_ASSERT_EQ((recovered), (endpoint)); // Expiry also released the one-role quota.
        native_ping(unclaimed, unclaimed_fd, 701U);
        on_loop(loop, [&]() {
            service.close_all();
            loop.stop();
        });
        worker.join();
        close_socket(unclaimed_fd);
    }
}

void test_broker_liveness_and_disconnected_owner_deadlines() {
    DaemonConfig config;
    config.target = "liveness-test";
    config.default_workdir = ".";
    config.liveness_interval_ms = 100UL;
    config.liveness_timeout_ms = 500UL;
    config.liveness_missed_pongs = 3UL;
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
    on_loop(loop, [&]() {
        silent_owner = service.observe(test_mux_peer::test_identity_id("blackhole"))->owner;
    });
    // Stop servicing the transport while it stays open: daemon probes must
    // produce a real close and only then begin the independent TTL.
    const auto deadline = platform::monotonic_ms() + test_assert::timeout_ms(8000UL);
    while (!silent_owner->is_expired() && platform::monotonic_ms() < deadline)
        platform::sleep_ms(2U);
    TEST_ASSERT(silent_owner->is_expired());
    close_socket(silent_fd);
    Connection responsive(Mode::Client);
    const auto responsive_fd = connect_mux_service(service, loop, 2U, "responsive", responsive);
    std::shared_ptr<MuxBrokerOwner> responsive_owner;
    on_loop(loop, [&]() {
        responsive_owner = service.observe(test_mux_peer::test_identity_id("responsive"))->owner;
    });
    // Client processing answers native Ping even with no business output.
    const auto pong_until = platform::monotonic_ms() + 1100U;
    while (platform::monotonic_ms() < pong_until) {
        native_ping(responsive, responsive_fd, 123U);
        platform::sleep_ms(5U);
    }
    TEST_ASSERT(!responsive_owner->is_expired());
    on_loop(loop, [&]() {
        service.close_all();
        loop.stop();
    });
    worker.join();
    close_socket(responsive_fd);

    // Synthetic monotonic deadlines exercise the full default hour, plus
    // connection replacement fencing, without sleeping for that duration.
    EventLoop clock_loop;
    config.broker_disconnect_ttl_seconds = 3600UL;
    std::vector<EventLoop*> clock_loops{&clock_loop};
    MuxService clock(config, metadata, nullptr, &pool, clock_loops, [](std::size_t) {});
    auto install = [&](std::uint64_t id) {
        SOCKET pair[2];
        test_net::connected_pair(pair);
        TEST_ASSERT(socket_set_nonblocking(pair[0], true));
        TEST_ASSERT(clock.adopt(id, 0U, make_socket_stream(UniqueSocket(pair[0])), ""));
        const auto committed = clock.activate(id, "owner", clock.observe("owner"));
        TEST_ASSERT(committed);
        close_socket(pair[1]);
        return committed->owner;
    };
    const auto old = install(10U);
    clock.on_closed(10U);
    const auto after = platform::monotonic_ms();
    clock.expire_owners_for_testing(after + 3599000U);
    TEST_ASSERT(!old->is_expired());
    TEST_ASSERT_EQ((install(11U)), (old));
    clock.on_closed(10U); // Late closure of replaced connection has no authority.
    clock.expire_owners_for_testing(after + 3600001U);
    TEST_ASSERT(!old->is_expired());
    clock.on_closed(11U);
    clock.expire_owners_for_testing(platform::monotonic_ms() + 3600001U);
    TEST_ASSERT(old->is_expired());
    const auto replacement = install(12U);
    TEST_ASSERT(replacement != old && !replacement->is_expired());
    clock.on_closed(11U);
    TEST_ASSERT(!replacement->is_expired());
    clock.close_all();
}

#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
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
        exec.start_async(
            remote_exec::wire::ExecOpen::start(std::move(request)),
            test_mux_peer::connection_lease(owner),
            [promise](const ExecRpcOutcome& outcome) { promise->set_value(outcome); }
        );
        TEST_ASSERT_EQ(
            (future.wait_for(std::chrono::milliseconds(test_assert::timeout_ms(3000UL)))),
            (std::future_status::ready)
        );
        const auto result = future.get();
        if (!result.has_error)
            TEST_ASSERT(exec.adopt_session(
                result.response.daemon_session_id,
                test_mux_peer::connection_lease(owner)
            ));
        return result;
    };
    auto touch = [&exec](const std::string& id, const ExecOwner& owner) {
        ExecInputRequest request;
        request.daemon_session_id = id;
        const auto promise = std::make_shared<std::promise<ExecRpcOutcome>>();
        auto future = promise->get_future();
        write_exec_service(
            exec,
            request,
            test_mux_peer::connection_lease(owner),
            [promise](const ExecRpcOutcome& outcome) { promise->set_value(outcome); }
        );
        TEST_ASSERT_EQ(
            (future.wait_for(std::chrono::milliseconds(test_assert::timeout_ms(3000UL)))),
            (std::future_status::ready)
        );
        return future.get();
    };
    const auto control_result = [](const std::function<void(const ExecCallback&)>& submit) {
        const auto promise = std::make_shared<std::promise<ExecRpcOutcome>>();
        auto future = promise->get_future();
        submit([promise](const ExecRpcOutcome& result) { promise->set_value(result); });
        TEST_ASSERT_EQ(
            (future.wait_for(std::chrono::milliseconds(test_assert::timeout_ms(3000UL)))),
            (std::future_status::ready)
        );
        return future.get();
    };
    {
        const auto lease = std::make_shared<MuxConnectionLease>(75U, owner_a);
        const auto provisional = control_result([&](const ExecCallback& done) {
            remote_exec::wire::ExecStartRequest request;
            request.cmd = "sleep 30";
            exec.start_async(remote_exec::wire::ExecOpen::start(std::move(request)), lease, done);
        });
        TEST_ASSERT(!provisional.has_error);
        RpcFailure error;
        const auto output = exec.authorized_output(
            provisional.response.daemon_session_id,
            test_mux_peer::connection_lease(owner_a),
            &error
        );
        TEST_ASSERT(output);
        TEST_ASSERT(!touch(provisional.response.daemon_session_id, owner_a).has_error);
        lease->revoke();
        TEST_ASSERT(!exec.adopt_session(provisional.response.daemon_session_id, lease));
        const auto abandoned = std::make_shared<std::promise<void>>();
        auto finished = abandoned->get_future();
        exec.abandon_async(provisional.response.daemon_session_id, [abandoned]() {
            abandoned->set_value();
        });
        TEST_ASSERT_EQ(
            (finished.wait_for(std::chrono::milliseconds(test_assert::timeout_ms(3000UL)))),
            (std::future_status::ready)
        );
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
        request.cmd = "touch " + test_fs::name_string("replaced-pool-job-started");
        exec.start_async(
            remote_exec::wire::ExecOpen::start(std::move(request)),
            lease,
            [reply](const ExecRpcOutcome& result) { reply->set_value(result); }
        );
        on_loop(loop, [&]() { lease->revoke(); });
        blocked.release();
        TEST_ASSERT_EQ(
            (outcome.wait_for(std::chrono::milliseconds(test_assert::timeout_ms(3000UL)))),
            (std::future_status::ready)
        );
        const auto result = outcome.get();
        TEST_ASSERT(
            result.has_error
            && result.error.code == remote_exec::contract::RpcErrorCode::DaemonUnavailable
        );
        TEST_ASSERT(!test_fs::exists(root / "replaced-pool-job-started"));
    }
    const auto first = start("sleep 30", owner_a);
    TEST_ASSERT(!first.has_error);
    RpcFailure auth_error;
    const auto revoked_lease = test_mux_peer::connection_lease(owner_a);
    revoked_lease->revoke();
    TEST_ASSERT(
        !exec.authorized_output(first.response.daemon_session_id, revoked_lease, &auth_error)
    );
    TEST_ASSERT_EQ((auth_error.code), (remote_exec::contract::RpcErrorCode::DaemonUnavailable));
    TEST_ASSERT(!exec.authorized_output(first.response.daemon_session_id, {}, &auth_error));
    TEST_ASSERT_EQ((auth_error.code), (remote_exec::contract::RpcErrorCode::DaemonUnavailable));
    // Losing the old connection does not retire its owner's retained source.
    TEST_ASSERT(exec.authorized_output(
        first.response.daemon_session_id,
        test_mux_peer::connection_lease(owner_a),
        &auth_error
    ));
    TEST_ASSERT(!exec.authorized_output(
        first.response.daemon_session_id,
        test_mux_peer::connection_lease(owner_b),
        &auth_error
    ));
    TEST_ASSERT_EQ((auth_error.code), (remote_exec::contract::RpcErrorCode::Unauthorized));
    const auto other_generation = std::make_shared<MuxBrokerOwner>(owner_a->principal);
    TEST_ASSERT(!exec.authorized_output(
        first.response.daemon_session_id,
        test_mux_peer::connection_lease(other_generation),
        &auth_error
    ));
    TEST_ASSERT_EQ((auth_error.code), (remote_exec::contract::RpcErrorCode::Unauthorized));
    const auto wrong_generation_touch = touch(first.response.daemon_session_id, other_generation);
    TEST_ASSERT(
        wrong_generation_touch.has_error
        && wrong_generation_touch.error.code == remote_exec::contract::RpcErrorCode::Unauthorized
    );
    TEST_ASSERT(
        !exec.authorized_output("missing", test_mux_peer::connection_lease(owner_a), &auth_error)
    );
    TEST_ASSERT_EQ((auth_error.code), (remote_exec::contract::RpcErrorCode::UnknownSession));
    const auto missing_session_release = control_result([&](const ExecCallback& done) {
        exec.release_async(
            "missing",
            test_mux_peer::connection_lease(owner_a),
            remote_exec::wire::ExecReleaseMode::abandon(
                remote_exec::wire::ExecCloseCause::Abandoned
            ),
            done
        );
    });
    TEST_ASSERT(!missing_session_release.has_error);
    const auto unauthorized_touch = touch(first.response.daemon_session_id, owner_b);
    TEST_ASSERT(
        unauthorized_touch.has_error
        && unauthorized_touch.error.code == remote_exec::contract::RpcErrorCode::Unauthorized
    );
    const auto unauthorized_stop = control_result([&](const ExecCallback& done) {
        exec.stop_async(
            first.response.daemon_session_id,
            test_mux_peer::connection_lease(owner_b),
            remote_exec::wire::ExecCloseCause::Cancelled,
            done
        );
    });
    TEST_ASSERT(
        unauthorized_stop.has_error
        && unauthorized_stop.error.code == remote_exec::contract::RpcErrorCode::Unauthorized
    );
    const auto unauthorized_release = control_result([&](const ExecCallback& done) {
        exec.release_async(
            first.response.daemon_session_id,
            test_mux_peer::connection_lease(owner_b),
            remote_exec::wire::ExecReleaseMode::abandon(
                remote_exec::wire::ExecCloseCause::Abandoned
            ),
            done
        );
    });
    TEST_ASSERT(
        unauthorized_release.has_error
        && unauthorized_release.error.code == remote_exec::contract::RpcErrorCode::Unauthorized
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
            request.cmd = "touch " + test_fs::name_string("replaced-lease-started");
            exec.start_async(
                remote_exec::wire::ExecOpen::start(std::move(request)),
                lease,
                [replies](const ExecRpcOutcome& result) { replies[0]->set_value(result); }
            );
            ExecInputRequest write;
            write.daemon_session_id = first.response.daemon_session_id;
            write_exec_service(
                exec,
                write,
                lease,
                [replies](const ExecRpcOutcome& result) { replies[1]->set_value(result); },
                DEFAULT_REQUEST_TIMEOUT_MS
            );
            exec.stop_async(
                first.response.daemon_session_id,
                lease,
                remote_exec::wire::ExecCloseCause::Cancelled,
                [replies](const ExecRpcOutcome& result) { replies[2]->set_value(result); }
            );
            exec.release_async(
                first.response.daemon_session_id,
                lease,
                remote_exec::wire::ExecReleaseMode::abandon(
                    remote_exec::wire::ExecCloseCause::Abandoned
                ),
                [replies](const ExecRpcOutcome& result) { replies[3]->set_value(result); }
            );
            lease->revoke();
        });
        for (auto& outcome : outcomes) {
            TEST_ASSERT_EQ(
                (outcome.wait_for(std::chrono::milliseconds(test_assert::timeout_ms(3000UL)))),
                (std::future_status::ready)
            );
            const auto result = outcome.get();
            TEST_ASSERT(
                result.has_error
                && result.error.code == remote_exec::contract::RpcErrorCode::DaemonUnavailable
            );
        }
        TEST_ASSERT(!test_fs::exists(root / "replaced-lease-started"));
        TEST_ASSERT(!exec.find_output(first.response.daemon_session_id)->terminal());
        TEST_ASSERT(!touch(first.response.daemon_session_id, owner_a).has_error);
    }
    const auto other = start("sleep 30", owner_b);
    TEST_ASSERT(
        other.has_error
        && other.error.code == remote_exec::contract::RpcErrorCode::ExecSessionLimitExceeded
    );
    TEST_ASSERT(other.error.quota.has);
    TEST_ASSERT_EQ((other.error.quota.value.scope), ("daemon"));
    TEST_ASSERT_EQ((other.error.quota.value.resource), ("sessions"));
    TEST_ASSERT_EQ((other.error.details.get("limit")), (nullptr));
    // Mapping loss on a connected owner can no longer strand its own daemon
    // capacity: daemon admission retires the unattached LRU source itself.
    const auto replacement = start("sleep 30", owner_a);
    TEST_ASSERT(!replacement.has_error);
    TEST_ASSERT(!exec.find_output(first.response.daemon_session_id));
    owner_a->expire();
    const auto evicted = std::make_shared<std::promise<void>>();
    auto evicted_ready = evicted->get_future();
    exec.evict_owner_async(owner_a, [evicted]() { evicted->set_value(); });
    TEST_ASSERT_EQ(
        (evicted_ready.wait_for(std::chrono::milliseconds(test_assert::timeout_ms(3000UL)))),
        (std::future_status::ready)
    );
    TEST_ASSERT(!exec.find_output(replacement.response.daemon_session_id));
    const auto recovered = start("true", owner_b);
    TEST_ASSERT(!recovered.has_error);
    const auto completed_replay = exec.find_output(recovered.response.daemon_session_id);
    const auto completed_deadline = platform::monotonic_ms() + test_assert::timeout_ms(3000UL);
    while (!completed_replay->terminal() && platform::monotonic_ms() < completed_deadline)
        platform::sleep_ms(1UL);
    TEST_ASSERT(completed_replay->terminal());
    TEST_ASSERT(!touch(recovered.response.daemon_session_id, owner_b).has_error);
    // A blocked PTY write never holds a fetch/activity ACK behind stdin or
    // occupies shared workers. The backend deadline ends the physical write.
    const auto ready_file = root / "stdin-ready";
    const auto tty = start(
        "stty raw -echo; touch " + test_fs::name_string("stdin-ready") + "; exec sleep 30",
        owner_b,
        true
    );
    TEST_ASSERT(!tty.has_error);
    const auto ready_deadline = platform::monotonic_ms() + test_assert::timeout_ms(3000UL);
    while (!test_fs::exists(ready_file) && platform::monotonic_ms() < ready_deadline)
        platform::sleep_ms(1UL);
    TEST_ASSERT(test_fs::exists(ready_file));
    ExecInputRequest write;
    write.daemon_session_id = tty.response.daemon_session_id;
    write.chars = std::string(1024U * 1024U, 'x');
    const auto written = std::make_shared<std::promise<ExecRpcOutcome>>();
    auto written_ready = written->get_future();
    write_exec_service(
        exec,
        write,
        test_mux_peer::connection_lease(owner_b),
        [written](const ExecRpcOutcome& outcome) { written->set_value(outcome); }
    );
    write.chars.clear();
    const auto queued = std::make_shared<std::promise<ExecRpcOutcome>>();
    auto queued_ready = queued->get_future();
    write_exec_service(
        exec,
        write,
        test_mux_peer::connection_lease(owner_b),
        [queued](const ExecRpcOutcome& outcome) { queued->set_value(outcome); }
    );
    const auto unrelated = std::make_shared<std::promise<void>>();
    auto unrelated_ready = unrelated->get_future();
    TEST_ASSERT(pool.post([unrelated]() { unrelated->set_value(); }));
    TEST_ASSERT_EQ(
        (unrelated_ready.wait_for(std::chrono::seconds(1))),
        (std::future_status::ready)
    );
    TEST_ASSERT_EQ((queued_ready.wait_for(std::chrono::seconds(1))), (std::future_status::ready));
    TEST_ASSERT(!queued_ready.get().has_error);
    TEST_ASSERT_EQ((written_ready.wait_for(std::chrono::seconds(2))), (std::future_status::ready));
    TEST_ASSERT(written_ready.get().has_error);
    TEST_ASSERT(!touch(tty.response.daemon_session_id, owner_b).has_error);
    const auto old_owner = owner_b;
    old_owner->expire();
    const auto expired_touch = touch(tty.response.daemon_session_id, old_owner);
    TEST_ASSERT(
        expired_touch.has_error
        && expired_touch.error.code == remote_exec::contract::RpcErrorCode::DaemonUnavailable
    );
    TEST_ASSERT(!exec.authorized_output(
        tty.response.daemon_session_id,
        test_mux_peer::connection_lease(old_owner),
        &auth_error
    ));
    TEST_ASSERT_EQ((auth_error.code), (remote_exec::contract::RpcErrorCode::DaemonUnavailable));
    const auto expired_stop = control_result([&](const ExecCallback& done) {
        exec.stop_async(
            tty.response.daemon_session_id,
            test_mux_peer::connection_lease(old_owner),
            remote_exec::wire::ExecCloseCause::Cancelled,
            done
        );
    });
    TEST_ASSERT(
        expired_stop.has_error
        && expired_stop.error.code == remote_exec::contract::RpcErrorCode::DaemonUnavailable
    );
    const auto expired_release = control_result([&](const ExecCallback& done) {
        exec.release_async(
            tty.response.daemon_session_id,
            test_mux_peer::connection_lease(old_owner),
            remote_exec::wire::ExecReleaseMode::abandon(
                remote_exec::wire::ExecCloseCause::Abandoned
            ),
            done
        );
    });
    TEST_ASSERT(
        expired_release.has_error
        && expired_release.error.code == remote_exec::contract::RpcErrorCode::DaemonUnavailable
    );
    const auto fresh_epoch = std::make_shared<MuxBrokerOwner>(old_owner->principal);
    const auto old_source_touch = touch(tty.response.daemon_session_id, fresh_epoch);
    TEST_ASSERT(
        old_source_touch.has_error
        && old_source_touch.error.code == remote_exec::contract::RpcErrorCode::Unauthorized
    );
    const auto ttl_done = std::make_shared<std::promise<void>>();
    auto ttl_ready = ttl_done->get_future();
    exec.evict_owner_async(old_owner, [ttl_done]() { ttl_done->set_value(); });
    TEST_ASSERT_EQ(
        (ttl_ready.wait_for(std::chrono::milliseconds(test_assert::timeout_ms(3000UL)))),
        (std::future_status::ready)
    );
    TEST_ASSERT(!exec.find_output(tty.response.daemon_session_id));
    const auto new_owner = std::make_shared<MuxBrokerOwner>("owner-b");
    const auto cleanup_source = start("true", new_owner);
    TEST_ASSERT(!cleanup_source.has_error);
    const auto replaced_touch = touch(cleanup_source.response.daemon_session_id, old_owner);
    TEST_ASSERT(
        replaced_touch.has_error
        && replaced_touch.error.code == remote_exec::contract::RpcErrorCode::DaemonUnavailable
    );
    const auto cleanup_replay = exec.find_output(cleanup_source.response.daemon_session_id);
    const auto cleanup_deadline = platform::monotonic_ms() + test_assert::timeout_ms(3000UL);
    while (!cleanup_replay->terminal() && platform::monotonic_ms() < cleanup_deadline)
        platform::sleep_ms(1UL);
    TEST_ASSERT(cleanup_replay->terminal());
    const test_fs::path replay_path(cleanup_replay->path());
    test_fs::FileCleanupFault replay_fault(replay_path);
    const auto retirement = control_result([&](const ExecCallback& done) {
        exec.release_async(
            cleanup_source.response.daemon_session_id,
            test_mux_peer::connection_lease(new_owner),
            remote_exec::wire::ExecReleaseMode::committed(cleanup_replay->terminal()->final_offset),
            done
        );
    });
    TEST_ASSERT(retirement.has_error);
    TEST_ASSERT_EQ(retirement.error.code, remote_exec::contract::RpcErrorCode::Internal);
    TEST_ASSERT(retirement.error.operation.has);
    TEST_ASSERT_EQ(retirement.error.operation.value, "exec_cleanup");
    TEST_ASSERT(!remote_exec::contract::error_spec(retirement.error.code)->retryable);
    TEST_ASSERT(test_fs::is_directory(replay_path));
    TEST_ASSERT(!exec.find_output(cleanup_source.response.daemon_session_id));
    const auto unrelated_owner = std::make_shared<MuxBrokerOwner>("owner-c");
    const auto missing_release = control_result([&](const ExecCallback& done) {
        exec.release_async(
            cleanup_source.response.daemon_session_id,
            test_mux_peer::connection_lease(new_owner),
            remote_exec::wire::ExecReleaseMode::abandon(
                remote_exec::wire::ExecCloseCause::Abandoned
            ),
            done
        );
    });
    TEST_ASSERT(!missing_release.has_error);
    TEST_ASSERT(!start("true", unrelated_owner).has_error);
    replay_fault.restore();

    loop.post([&loop, &exec]() {
        exec.cancel_all();
        loop.stop();
    });
    loop_thread.join();
    test_fs::remove_all(root);
}

#endif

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
    MuxRpc mux_rpc(config, metadata, test_mux_peer::path_context(config, sandbox));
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
        &mux_rpc
    );

    SOCKET fds[2];
    test_net::connected_pair(fds);
    TEST_ASSERT(socket_set_nonblocking(fds[0], true));
    service.adopt(1U, 0U, fragmented_stream(fds[0]), std::string());
    std::thread loop_thread([&loop]() { loop.run(); });
    const SOCKET client_fd = fds[1];

    Connection client(Mode::Client);
    reset_pending_events();
    std::uint32_t control = 0U;
    TEST_ASSERT(client.open_stream(&control));
    pump(client, client_fd);
    send_tlv(client, client_fd, control, MessageKind::Hello, hello_body("broker-a"));
    MessageKind kind = MessageKind::Error;
    std::vector<std::uint8_t> body;
    TEST_ASSERT(read_one(client, client_fd, control, &kind, &body));
    TEST_ASSERT_EQ((kind), (MessageKind::Welcome));
    activate_candidate(client, client_fd, control, body);

    {
        PoolGate blocked(pool, 2U);
        std::uint32_t pending = 0U, removing = 0U;
        TEST_ASSERT(client.open_stream(&pending));
        send_tlv(client, client_fd, pending, MessageKind::ForwardRegister, [&]() {
            remote_exec::wire::ForwardRegister request;
            request.forward_id = "fwd-pending";
            request.role = remote_exec::wire::ForwardRole::Listen;
            request.protocol = remote_exec::wire::ForwardProtocol::Tcp;
            request.listen_endpoint = "127.0.0.1:0";
            request.connect_endpoint = "127.0.0.1:9";
            return request;
        }());
        native_ping(client, client_fd, 301U);
        TEST_ASSERT(client.open_stream(&removing));
        send_tlv(client, client_fd, removing, MessageKind::ForwardRemove, [&]() {
            remote_exec::wire::ForwardRemove request;
            request.forward_id = "fwd-pending";
            return request;
        }());
        native_ping(client, client_fd, 302U);
        blocked.release();
        TEST_ASSERT(read_one(client, client_fd, pending, &kind, &body));
        TEST_ASSERT_EQ((kind), (MessageKind::ForwardRegisterAck));
        const auto pending_ack = decode_tlv<remote_exec::wire::ForwardRegisterAck>(body);
        TEST_ASSERT(pending_ack.error.has);
        TEST_ASSERT_EQ((pending_ack.error.value.code), ("unavailable"));
        TEST_ASSERT(read_one(client, client_fd, removing, &kind, &body));
        TEST_ASSERT_EQ((kind), (MessageKind::ForwardRemoveAck));
    }

    std::uint32_t register_one = 0U;
    TEST_ASSERT(client.open_stream(&register_one));
    send_tlv(client, client_fd, register_one, MessageKind::ForwardRegister, [&]() {
        remote_exec::wire::ForwardRegister request;
        request.forward_id = "fwd-one";
        request.role = remote_exec::wire::ForwardRole::Listen;
        request.protocol = remote_exec::wire::ForwardProtocol::Tcp;
        request.listen_endpoint = "127.0.0.1:0";
        request.connect_endpoint = "127.0.0.1:9";
        return request;
    }());
    TEST_ASSERT(client.finish_stream(register_one));
    pump(client, client_fd);
    TEST_ASSERT(read_one(client, client_fd, register_one, &kind, &body));
    TEST_ASSERT_EQ((kind), (MessageKind::ForwardRegisterAck));
    auto first = decode_tlv<remote_exec::wire::ForwardRegisterAck>(body);
    TEST_ASSERT(!first.error.has);

    std::uint32_t register_two = 0U;
    TEST_ASSERT(client.open_stream(&register_two));
    send_tlv(client, client_fd, register_two, MessageKind::ForwardRegister, [&]() {
        remote_exec::wire::ForwardRegister request;
        request.forward_id = "fwd-two";
        request.role = remote_exec::wire::ForwardRole::Listen;
        request.protocol = remote_exec::wire::ForwardProtocol::Tcp;
        request.listen_endpoint = "127.0.0.1:0";
        request.connect_endpoint = "127.0.0.1:9";
        return request;
    }());
    TEST_ASSERT(client.finish_stream(register_two));
    pump(client, client_fd);
    TEST_ASSERT(read_one(client, client_fd, register_two, &kind, &body));
    TEST_ASSERT_EQ((kind), (MessageKind::ForwardRegisterAck));
    const auto second = decode_tlv<remote_exec::wire::ForwardRegisterAck>(body);
    TEST_ASSERT(second.error.has && second.error.value.quota.has);
    TEST_ASSERT_EQ((second.error.value.code), ("forward_limit_exceeded"));
    TEST_ASSERT_EQ((second.error.value.quota.value.scope), ("broker"));
    TEST_ASSERT_EQ((second.error.value.quota.value.resource), ("forward_streams"));

    loop.post([&service, &loop]() {
        service.close_all();
        loop.stop();
    });
    loop_thread.join();
    close_socket(client_fd);
    test_fs::remove_all(root);
}

#if defined(REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK)                                                   \
    && !defined(REMOTE_EXEC_CPP_TEST_EXCLUDE_TRANSCRIPT_STORE)
void test_transcript_soft_broker_quota_rotates_and_acknowledges_over_mux() {
    const test_fs::path root = test_fs::unique_test_root("cpp-transcript-quota");
    test_fs::create_directory_if_missing(root.string());
    TranscriptStore::Config store_config;
    store_config.dir = root.string();
    store_config.max_transcript_bytes_per_broker = 4U;
    std::shared_ptr<TranscriptStore> store(new TranscriptStore(store_config));

    {
        DaemonConfig config;
        config.target = "cpp-transcript-quota";
        config.daemon_id = "cpp-transcript-quota-daemon";
        config.max_transcript_bytes_per_broker = 4U;

        AppMetadata metadata;
        metadata.daemon_instance_id = "cpp-transcript-quota-instance";
        metadata.hostname = "cpp-transcript-quota-host";
        metadata.capabilities = DaemonCapabilities();

        AppSandboxState sandbox;
        MuxRpc mux_rpc(config, metadata, test_mux_peer::path_context(config, sandbox));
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
            &mux_rpc,
            store
        );

        SOCKET fds[2];
        test_net::connected_pair(fds);
        TEST_ASSERT(socket_set_nonblocking(fds[0], true));
        service.adopt(1U, 0U, fragmented_stream(fds[0]), std::string());
        std::thread loop_thread([&loop]() { loop.run(); });
        const SOCKET client_fd = fds[1];

        Connection client(Mode::Client);
        reset_pending_events();
        std::uint32_t control = 0U;
        TEST_ASSERT(client.open_stream(&control));
        pump(client, client_fd);
        send_tlv(client, client_fd, control, MessageKind::Hello, hello_body("broker-a"));
        MessageKind kind = MessageKind::Error;
        std::vector<std::uint8_t> body;
        TEST_ASSERT(read_one(client, client_fd, control, &kind, &body));
        TEST_ASSERT_EQ((kind), (MessageKind::Welcome));
        activate_candidate(client, client_fd, control, body);

        std::uint32_t sink = 0U;
        TEST_ASSERT(client.open_stream(&sink));
        pump(client, client_fd);
        send_tlv(client, client_fd, sink, MessageKind::TranscriptOpen, [&]() {
            remote_exec::wire::TranscriptOpen request;
            request.public_session_id = "sess_cpp_quota";
            request.mode = remote_exec::wire::TranscriptOpenMode::CreateNew;
            return request;
        }());
        std::vector<std::uint8_t> pending;
        TEST_ASSERT(read_buffered(client, client_fd, sink, &pending, &kind, &body));
        TEST_ASSERT_EQ((kind), (MessageKind::TranscriptOpenResult));

        send_tlv(client, client_fd, sink, MessageKind::TranscriptAppendHeader, [&]() {
            remote_exec::wire::TranscriptAppendHeader request;
            request.from_offset = 0;
            request.length = 5;
            return request;
        }());
        const std::vector<std::uint8_t> payload = string_bytes("hello");
        const std::vector<std::uint8_t> frame =
            remote_exec::mux::encode_envelope(MessageKind::RawData, payload);
        TEST_ASSERT(client.write_stream(sink, frame.data(), frame.size()));
        pump(client, client_fd);
        TEST_ASSERT(read_buffered(client, client_fd, sink, &pending, &kind, &body));
        TEST_ASSERT_EQ((kind), (MessageKind::TranscriptAck));
        const auto ack = decode_tlv<remote_exec::wire::TranscriptAck>(body);
        TEST_ASSERT_EQ((ack.through_offset), (5U));
        TEST_ASSERT_EQ(
            (store->retained_bytes_for_broker(test_mux_peer::test_identity_id("broker-a"))),
            (3U)
        );

        loop.post([&service, &loop]() {
            service.close_all();
            loop.stop();
        });
        loop_thread.join();
        close_socket(client_fd);
    }
    store.reset();
    test_fs::remove_all(root);
}
#endif

#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
#include "test_exec_abandon.h"
#include "test_exec_output_drain.h"
#endif
#include "test_exec_capacity.h"
#include "test_exec_input_stream.h"
#include "test_exec_start_ownership.h"
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
#include "test_exec_output_finish_windows.h"
#endif
#include "test_file_limits.h"
#include "test_file_write_stream.h"
#include "test_forward_backpressure.h"
#include "test_forward_errors.h"
#include "test_image_limits.h"
#include "test_mux_exec_native.h"
#include "test_mux_session_lifecycle.h"
#if defined(REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK)                                                   \
    && !defined(REMOTE_EXEC_CPP_TEST_EXCLUDE_TRANSCRIPT_STORE)
#include "test_mux_transcript_lifecycle.h"
#endif
#include "test_request_workdir.h"
#include "test_rpc_backpressure.h"
#include "test_streamed_response.h"
#include "test_transfer_lifecycle.h"

int main(int argc, char** argv) {
    TEST_SUITE("mux-connection");
    test_commands::initialize_executable_path(argc > 0 ? argv[0] : nullptr);
    if (test_assert::reduced_mux_profile_enabled())
        std::fprintf(stderr, "[ PROFILE  ] mux-connection REDUCED\n");
    if (argc == 2 && std::string(argv[1]) == "--typed-message-binding") {
        TEST_RUN(test_typed_message_binding());
        return 0;
    }
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    if (test_commands::run_delay_fixture(argc, argv))
        return 0;
    int fixture_exit = 0;
    if (run_windows_exec_background_fixture(argc, argv, &fixture_exit))
        return fixture_exit;
#endif
    NetworkSession network;
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    if (argc == 2 && std::string(argv[1]) == "--exec-output-finish") {
        TEST_RUN(test_exec_output_finish_windows::run());
        return 0;
    }
#endif
    if (argc == 2 && std::string(argv[1]) == "--unique-test-roots") {
        TEST_RUN(test_unique_test_roots_do_not_reuse_existing_files());
        TEST_RUN(test_test_name_profile_codec());
        return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--forward-errors") {
        TEST_RUN(forward_error_test::run());
        return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--forward-budget") {
        TEST_RUN(test_forward_connection_budget_preserves_tcp_bytes_and_fin());
        TEST_RUN(test_forward_connection_budget_preserves_udp_datagram());
        return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--broker-liveness") {
        TEST_RUN(test_broker_liveness_and_disconnected_owner_deadlines());
        return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--source-storage") {
        if (test_assert::reduced_mux_profile_enabled()) {
            std::fprintf(
                stderr,
                "[ SKIPPED ] test_consumed_source_chunks_release_real_storage() in REDUCED "
                "profile\n"
            );
        } else {
            TEST_RUN(test_consumed_source_chunks_release_real_storage());
        }
        TEST_RUN(test_driver_retry_budget_and_fair_pump());
        return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--image-limits") {
        TEST_RUN(run_image_limit_tests());
        return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--image-stream") {
        TEST_RUN(run_streamed_response_tests());
        return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--handshake-control") {
        TEST_RUN(test_handshake_control_and_metadata());
        return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--transfer-roundtrip") {
        TEST_RUN(test_transfer_roundtrip_over_mux());
        return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--transfer-writer") {
        TEST_RUN(test_transfer_writer_terminal_ownership());
        return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--transfer-lifecycle") {
        TEST_RUN(run_transfer_lifecycle_tests());
        return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--receive-input") {
#if defined(REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK)                                                   \
    && !defined(REMOTE_EXEC_CPP_TEST_EXCLUDE_TRANSCRIPT_STORE)
        if (test_fs::transcript_store_supported())
            TEST_RUN(test_transcript_sink_over_mux());
#endif
        TEST_RUN(run_file_write_stream_tests());
        TEST_RUN(test_plain_import_slow_writer_propagates_credit_beyond_old_queue_cap());
        return 0;
    }
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
    if (argc == 2 && std::string(argv[1]) == "--exec-output-drain") {
        TEST_RUN(test_exec_output_drain::run());
        return 0;
    }
#endif
    if (argc == 2 && std::string(argv[1]) == "--exec-input") {
        TEST_RUN(test_finite_exec_input_over_mux());
        return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--exec-native") {
        TEST_RUN(test_exec_capacity::run());
        TEST_RUN(test_exec_start_payload_ownership());
        TEST_RUN(test_exec_native_lifecycle_over_mux());
        return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--exec-capacity") {
        TEST_RUN(test_exec_capacity::run());
        return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--exec-native-lifecycle") {
        TEST_RUN(test_exec_native_lifecycle_over_mux());
        return 0;
    }
#ifdef REMOTE_EXEC_CPP_HAS_OPENSSL
    if (argc == 2 && std::string(argv[1]) == "--tls-principal") {
        TEST_RUN(tls_mux_principal_test::run());
        return 0;
    }
#endif
    if (argc == 2 && std::string(argv[1]) == "--tls-policy") {
        TEST_RUN(run_tls_peer_policy_tests());
        TEST_RUN(test_mux_hello_enforces_authenticated_broker_policy());
        return 0;
    }
#ifdef REMOTE_EXEC_CPP_HAS_TLS
    if (argc == 2 && std::string(argv[1]) == "--tls-identity") {
        TEST_RUN(run_tls_peer_policy_tests());
        TEST_RUN(tls_shared_test::local_identity_is_required());
        TEST_RUN(test_tls_pinned_client_certificate());
        TEST_RUN(test_tls_bidirectional_backpressure());
        TEST_RUN(test_tls_context_shared_across_connection_threads());
        TEST_RUN(tls_timeout_test::listener_timeout_releases_capacity());
        TEST_RUN(tls_timeout_test::client_rejects_a_mismatched_dns_name());
        TEST_RUN(tls_timeout_test::reverse_handshake_timeout_retries());
#ifdef REMOTE_EXEC_CPP_HAS_OPENSSL
        TEST_RUN(tls_mux_principal_test::run());
#endif
        return 0;
    }
#endif
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
    if (argc == 2 && std::string(argv[1]) == "--daemon-lifecycle") {
        TEST_RUN(test_daemon_process_lifecycle(argv[0]));
        return 0;
    }
#endif
    if (argc == 2 && std::string(argv[1]) == "--request-workdir") {
        TEST_RUN(request_workdir_tests::run());
        return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--streamed-response-probe") {
        TEST_RUN(test_twenty_mib_image_streams_through_a_smaller_connection_budget());
        TEST_RUN(test_backpressured_image_cancel_and_disconnect_release_the_file());
        TEST_RUN(test_image_stream_idle_counts_only_its_own_transport_progress());
        return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--handshake-control-probe") {
        TEST_RUN(test_handshake_control_and_metadata());
        return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--streamed-response") {
        TEST_RUN(test_activation_notification_requires_the_committed_activated_reply());
        TEST_RUN(run_streamed_response_tests());
        TEST_RUN(run_rpc_backpressure_tests());
        TEST_RUN(run_file_write_stream_tests());
        return 0;
    }
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
    if (run_exec_escape_fixture(argc, argv))
        return 0;
    if ((argc == 5 || argc == 7) && std::string(argv[1]) == "--client") {
        return run_mux_client(
            argv[2],
            argv[3],
            argv[4],
            argc == 7 ? argv[5] : "",
            argc == 7 ? argv[6] : ""
        );
    }
#endif
    if (argc != 1) {
        std::fprintf(
            stderr,
            "usage: %s [--client <host:port> <target> <daemon-id> "
            "[<tcp-echo> <udp-echo>]]\n",
            argv[0]
        );
        return 2;
    }
    const bool reduced_profile = test_assert::reduced_mux_profile_enabled();
    TEST_RUN(test_unique_test_roots_do_not_reuse_existing_files());
    TEST_RUN(test_test_name_profile_codec());
    TEST_RUN(test_typed_message_binding());
    TEST_RUN(test_message_factories_reject_unsendable_payloads());
    TEST_RUN(run_tls_peer_policy_tests());
    TEST_RUN(test_mux_hello_enforces_authenticated_broker_policy());
    TEST_RUN(forward_error_test::run());
    TEST_RUN(test_ownership_quotas());
    TEST_RUN(test_forward_connection_budget_preserves_tcp_bytes_and_fin());
    TEST_RUN(test_forward_connection_budget_preserves_udp_datagram());
    TEST_RUN(test_forward_registry_sweep_expiry());
    TEST_RUN(test_forward_role_retirement_across_loops());
#ifdef REMOTE_EXEC_CPP_HAS_TLS
    TEST_RUN(tls_shared_test::local_identity_is_required());
    TEST_RUN(test_tls_pinned_client_certificate());
#ifdef REMOTE_EXEC_CPP_HAS_OPENSSL
    TEST_RUN(tls_mux_principal_test::run());
#endif
    TEST_RUN(test_tls_bidirectional_backpressure());
    TEST_RUN(test_tls_context_shared_across_connection_threads());
#endif
    TEST_RUN(test_known_fatal_stops_business_dispatch_in_the_same_batch());
    TEST_RUN(test_activation_notification_requires_the_committed_activated_reply());
    TEST_RUN(test_session_dies_on_its_loop_while_a_cancelled_rpc_remains_queued());
    TEST_RUN(test_pool_preserves_admitted_cleanup_when_full_and_stopping());
#if defined(REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK)                                                   \
    && !defined(REMOTE_EXEC_CPP_TEST_EXCLUDE_TRANSCRIPT_STORE)
    if (test_fs::transcript_store_supported())
        TEST_RUN(test_mux_transcript_lifecycle());
#endif
    TEST_RUN(run_transfer_lifecycle_tests());
    TEST_RUN(run_file_limit_tests());
    TEST_RUN(run_file_write_stream_tests());
    TEST_RUN(run_image_limit_tests());
    TEST_RUN(run_rpc_backpressure_tests());
    TEST_RUN(run_streamed_response_tests());
    if (reduced_profile) {
        std::fprintf(
            stderr,
            "[ SKIPPED ] test_consumed_source_chunks_release_real_storage() in REDUCED profile\n"
        );
    } else {
        TEST_RUN(test_consumed_source_chunks_release_real_storage());
    }
    TEST_RUN(test_driver_retry_budget_and_fair_pump());
    TEST_RUN(test_candidate_commit_fences_queued_rpc_without_renewing_owner());
    TEST_RUN(test_handshake_control_and_metadata());
    TEST_RUN(test_reverse_activation_uses_alternative_after_registration_failure(true));
    TEST_RUN(test_reverse_activation_uses_alternative_after_registration_failure(false));
#if defined(REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK)                                                   \
    && !defined(REMOTE_EXEC_CPP_TEST_EXCLUDE_TRANSCRIPT_STORE)
    if (test_fs::transcript_store_supported()) {
        TEST_RUN(test_transcript_maintenance_over_mux());
        TEST_RUN(test_transcript_sink_over_mux());
        TEST_RUN(test_transcript_rotation_releases_quota_over_mux());
    }
#endif
    TEST_RUN(test_transfer_writer_terminal_ownership());
    TEST_RUN(test_transfer_roundtrip_over_mux());
    TEST_RUN(test_exec_capacity::run());
    TEST_RUN(test_exec_start_payload_ownership());
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    TEST_RUN(test_exec_output_finish_windows::run());
#endif
    TEST_RUN(test_exec_native_lifecycle_over_mux());
    TEST_RUN(test_finite_exec_input_over_mux());
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
    TEST_RUN(test_exec_output_drain::run());
#endif
    TEST_RUN(request_workdir_tests::run());
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
    TEST_RUN(test_exec_rpc_over_mux());
    TEST_RUN(test_exec_session_can_run_on_a_different_loop_than_its_mux_connection());
    TEST_RUN(test_exec_abandon_lifecycle(argv[0]));
#endif
    TEST_RUN(test_forward_listeners_follow_configured_retention());
    TEST_RUN(test_broker_liveness_and_disconnected_owner_deadlines());
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
    TEST_RUN(test_exec_global_cap_reports_daemon_details());
#endif
    TEST_RUN(test_forward_quota_details_over_mux());
#if defined(REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK)                                                   \
    && !defined(REMOTE_EXEC_CPP_TEST_EXCLUDE_TRANSCRIPT_STORE)
    if (test_fs::transcript_store_supported())
        TEST_RUN(test_transcript_soft_broker_quota_rotates_and_acknowledges_over_mux());
#endif
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
    TEST_RUN(test_daemon_process_lifecycle(argv[0]));
#endif
    return 0;
}

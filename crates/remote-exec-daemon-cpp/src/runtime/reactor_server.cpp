#include "runtime/reactor_server.h"
#include "platform/platform_macro.h"
#include <mutex>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <utility>
#include <vector>

#include "capabilities/daemon_capabilities.h"
#include "core/blocking_pool.h"
#include "core/event_loop.h"
#include "core/exception_message.h"
#include "core/logging.h"
#include "exec/exec_service.h"
#include "exec/process_session.h"
#include "mux/handshake_codec.h"
#include "mux/mux_service.h"
#include "platform/deadline.h"
#include "platform/platform.h"
#include "policy/filesystem_sandbox.h"
#include "rpc/mux_rpc.h"
#include "runtime/route_context.h"
#include "tls/tls_connection_transport.h"

#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
#include <netinet/in.h>
#endif

namespace {

const int MAX_ACCEPTS_PER_EVENT = 64;
const unsigned long REVERSE_REGISTRATION_TIMEOUT_MS = 15000UL;
const std::size_t REVERSE_PREFACE_BYTES = remote_exec::contract::kProtocolPrefaceBytes;
const std::size_t REVERSE_HEADER_BYTES = REVERSE_PREFACE_BYTES + 4U;
const std::size_t MAX_REVERSE_REGISTRATION_BYTES =
    remote_exec::contract::limits::kMaxReverseRegistrationBytes;

bool prepare_mux_socket(SOCKET socket) {
    // Bulk fragments share the connection with short control/result frames.
    // Sending a message tail must not wait for an ACK of the preceding data.
    return socket_set_nonblocking(socket, true) && set_socket_nodelay(socket) == 0;
}

bool split_host_port(const std::string& address, std::string* host, std::string* service) {
    if (host == nullptr || service == nullptr || address.empty()) {
        return false;
    }
    std::string host_value;
    std::string service_value;
    if (address[0] == '[') {
        const std::size_t close = address.find(']');
        if (close == std::string::npos || close + 1U >= address.size()
            || address[close + 1U] != ':') {
            return false;
        }
        host_value = address.substr(1U, close - 1U);
        service_value = address.substr(close + 2U);
    } else {
        const std::size_t colon = address.rfind(':');
        if (colon == std::string::npos || address.find(':') != colon) {
            return false;
        }
        host_value = address.substr(0U, colon);
        service_value = address.substr(colon + 1U);
    }
    if (host_value.empty() || service_value.empty()) {
        return false;
    }
    char* end = nullptr;
    const unsigned long port = std::strtoul(service_value.c_str(), &end, 10);
    if (end == service_value.c_str() || *end != '\0' || port == 0UL || port > 65535UL) {
        return false;
    }
    *host = host_value;
    *service = service_value;
    return true;
}

std::string make_instance_id() {
    std::ostringstream out;
    out << platform::monotonic_ms();
    return out.str();
}

DaemonCapabilities reactor_capabilities(const DaemonConfig& config) {
    DaemonCapabilities capabilities = detect_daemon_capabilities(config);
    capabilities.supports_exec = config.allow_exec;
    capabilities.supports_pty = process_session_supports_pty();
    capabilities.supports_port_forward = true;
    capabilities.supports_file_tools = true;
    return capabilities;
}

SOCKET create_listener_socket(const DaemonConfig& config) {
    char port_buffer[16];
    std::snprintf(port_buffer, sizeof(port_buffer), "%d", config.listen_port);

    SocketAddressQuery query;
    query.family = AF_INET;
    query.socktype = SOCK_STREAM;
    query.protocol = IPPROTO_TCP;
    query.passive = true;

    std::vector<SocketAddress> addresses;
    std::string resolve_error;
    if (!resolve_socket_addresses(
            config.listen_host.c_str(),
            port_buffer,
            query,
            &addresses,
            &resolve_error
        )) {
        throw std::runtime_error("resolve listen address failed: " + resolve_error);
    }

    SOCKET listener = try_create_socket_for_addresses(
        addresses,
        [](SOCKET created, const SocketAddress& current) {
            (void)set_socket_reuseaddr(created);
            return bind_socket(created, current.sockaddr_ptr(), current.address_len) == 0;
        }
    );
    if (listener == INVALID_SOCKET) {
        throw std::runtime_error(socket_error_message("bind"));
    }
    if (listen_socket(listener, SOMAXCONN) != 0) {
        const std::string message = socket_error_message("listen");
        close_socket(listener);
        throw std::runtime_error(message);
    }
    if (!socket_set_nonblocking(listener, true)) {
        const auto message = socket_error_message("setting listener non-blocking");
        close_socket(listener);
        throw std::runtime_error(message);
    }
    return listener;
}

} // namespace

struct ReverseConn : public std::enable_shared_from_this<ReverseConn> {
    struct Candidate {
        std::string host;
        std::string service;
        std::size_t diagnostic_index;
    };
    enum State {
        Connecting,
        Handshaking,
        WritingRegistration,
        ReadingAck,
        Done,
    };

    ReverseConn(ReactorServer* server_value, std::uint64_t id_value)
        : server(server_value), id(id_value), socket(), stream(), state(Connecting), candidates(),
          next_candidate(0U), addresses(), next_address(0U), generation(0U),
          registration_offset(0U), finished(false) {}

    ~ReverseConn() {
        // The owning loop may already be mid-destruction. Never call back into
        // the server from this destructor; finalize() cancels live connections
        // while the loops are still valid.
        if (finished) {
            return;
        }
        finished = true;
        if (stream) {
            stream->close();
        } else if (socket.valid()) {
            socket.reset();
        }
    }

    void cancel() {
        if (finished) {
            return;
        }
        finished = true;
        cancel_timer();
        const bool loops_available = server != nullptr && !server->loops_.empty();
        if (stream) {
            if (loops_available) {
                server->loops_[0]->remove(stream->native_fd());
            }
            stream->close();
            stream.reset();
        } else if (socket.valid()) {
            if (loops_available) {
                server->loops_[0]->remove(socket.get());
            }
            socket.reset();
        }
    }

    void start() {
        candidates.push_back(
            Candidate{
                server->config_.reverse_broker_host,
                std::to_string(server->config_.reverse_broker_port),
                0U
            }
        );
        const std::vector<std::string>& alternatives =
            server->config_.reverse_broker_alternative_addresses;
        for (std::size_t i = 0U; i < alternatives.size(); ++i) {
            std::string host;
            std::string service;
            if (split_host_port(alternatives[i], &host, &service)) {
                candidates.push_back(Candidate{host, service, i + 1U});
            } else {
                server->reverse_candidate_failed(
                    i + 1U,
                    alternatives[i],
                    "invalid reverse broker address",
                    true
                );
            }
        }
        start_next_candidate();
    }

    std::string candidate_label() const {
        if (next_candidate == 0U || next_candidate > candidates.size()) {
            return "unknown";
        }
        const auto& current = candidates[next_candidate - 1U];
        return current.host + ":" + current.service;
    }

    std::size_t candidate_index() const {
        return next_candidate && next_candidate <= candidates.size()
                   ? candidates[next_candidate - 1U].diagnostic_index
                   : 0U;
    }

    void start_next_candidate() {
        if (finished || server->shutting_down_.load()) {
            return;
        }
        if (next_candidate == candidates.size()) {
            finish_failed();
            return;
        }
        const auto endpoint = candidates[next_candidate++];
        const std::uint64_t attempt = ++generation;
        addresses.clear();
        address_failure.clear();
        next_address = 0U;
        state = Connecting;
        std::shared_ptr<ReverseConn> self = shared_from_this();
        arm_timer();
        if (!server->pool_->post([self, endpoint, attempt]() {
                SocketAddressQuery query;
                query.family = AF_UNSPEC;
                query.socktype = SOCK_STREAM;
                query.protocol = IPPROTO_TCP;
                query.passive = false;
                std::vector<SocketAddress> resolved;
                std::string error;
                const bool ok = resolve_socket_addresses(
                    endpoint.host.c_str(),
                    endpoint.service.c_str(),
                    query,
                    &resolved,
                    &error
                );
                self->server->loops_[0]->post([self, resolved, error, ok, attempt]() {
                    if (self->finished || self->generation != attempt
                        || self->server->shutting_down_.load()) {
                        return;
                    }
                    self->cancel_timer();
                    if (!ok || resolved.empty()) {
                        self->fail("broker address resolution failed: " + error, false);
                        return;
                    }
                    self->addresses = resolved;
                    self->start_next_address();
                });
            })) {
            fail("reverse broker DNS worker queue is full", false);
        }
    }

    void start_next_address() {
        while (!finished && next_address < addresses.size()) {
            const SocketAddress& address = addresses[next_address++];
            socket.reset(create_socket_cloexec(address.family, address.socktype, address.protocol));
            if (!socket.valid()) {
                address_failure = socket_error_message("creating reverse broker socket");
                continue;
            }
            if (!prepare_mux_socket(socket.get())) {
                address_failure = socket_error_message("preparing reverse broker socket");
                socket.reset();
                continue;
            }
            const SocketConnectResult result =
                start_socket_connect(socket.get(), address.sockaddr_ptr(), address.address_len);
            if (result.status == SocketConnectStatus::Connected) {
                on_connected();
                return;
            }
            if (result.status == SocketConnectStatus::Failed) {
                address_failure =
                    socket_error_message("reverse broker TCP connect", result.native_error);
                socket.reset();
                continue;
            }
            std::shared_ptr<ReverseConn> self = shared_from_this();
            if (!server->loops_[0]->add(
                    socket.get(),
                    IO_WRITE,
                    [self](const SocketReadyEvents& events) { self->on_events(events); }
                )) {
                address_failure = "failed to register reverse connect with event loop";
                socket.reset();
                continue;
            }
            arm_timer();
            return;
        }
        fail(
            address_failure.empty() ? "reverse broker TCP connect failed" : address_failure,
            false
        );
    }

    void on_events(const SocketReadyEvents& events) {
        if (finished) {
            return;
        }
        if (state == Connecting) {
            const SocketConnectResult result = finish_socket_connect(socket.get(), events);
            if (result.status == SocketConnectStatus::Pending)
                return;
            if (result.status == SocketConnectStatus::Failed) {
                fail(
                    socket_error_message("reverse broker TCP connect", result.native_error),
                    false
                );
                return;
            }
            if (result.status == SocketConnectStatus::Error) {
                fail(
                    socket_error_message(
                        "reading reverse broker TCP connect result",
                        result.native_error
                    ),
                    false
                );
                return;
            }
            on_connected();
            return;
        }
        if (state == Handshaking) {
            on_handshake();
            return;
        }
        if (state == WritingRegistration) {
            on_write();
            return;
        }
        if (state == ReadingAck) {
            on_read();
        }
    }

    void on_connected() {
        server->loops_[0]->remove(socket.get());
        try {
            if (server->config_.reverse_transport == Transport::Tls) {
                stream = make_tls_client_stream(
                    std::move(socket),
                    server->tls_client_context_,
                    server->config_.reverse_tls_server_name
                );
            } else {
                stream = make_socket_stream(std::move(socket));
            }
        } catch (...) {
            fail("reverse stream setup: " + exception_message(std::current_exception()), true);
            return;
        }
        state = Handshaking;
        std::shared_ptr<ReverseConn> self = shared_from_this();
        if (!server->loops_[0]->add(
                stream->native_fd(),
                IO_WRITE,
                [self](const SocketReadyEvents& events) { self->on_events(events); }
            )) {
            fail("failed to register reverse stream with event loop", false);
            return;
        }
        arm_timer();
        on_handshake();
    }

    void on_handshake() {
        const auto result = stream->handshake();
        if (result == IoStatus::WouldBlock) {
            update_interest(IO_READ);
            return;
        }
        if (result != IoStatus::Ok) {
            fail("reverse TLS peer handshake failed: " + stream->failure(), true);
            return;
        }
        state = WritingRegistration;
        arm_timer();
        on_write();
    }

    void on_write() {
        while (registration_offset < registration.size()) {
            const WriteResult result = stream->write(
                registration.data() + registration_offset,
                registration.size() - registration_offset
            );
            if (result.status == IoStatus::Ok) {
                if (result.bytes == 0U) {
                    fail("reverse registration write made no progress", false);
                    return;
                }
                registration_offset += result.bytes;
                continue;
            }
            if (result.status == IoStatus::WouldBlock) {
                update_interest(IO_WRITE);
                return;
            }
            fail(
                "reverse registration write failed: " + stream->failure(),
                server->config_.reverse_transport == Transport::Tls
            );
            return;
        }
        state = ReadingAck;
        update_interest(IO_READ);
        on_read();
    }

    void on_read() {
        for (;;) {
            std::size_t wanted = REVERSE_HEADER_BYTES;
            if (ack.size() >= REVERSE_HEADER_BYTES) {
                const std::vector<std::uint8_t> prefix(
                    ack.begin(),
                    ack.begin() + REVERSE_PREFACE_BYTES
                );
                const std::uint8_t* unused_body = nullptr;
                std::size_t unused_size = 0U;
                std::string error;
                if (!remote_exec::mux::handshake_codec::prefaced_body(
                        prefix,
                        &unused_body,
                        &unused_size,
                        &error
                    )) {
                    fail("invalid reverse acknowledgement: " + error, true);
                    return;
                }
                std::uint32_t length = 0U;
                for (std::size_t i = REVERSE_PREFACE_BYTES; i < REVERSE_HEADER_BYTES; ++i)
                    length = (length << 8U) | static_cast<unsigned char>(ack[i]);
                if (length > MAX_REVERSE_REGISTRATION_BYTES) {
                    fail("invalid reverse registration acknowledgement length", true);
                    return;
                }
                wanted = REVERSE_HEADER_BYTES + length;
                if (ack.size() >= wanted) {
                    remote_exec::wire::ReverseRegistrationAck reply;
                    const std::uint8_t* body =
                        reinterpret_cast<const std::uint8_t*>(ack.data() + REVERSE_HEADER_BYTES);
                    if (!remote_exec::id_tlv::Codec<remote_exec::wire::ReverseRegistrationAck>::
                            read(remote_exec::id_tlv::View{body, length}, &reply, 0U, &error)) {
                        fail("invalid reverse registration acknowledgement: " + error, true);
                        return;
                    }
                    if (!reply.accepted) {
                        fail("broker rejected reverse registration: " + reply.message, true);
                        return;
                    }
                    finish();
                    return;
                }
            }

            char buffer[4096];
            const std::size_t ask = std::min<std::size_t>(sizeof(buffer), wanted - ack.size());
            const ReadResult result = stream->read(buffer, ask);
            if (result.status == IoStatus::Ok) {
                if (result.bytes == 0U) {
                    fail("reverse acknowledgement ended during registration", false);
                    return;
                }
                ack.append(buffer, result.bytes);
                continue;
            }
            if (result.status == IoStatus::WouldBlock) {
                update_interest(IO_READ);
                return;
            }
            fail(
                result.status == IoStatus::Eof
                    ? "reverse acknowledgement ended during registration"
                    : "reverse registration read failed: " + stream->failure(),
                server->config_.reverse_transport == Transport::Tls
            );
            return;
        }
    }

    void update_interest(int fallback) {
        const int want = stream ? stream->wanted_events() : 0;
        const SOCKET fd = stream ? stream->native_fd() : socket.get();
        server->loops_[0]->set_interest(fd, want != 0 ? want : fallback);
    }

    void finish() {
        if (finished) {
            return;
        }
        if (server->shutting_down_.load()) {
            cancel();
            return;
        }
        cancel_timer();
        server->loops_[0]->remove(stream->native_fd());
        const std::shared_ptr<Stream> handed = stream;
        stream.reset();
        state = Done;
        server->reverse_attempt_finished(true);
        const std::uint64_t mux_id = server->next_connection_id_++;
        std::shared_ptr<ReverseConn> self = shared_from_this();
        server->mux_->adopt_reverse(
            mux_id,
            handed,
            [self](bool hello_complete, const std::string& failure) {
                self->server->reverse_mux_active_ = false;
                if (self->server->shutting_down_.load()) {
                    self->finished = true;
                    return;
                }
                if (!hello_complete) {
                    self->server->reverse_mux_connect_in_progress_ = true;
                    self->fail(failure.empty() ? "broker rejected mux Hello" : failure, true);
                    return;
                }
                self->server->reverse_candidate_failed(
                    self->candidate_index(),
                    self->candidate_label(),
                    failure.empty() ? "reverse mux connection closed; reconnecting" : failure,
                    false
                );
                self->finish_failed();
            },
            [self]() {
                self->server->reverse_candidate_activated(
                    self->candidate_index(),
                    self->candidate_label()
                );
            }
        );
    }

    void fail(const std::string& reason, bool rejected) {
        if (finished) {
            return;
        }
        cancel_timer();
        if (stream) {
            server->loops_[0]->remove(stream->native_fd());
            stream->close();
            stream.reset();
        } else if (socket.valid()) {
            server->loops_[0]->remove(socket.get());
            socket.reset();
        }
        server->reverse_candidate_failed(candidate_index(), candidate_label(), reason, rejected);
        registration_offset = 0U;
        ack.clear();
        state = Connecting;
        if (next_address < addresses.size()) {
            start_next_address();
            return;
        }
        start_next_candidate();
    }

    void finish_failed() {
        if (finished)
            return;
        finished = true;
        cancel_timer();
        REMOTE_EXEC_CPP_LOG(
            LOG_DEBUG,
            "server",
            "reverse broker candidate scan ended; reconnect scheduled"
        );
        server->reverse_attempt_finished(false);
    }

    void arm_timer() {
        cancel_timer();
        std::weak_ptr<ReverseConn> weak = shared_from_this();
        const auto timeout = state == Handshaking ? server->config_.tls_handshake_timeout_ms
                                                  : REVERSE_REGISTRATION_TIMEOUT_MS;
        timer = server->loops_[0]->add_timer(
            platform::monotonic_deadline_after_ms(timeout),
            [weak](EventLoop::TimerKey fired) {
                std::shared_ptr<ReverseConn> conn = weak.lock();
                if (conn && conn->timer.consume(fired)) {
                    conn->fail(
                        conn->state == Handshaking
                            ? "reverse TLS handshake timed out"
                            : "reverse broker connect or registration timed out",
                        false
                    );
                }
            }
        );
    }

    void cancel_timer() { timer.cancel(); }

    ReactorServer* server;
    std::uint64_t id;
    UniqueSocket socket;
    std::shared_ptr<Stream> stream;
    State state;
    std::vector<Candidate> candidates;
    std::size_t next_candidate;
    std::vector<SocketAddress> addresses;
    std::string address_failure;
    std::size_t next_address;
    std::uint64_t generation;
    std::string registration;
    std::size_t registration_offset;
    std::string ack;
    EventLoop::Timer timer;
    bool finished;
};

ReactorServer::ReactorServer(const DaemonConfig& config)
    : config_(config), metadata_(), sandbox_(), shutting_down_(false), loops_(), loop_threads_(),
      pool_(new BlockingPool(config.blocking_workers, config.blocking_workers * 8U + 8U)), exec_(),
      mux_rpc_(), mux_(), listener_(), connections_mutex_(), shard_connections_(), next_shard_(0U),
      next_connection_id_(1U), bound_port_(0U), listener_paused_(false), finalized_(false),
      reverse_mux_active_(false), reverse_mux_connect_in_progress_(false), next_reverse_id_(1U),
      reverse_diagnostics_(config.reverse_broker_alternative_addresses.size() + 1U),
      selected_reverse_candidate_(std::numeric_limits<std::size_t>::max()) {
    if (config_.transport == Transport::Tls && config_.connection_mode == ConnectionMode::Listen) {
        tls_server_context_ = make_tls_server_context(config_);
    }
    if (config_.connection_mode == ConnectionMode::Reverse
        && config_.reverse_transport == Transport::Tls) {
        tls_client_context_ = make_tls_client_context(config_);
    }

    const std::size_t shards = config_.io_threads;
    loops_.reserve(shards);
    shard_connections_.reserve(shards);
    for (std::size_t i = 0; i < shards; ++i) {
        loops_.push_back(std::unique_ptr<EventLoop>(new EventLoop()));
        shard_connections_.push_back(0U);
    }

    metadata_.daemon_instance_id = make_instance_id();
    metadata_.hostname = platform::hostname();
    metadata_.default_shell =
        platform::resolve_default_shell(config_.default_shell, config_.windows_posix_root);
    metadata_.capabilities = reactor_capabilities(config_);
    sandbox_.enabled = config_.sandbox_configured;
    if (sandbox_.enabled) {
        sandbox_.compiled =
            compile_filesystem_sandbox(config_.sandbox, config_.posix_filename_encoding);
    }

    const PathResolutionContext paths(
        config_.default_workdir,
        config_.windows_posix_root,
        sandbox_.active(),
        config_.posix_filename_encoding
    );
    const ExecRequestContext exec_request(
        paths,
        metadata_.capabilities,
        metadata_.default_shell,
        config_.allow_login_shell
    );
    exec_.reset(new ExecService(
        exec_request,
        config_.target,
        metadata_.daemon_instance_id,
        config_.stdin_write_timeout_ms,
        config_.max_open_sessions,
        config_.allow_exec,
        loops_[0].get(),
        pool_.get(),
        config_.exec_replay,
        config_.daemon_id.empty() ? config_.target : config_.daemon_id,
        config_.max_sessions_per_broker
    ));
    mux_rpc_.reset(new MuxRpc(config_, metadata_, sandbox_));
    std::vector<EventLoop*> mux_loops;
    mux_loops.reserve(loops_.size());
    for (std::size_t i = 0; i < loops_.size(); ++i) {
        mux_loops.push_back(loops_[i].get());
    }
#ifdef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
    if (!config_.exec_output_dir.empty()) {
        TranscriptStore::Config transcript_config;
        transcript_config.dir = config_.exec_output_dir;
        transcript_config.per_session_bytes = config_.exec_output_per_session_bytes;
        transcript_config.max_entries = config_.exec_output_max_entries;
        transcript_config.total_bytes = config_.exec_output_total_bytes;
        transcript_config.max_transcript_bytes_per_broker = config_.max_transcript_bytes_per_broker;
        transcript_config.ttl_seconds = config_.exec_output_ttl_seconds;
        transcript_store_ = std::make_shared<TranscriptStore>(transcript_config);
    }
#endif
    mux_.reset(new MuxService(
        config_,
        metadata_,
        exec_.get(),
        pool_.get(),
        mux_loops,
        [this](std::size_t shard) { on_mux_conn_closed(shard); },
        mux_rpc_.get()
#ifdef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
            ,
        transcript_store_
#endif
    ));
}

ReactorServer::~ReactorServer() {
    finalize();
}

std::size_t ReactorServer::shard_count() const {
    return loops_.size();
}

bool ReactorServer::assign_shard(std::size_t* shard) {
    std::lock_guard<std::mutex> lock(connections_mutex_);
    const std::size_t count = loops_.size();
    if (count == 0U) {
        return false;
    }
    std::size_t active = 0U;
    for (std::size_t i = 0; i < count; ++i)
        active += shard_connections_[i];
    if (active >= config_.max_connections) {
        listener_paused_ = true;
        return false;
    }
    std::size_t selected = next_shard_;
    std::size_t load = loops_[selected]->watched_socket_count();
    for (std::size_t i = 1U; i < count; ++i) {
        const std::size_t candidate = (next_shard_ + i) % count;
        const std::size_t candidate_load = loops_[candidate]->watched_socket_count();
        if (candidate_load < load) {
            selected = candidate;
            load = candidate_load;
        }
    }
    *shard = selected;
    next_shard_ = (selected + 1U) % count;
    return true;
}

void ReactorServer::resume_listener() {
    if (!listener_.valid()) {
        return;
    }
    loops_[0]->set_interest(listener_.get(), IO_READ);
}

bool ReactorServer::start(std::string* error) {
    if (loops_.empty()) {
        if (error != nullptr) {
            *error = "no event loop shards configured";
        }
        return false;
    }
    for (std::size_t i = 0; i < loops_.size(); ++i) {
        if (!loops_[i]->valid()) {
            if (error != nullptr) {
                *error = "event loop shard initialization failed";
            }
            return false;
        }
    }
#ifdef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
    schedule_transcript_maintenance();
#endif
    if (config_.connection_mode == ConnectionMode::Reverse) {
        schedule_reverse_connect();
        return true;
    }

    try {
        listener_.reset(create_listener_socket(config_));
    } catch (...) {
        if (error != nullptr) {
            *error = exception_message(std::current_exception());
        }
        return false;
    }

    if (!loops_[0]->add(listener_.get(), IO_READ, [this](const SocketReadyEvents&) {
            accept_ready();
        })) {
        if (error != nullptr) {
            *error = "failed to register listener with the event loop";
        }
        listener_.reset();
        return false;
    }

    bound_port_ = socket_bound_port_or_zero(listener_.get());
    return true;
}

void ReactorServer::run() {
    if (loops_.empty()) {
        return;
    }
    std::exception_ptr failure;
    const auto run_loop = [this, &failure](std::size_t shard) {
        try {
            loops_[shard]->run();
            if (!shutting_down_.load())
                throw std::runtime_error("event loop stopped without server shutdown");
        } catch (...) {
            const auto cause = std::current_exception();
            {
                std::lock_guard<std::mutex> lock(connections_mutex_);
                if (!failure)
                    failure = cause;
            }
            REMOTE_EXEC_CPP_LOG(
                LOG_ERROR,
                "server",
                LogMessageBuilder("event loop failed")
                    .field("shard", shard)
                    .quoted_field("reason", exception_message(cause))
                    .str()
            );
            shutting_down_.store(true);
            // This loop has unwound. Close its descriptors here, on their
            // owning thread, before coordinating cleanup on the other loops.
            try {
                stop_shard(shard);
            } catch (...) {
                REMOTE_EXEC_CPP_LOG(
                    LOG_ERROR,
                    "server",
                    LogMessageBuilder("failed event loop cleanup failed")
                        .field("shard", shard)
                        .quoted_field("reason", exception_message(std::current_exception()))
                        .str()
                );
            }
            request_stop();
        }
    };
    try {
        for (std::size_t i = 1; i < loops_.size(); ++i) {
            loop_threads_.push_back(std::thread([run_loop, i]() { run_loop(i); }));
        }
        run_loop(0U);
    } catch (...) {
        // Thread creation can fail after earlier shards have started.
        const auto cause = std::current_exception();
        {
            std::lock_guard<std::mutex> lock(connections_mutex_);
            if (!failure)
                failure = cause;
        }
        request_stop();
    }
    shutting_down_.store(true);
    // A backend failure may return without the ordinary stop callback.
    if (mux_)
        mux_->close_shard(0U);
    stop_loops();
    for (std::size_t i = 0; i < loop_threads_.size(); ++i) {
        if (loop_threads_[i].joinable()) {
            loop_threads_[i].join();
        }
    }
    loop_threads_.clear();
    finalize();
    if (failure)
        std::rethrow_exception(failure);
}

void ReactorServer::request_stop() {
    shutting_down_.store(true);
    // Finalization closes this cross-thread entry point before releasing any
    // loop. Keep the lock through submission, never through owner cleanup.
    std::lock_guard<std::mutex> lock(connections_mutex_);
    if (finalized_ || loops_.empty()) {
        return;
    }
    loops_[0]->post([this]() {
        if (listener_.valid()) {
            loops_[0]->remove(listener_.get());
            listener_.reset();
        }
    });
    for (std::size_t i = 0; i < loops_.size(); ++i) {
        loops_[i]->post([this, i]() { stop_shard(i); });
    }
}

#ifdef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
void ReactorServer::schedule_transcript_maintenance() {
    if (!transcript_store_ || shutting_down_.load() || transcript_maintenance_timer_)
        return;
    const auto interval =
        config_.exec_output_ttl_seconds == 0U
            ? 60000U
            : std::min<std::uint64_t>(60U, config_.exec_output_ttl_seconds) * 1000U;
    transcript_maintenance_timer_ = loops_[0]->add_timer(
        platform::monotonic_ms() + interval,
        [this](EventLoop::TimerKey fired) {
            if (!transcript_maintenance_timer_.consume(fired))
                return;
            if (shutting_down_.load())
                return;
            const auto work = mux_->transcript_maintenance();
            EventLoop* const loop = loops_[0].get();
            if (!pool_->post([this, loop, work]() {
                    work();
                    loop->post([this]() { schedule_transcript_maintenance(); });
                }))
                schedule_transcript_maintenance();
        }
    );
}
#endif

void ReactorServer::schedule_reverse_connect() {
    if (config_.connection_mode != ConnectionMode::Reverse || shutting_down_.load()
        || reverse_mux_active_ || reverse_mux_connect_in_progress_ || reverse_retry_timer_) {
        return;
    }
    reverse_retry_timer_ = loops_[0]->add_timer(
        platform::monotonic_ms() + config_.reverse_reconnect_ms,
        [this](EventLoop::TimerKey fired) {
            if (!reverse_retry_timer_.consume(fired))
                return;
            if (!shutting_down_.load() && !reverse_mux_active_
                && !reverse_mux_connect_in_progress_) {
                start_reverse_connect();
            }
        }
    );
}

void ReactorServer::start_reverse_connect() {
    reverse_mux_connect_in_progress_ = true;
    std::shared_ptr<ReverseConn> conn = std::make_shared<ReverseConn>(this, next_reverse_id_++);
    remote_exec::wire::ReverseRegistration registration;
    registration.target = config_.target;
    registration.daemon_instance_id = metadata_.daemon_instance_id;
    const auto payload = remote_exec::id_tlv::encode(registration, 0U);
    if (payload.size() > MAX_REVERSE_REGISTRATION_BYTES) {
        reverse_candidate_failed(
            0U,
            config_.reverse_broker_host + ":" + std::to_string(config_.reverse_broker_port),
            "reverse registration exceeds size limit",
            true
        );
        conn->finish_failed();
        return;
    }
    const std::uint32_t payload_size = static_cast<std::uint32_t>(payload.size());
    const auto prefix = remote_exec::mux::handshake_codec::with_preface({});
    conn->registration.assign(prefix.begin(), prefix.end());
    conn->registration.push_back(static_cast<char>((payload_size >> 24U) & 0xffU));
    conn->registration.push_back(static_cast<char>((payload_size >> 16U) & 0xffU));
    conn->registration.push_back(static_cast<char>((payload_size >> 8U) & 0xffU));
    conn->registration.push_back(static_cast<char>(payload_size & 0xffU));
    conn->registration.append(payload.begin(), payload.end());
    {
        std::lock_guard<std::mutex> lock(connections_mutex_);
        for (std::vector<std::weak_ptr<ReverseConn>>::iterator it = reverse_connections_.begin();
             it != reverse_connections_.end();) {
            if (it->expired()) {
                it = reverse_connections_.erase(it);
            } else {
                ++it;
            }
        }
        reverse_connections_.push_back(conn);
    }
    conn->start();
}

void ReactorServer::reverse_attempt_finished(bool success) {
    reverse_mux_connect_in_progress_ = false;
    reverse_mux_active_ = success;
    if (!success) {
        schedule_reverse_connect();
    }
}

void ReactorServer::reverse_candidate_failed(
    std::size_t candidate,
    const std::string& address,
    const std::string& reason,
    bool rejected
) {
    const auto level =
        reverse_diagnostics_.at(candidate).failed(platform::monotonic_ms(), reason, rejected);
    REMOTE_EXEC_CPP_LOG(
        level,
        "server",
        LogMessageBuilder("reverse broker candidate failed")
            .quoted_field("address", address)
            .bool_field("rejected", rejected)
            .quoted_field("reason", reason)
            .str()
    );
}

void ReactorServer::reverse_candidate_activated(std::size_t candidate, const std::string& address) {
    const auto recovery = reverse_diagnostics_.at(candidate).activated(platform::monotonic_ms());
    if (recovery.recovered)
        REMOTE_EXEC_CPP_LOG(
            LOG_INFO,
            "server",
            LogMessageBuilder("reverse broker candidate recovered")
                .quoted_field("address", address)
                .field("duration_ms", recovery.duration_ms)
                .field("suppressed", recovery.suppressed)
                .str()
        );
    else {
        const bool changed = selected_reverse_candidate_ != candidate;
        REMOTE_EXEC_CPP_LOG(
            changed ? LOG_INFO : LOG_DEBUG,
            "server",
            LogMessageBuilder(
                changed ? "reverse broker candidate selected" : "reverse broker reconnected"
            )
                .quoted_field("address", address)
                .str()
        );
    }
    selected_reverse_candidate_ = candidate;
}

void ReactorServer::stop_loops() {
    // A coordinator must not set another shard's stop flag before its queued
    // owner cleanup runs. Each shard closes its connections before exiting.
    for (std::size_t i = 1; i < loops_.size(); ++i) {
        loops_[i]->post([this, i]() { stop_shard(i); });
    }
}

void ReactorServer::stop_shard(std::size_t shard) {
    if (shard == 0U) {
#ifdef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
        transcript_maintenance_timer_.cancel();
#endif
        reverse_retry_timer_.cancel();
    }
    if (mux_)
        mux_->close_shard(shard);
#ifdef REMOTE_EXEC_CPP_TESTING
    if (shard_closed_for_testing_)
        shard_closed_for_testing_(shard);
#endif
    loops_[shard]->stop();
}

unsigned short ReactorServer::bound_port() const {
    return bound_port_;
}

const DaemonConfig& ReactorServer::config() const {
    return config_;
}

const AppMetadata& ReactorServer::metadata() const {
    return metadata_;
}

void ReactorServer::accept_ready() {
    if (shutting_down_.load() || !listener_.valid()) {
        return;
    }

    for (int i = 0; i < MAX_ACCEPTS_PER_EVENT; ++i) {
        if (shutting_down_.load())
            return;
        std::size_t shard = 0U;
        if (!assign_shard(&shard)) {
            loops_[0]->set_interest(listener_.get(), 0);
            return;
        }

        SOCKET accepted = accept_socket_cloexec(listener_.get(), nullptr, nullptr);
        if (accepted == INVALID_SOCKET) {
            const int error = last_socket_error();
            if (would_block_error(error)) {
                return;
            }
            if (accept_connection_aborted_error(error)) {
                continue;
            }
            REMOTE_EXEC_CPP_LOG(LOG_WARN, "server", socket_error_message("accept", error));
            return;
        }

        if (!prepare_mux_socket(accepted)) {
            const int error = last_socket_error();
            close_socket(accepted);
            REMOTE_EXEC_CPP_LOG(
                LOG_WARN,
                "server",
                socket_error_message("preparing accepted mux socket", error)
            );
            continue;
        }

        std::shared_ptr<Stream> stream;
        try {
            if (config_.transport == Transport::Tls) {
                stream = make_tls_server_stream(UniqueSocket(accepted), tls_server_context_);
            } else {
                stream = make_socket_stream(UniqueSocket(accepted));
            }
        } catch (...) {
            // The factory owns accepted through UniqueSocket, including failure.
            REMOTE_EXEC_CPP_LOG(
                LOG_WARN,
                "server",
                "client stream setup failed: " + exception_message(std::current_exception())
            );
            continue;
        }

        const std::uint64_t id = next_connection_id_++;
        {
            std::lock_guard<std::mutex> lock(connections_mutex_);
            ++shard_connections_[shard];
        }
        std::shared_ptr<Stream> connection_stream = stream;
        auto adopt = [this, id, shard, connection_stream]() {
            if (!shutting_down_.load() && mux_ != nullptr
                && mux_->adopt(id, shard, connection_stream, std::string())) {
                return;
            }
            if (connection_stream) {
                connection_stream->close();
            }
            on_mux_conn_closed(shard);
        };
        if (shard == 0U) {
            adopt();
        } else {
            loops_[shard]->post(adopt);
        }
    }
}

void ReactorServer::on_mux_conn_closed(std::size_t shard) {
    bool resume = false;
    {
        std::lock_guard<std::mutex> lock(connections_mutex_);
        if (shard < shard_connections_.size() && shard_connections_[shard] > 0U) {
            --shard_connections_[shard];
        }
        if (listener_paused_) {
            listener_paused_ = false;
            resume = true;
        }
    }
    if (resume && !shutting_down_.load() && !loops_.empty()) {
        loops_[0]->post([this]() { resume_listener(); });
    }
}

void ReactorServer::finalize() {
    {
        std::lock_guard<std::mutex> lock(connections_mutex_);
        if (finalized_) {
            return;
        }
        finalized_ = true;
    }
    shutting_down_.store(true);
    if (exec_) {
        exec_->cancel_all();
    }
    if (mux_) {
        mux_->close_all();
    }
    if (pool_) {
        pool_->stop();
    }

    std::vector<std::shared_ptr<ReverseConn>> reverse_connections;
    {
        std::lock_guard<std::mutex> lock(connections_mutex_);
        for (std::vector<std::weak_ptr<ReverseConn>>::const_iterator it =
                 reverse_connections_.begin();
             it != reverse_connections_.end();
             ++it) {
            std::shared_ptr<ReverseConn> conn = it->lock();
            if (conn) {
                reverse_connections.push_back(conn);
            }
        }
        reverse_connections_.clear();
    }
    for (std::size_t i = 0; i < reverse_connections.size(); ++i) {
        reverse_connections[i]->cancel();
    }

    {
        std::lock_guard<std::mutex> lock(connections_mutex_);
        for (std::size_t i = 0; i < shard_connections_.size(); ++i) {
            shard_connections_[i] = 0U;
        }
    }
    if (listener_.valid()) {
        listener_.reset();
    }
    // Destroy callbacks while the server state used by them is still alive.
    // Every service that owns loop registrations has been stopped above.
    loops_.clear();
}

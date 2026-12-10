#include "mux/mux_session.h"
#include "mux/mux_session_io.h"
#include <mutex>

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "core/blocking_pool.h"
#include "core/event_loop.h"
#include "core/exception_message.h"
#include "core/logging.h"
#include "core/reconnect_diagnostics.h"
#include "core/uuid.h"
#include "core/worker_notify.h"
#include "exec/exec_service.h"
#include "mux/envelope.h"
#include "mux/error_reply.h"
#include "mux/handshake_codec.h"
#include "mux/mux_forward.h"
#include "platform/deadline.h"
#include "platform/platform.h"
#include "rpc/error_context.h"
#include "rpc/mux_rpc.h"
#include "rpc/rpc_failures.h"
#include "transfer/transfer_stream.h"

using namespace mux_session_detail;

// Lives across spawn callbacks and connection teardown. The broker takes over
// only after its complete ExecTakeover; until then this guard owns retirement.
struct ExecStartup {
    ExecStartup(ExecService* value, const std::shared_ptr<MuxConnectionLease>& connection)
        : service(value), lease(connection), phase(Phase::Pending) {}
    ~ExecStartup() { abandon(); }
    void created(const std::string& id) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            session_id = id;
        }
        cleanup_if_abandoned();
    }
    bool adopt() {
        std::lock_guard<std::mutex> lock(mutex);
        if (phase != Phase::Pending || session_id.empty())
            return false;
        if (!service->adopt_session(session_id, lease))
            return false;
        phase = Phase::Adopted;
        return true;
    }
    void abandon() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (phase == Phase::Adopted)
                return;
            phase = Phase::Abandoned;
        }
        cleanup_if_abandoned();
    }
    void cleanup_if_abandoned() {
        std::string id;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (phase != Phase::Abandoned || session_id.empty())
                return;
            id.swap(session_id);
        }
        service->abandon_async(id, []() {});
    }
    std::mutex mutex;
    ExecService* service;
    std::shared_ptr<MuxConnectionLease> lease;
    std::string session_id;
    enum class Phase : std::uint8_t { Pending, Abandoned, Adopted };
    Phase phase;
};

struct ExecPendingFrame : PendingSend {
    ExecPendingFrame(OwnedBytes bytes, std::uint64_t next, bool finish)
        : PendingSend(std::move(bytes), finish), next_offset(next) {}
    std::uint64_t next_offset;
};
struct ExecPumpResult {
    ExecReplayLog::Snapshot snapshot;
    std::deque<ExecPendingFrame> frames;
    std::string read_failure;
};
struct ExecProgressWork {
    explicit ExecProgressWork(std::uint64_t value) : requested(value) {}
    std::atomic<std::uint64_t> requested;
};
struct ExecAttachState {
    std::uint32_t stream_id = 0U;
    std::string daemon_session_id;
    std::shared_ptr<ExecReplayLog> output;
    std::uint64_t next_offset = 0U;
    std::uint64_t subscription = 0U;
    std::atomic<bool> wake_posted{false};
    std::shared_ptr<ExecPumpResult> pump;
    std::shared_ptr<ExecProgressWork> progress;
    ReconnectDiagnostics trim_diagnostics;
    bool replay_prepared = false;
    std::shared_ptr<remote_exec::mux::ReceiveInput> input;
    std::deque<ExecPendingFrame> pending;
    std::shared_ptr<ExecStartup> startup;
};

struct RpcResponseRead {
    RpcResponseRead()
        : chunk(), trace_enabled(false), had_error(false), queued_at_ms(0U),
          worker_started_at_ms(0U), worker_finished_at_ms(0U), chunk_index(0U) {}

    MuxRpc::Result::Chunk chunk;
    bool trace_enabled;
    bool had_error;
    std::uint64_t queued_at_ms;
    std::uint64_t worker_started_at_ms;
    std::uint64_t worker_finished_at_ms;
    std::uint64_t chunk_index;
};

// A queued task holds only the handoff slot. Cancellation can release an
// unclaimed envelope immediately; an accepted worker moves the one owner out.
struct RpcRequestBody {
    explicit RpcRequestBody(OwnedBytes value) : bytes(std::move(value)) {}
    OwnedBytes take() {
        std::lock_guard<std::mutex> lock(mutex);
        return std::move(bytes);
    }
    void cancel() {
        OwnedBytes discarded;
        {
            std::lock_guard<std::mutex> lock(mutex);
            discarded = std::move(bytes);
        }
    }
    std::mutex mutex;
    OwnedBytes bytes;
};

void compute_exec_pump(
    ExecPumpResult& result,
    const std::shared_ptr<ExecReplayLog>& output,
    std::uint64_t from_offset,
    bool include_replay,
    std::uint16_t minor
) {
    result.snapshot = output->snapshot();
    auto cursor = from_offset;
    auto frame = [&](EncodedMessage message, std::uint64_t offset) {
        const bool terminal = message.kind() == remote_exec::contract::MessageKind::ExecTerminal;
        result.frames.emplace_back(message.take_envelope(minor), offset, terminal);
    };
    if (include_replay) {
        remote_exec::wire::ReplayInfo replay;
        replay.earliest_offset = result.snapshot.earliest_offset;
        replay.total_bytes = result.snapshot.total_bytes;
        frame(
            encode_message<remote_exec::contract::MessageKind::ReplayInfo>(replay, minor),
            cursor
        );
    }
    if (cursor < result.snapshot.earliest_offset) {
        remote_exec::wire::GapInfo gap;
        gap.from_offset = cursor;
        gap.to_offset = result.snapshot.earliest_offset;
        gap.reason = remote_exec::wire::GapReason::ReplayOverflow;
        cursor = gap.to_offset;
        frame(encode_message<remote_exec::contract::MessageKind::ExecGap>(gap, minor), cursor);
    }
    if (cursor < result.snapshot.total_bytes) {
        auto read = output->read(cursor, 256U * 1024U);
        if (read.bytes.empty())
            throw std::runtime_error("exec replay read made no progress");
        remote_exec::wire::ExecOutputChunk chunk;
        chunk.from_offset = read.from_offset;
        cursor = read.from_offset + static_cast<std::uint64_t>(read.bytes.size());
        chunk.text = std::move(read.bytes);
        frame(
            EncodedMessage::owned<remote_exec::contract::MessageKind::ExecOutputChunk>(
                std::move(chunk),
                minor
            ),
            cursor
        );
    }
    if (result.snapshot.terminal && cursor >= result.snapshot.terminal->final_offset)
        frame(
            encode_message<remote_exec::contract::MessageKind::ExecTerminal>(
                *result.snapshot.terminal,
                minor
            ),
            cursor
        );
}

namespace {

constexpr unsigned long REQUEST_PREFACE_TIMEOUT_MS = 10000UL;

remote_exec::wire::InstanceId instance_id_from_string(const std::string& value) {
    remote_exec::wire::InstanceId id;
    if (value.compare(0U, 5U, "inst_") == 0 && value.size() == 37U) {
        const auto hex_digit = [](char digit) -> std::uint8_t {
            if (digit >= '0' && digit <= '9') {
                return static_cast<std::uint8_t>(digit - '0');
            }
            if (digit >= 'a' && digit <= 'f') {
                return static_cast<std::uint8_t>(digit - 'a' + 10);
            }
            if (digit >= 'A' && digit <= 'F') {
                return static_cast<std::uint8_t>(digit - 'A' + 10);
            }
            return 0U;
        };
        for (std::size_t i = 0U; i < id.value.size(); ++i) {
            const std::size_t offset = 5U + i * 2U;
            id.value[i] = static_cast<std::uint8_t>(
                (hex_digit(value[offset]) << 4U) | hex_digit(value[offset + 1U])
            );
        }
        return id;
    }
    for (std::size_t i = 0U; i < id.value.size(); ++i) {
        id.value[i] = i < value.size() ? static_cast<std::uint8_t>(value[i]) : 0U;
    }
    return id;
}

std::string make_connection_id(std::uint64_t connection_id) {
    std::ostringstream out;
    out << "mux_" << connection_id << "_" << platform::monotonic_ms();
    return out.str();
}

} // namespace

MuxSession::Options::Options()
    : config(nullptr), metadata(nullptr), mux_rpc(nullptr), exec(nullptr), forward_registry(),
      pool(nullptr), loop(nullptr), connection_id(0U), send(), reset(), open_stream(),
      queued_bytes(), hello(), close() {
}

MuxSession::MuxSession(const Options& options)
    : options_(options), closed_(false), handshake_stream_seen_(false),
      handshake_(Handshake::Hello), protocol_minor_(0U),
      candidate_id_(make_connection_id(options.connection_id)), handshake_stream_id_(0U),
      handshake_input_(), broker_id_(), streams_(), forward_() {
    MuxForwardManager::Options forward_options;
    forward_options.limits =
        options_.config != nullptr ? &options_.config->port_forward_limits : nullptr;
    forward_options.registry = options_.forward_registry;
    forward_options.loop = options_.loop;
    forward_options.pool = options_.pool;
    forward_options.open_stream = options_.open_stream;
    forward_options.queued_bytes = options_.queued_bytes;
    forward_options.send = options_.send;
    forward_options.reset = options_.reset;
    forward_options.consume = options_.consume;
    forward_.reset(new MuxForwardManager(forward_options));
}

MuxSession::~MuxSession() {
    // All event-loop resources are detached by on_connection_closed. Workers
    // must not keep the session alive or run this teardown on a pool thread.
#ifdef REMOTE_EXEC_CPP_TESTING
    if (options_.destroyed_for_testing)
        options_.destroyed_for_testing();
#endif
}

void MuxSession::on_stream_opened(std::uint32_t stream_id) {
    if (closed_) {
        return;
    }
    if (!handshake_stream_seen_) {
        handshake_stream_seen_ = true;
        handshake_stream_id_ = stream_id;
        handshake_input_ =
            std::make_shared<remote_exec::mux::ReceiveInput>(stream_id, options_.consume);
        return;
    }
    if (handshake_ != Handshake::Active) {
        if (options_.reset) {
            options_.reset(stream_id);
        }
        return;
    }
    assert(stream_role(stream_id) == StreamRole::None);
    streams_[stream_id] = StreamState();
    streams_[stream_id].opened_at_ms = platform::monotonic_ms();
    streams_[stream_id].input =
        std::make_shared<remote_exec::mux::ReceiveInput>(stream_id, options_.consume);
    if (options_.loop != nullptr) {
        const std::weak_ptr<MuxSession> weak = shared_from_this();
        rpc_timers_[stream_id] = options_.loop->add_timer(
            platform::monotonic_deadline_after_ms(REQUEST_PREFACE_TIMEOUT_MS),
            [weak, stream_id](const EventLoop::TimerKey& fired) {
                const std::shared_ptr<MuxSession> self = weak.lock();
                if (self) {
                    self->on_preface_timeout(stream_id, fired);
                }
            }
        );
    }
}

MuxSession::StreamRole MuxSession::stream_role(std::uint32_t stream_id) const {
    StreamRole role = StreamRole::None;
    const auto claim = [&role](bool present, StreamRole candidate) {
        if (present) {
            assert(role == StreamRole::None && "mux stream has more than one handler");
            role = candidate;
        }
    };
    claim(handshake_stream_seen_ && stream_id == handshake_stream_id_, StreamRole::Control);
    claim(streams_.count(stream_id) != 0U, StreamRole::Request);
    claim(exec_attaches_.count(stream_id) != 0U, StreamRole::Exec);
#ifdef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
    claim(transcript_sinks_.count(stream_id) != 0U, StreamRole::Transcript);
#endif
    claim(transfer_exports_.count(stream_id) != 0U, StreamRole::Export);
    claim(transfer_imports_.count(stream_id) != 0U, StreamRole::Import);
    // The forward manager's weak index routes to the forward-owned relay. It
    // does not transfer relay or backend ownership into this classification.
    claim(forward_ && forward_->owns_stream(stream_id), StreamRole::Forward);
    return role;
}

void MuxSession::on_stream_data(std::uint32_t stream_id, std::vector<std::uint8_t> data) {
    on_stream_data(stream_id, OwnedBytes(std::move(data)));
}

void MuxSession::on_stream_data(std::uint32_t stream_id, OwnedBytes data) {
    if (closed_) {
        return;
    }
    const auto role = stream_role(stream_id);
    if (role == StreamRole::Control) {
        if (!handshake_input_->append(std::move(data))) {
            request_close();
            return;
        }
        process_handshake_stream();
        return;
    }
    if (handshake_ != Handshake::Active) {
        if (options_.reset) {
            options_.reset(stream_id);
        }
        return;
    }
    switch (role) {
    case StreamRole::Forward:
        forward_->on_stream_data(stream_id, std::move(data));
        return;
    case StreamRole::Export:
        handle_transfer_data(stream_id, std::move(data), true);
        return;
    case StreamRole::Import:
        handle_transfer_data(stream_id, std::move(data), false);
        return;
#ifdef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
    case StreamRole::Transcript:
        handle_transcript_sink_data(stream_id, std::move(data));
        return;
#endif
    case StreamRole::Exec:
        handle_exec_attach_data(stream_id, std::move(data));
        return;
    case StreamRole::Request:
        break;
    case StreamRole::None:
    case StreamRole::Control:
        // A reset can leave decoded data in the current yamux batch. Only
        // on_stream_opened creates the initial request handler.
        return;
    }

    StreamState& stream = streams_.find(stream_id)->second;
    if (stream.exec_input) {
        append_exec_input(stream_id, std::move(data));
        return;
    }
    if (stream.file_write) {
        append_file_write(stream_id, std::move(data));
        return;
    }
    if (stream.handled && !stream.startup) {
        if (options_.consume)
            options_.consume(stream_id, data.size());
        return;
    }
    if (!stream.input->append(std::move(data))) {
        cancel_rpc_timer(stream_id);
        send_error(
            stream_id,
            remote_exec::contract::RpcErrorCode::BadRequest,
            "mux request envelope is too large"
        );
        streams_.erase(stream_id);
        return;
    }
    if (!stream.handled)
        process_request_stream(stream_id);
}

void MuxSession::on_stream_closed(std::uint32_t stream_id) {
    if (closed_) {
        return;
    }
    switch (stream_role(stream_id)) {
    case StreamRole::Control:
        if (handshake_ != Handshake::Active || (handshake_input_ && !handshake_input_->empty()))
            request_close();
        return;
    case StreamRole::Forward:
        forward_->on_stream_closed(stream_id);
        return;
    case StreamRole::Export:
    case StreamRole::Import:
        close_transfer_input(stream_id);
        return;
    case StreamRole::Exec: {
        const auto state = exec_attaches_.find(stream_id)->second;
        if (!state->input->empty() && options_.reset)
            options_.reset(stream_id);
        drop_exec_attach(stream_id);
        return;
    }
#ifdef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
    case StreamRole::Transcript:
        close_transcript_input(stream_id);
        return;
#endif
    case StreamRole::Request: {
        const auto it = streams_.find(stream_id);
        if (it->second.exec_input) {
            close_exec_input(stream_id);
            return;
        }
        if (it->second.file_write) {
            close_file_write(stream_id);
            return;
        }
        if (it->second.startup) {
            cancel_rpc_timer(stream_id);
            streams_.erase(it);
        } else if (!it->second.handled) {
            // A complete request may half-close while its response is pending.
            cancel_rpc_timer(stream_id);
            send_error(
                stream_id,
                remote_exec::contract::RpcErrorCode::BadRequest,
                "mux request stream closed before a complete envelope"
            );
            streams_.erase(it);
        }
        return;
    }
    case StreamRole::None:
        return;
    }
}

void MuxSession::on_stream_reset(std::uint32_t stream_id) {
    if (closed_) {
        return;
    }
    cancel_replies(stream_id);
    cancel_file_write(stream_id);
    cancel_exec_input(stream_id);
    cancel_rpc_timer(stream_id);
    cancel_forward_request(stream_id);
    switch (stream_role(stream_id)) {
    case StreamRole::Control:
        if (handshake_ != Handshake::Active)
            request_close();
        return;
    case StreamRole::Forward:
        forward_->on_stream_reset(stream_id);
        return;
    case StreamRole::Export:
    case StreamRole::Import:
        drop_transfer(stream_id);
        return;
    case StreamRole::Exec:
        drop_exec_attach(stream_id);
        return;
#ifdef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
    case StreamRole::Transcript:
        drop_transcript_sink(stream_id);
        return;
#endif
    case StreamRole::Request: {
        const auto request = streams_.find(stream_id);
        if (request->second.interest)
            request->second.interest->cancel();
        streams_.erase(request);
        return;
    }
    case StreamRole::None:
        return;
    }
}

void MuxSession::on_connection_closed() {
    if (closed_)
        return;
    closed_ = true;
    if (options_.connection_lease)
        options_.connection_lease->revoke();
    if (options_.loop != nullptr) {
        for (std::map<std::uint32_t, EventLoop::Timer>::iterator it = rpc_timers_.begin();
             it != rpc_timers_.end();
             ++it) {
            options_.loop->cancel_timer(it->second);
        }
    }
    rpc_timers_.clear();
    stream_idle_.clear();
    while (!exec_attaches_.empty()) {
        drop_exec_attach(exec_attaches_.begin()->first);
    }
    while (!transfer_exports_.empty()) {
        drop_transfer(transfer_exports_.begin()->first);
    }
    while (!transfer_imports_.empty()) {
        drop_transfer(transfer_imports_.begin()->first);
    }
#ifdef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
    while (!transcript_sinks_.empty()) {
        drop_transcript_sink(transcript_sinks_.begin()->first);
    }
#endif
    for (const auto& request : streams_) {
        cancel_file_write(request.first);
        cancel_exec_input(request.first);
        if (request.second.interest)
            request.second.interest->cancel();
    }
    streams_.clear();
    while (!replies_.empty())
        cancel_replies(replies_.begin()->first);
    handshake_input_.reset();
    if (forward_) {
        forward_->close();
        forward_.reset();
    }
}

bool MuxSession::closed() const {
    return closed_;
}

void MuxSession::process_handshake_stream() {
    for (;;) {
        remote_exec::mux::Envelope message;
        const auto status = handshake_input_->next(protocol_minor_, &message);
        const auto kind = message.kind;
        auto& body = message.body;
        if (status == remote_exec::mux::EnvelopeStatus::Truncated) {
            return;
        }
        if (status == remote_exec::mux::EnvelopeStatus::Invalid) {
            send_error(
                handshake_stream_id_,
                remote_exec::contract::RpcErrorCode::BadRequest,
                "invalid mux control envelope"
            );
            request_close();
            return;
        }

        handshake_input_->complete(message.wire_bytes);
        if (handshake_ == Handshake::Hello) {
            if (kind != remote_exec::contract::MessageKind::Hello) {
                request_close();
                return;
            }
            if (!handle_hello(body))
                return;
            continue;
        }
        if (handshake_ == Handshake::Activate) {
            if (kind != remote_exec::contract::MessageKind::Activate || !handle_activate(body)) {
                request_close();
                return;
            }
            continue;
        }
        REMOTE_EXEC_CPP_LOG(LOG_WARN, "mux", "unexpected data after Hello handshake");
        request_close();
        return;
    }
}

bool MuxSession::handle_hello(const OwnedBytes& body) {
    if (options_.config == nullptr || options_.metadata == nullptr) {
        request_close();
        return false;
    }

    remote_exec::wire::Hello hello;
    std::string error;
    if (!remote_exec::mux::handshake_codec::decode_hello(body.flatten(), &hello, &error)) {
        REMOTE_EXEC_CPP_LOG(LOG_WARN, "mux", "invalid mux Hello: " + error);
        request_close();
        return false;
    }

    const std::uint16_t minimum =
        std::max(hello.min_minor, remote_exec::contract::kMinProtocolMinor);
    const std::uint16_t maximum =
        std::min(hello.max_minor, remote_exec::contract::kMaxProtocolMinor);
    if (minimum > maximum) {
        REMOTE_EXEC_CPP_LOG(
            LOG_WARN,
            "mux",
            "unsupported protocol minor range: received " + std::to_string(hello.min_minor)
                + "..=" + std::to_string(hello.max_minor) + ", expected overlap with "
                + std::to_string(remote_exec::contract::kMinProtocolMinor)
                + "..=" + std::to_string(remote_exec::contract::kMaxProtocolMinor)
        );
        request_close();
        return false;
    }
    protocol_minor_ = maximum;
    if (!is_canonical_uuid(hello.broker_id)) {
        REMOTE_EXEC_CPP_LOG(LOG_WARN, "mux", "mux hello used a noncanonical broker UUID");
        request_close();
        return false;
    }
    if (options_.config != nullptr && options_.config->connection_mode == ConnectionMode::Reverse
        && !options_.config->expected_broker_id.empty()
        && hello.broker_id != options_.config->expected_broker_id) {
        REMOTE_EXEC_CPP_LOG(
            LOG_ERROR,
            "mux",
            "reverse mux broker id `" + hello.broker_id + "` does not match expected `"
                + options_.config->expected_broker_id + "`"
        );
        request_close();
        return false;
    }
    const std::string authenticated_broker_id =
        options_.authenticated_broker_id ? options_.authenticated_broker_id() : std::string();
    if (!authenticated_broker_id.empty() && hello.broker_id != authenticated_broker_id) {
        REMOTE_EXEC_CPP_LOG(
            LOG_WARN,
            "mux",
            "mux hello broker id does not match the TLS principal"
        );
        request_close();
        return false;
    }
    if (!options_.allowed_brokers.empty()) {
        bool allowed = false;
        for (std::size_t i = 0; i < options_.allowed_brokers.size(); ++i) {
            if (options_.allowed_brokers[i] == hello.broker_id) {
                allowed = true;
                break;
            }
        }
        if (!allowed) {
            REMOTE_EXEC_CPP_LOG(LOG_WARN, "mux", "mux hello broker is not allowlisted");
            request_close();
            return false;
        }
    }

    broker_id_ = hello.broker_id;
    if (options_.hello)
        options_.hello(broker_id_);
    handshake_ = Handshake::Activate;
    send_stream(handshake_stream_id_, welcome_message(), false);
    return !closed_;
}
bool MuxSession::handle_activate(const OwnedBytes& body) {
    remote_exec::wire::Activate activation;
    std::string error;
    if (!decode_message<remote_exec::contract::MessageKind::Activate>(
            body,
            &activation,
            protocol_minor_,
            &error
        )
        || activation.connection_id != candidate_id_)
        return false;
    options_.connection_lease = options_.activate ? options_.activate(broker_id_)
                                                  : std::make_shared<MuxConnectionLease>(
                                                        options_.connection_id,
                                                        std::make_shared<MuxBrokerOwner>(broker_id_)
                                                    );
    if (!options_.connection_lease)
        return false;
    if (forward_)
        forward_->set_owner(
            options_.connection_lease->owner->token,
            options_.ownership,
            protocol_minor_
        );
    handshake_ = Handshake::Active;
    remote_exec::wire::Activated activated;
    activated.connection_id = candidate_id_;
    send_stream(
        handshake_stream_id_,
        encode_message<remote_exec::contract::MessageKind::Activated>(activated, protocol_minor_),
        true
    );
    return !closed_;
}

void MuxSession::handle_forward_register(std::uint32_t stream_id, const OwnedBytes& body) {
    remote_exec::wire::ForwardRegister registration;
    std::string decode_error;
    if (!decode_message<remote_exec::contract::MessageKind::ForwardRegister>(
            body,
            &registration,
            protocol_minor_,
            &decode_error
        )
        || !forward_) {
        send_error(
            stream_id,
            remote_exec::contract::RpcErrorCode::BadRequest,
            "invalid forward registration"
        );
        streams_.erase(stream_id);
        return;
    }
    streams_[stream_id].registering_forward = registration.forward_id;
    streams_[stream_id].registering_role = registration.role;
    REMOTE_EXEC_CPP_LOG(
        LOG_TRACE,
        "mux",
        LogMessageBuilder("forward registration request")
            .field("stream_id", stream_id)
            .quoted_field("forward_id", registration.forward_id)
            .field("role", static_cast<unsigned>(registration.role))
            .field("protocol", static_cast<unsigned>(registration.protocol))
            .str()
    );
    const std::weak_ptr<MuxSession> weak = shared_from_this();
    const std::string forward_id = registration.forward_id;
    const std::uint64_t timeout = options_.config ? options_.config->request_timeout_ms : 300000UL;
    rpc_timers_[stream_id] = options_.loop->add_timer(
        platform::monotonic_ms() + timeout,
        [weak, stream_id](const EventLoop::TimerKey& fired) {
            const auto self = weak.lock();
            if (self)
                self->on_rpc_timeout(stream_id, fired);
        }
    );
    forward_->register_forward_async(
        registration,
        [weak, stream_id, forward_id](const remote_exec::wire::ForwardRegisterAck& ack) {
            const auto self = weak.lock();
            if (!self || self->closed_ || self->streams_.find(stream_id) == self->streams_.end())
                return;
            REMOTE_EXEC_CPP_LOG(
                LOG_TRACE,
                "mux",
                LogMessageBuilder("forward registration result")
                    .field("stream_id", stream_id)
                    .quoted_field("forward_id", forward_id)
                    .field("result", ack.error.has ? "error" : "accepted")
                    .quoted_field(
                        "error_code",
                        ack.error.has ? ack.error.value.code : std::string()
                    )
                    .str()
            );
            self->cancel_rpc_timer(stream_id);
            self->send_stream(
                stream_id,
                encode_message<remote_exec::contract::MessageKind::ForwardRegisterAck>(
                    ack,
                    self->protocol_minor_
                ),
                true
            );
            self->streams_.erase(stream_id);
        },
        stream_id
    );
}

void MuxSession::handle_forward_remove(std::uint32_t stream_id, const OwnedBytes& body) {
    remote_exec::wire::ForwardRemove removal;
    std::string decode_error;
    if (!decode_message<remote_exec::contract::MessageKind::ForwardRemove>(
            body,
            &removal,
            protocol_minor_,
            &decode_error
        )
        || !forward_) {
        send_error(
            stream_id,
            remote_exec::contract::RpcErrorCode::BadRequest,
            "invalid forward removal"
        );
        streams_.erase(stream_id);
        return;
    }
    const std::weak_ptr<MuxSession> weak = shared_from_this();
    const std::uint64_t timeout = options_.config ? options_.config->request_timeout_ms : 300000UL;
    rpc_timers_[stream_id] = options_.loop->add_timer(
        platform::monotonic_ms() + timeout,
        [weak, stream_id](const EventLoop::TimerKey& fired) {
            const auto self = weak.lock();
            if (self)
                self->on_rpc_timeout(stream_id, fired);
        }
    );
    forward_->remove_forward_async(removal.forward_id, [weak, stream_id, removal]() {
        const auto self = weak.lock();
        if (!self || self->closed_ || self->streams_.find(stream_id) == self->streams_.end())
            return;
        self->cancel_rpc_timer(stream_id);
        remote_exec::wire::ForwardRemoveAck ack;
        ack.forward_id = removal.forward_id;
        self->send_stream(
            stream_id,
            encode_message<remote_exec::contract::MessageKind::ForwardRemoveAck>(
                ack,
                self->protocol_minor_
            ),
            true
        );
        self->streams_.erase(stream_id);
    });
}

void MuxSession::cancel_forward_request(std::uint32_t stream_id) {
    const auto request = streams_.find(stream_id);
    if (request != streams_.end() && forward_ && !request->second.registering_forward.empty()) {
        forward_->cancel_registration(
            request->second.registering_forward,
            request->second.registering_role,
            stream_id
        );
    }
}

void MuxSession::process_request_stream(std::uint32_t stream_id) {
    const auto it = streams_.find(stream_id);
    if (it == streams_.end() || it->second.handled)
        return;
    const auto input = it->second.input;
    remote_exec::mux::Envelope message;
    const auto status = input->next(protocol_minor_, &message);
    if (status == remote_exec::mux::EnvelopeStatus::Truncated)
        return;
    if (status == remote_exec::mux::EnvelopeStatus::Ok) {
        REMOTE_EXEC_CPP_LOG(
            LOG_TRACE,
            "mux",
            LogMessageBuilder("mux request preface completed")
                .field("stream_id", stream_id)
                .quoted_field("kind", remote_exec::contract::message_kind_name(message.kind))
                .field("wire_bytes", message.wire_bytes)
                .field("elapsed_ms", platform::monotonic_ms() - it->second.opened_at_ms)
                .str()
        );
    }
    cancel_rpc_timer(stream_id);
    if (status == remote_exec::mux::EnvelopeStatus::Invalid) {
        input->clear();
        send_error(
            stream_id,
            remote_exec::contract::RpcErrorCode::BadRequest,
            "invalid mux request envelope"
        );
        streams_.erase(stream_id);
        return;
    }
    input->complete(message.wire_bytes);
    const auto kind = message.kind;
    auto& body = message.body;
    if (kind == remote_exec::contract::MessageKind::ForwardDial) {
        remote_exec::wire::ForwardDial dial;
        std::string error;
        if (!decode_message<remote_exec::contract::MessageKind::ForwardDial>(
                body,
                &dial,
                protocol_minor_,
                &error
            )
            || !forward_) {
            if (options_.reset)
                options_.reset(stream_id);
            streams_.erase(stream_id);
            return;
        }
        streams_.erase(stream_id);
        forward_->on_dial(stream_id, dial, input);
        return;
    }
    it->second.handled = true;
    if (kind == remote_exec::contract::MessageKind::ExecWriteStart) {
        dispatch_exec_input(stream_id, body);
        return;
    }
    if (kind == remote_exec::contract::MessageKind::FileWriteStart) {
        dispatch_file_write(stream_id, body);
        return;
    }
    dispatch_request(stream_id, kind, std::move(body));
    // The installed owner retains this same queue, including a coalesced suffix.
    switch (stream_role(stream_id)) {
    case StreamRole::Export:
        pump_export(stream_id);
        break;
    case StreamRole::Import:
        pump_import(stream_id);
        break;
#ifdef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
    case StreamRole::Transcript:
        process_transcript_sink(stream_id);
        break;
#endif
    case StreamRole::Exec:
        process_exec_attach_input(stream_id);
        break;
    default:
        break;
    }
}

namespace {

bool is_typed_mux_request(remote_exec::contract::MessageKind kind) {
    using remote_exec::contract::MessageKind;
    switch (kind) {
    case MessageKind::FileReadRequest:
    case MessageKind::FileEditRequest:
    case MessageKind::ImageReadRequest:
    case MessageKind::PatchApplyRequest:
        return true;
    default:
        return false;
    }
}

} // namespace

void MuxSession::dispatch_request(
    std::uint32_t stream_id,
    remote_exec::contract::MessageKind kind,
    OwnedBytes body
) {
#ifdef REMOTE_EXEC_CPP_TESTING
    if (options_.dispatched_for_testing)
        options_.dispatched_for_testing();
#endif
    if (!options_.connection_lease || !options_.connection_lease->available()) {
        request_close();
        return;
    }
    if (kind == remote_exec::contract::MessageKind::ForwardRegister) {
        handle_forward_register(stream_id, body);
        return;
    }
    if (kind == remote_exec::contract::MessageKind::ForwardRemove) {
        handle_forward_remove(stream_id, body);
        return;
    }
    if (kind == remote_exec::contract::MessageKind::TranscriptOpen) {
#ifdef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
        dispatch_transcript_open(stream_id, std::move(body));
#else
        streams_.erase(stream_id);
        send_error(
            stream_id,
            remote_exec::contract::RpcErrorCode::TranscriptSinkDisabled,
            "transcript sink was not compiled into this daemon"
        );
#endif
        return;
    }
    if (kind == remote_exec::contract::MessageKind::ExecOpen) {
        dispatch_exec_open(stream_id, body);
        return;
    }
    if (kind == remote_exec::contract::MessageKind::ExportOpen) {
        dispatch_transfer_export(stream_id, body);
        return;
    }
    if (kind == remote_exec::contract::MessageKind::ImportOpen) {
        dispatch_transfer_import(stream_id, body);
        return;
    }
    if (is_typed_mux_request(kind)) {
        if (options_.mux_rpc == nullptr) {
            send_error(
                stream_id,
                remote_exec::contract::RpcErrorCode::DaemonUnavailable,
                "mux RPC dispatcher unavailable"
            );
            streams_.erase(stream_id);
            return;
        }
        dispatch_typed_rpc(stream_id, kind, std::move(body));
        return;
    }

    if (kind == remote_exec::contract::MessageKind::ExecInterruptRequest) {
        dispatch_exec_interrupt(stream_id, body);
        return;
    }
    if (kind == remote_exec::contract::MessageKind::ExecRelease
        || kind == remote_exec::contract::MessageKind::ExecStop) {
        dispatch_exec_control(stream_id, kind, body);
        return;
    }

    send_error(
        stream_id,
        remote_exec::contract::RpcErrorCode::BadRequest,
        "unexpected mux request kind"
    );
    streams_.erase(stream_id);
}

void MuxSession::dispatch_typed_rpc(
    std::uint32_t stream_id,
    remote_exec::contract::MessageKind kind,
    OwnedBytes body
) {
    if (options_.pool == nullptr || options_.loop == nullptr || options_.config == nullptr) {
        send_error(
            stream_id,
            remote_exec::contract::RpcErrorCode::DaemonUnavailable,
            "mux RPC dispatch is unavailable"
        );
        streams_.erase(stream_id);
        return;
    }

    streams_[stream_id].request_started_at_ms = platform::monotonic_ms();
    arm_rpc_timer(
        stream_id,
        platform::monotonic_deadline_after_ms(options_.config->request_timeout_ms)
    );
    std::weak_ptr<MuxSession> weak = shared_from_this();

    const auto interest = std::make_shared<ExecRequestInterest>();
    const auto lease = options_.connection_lease;
    streams_[stream_id].interest = interest;
    const MuxRpc* rpc = options_.mux_rpc;
    BlockingPool* pool = options_.pool;
    EventLoop* loop = options_.loop;
    const auto request_body = std::make_shared<RpcRequestBody>(std::move(body));
    const std::weak_ptr<RpcRequestBody> queued = request_body;
    interest->wake = [queued]() {
        if (const auto body = queued.lock())
            body->cancel();
    };
    const std::uint16_t minor = protocol_minor_;
    const bool posted = options_.pool->post(
        [rpc, pool, loop, weak, stream_id, kind, request_body, minor, interest, lease]() {
            // Worker jobs own values and cancellation interest, never the loop's
            // session. Only the completion posted to that loop may lock it.
            if (interest->cancelled.load() || !lease || !lease->available())
                return;
            auto body = request_body->take();
            if (interest->cancelled.load())
                return;
            std::shared_ptr<MuxRpc::Result> result;
            try {
                result = std::make_shared<MuxRpc::Result>(rpc->dispatch(kind, body, minor));
                result->defer_cleanup(pool);
            } catch (...) {
                result = std::make_shared<MuxRpc::Result>(
                    MuxRpc::Result::failure(rpc_failure(std::current_exception()), minor)
                );
            }
            loop->post([weak, stream_id, kind, result, interest, lease]() {
                const auto self = weak.lock();
                if (!self || self->closed_ || interest->cancelled.load() || !lease->available())
                    return;
                const auto request = self->streams_.find(stream_id);
                if (request == self->streams_.end() || request->second.interest != interest)
                    return;
                const auto source = result->take_producer();
                if (result->error()) {
                    auto error = *result->error();
                    error.operation.has = true;
                    error.operation.value = remote_exec::contract::message_kind_name(kind);
                    report_rpc_failure("mux_rpc", stream_id, error);
                    self->cancel_rpc_timer(stream_id);
                    self->send_wire_error(stream_id, error);
                } else if (source) {
                    auto& reply = self->replies_[stream_id];
                    reply.source = source;
                    reply.request_started_at_ms = request->second.request_started_at_ms;
                    reply.source_started_at_ms = platform::monotonic_ms();
                    REMOTE_EXEC_CPP_LOG(
                        LOG_TRACE,
                        "mux",
                        LogMessageBuilder("streamed response source ready")
                            .field("stream_id", stream_id)
                            .quoted_field("operation", source->operation())
                            .str()
                    );
                    self->flush_replies(stream_id);
                } else {
                    self->cancel_rpc_timer(stream_id);
                    self->send_stream(stream_id, result->take_message(), true);
                }
                self->streams_.erase(stream_id);
            });
        }
    );
    if (!posted) {
        cancel_rpc_timer(stream_id);
        send_error(
            stream_id,
            remote_exec::contract::RpcErrorCode::DaemonUnavailable,
            "mux RPC worker queue is full"
        );
        streams_.erase(stream_id);
    }
}

void MuxSession::on_preface_timeout(std::uint32_t stream_id, const EventLoop::TimerKey& fired) {
    if (!consume_rpc_timer(stream_id, fired))
        return;
    const auto it = streams_.find(stream_id);
    if (it != streams_.end())
        REMOTE_EXEC_CPP_LOG(
            LOG_DEBUG,
            "mux",
            LogMessageBuilder("mux request preface timed out")
                .field("stream_id", stream_id)
                .field("elapsed_ms", platform::monotonic_ms() - it->second.opened_at_ms)
                .field("buffered_bytes", it->second.input ? it->second.input->size() : 0U)
                .field("resident_bytes", it->second.input ? it->second.input->resident_bytes() : 0U)
                .str()
        );
    if (closed_ || it == streams_.end() || it->second.handled) {
        return;
    }
    streams_.erase(it);
    if (options_.reset) {
        options_.reset(stream_id);
    }
}

void MuxSession::arm_rpc_timer(std::uint32_t stream_id, std::uint64_t deadline) {
    const std::weak_ptr<MuxSession> weak = shared_from_this();
    rpc_timers_[stream_id] =
        options_.loop->add_timer(deadline, [weak, stream_id](const EventLoop::TimerKey& fired) {
            if (const auto self = weak.lock())
                self->on_rpc_timeout(stream_id, fired);
        });
}

void MuxSession::begin_stream_idle(std::uint32_t stream_id, bool response) {
    const auto timeout =
        options_.config ? options_.config->request_timeout_ms : DEFAULT_REQUEST_TIMEOUT_MS;
    const auto deadline = platform::monotonic_deadline_after_ms(timeout);
    stream_idle_[stream_id] = {deadline, response};
    arm_rpc_timer(stream_id, deadline);
}

void MuxSession::refresh_stream_idle(std::uint32_t stream_id, bool response) {
    const auto found = stream_idle_.find(stream_id);
    if (found == stream_idle_.end() || found->second.response != response)
        return;
    const auto timeout =
        options_.config ? options_.config->request_timeout_ms : DEFAULT_REQUEST_TIMEOUT_MS;
    // Let the current arm wake and consult the new deadline. This keeps timer
    // registration off the per-byte path and never counts unrelated streams.
    found->second.deadline = platform::monotonic_deadline_after_ms(timeout);
}

void MuxSession::on_response_written(std::uint32_t stream_id, bool fin) {
    const auto found = stream_idle_.find(stream_id);
    if (found == stream_idle_.end() || !found->second.response)
        return;
    if (fin)
        cancel_rpc_timer(stream_id);
    else
        refresh_stream_idle(stream_id, true);
}

void MuxSession::on_rpc_timeout(std::uint32_t stream_id, const EventLoop::TimerKey& fired) {
    if (!consume_rpc_timer(stream_id, fired))
        return;
    bool idle_write = false;
    const auto idle = stream_idle_.find(stream_id);
    if (idle != stream_idle_.end()) {
        if (platform::monotonic_ms() < idle->second.deadline) {
            arm_rpc_timer(stream_id, idle->second.deadline);
            return;
        }
        const bool response = idle->second.response;
        stream_idle_.erase(idle);
        if (response) {
            REMOTE_EXEC_CPP_LOG(
                LOG_DEBUG,
                "mux",
                LogMessageBuilder("streamed response made no progress")
                    .field("stream_id", stream_id)
                    .str()
            );
            // A partial envelope or a committed terminal may be in flight.
            // Reset the stream instead of attempting a second terminal reply.
            cancel_replies(stream_id);
            if (options_.reset)
                options_.reset(stream_id);
            return;
        }
        idle_write = true;
    }
    const auto found_reply = replies_.find(stream_id);
    if (found_reply != replies_.end()) {
        if (log_enabled(LOG_DEBUG)) {
            const auto& reply = found_reply->second;
            std::size_t pending_bytes = 0U;
            for (const auto& frame : reply.pending)
                pending_bytes += frame.bytes.size();
            log_message(
                LOG_DEBUG,
                "mux",
                LogMessageBuilder("streamed response timed out")
                    .field("stream_id", stream_id)
                    .quoted_field("operation", reply.source ? reply.source->operation() : "unknown")
                    .field(
                        "request_elapsed_ms",
                        platform::monotonic_ms() - reply.request_started_at_ms
                    )
                    .field(
                        "source_elapsed_ms",
                        platform::monotonic_ms() - reply.source_started_at_ms
                    )
                    .field("source_chunks", reply.source_read_count)
                    .field("pending_frames", reply.pending.size())
                    .field("pending_bytes", pending_bytes)
                    .field(
                        "queued_bytes",
                        options_.queued_bytes ? options_.queued_bytes(stream_id) : 0U
                    )
                    .field("read_in_flight", reply.read ? 1 : 0)
                    .str()
            );
        }
        // Transport-accepted envelopes retain their owner and drain in order.
        // Only not-yet-accepted data and interest in the source are withdrawn.
        cancel_replies(stream_id);
        send_error(
            stream_id,
            remote_exec::contract::RpcErrorCode::RequestTimeout,
            "response source exceeded the daemon timeout"
        );
        return;
    }
    const auto starting = exec_attaches_.find(stream_id);
    if (starting != exec_attaches_.end() && starting->second->startup) {
        send_error(
            stream_id,
            remote_exec::contract::RpcErrorCode::RequestTimeout,
            "exec creation exceeded the daemon timeout"
        );
        drop_exec_attach(stream_id);
        return;
    }
    if (closed_ || streams_.find(stream_id) == streams_.end()) {
        return;
    }
    if (streams_[stream_id].exec_input) {
        RpcFailure error(remote_exec::contract::RpcErrorCode::RequestTimeout);
        error.message = "exec input exceeded the daemon timeout";
        fail_exec_input(stream_id, error);
        return;
    }
    if (streams_[stream_id].file_write) {
        RpcFailure error(remote_exec::contract::RpcErrorCode::RequestTimeout);
        error.message = idle_write ? "file write stream made no progress"
                                   : "file write preparation exceeded the daemon timeout";
        fail_file_write(stream_id, error);
        return;
    }
    cancel_forward_request(stream_id);
    cancel_file_write(stream_id);
    cancel_exec_input(stream_id);
    if (streams_[stream_id].interest)
        streams_[stream_id].interest->cancel();
    send_error(
        stream_id,
        remote_exec::contract::RpcErrorCode::RequestTimeout,
        "RPC request exceeded the daemon timeout"
    );
    streams_.erase(stream_id);
}

bool MuxSession::consume_rpc_timer(std::uint32_t stream_id, const EventLoop::TimerKey& fired) {
    const auto it = rpc_timers_.find(stream_id);
    if (it == rpc_timers_.end() || !it->second.consume(fired))
        return false;
    rpc_timers_.erase(it);
    return true;
}

void MuxSession::cancel_rpc_timer(std::uint32_t stream_id) {
    stream_idle_.erase(stream_id);
    std::map<std::uint32_t, EventLoop::Timer>::iterator it = rpc_timers_.find(stream_id);
    if (it == rpc_timers_.end()) {
        return;
    }
    if (options_.loop != nullptr) {
        options_.loop->cancel_timer(it->second);
    }
    rpc_timers_.erase(it);
}

void MuxSession::dispatch_exec_attach(
    std::uint32_t stream_id,
    const remote_exec::wire::ExecResume& attach
) {
    if (options_.exec == nullptr || options_.loop == nullptr) {
        send_error(
            stream_id,
            remote_exec::contract::RpcErrorCode::DaemonUnavailable,
            "exec service unavailable"
        );
        streams_.erase(stream_id);
        return;
    }

    RpcFailure auth_error;
    const auto output = options_.exec->authorized_output(
        attach.daemon_session_id,
        options_.connection_lease,
        &auth_error
    );
    if (!output) {
        send_wire_error(stream_id, auth_error);
        streams_.erase(stream_id);
        return;
    }

    std::shared_ptr<ExecAttachState> state = std::make_shared<ExecAttachState>();
    state->stream_id = stream_id;
    state->daemon_session_id = attach.daemon_session_id;
    state->output = output;
    state->next_offset = attach.from_offset;
    state->input = std::move(streams_[stream_id].input);
    streams_.erase(stream_id);
    exec_attaches_[stream_id] = state;

    remote_exec::wire::ExecControlResponse opened;
    opened.daemon_session_id = attach.daemon_session_id;
    opened.daemon_instance_id = options_.metadata->daemon_instance_id;
    state->pending.emplace_back(
        encode_message<remote_exec::contract::MessageKind::ExecOpened>(opened, protocol_minor_)
            .take_envelope(protocol_minor_),
        state->next_offset,
        false
    );
    begin_exec_output(state);
}

void MuxSession::begin_exec_output(const std::shared_ptr<ExecAttachState>& state) {
    const std::weak_ptr<MuxSession> weak = shared_from_this();
    const std::weak_ptr<ExecAttachState> weak_state = state;
    EventLoop* loop = options_.loop;
    state->subscription = state->output->subscribe([weak, weak_state, loop]() {
        const auto held = weak_state.lock();
        if (!held || held->wake_posted.exchange(true))
            return;
        loop->post([weak, weak_state]() {
            const auto self = weak.lock();
            const auto held = weak_state.lock();
            if (!self || !held)
                return;
            held->wake_posted.store(false);
            const auto found = self->exec_attaches_.find(held->stream_id);
            if (found == self->exec_attaches_.end() || found->second != held)
                return;
            if (held->output->discarded()) {
                self->drop_exec_attach(held->stream_id);
                if (self->options_.reset)
                    self->options_.reset(held->stream_id);
                return;
            }
            self->pump_exec_attach(held->stream_id);
        });
    });
    flush_exec_output(state);
}
void MuxSession::on_stream_writable(std::uint32_t stream_id) {
    if (closed_)
        return;
    if (!flush_replies(stream_id))
        return;
    switch (stream_role(stream_id)) {
    case StreamRole::Export:
    case StreamRole::Import:
        writable_transfer(stream_id);
        return;
    case StreamRole::Forward:
        forward_->on_stream_writable(stream_id);
        return;
#ifdef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
    case StreamRole::Transcript:
        writable_transcript(stream_id);
        return;
#endif
    case StreamRole::Exec: {
        const auto state = exec_attaches_.find(stream_id)->second;
        flush_exec_output(state);
        return;
    }
    case StreamRole::None:
    case StreamRole::Control:
    case StreamRole::Request:
        return;
    }
}

void MuxSession::flush_exec_output(const std::shared_ptr<ExecAttachState>& state) {
    const auto result = drain_pending(
        state->pending,
        [&](OwnedBytes& bytes, bool finish) {
            return options_.send(state->stream_id, bytes, finish);
        },
        [&](const ExecPendingFrame& frame) { state->next_offset = frame.next_offset; }
    );
    if (result == PendingDrain::Backpressured)
        return;
    if (result == PendingDrain::Closed || result == PendingDrain::TerminalAccepted) {
        drop_exec_attach(state->stream_id);
        return;
    }
    pump_exec_attach(state->stream_id);
}
void MuxSession::pump_exec_attach(std::uint32_t stream_id) {
    const auto found = exec_attaches_.find(stream_id);
    if (found == exec_attaches_.end())
        return;
    const auto state = found->second;
    const auto queued = options_.queued_bytes ? options_.queued_bytes(stream_id) : 0U;
    if (state->startup || !source_can_advance(state->pending.empty(), bool(state->pump), queued))
        return;
    if (state->output->discarded()) {
        drop_exec_attach(stream_id);
        if (options_.reset)
            options_.reset(stream_id);
        return;
    }
    // A caught-up attachment waits for its replay-log subscription to notify
    // this loop when output or the terminal result changes.
    if (state->replay_prepared && state->next_offset >= state->output->total_bytes()
        && !state->output->terminal_published())
        return;
    const auto result = std::make_shared<ExecPumpResult>();
    state->pump = result;
    const auto cursor = state->next_offset;
    const bool include_replay = !state->replay_prepared;
    const std::weak_ptr<MuxSession> weak = shared_from_this();
    EventLoop* const completion_loop = options_.loop;
    const std::uint16_t minor = protocol_minor_;
    state->output->enqueue_io(
        [state, result, cursor, include_replay, minor]() {
            compute_exec_pump(*result, state->output, cursor, include_replay, minor);
        },
        [weak, state, result, stream_id, completion_loop](std::exception_ptr read_failure) {
            completion_loop->post([weak, state, result, stream_id, read_failure]() {
                if (read_failure) {
                    result->snapshot = state->output->snapshot();
                    result->read_failure = exception_message(read_failure);
                }
                const auto self = weak.lock();
                if (!self)
                    return;
                const auto found = self->exec_attaches_.find(stream_id);
                if (found == self->exec_attaches_.end() || found->second != state)
                    return;
                state->pump.reset();
                state->replay_prepared = true;
                if (!result->read_failure.empty()) {
                    REMOTE_EXEC_CPP_LOG(
                        LOG_ERROR,
                        "exec_replay",
                        "session=" + state->daemon_session_id
                            + " stream=" + std::to_string(stream_id) + ": " + result->read_failure
                    );
                    remote_exec::wire::ExecReadFailure failure;
                    failure.error.kind = "internal";
                    failure.error.code = "internal_error";
                    failure.error.operation.has = true;
                    failure.error.operation.value = "exec_replay";
                    failure.error.details.set(
                        "phase",
                        remote_exec::id_tlv::ExtensionValue::string("replay_read")
                    );
                    if (result->snapshot.terminal) {
                        failure.known_terminal.has = true;
                        failure.known_terminal.value = *result->snapshot.terminal;
                    }
                    auto message =
                        encode_message<remote_exec::contract::MessageKind::ExecReadFailure>(
                            failure,
                            self->protocol_minor_
                        );
                    state->pending.push_back(
                        {message.take_envelope(self->protocol_minor_), state->next_offset, true}
                    );
                } else
                    state->pending.swap(result->frames);
                self->flush_exec_output(state);
            });
        }
    );
}

void MuxSession::handle_exec_attach_data(std::uint32_t stream_id, OwnedBytes data) {
    const std::map<std::uint32_t, std::shared_ptr<ExecAttachState>>::iterator it =
        exec_attaches_.find(stream_id);
    if (it == exec_attaches_.end()) {
        return;
    }
    std::shared_ptr<ExecAttachState> state = it->second;
    if (state->input->size() > MAX_STREAM_INPUT_BYTES
        || data.size() > MAX_STREAM_INPUT_BYTES - state->input->size()) {
        drop_exec_attach(stream_id);
        if (options_.reset) {
            options_.reset(stream_id);
        }
        return;
    }
    state->input->append(std::move(data));
    process_exec_attach_input(stream_id);
}

void MuxSession::process_exec_attach_input(std::uint32_t stream_id) {
    const auto found = exec_attaches_.find(stream_id);
    if (found == exec_attaches_.end())
        return;
    if (!options_.connection_lease || !options_.connection_lease->available()) {
        request_close();
        return;
    }
    const auto state = found->second;
    while (!state->input->empty()) {
        remote_exec::mux::Envelope message;
        const auto status = state->input->next(protocol_minor_, &message);
        state->input->complete(message.wire_bytes);
        const auto kind = message.kind;
        auto& body = message.body;
        if (status == remote_exec::mux::EnvelopeStatus::Truncated)
            return;
        std::string error;
        bool valid = status == remote_exec::mux::EnvelopeStatus::Ok;
        if (valid && state->startup) {
            remote_exec::wire::ExecTakeover takeover;
            valid = kind == remote_exec::contract::MessageKind::ExecTakeover
                    && decode_message<remote_exec::contract::MessageKind::ExecTakeover>(
                        body,
                        &takeover,
                        protocol_minor_,
                        &error
                    )
                    && state->startup->adopt();
            if (valid) {
                state->startup.reset();
                cancel_rpc_timer(stream_id);
                begin_exec_output(state);
            }
        } else if (valid) {
            remote_exec::wire::ExecProgress progress;
            valid = kind == remote_exec::contract::MessageKind::ExecProgress
                    && decode_message<remote_exec::contract::MessageKind::ExecProgress>(
                        body,
                        &progress,
                        protocol_minor_,
                        &error
                    )
                    && progress.through_offset <= state->output->total_bytes();
            if (valid) {
                if (state->progress)
                    state->progress->requested.store(
                        std::max(progress.through_offset, state->progress->requested.load())
                    );
                else {
                    state->progress = std::make_shared<ExecProgressWork>(progress.through_offset);
                    pump_exec_progress(state);
                }
            }
        }
        if (!valid) {
            drop_exec_attach(stream_id);
            if (options_.reset)
                options_.reset(stream_id);
            return;
        }
    }
}

void MuxSession::pump_exec_progress(const std::shared_ptr<ExecAttachState>& state) {
    const auto work = state->progress;
    const auto through = work->requested.load();
    const std::weak_ptr<MuxSession> weak = shared_from_this();
    EventLoop* const completion_loop = options_.loop;
    // One coalesced trim per attachment bounds source I/O work even when many
    // progress frames arrive while the disk worker is waiting for capacity.
    state->output->enqueue_io(
        [state, through]() {
            if (!state->output->discarded() && !state->output->trim_to(through))
                throw std::runtime_error("failed to trim acknowledged exec output");
        },
        [weak, state, work, through, completion_loop](std::exception_ptr failure) {
            completion_loop->post([weak, state, work, through, failure]() {
                const auto self = weak.lock();
                if (!self)
                    return;
                const auto found = self->exec_attaches_.find(state->stream_id);
                if (found == self->exec_attaches_.end() || found->second != state)
                    return;
                if (failure) {
                    const auto message = exception_message(failure);
                    const auto level =
                        state->trim_diagnostics.failed(platform::monotonic_ms(), message, false);
                    REMOTE_EXEC_CPP_LOG(
                        level,
                        "exec_replay",
                        "session=" + state->daemon_session_id + " trim: " + message
                    );
                } else {
                    const auto recovery =
                        state->trim_diagnostics.activated(platform::monotonic_ms());
                    if (recovery.recovered)
                        REMOTE_EXEC_CPP_LOG(
                            LOG_INFO,
                            "exec_replay",
                            "session=" + state->daemon_session_id + " trim recovered"
                        );
                }
                if (work->requested.load() > through)
                    self->pump_exec_progress(state);
                else
                    state->progress.reset();
            });
        }
    );
}

void MuxSession::drop_exec_attach(std::uint32_t stream_id) {
    const std::map<std::uint32_t, std::shared_ptr<ExecAttachState>>::iterator it =
        exec_attaches_.find(stream_id);
    if (it == exec_attaches_.end()) {
        return;
    }
    const std::shared_ptr<ExecAttachState> state = it->second;
    if (state->startup)
        cancel_rpc_timer(stream_id);
    if (state->subscription)
        state->output->unsubscribe(state->subscription);
    exec_attaches_.erase(it);
}

// Only metadata waits for the source input lease. A block remains stream-owned
// until its actual physical write callback returns; credit is released then.
struct ExecInputState {
    remote_exec::wire::ExecWriteStart request;
    remote_exec::mux::FiniteBodyInput input;
    std::shared_ptr<ExecControlWork> lease;
    enum class Phase : std::uint8_t { Receiving, Writing, Finishing };
    Phase phase = Phase::Receiving;
};

void MuxSession::dispatch_exec_input(std::uint32_t id, const OwnedBytes& body) {
    const auto state = std::make_shared<ExecInputState>();
    streams_[id].exec_input = state;
    std::string error;
    if (!decode_message<remote_exec::contract::MessageKind::ExecWriteStart>(
            body,
            &state->request,
            protocol_minor_,
            &error
        )
        || !options_.exec || !options_.loop) {
        RpcFailure failure(remote_exec::contract::RpcErrorCode::BadRequest);
        failure.message = error.empty() ? "exec service unavailable" : error;
        fail_exec_input(id, failure);
        return;
    }
    state->input = remote_exec::mux::FiniteBodyInput(
        std::move(streams_[id].input),
        state->request.content_bytes
    );
    const auto timeout =
        options_.config ? options_.config->request_timeout_ms : DEFAULT_REQUEST_TIMEOUT_MS;
    const std::weak_ptr<MuxSession> weak = shared_from_this();
    EventLoop* loop = options_.loop;
    rpc_timers_[id] = loop->add_timer(
        platform::monotonic_ms() + timeout,
        [weak, id](const EventLoop::TimerKey& fired) {
            if (const auto self = weak.lock())
                self->on_rpc_timeout(id, fired);
        }
    );
    const std::weak_ptr<ExecInputState> input = state;
    streams_[id].interest = options_.exec->open_input_async(
        state->request,
        options_.connection_lease,
        [weak, id, input](const std::shared_ptr<ExecControlWork>& lease) {
            const auto self = weak.lock();
            const auto state = input.lock();
            if (!self || self->closed_ || !state)
                return;
            const auto found = self->streams_.find(id);
            if (found == self->streams_.end() || found->second.exec_input != state)
                return;
            state->lease = lease;
            self->process_exec_input(id);
        },
        [weak, id, input](const ExecRpcOutcome& result) {
            const auto self = weak.lock();
            const auto state = input.lock();
            if (!self || self->closed_ || !state)
                return;
            const auto found = self->streams_.find(id);
            if (found == self->streams_.end() || found->second.exec_input != state)
                return;
            self->cancel_rpc_timer(id);
            if (result.has_error) {
                self->fail_exec_input(id, result.error);
                return;
            }
            self->send_stream(
                id,
                encode_message<remote_exec::contract::MessageKind::ExecWriteResponse>(
                    result.response,
                    self->protocol_minor_
                ),
                true
            );
            self->streams_.erase(id);
        },
        timeout,
        loop,
        protocol_minor_ < 3U
    );
}
void MuxSession::append_exec_input(std::uint32_t id, OwnedBytes bytes) {
    const auto state = streams_.find(id)->second.exec_input;
    if (!state->input.owner()->append(std::move(bytes))) {
        RpcFailure error(remote_exec::contract::RpcErrorCode::BadRequest);
        error.message = "exec input buffer exceeds its stream budget";
        fail_exec_input(id, error);
        return;
    }
    process_exec_input(id);
}
void MuxSession::process_exec_input(std::uint32_t id) {
    const auto found = streams_.find(id);
    if (found == streams_.end())
        return;
    const auto state = found->second.exec_input;
    if (!state || !state->lease || state->phase != ExecInputState::Phase::Receiving)
        return;
    remote_exec::mux::EnvelopePiece piece;
    const auto step = state->input.next(protocol_minor_, 64U * 1024U, &piece);
    using Step = remote_exec::mux::FiniteBodyInput::Step;
    if (step == Step::Waiting)
        return;
    if (step != Step::Data && step != Step::End) {
        RpcFailure error(remote_exec::contract::RpcErrorCode::BadRequest);
        error.message = step == Step::LengthMismatch
                            ? "exec input is truncated or has the wrong length"
                        : step == Step::UnexpectedFrame ? "unexpected stdin data frame"
                        : step == Step::LimitExceeded   ? "stdin frame exceeds its input limit"
                                                        : "invalid stdin stream";
        error.details.set(
            "reason",
            remote_exec::id_tlv::ExtensionValue::string(
                step == Step::LengthMismatch    ? "stdin_length"
                : step == Step::UnexpectedFrame ? "unexpected_stdin_frame"
                : step == Step::LimitExceeded   ? "stdin_frame_limit"
                                                : "invalid_stdin_stream"
            )
        );
        fail_exec_input(id, error);
        return;
    }
    if (step == Step::End) {
        state->phase = ExecInputState::Phase::Finishing;
        options_.exec->finish_input_async(state->lease);
        return;
    }
    if (piece.body.empty()) {
        state->input.owner()->complete(piece.wire_bytes);
        const std::weak_ptr<MuxSession> weak = shared_from_this();
        options_.loop->post([weak, id]() {
            if (const auto self = weak.lock())
                self->process_exec_input(id);
        });
        return;
    }
    std::string bytes;
    bytes.reserve(piece.body.size());
    piece.body.for_each([&](ByteView data) {
        bytes.append(reinterpret_cast<const char*>(data.data), data.size);
    });
    const auto credit = piece.wire_bytes;
    state->phase = ExecInputState::Phase::Writing;
    const std::weak_ptr<MuxSession> weak = shared_from_this();
    const std::weak_ptr<ExecInputState> input = state;
    options_.exec->write_input_async(
        state->lease,
        std::move(bytes),
        [weak, id, input, credit](const ExecRpcOutcome&) {
            const auto self = weak.lock();
            const auto state = input.lock();
            if (!self || self->closed_ || !state)
                return;
            const auto found = self->streams_.find(id);
            if (found == self->streams_.end() || found->second.exec_input != state)
                return;
            state->phase = ExecInputState::Phase::Receiving;
            state->input.owner()->complete(credit);
            self->process_exec_input(id);
        }
    );
}
void MuxSession::close_exec_input(std::uint32_t id) {
    const auto found = streams_.find(id);
    if (found == streams_.end() || !found->second.exec_input)
        return;
    found->second.exec_input->input.owner()->finish_input();
    process_exec_input(id);
}
void MuxSession::cancel_exec_input(std::uint32_t id) {
    const auto found = streams_.find(id);
    if (found != streams_.end() && found->second.exec_input && found->second.interest)
        found->second.interest->cancel();
}
void MuxSession::fail_exec_input(std::uint32_t id, const RpcFailure& error) {
    const auto found = streams_.find(id);
    if (found == streams_.end())
        return;
    cancel_exec_input(id);
    cancel_rpc_timer(id);
    if (found->second.exec_input && found->second.exec_input->input.owner())
        found->second.exec_input->input.owner()->clear();
    send_wire_error(id, error);
    streams_.erase(id);
}

void MuxSession::dispatch_exec(std::uint32_t stream_id, remote_exec::wire::ExecOpen start) {
    if (options_.exec == nullptr || options_.loop == nullptr) {
        send_error(
            stream_id,
            remote_exec::contract::RpcErrorCode::DaemonUnavailable,
            "exec service unavailable"
        );
        streams_.erase(stream_id);
        return;
    }

    std::uint64_t timeout_ms =
        options_.config != nullptr ? options_.config->request_timeout_ms : 300000UL;
    std::weak_ptr<MuxSession> weak = shared_from_this();
    EventLoop* loop = options_.loop;
    {
        rpc_timers_[stream_id] = loop->add_timer(
            platform::monotonic_ms() + timeout_ms,
            [weak, stream_id](const EventLoop::TimerKey& fired) {
                std::shared_ptr<MuxSession> self = weak.lock();
                if (self) {
                    self->on_rpc_timeout(stream_id, fired);
                }
            }
        );
    }
    const auto startup = std::make_shared<ExecStartup>(options_.exec, options_.connection_lease);
    if (startup)
        streams_[stream_id].startup = startup;
    ExecCallback done = [weak, stream_id, startup](const ExecRpcOutcome& outcome) {
        const std::shared_ptr<MuxSession> self = weak.lock();
        if (!self || self->closed_ || self->streams_.find(stream_id) == self->streams_.end()) {
            if (startup)
                startup->abandon();
            return;
        }
        if (outcome.has_error) {
            if (startup)
                startup->abandon();
            self->cancel_rpc_timer(stream_id);
            self->send_wire_error(stream_id, outcome.error);
            self->streams_.erase(stream_id);
            return;
        }
        const auto output = self->options_.exec->find_output(outcome.response.daemon_session_id);
        if (!output) {
            if (startup)
                startup->abandon();
            self->cancel_rpc_timer(stream_id);
            self->streams_.erase(stream_id);
            self->send_error(
                stream_id,
                remote_exec::contract::RpcErrorCode::Internal,
                "started exec output is unavailable"
            );
            return;
        }
        std::shared_ptr<ExecAttachState> state = std::make_shared<ExecAttachState>();
        state->stream_id = stream_id;
        state->daemon_session_id = outcome.response.daemon_session_id;
        state->output = output;
        state->startup = startup;
        state->input = std::move(self->streams_[stream_id].input);
        self->exec_attaches_[stream_id] = state;
        self->streams_.erase(stream_id);
        state->pending.emplace_back(
            encode_message<remote_exec::contract::MessageKind::ExecOpened>(
                outcome.response,
                self->protocol_minor_
            )
                .take_envelope(self->protocol_minor_),
            state->next_offset,
            false
        );
        self->flush_exec_output(state);
        if (!state->input->empty())
            self->process_exec_attach_input(stream_id);
    };

    streams_[stream_id].interest = options_.exec->start_async(
        std::move(start),
        options_.connection_lease,
        done,
        options_.loop,
        [startup](const std::string& id) {
            if (startup)
                startup->created(id);
        }
    );
}

void MuxSession::dispatch_exec_open(std::uint32_t stream_id, const OwnedBytes& body) {
    remote_exec::wire::ExecOpen open;
    std::string error;
    if (!decode_message<remote_exec::contract::MessageKind::ExecOpen>(
            body,
            &open,
            protocol_minor_,
            &error
        )) {
        send_error(
            stream_id,
            remote_exec::contract::RpcErrorCode::BadRequest,
            "invalid ExecOpen body"
        );
        streams_.erase(stream_id);
    } else if (open.as_start())
        dispatch_exec(stream_id, std::move(open));
    else
        dispatch_exec_attach(stream_id, *open.as_resume());
}
void MuxSession::dispatch_exec_control(
    std::uint32_t stream_id,
    remote_exec::contract::MessageKind kind,
    const OwnedBytes& body
) {
    if (!options_.exec || !options_.loop) {
        send_error(
            stream_id,
            remote_exec::contract::RpcErrorCode::DaemonUnavailable,
            "exec service unavailable"
        );
        streams_.erase(stream_id);
        return;
    }
    std::string error;
    remote_exec::wire::ExecRelease release;
    remote_exec::wire::ExecStop stop;
    const bool releasing = kind == remote_exec::contract::MessageKind::ExecRelease;
    const bool valid = releasing ? decode_message<remote_exec::contract::MessageKind::ExecRelease>(
                                       body,
                                       &release,
                                       protocol_minor_,
                                       &error
                                   )
                                 : decode_message<remote_exec::contract::MessageKind::ExecStop>(
                                       body,
                                       &stop,
                                       protocol_minor_,
                                       &error
                                   );
    if (!valid) {
        send_error(
            stream_id,
            remote_exec::contract::RpcErrorCode::BadRequest,
            error.empty() ? "invalid exec control body" : error
        );
        streams_.erase(stream_id);
        return;
    }
    const std::weak_ptr<MuxSession> weak = shared_from_this();
    EventLoop* loop = options_.loop;
    const auto timeout = options_.config ? options_.config->request_timeout_ms : 300000UL;
    rpc_timers_[stream_id] = loop->add_timer(
        platform::monotonic_ms() + timeout,
        [weak, stream_id](const EventLoop::TimerKey& fired) {
            if (const auto self = weak.lock())
                self->on_rpc_timeout(stream_id, fired);
        }
    );
    const auto done = [weak, stream_id, releasing](const ExecRpcOutcome& outcome) {
        const auto self = weak.lock();
        if (!self || self->closed_ || self->streams_.find(stream_id) == self->streams_.end())
            return;
        self->cancel_rpc_timer(stream_id);
        if (outcome.has_error)
            self->send_wire_error(stream_id, outcome.error);
        else if (releasing)
            self->send_stream(
                stream_id,
                encode_message<remote_exec::contract::MessageKind::ExecReleased>(
                    remote_exec::wire::ExecReleased(),
                    self->protocol_minor_
                ),
                true
            );
        else
            self->send_stream(
                stream_id,
                encode_message<remote_exec::contract::MessageKind::ExecStopped>(
                    remote_exec::wire::ExecStopped(),
                    self->protocol_minor_
                ),
                true
            );
        self->streams_.erase(stream_id);
    };
    if (releasing) {
        auto& waiter = streams_.at(stream_id).exec_release;
        const ExecCallback waiting_done = [loop, done](const ExecRpcOutcome& outcome) {
            loop->post([done, outcome]() { done(outcome); });
        };
        waiter = std::make_shared<ExecCallback>(waiting_done);
        options_.exec->release_async(
            release.daemon_session_id,
            options_.connection_lease,
            release.mode,
            {},
            waiter,
            loop
        );
    } else
        options_.exec
            ->stop_async(stop.daemon_session_id, options_.connection_lease, stop.cause, done, loop);
}

void MuxSession::dispatch_exec_interrupt(std::uint32_t stream_id, const OwnedBytes& body) {
    if (!options_.exec || !options_.loop) {
        send_error(
            stream_id,
            remote_exec::contract::RpcErrorCode::DaemonUnavailable,
            "exec service unavailable"
        );
        streams_.erase(stream_id);
        return;
    }
    remote_exec::wire::ExecInterruptRequest request;
    std::string error;
    if (!decode_message<remote_exec::contract::MessageKind::ExecInterruptRequest>(
            body,
            &request,
            protocol_minor_,
            &error
        )) {
        send_error(
            stream_id,
            remote_exec::contract::RpcErrorCode::BadRequest,
            error.empty() ? "invalid exec interrupt body" : error
        );
        streams_.erase(stream_id);
        return;
    }

    const std::weak_ptr<MuxSession> weak = shared_from_this();
    EventLoop* loop = options_.loop;
    const auto timeout = options_.config ? options_.config->request_timeout_ms : 300000UL;
    rpc_timers_[stream_id] = loop->add_timer(
        platform::monotonic_ms() + timeout,
        [weak, stream_id](const EventLoop::TimerKey& fired) {
            if (const auto self = weak.lock())
                self->on_rpc_timeout(stream_id, fired);
        }
    );
    const auto done = [weak, stream_id](const ExecRpcOutcome& outcome) {
        const auto self = weak.lock();
        if (!self || self->closed_ || self->streams_.find(stream_id) == self->streams_.end())
            return;
        self->cancel_rpc_timer(stream_id);
        if (outcome.has_error) {
            self->send_wire_error(stream_id, outcome.error);
        } else {
            self->send_stream(
                stream_id,
                encode_message<remote_exec::contract::MessageKind::ExecInterruptResponse>(
                    outcome.response,
                    self->protocol_minor_
                ),
                true
            );
        }
        self->streams_.erase(stream_id);
    };
    options_.exec
        ->interrupt_async(request.daemon_session_id, options_.connection_lease, done, loop);
}

void MuxSession::send_error(
    std::uint32_t stream_id,
    remote_exec::contract::RpcErrorCode code,
    const std::string& message
) {
    send_wire_error(stream_id, rpc_failure(code, message));
}

void MuxSession::send_wire_error(std::uint32_t stream_id, const RpcFailure& error) {
    send_wire_error(stream_id, to_wire_error(error));
}

void MuxSession::send_wire_error(
    std::uint32_t stream_id,
    const remote_exec::wire::ErrorReply& error
) {
    if (closed_) {
        return;
    }
    send_stream(stream_id, encode_error_response(error, protocol_minor_, stream_id), true);
}

void MuxSession::send_stream(std::uint32_t stream_id, EncodedMessage message, bool finish) {
    const auto kind = message.kind();
    if (closed_) {
        return;
    }
    const auto existing = replies_.find(stream_id);
    if (existing != replies_.end() && !existing->second.pending.empty()
        && existing->second.pending.back().finish) {
        REMOTE_EXEC_CPP_LOG(
            LOG_WARN,
            "mux",
            LogMessageBuilder("reply rejected after terminal was queued")
                .field("stream_id", stream_id)
                .quoted_field("kind", remote_exec::contract::message_kind_name(kind))
                .field("finish", finish)
                .str()
        );
        return;
    }
    if (!message_allowed(kind, protocol_minor_)) {
        send_error(
            stream_id,
            remote_exec::contract::RpcErrorCode::Internal,
            "response message requires a newer protocol minor"
        );
        return;
    }
    auto encoded = message.take_envelope(protocol_minor_);
    if (!options_.send)
        return;
    const bool waiting = existing != replies_.end();
    auto& reply = replies_[stream_id];
    reply.pending.emplace_back(std::move(encoded), finish);
    if (!waiting)
        flush_replies(stream_id);
}

bool MuxSession::flush_replies(std::uint32_t stream_id) {
    const auto found = replies_.find(stream_id);
    if (found == replies_.end())
        return true;
    auto& reply = found->second;
    const auto result = drain_pending(reply.pending, [&](OwnedBytes& bytes, bool finish) {
        const bool trace = reply.source && log_enabled(LOG_TRACE);
        const auto bytes_before = trace ? bytes.size() : 0U;
        const auto retained_before = trace ? bytes.retained_size() : 0U;
        const auto queued_before =
            trace && options_.queued_bytes ? options_.queued_bytes(stream_id) : 0U;
        const auto sent = options_.send(stream_id, bytes, finish);
        if (trace) {
            ++reply.source_send_attempt;
            const char* result_name = sent == MuxSendResult::Accepted        ? "accepted"
                                      : sent == MuxSendResult::Backpressured ? "backpressured"
                                                                             : "closed";
            log_message(
                LOG_TRACE,
                "mux",
                LogMessageBuilder("streamed response send")
                    .field("stream_id", stream_id)
                    .field("chunk", reply.source_read_count)
                    .field("attempt", reply.source_send_attempt)
                    .field("result", result_name)
                    .field("bytes", bytes_before)
                    .field("retained_bytes", retained_before)
                    .field("finish", finish)
                    .field("queued_before", queued_before)
                    .field(
                        "queued_after",
                        options_.queued_bytes ? options_.queued_bytes(stream_id) : 0U
                    )
                    .str()
            );
        }
        return sent;
    });
    if (result == PendingDrain::Backpressured)
        return false;
    if (result == PendingDrain::Closed || result == PendingDrain::TerminalAccepted) {
        // Transport owns an accepted terminal until the stream FIN is written.
        if (result == PendingDrain::Closed || !stream_idle_.count(stream_id))
            cancel_rpc_timer(stream_id);
        cancel_replies(stream_id);
        if (result == PendingDrain::TerminalAccepted && stream_id == handshake_stream_id_
            && handshake_ == Handshake::Active && options_.activated) {
            auto activated = std::move(options_.activated);
            activated();
        }
        return false;
    }
    if (reply.source) {
        const auto queued = options_.queued_bytes ? options_.queued_bytes(stream_id) : 0U;
        if (source_can_advance(reply.pending.empty(), bool(reply.read), queued))
            read_reply(stream_id);
        return false;
    }
    replies_.erase(found);
    return true;
}

void MuxSession::read_reply(std::uint32_t stream_id) {
    const auto found = replies_.find(stream_id);
    if (found == replies_.end() || !options_.pool || !options_.loop)
        return;
    auto& reply = found->second;
    if (!reply.source || reply.read)
        return;
    const auto work = std::make_shared<RpcResponseRead>();
    reply.read = work;
    work->trace_enabled = log_enabled(LOG_TRACE);
    work->chunk_index = ++reply.source_read_count;
    reply.source_send_attempt = 0U;
    if (work->trace_enabled)
        work->queued_at_ms = platform::monotonic_ms();
    const auto source = reply.source;
    const std::weak_ptr<MuxSession> weak = shared_from_this();
    EventLoop* loop = options_.loop;
    const bool posted = options_.pool->post([weak, source, work, stream_id, loop]() {
        if (work->trace_enabled)
            work->worker_started_at_ms = platform::monotonic_ms();
        if (source->cancelled.load())
            return;
        try {
            work->chunk = source->next(64U * 1024U);
            if (work->chunk.bytes.empty() && !work->chunk.finish && !work->chunk.error)
                throw std::runtime_error("streamed response source made no progress");
        } catch (...) {
            work->chunk.error.reset(new RpcFailure(rpc_failure(std::current_exception())));
            work->chunk.finish = true;
        }
        if (work->chunk.error) {
            work->chunk.error->operation.has = true;
            work->chunk.error->operation.value = source->operation();
        }
        if (work->trace_enabled)
            work->worker_finished_at_ms = platform::monotonic_ms();
        loop->post([weak, work, stream_id]() {
            const auto self = weak.lock();
            if (!self || self->closed_)
                return;
            const auto found = self->replies_.find(stream_id);
            if (found == self->replies_.end() || found->second.read != work)
                return;
            if (work->chunk.error) {
                report_rpc_failure("mux_rpc", stream_id, *work->chunk.error);
                work->had_error = true;
                work->chunk.bytes =
                    encode_error_response(*work->chunk.error, self->protocol_minor_, stream_id)
                        .take_envelope(self->protocol_minor_);
                work->chunk.finish = true;
                work->chunk.error.reset();
            }
            auto& reply = found->second;
            reply.read.reset();
            if (work->trace_enabled) {
                const auto callback_at_ms = platform::monotonic_ms();
                log_message(
                    LOG_TRACE,
                    "mux",
                    LogMessageBuilder("streamed response source chunk")
                        .field("stream_id", stream_id)
                        .quoted_field(
                            "operation",
                            reply.source ? reply.source->operation() : "unknown"
                        )
                        .field("chunk", work->chunk_index)
                        .field("encoded_bytes", work->chunk.bytes.size())
                        .field("finish", work->chunk.finish)
                        .field("error", work->had_error)
                        .field("worker_queue_ms", work->worker_started_at_ms - work->queued_at_ms)
                        .field(
                            "source_next_ms",
                            work->worker_finished_at_ms - work->worker_started_at_ms
                        )
                        .field("loop_handoff_ms", callback_at_ms - work->worker_finished_at_ms)
                        .field("source_elapsed_ms", callback_at_ms - reply.source_started_at_ms)
                        .field("request_elapsed_ms", callback_at_ms - reply.request_started_at_ms)
                        .str()
                );
            }
            if (!self->stream_idle_.count(stream_id))
                self->begin_stream_idle(stream_id, true);
            reply.pending.emplace_back(std::move(work->chunk.bytes), work->chunk.finish);
            self->flush_replies(stream_id);
        });
    });
    if (!posted) {
        if (!options_.pool->accepting()) {
            cancel_replies(stream_id);
            cancel_rpc_timer(stream_id);
            auto error = rpc_failure(
                remote_exec::contract::RpcErrorCode::DaemonUnavailable,
                "response worker is shutting down"
            );
            error.operation.has = true;
            error.operation.value = source->operation();
            send_wire_error(stream_id, error);
            return;
        }
        const std::weak_ptr<RpcResponseRead> pending = work;
        when_available_on(
            *options_.pool,
            *loop,
            pending,
            [weak, stream_id](const std::shared_ptr<RpcResponseRead>& work) {
                const auto self = weak.lock();
                if (!self || self->closed_)
                    return;
                const auto found = self->replies_.find(stream_id);
                if (found == self->replies_.end() || found->second.read != work)
                    return;
                found->second.read.reset();
                self->flush_replies(stream_id);
            }
        );
    }
}

void MuxSession::cancel_replies(std::uint32_t stream_id) {
    const auto found = replies_.find(stream_id);
    if (found == replies_.end())
        return;
    if (found->second.source && log_enabled(LOG_TRACE)) {
        std::size_t pending_size = 0U;
        for (const auto& frame : found->second.pending)
            pending_size += frame.bytes.size();
        log_message(
            LOG_TRACE,
            "mux",
            LogMessageBuilder("streamed response source released")
                .field("stream_id", stream_id)
                .quoted_field("operation", found->second.source->operation())
                .field(
                    "source_elapsed_ms",
                    platform::monotonic_ms() - found->second.source_started_at_ms
                )
                .field(
                    "request_elapsed_ms",
                    platform::monotonic_ms() - found->second.request_started_at_ms
                )
                .field("chunks", found->second.source_read_count)
                .field("pending_frames", found->second.pending.size())
                .field("pending_bytes", pending_size)
                .field(
                    "queued_bytes",
                    options_.queued_bytes ? options_.queued_bytes(stream_id) : 0U
                )
                .field("read_in_flight", found->second.read ? 1 : 0)
                .str()
        );
    }
    if (found->second.source)
        found->second.source->cancelled.store(true);
    replies_.erase(found);
}

void MuxSession::request_close() {
    if (closed_) {
        return;
    }
    if (options_.close) {
        options_.close();
    } else {
        on_connection_closed();
    }
}

EncodedMessage MuxSession::welcome_message() const {
    const DaemonConfig& config = *options_.config;
    const AppMetadata& metadata = *options_.metadata;

    const std::string daemon_id = config.daemon_id.empty() ? config.target : config.daemon_id;
    remote_exec::wire::Welcome welcome;
    welcome.protocol_minor = protocol_minor_;
    welcome.daemon_id = daemon_id;
    welcome.instance_id = instance_id_from_string(metadata.daemon_instance_id);
    welcome.connection_id = candidate_id_;
    if (options_.mux_rpc) {
#ifdef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
        welcome.metadata = options_.mux_rpc->target_info(options_.transcript_store != nullptr);
#else
        welcome.metadata = options_.mux_rpc->target_info(false);
#endif
    }
    return EncodedMessage::welcome(welcome);
}

#include "mux/mux_session.h"
#include "mux/mux_session_io.h"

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
#include "core/logging.h"
#include "exec/exec_service.h"
#include "mux/envelope.h"
#include "mux/handshake_codec.h"
#include "mux/mux_forward.h"
#include "platform/platform.h"
#include "rpc/mux_rpc.h"
#include "rpc/rpc_failures.h"
#include "transfer/transfer_stream.h"

using namespace mux_session_detail;

// Lives across spawn callbacks and connection teardown. The broker takes over
// only after its complete ExecTakeover; until then this guard owns retirement.
struct ExecStartup {
    ExecStartup(
        ExecService* value,
        const ExecOwner& identity,
        const std::shared_ptr<MuxConnectionLease>& connection
    )
        : service(value), owner(identity), lease(connection), phase(Phase::Pending) {}
    ~ExecStartup() { abandon(); }
    void created(const std::string& id) {
        {
            BasicLockGuard lock(mutex);
            session_id = id;
        }
        cleanup_if_abandoned();
    }
    bool adopt() {
        BasicLockGuard lock(mutex);
        if (phase != Phase::Pending || session_id.empty() || (owner && owner->expired.load()))
            return false;
        if (!service->adopt_session(session_id, owner, lease))
            return false;
        phase = Phase::Adopted;
        return true;
    }
    void abandon() {
        {
            BasicLockGuard lock(mutex);
            if (phase == Phase::Adopted)
                return;
            phase = Phase::Abandoned;
        }
        cleanup_if_abandoned();
    }
    void cleanup_if_abandoned() {
        std::string id;
        {
            BasicLockGuard lock(mutex);
            if (phase != Phase::Abandoned || session_id.empty())
                return;
            id.swap(session_id);
        }
        service->abandon_async(id, []() {});
    }
    BasicMutex mutex;
    ExecService* service;
    ExecOwner owner;
    std::shared_ptr<MuxConnectionLease> lease;
    std::string session_id;
    enum class Phase { Pending, Abandoned, Adopted };
    Phase phase;
};

struct ExecPendingFrame {
    OwnedBytes bytes;
    std::uint64_t next_offset;
    remote_exec::contract::MessageKind kind;
};
struct ExecPumpResult {
    ExecReplayLog::Snapshot snapshot;
    std::deque<ExecPendingFrame> frames;
    std::string read_failure;
};
struct ExecObservedSnapshot {
    std::uint64_t version;
    ExecReplayLog::Snapshot snapshot;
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
    std::shared_ptr<ExecObservedSnapshot> observed;
    remote_exec::mux::EnvelopeReader input;
    std::deque<ExecPendingFrame> pending;
    std::shared_ptr<ExecStartup> startup;
};

struct RpcResponseRead {
    MuxRpc::Result::Chunk chunk;
    std::string failure;
};

// A queued task holds only the handoff slot. Cancellation can release an
// unclaimed envelope immediately; an accepted worker moves the one owner out.
struct RpcRequestBody {
    explicit RpcRequestBody(OwnedBytes value) : bytes(std::move(value)) {}
    OwnedBytes take() {
        BasicLockGuard lock(mutex);
        return std::move(bytes);
    }
    void cancel() {
        OwnedBytes discarded;
        {
            BasicLockGuard lock(mutex);
            discarded = std::move(bytes);
        }
    }
    BasicMutex mutex;
    OwnedBytes bytes;
};

ExecPumpResult compute_exec_pump(
    const std::shared_ptr<ExecReplayLog>& output,
    std::uint64_t from_offset,
    bool include_replay,
    std::uint16_t minor
) {
    ExecPumpResult result;
    result.snapshot = output->snapshot();
    auto cursor = from_offset;
    auto frame = [&](EncodedMessage message, std::uint64_t offset) {
        result.frames.push_back({message.take_envelope(minor), offset, message.kind()});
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
    return result;
}

namespace {

remote_exec::wire::InstanceId instance_id_from_string(const std::string& value) {
    remote_exec::wire::InstanceId id;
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
    if (options_.loop != nullptr) {
        const std::weak_ptr<MuxSession> weak = shared_from_this();
        rpc_timers_[stream_id] = options_.loop->add_timer(
            platform::monotonic_ms() + 10000U,
            [weak, stream_id](EventLoop::TimerKey fired) {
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
    claim(transcript_sinks_.count(stream_id) != 0U, StreamRole::Transcript);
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

void MuxSession::on_stream_data(std::uint32_t stream_id, OwnedBytes data, bool* defer_credit) {
    if (closed_) {
        return;
    }
    const auto role = stream_role(stream_id);
    if (role == StreamRole::Control) {
        if (handshake_input_.size() > MAX_STREAM_INPUT_BYTES
            || data.size() > MAX_STREAM_INPUT_BYTES - handshake_input_.size()) {
            send_error(
                stream_id,
                remote_exec::contract::ErrorKind::InvalidInput,
                "bad_request",
                "mux control envelope is too large",
                false
            );
            request_close();
            return;
        }
        handshake_input_.append(std::move(data));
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
    case StreamRole::Transcript:
        handle_transcript_sink_data(stream_id, std::move(data));
        return;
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
        if (defer_credit)
            *defer_credit = true;
        append_exec_input(stream_id, std::move(data));
        return;
    }
    if (stream.file_write) {
        if (defer_credit)
            *defer_credit = true;
        // The write handler keeps its incremental reader, worker and credits.
        append_file_write(stream_id, std::move(data));
        return;
    }
    if (stream.handled && !stream.startup) {
        return;
    }
    if (stream.input.size() > MAX_STREAM_INPUT_BYTES
        || data.size() > MAX_STREAM_INPUT_BYTES - stream.input.size()) {
        cancel_rpc_timer(stream_id);
        send_error(
            stream_id,
            remote_exec::contract::ErrorKind::InvalidInput,
            "bad_request",
            "mux request envelope is too large",
            false
        );
        streams_.erase(stream_id);
        return;
    }
    const auto event_bytes = data.size();
    stream.input.append(std::move(data));
    if (!stream.handled)
        process_request_stream(stream_id, event_bytes, defer_credit);
}

void MuxSession::on_stream_closed(std::uint32_t stream_id) {
    if (closed_) {
        return;
    }
    switch (stream_role(stream_id)) {
    case StreamRole::Control:
        if (handshake_ != Handshake::Active || !handshake_input_.empty())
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
        if (!state->input.empty() && options_.reset)
            options_.reset(stream_id);
        drop_exec_attach(stream_id);
        return;
    }
    case StreamRole::Transcript:
        close_transcript_input(stream_id);
        return;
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
                remote_exec::contract::ErrorKind::InvalidInput,
                "bad_request",
                "mux request stream closed before a complete envelope",
                false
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
    case StreamRole::Transcript:
        drop_transcript_sink(stream_id);
        return;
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
    if (options_.loop != nullptr) {
        for (std::map<std::uint32_t, EventLoop::Timer>::iterator it = rpc_timers_.begin();
             it != rpc_timers_.end();
             ++it) {
            options_.loop->cancel_timer(it->second);
        }
    }
    rpc_timers_.clear();
    while (!exec_attaches_.empty()) {
        drop_exec_attach(exec_attaches_.begin()->first);
    }
    while (!transfer_exports_.empty()) {
        drop_transfer(transfer_exports_.begin()->first);
    }
    while (!transfer_imports_.empty()) {
        drop_transfer(transfer_imports_.begin()->first);
    }
    while (!transcript_sinks_.empty()) {
        drop_transcript_sink(transcript_sinks_.begin()->first);
    }
    for (const auto& request : streams_) {
        cancel_file_write(request.first);
        cancel_exec_input(request.first);
        if (request.second.interest)
            request.second.interest->cancel();
    }
    streams_.clear();
    while (!replies_.empty())
        cancel_replies(replies_.begin()->first);
    handshake_input_.clear();
    if (forward_) {
        forward_->close();
        forward_.reset();
    }
}

bool MuxSession::closed() const {
    return closed_;
}

bool MuxSession::hello_complete() const {
    return handshake_ == Handshake::Active;
}

void MuxSession::process_handshake_stream() {
    for (;;) {
        remote_exec::mux::Envelope message;
        const auto status = handshake_input_.next(protocol_minor_, &message);
        const auto kind = message.kind;
        auto& body = message.body;
        if (status == remote_exec::mux::EnvelopeStatus::Truncated) {
            return;
        }
        if (status == remote_exec::mux::EnvelopeStatus::Invalid) {
            send_error(
                handshake_stream_id_,
                remote_exec::contract::ErrorKind::InvalidInput,
                "bad_request",
                "invalid mux control envelope",
                false
            );
            request_close();
            return;
        }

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
        log_message(LOG_WARN, "mux", "unexpected data after Hello handshake");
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
        log_message(LOG_WARN, "mux", "invalid mux Hello: " + error);
        request_close();
        return false;
    }

    const std::uint16_t minimum =
        std::max(hello.min_minor, remote_exec::contract::kMinProtocolMinor);
    const std::uint16_t maximum =
        std::min(hello.max_minor, remote_exec::contract::kMaxProtocolMinor);
    if (minimum > maximum) {
        log_message(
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
    if (hello.broker_id.empty()) {
        log_message(LOG_WARN, "mux", "mux hello used an empty broker id");
        request_close();
        return false;
    }
    if (options_.config != nullptr && options_.config->connection_mode == ConnectionMode::Reverse
        && !options_.config->expected_broker_id.empty()
        && hello.broker_id != options_.config->expected_broker_id) {
        log_message(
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
        log_message(LOG_WARN, "mux", "mux hello broker id does not match the TLS principal");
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
            log_message(LOG_WARN, "mux", "mux hello broker is not allowlisted");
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
    options_.broker_owner = options_.connection_lease->owner;
    if (forward_)
        forward_->set_owner(options_.broker_owner->token, options_.ownership, protocol_minor_);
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
            remote_exec::contract::ErrorKind::InvalidInput,
            "bad_request",
            "invalid forward registration",
            false
        );
        streams_.erase(stream_id);
        return;
    }
    streams_[stream_id].registering_forward = registration.forward_id;
    streams_[stream_id].registering_role = registration.role;
    const std::weak_ptr<MuxSession> weak = shared_from_this();
    const std::uint64_t timeout = options_.config ? options_.config->request_timeout_ms : 300000UL;
    rpc_timers_[stream_id] = options_.loop->add_timer(
        platform::monotonic_ms() + timeout,
        [weak, stream_id](EventLoop::TimerKey fired) {
            const auto self = weak.lock();
            if (self)
                self->on_rpc_timeout(stream_id, fired);
        }
    );
    forward_->register_forward_async(
        registration,
        [weak, stream_id](const remote_exec::wire::ForwardRegisterAck& ack) {
            const auto self = weak.lock();
            if (!self || self->closed_ || self->streams_.find(stream_id) == self->streams_.end())
                return;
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
        }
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
            remote_exec::contract::ErrorKind::InvalidInput,
            "bad_request",
            "invalid forward removal",
            false
        );
        streams_.erase(stream_id);
        return;
    }
    const std::weak_ptr<MuxSession> weak = shared_from_this();
    const std::uint64_t timeout = options_.config ? options_.config->request_timeout_ms : 300000UL;
    rpc_timers_[stream_id] = options_.loop->add_timer(
        platform::monotonic_ms() + timeout,
        [weak, stream_id](EventLoop::TimerKey fired) {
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
            request->second.registering_role
        );
    }
}

void MuxSession::process_request_stream(
    std::uint32_t stream_id,
    std::size_t event_bytes,
    bool* defer_credit
) {
    std::map<std::uint32_t, StreamState>::iterator it = streams_.find(stream_id);
    if (it == streams_.end() || it->second.handled) {
        return;
    }
    StreamState& stream = it->second;

    remote_exec::mux::Envelope message;
    const auto status = stream.input.next(protocol_minor_, &message);
    const auto kind = message.kind;
    auto& body = message.body;
    if (status == remote_exec::mux::EnvelopeStatus::Truncated) {
        return;
    }
    cancel_rpc_timer(stream_id);
    if (status == remote_exec::mux::EnvelopeStatus::Invalid) {
        send_error(
            stream_id,
            remote_exec::contract::ErrorKind::InvalidInput,
            "bad_request",
            "invalid mux request envelope",
            false
        );
        streams_.erase(stream_id);
        return;
    }

    if (kind == remote_exec::contract::MessageKind::ForwardDial) {
        auto leftover = stream.input.take_remaining();
        streams_.erase(it);

        remote_exec::wire::ForwardDial dial;
        std::string decode_error;
        if (!decode_message<remote_exec::contract::MessageKind::ForwardDial>(
                body,
                &dial,
                protocol_minor_,
                &decode_error
            )
            || !forward_) {
            if (options_.reset) {
                options_.reset(stream_id);
            }
            return;
        }

        forward_->on_dial(stream_id, dial);
        if (!leftover.empty()) {
            forward_->on_stream_data(stream_id, std::move(leftover));
        }
        return;
    }

    stream.handled = true;
    auto leftover = stream.input.take_remaining();
    if (kind == remote_exec::contract::MessageKind::ExecWriteStart) {
        if (defer_credit)
            *defer_credit = true;
        const auto start_credit = event_bytes - std::min(event_bytes, leftover.size());
        dispatch_exec_input(stream_id, body, std::move(leftover), event_bytes, start_credit);
        return;
    }
    if (kind == remote_exec::contract::MessageKind::FileWriteStart) {
        if (defer_credit)
            *defer_credit = true;
        const auto start_credit = event_bytes - std::min(event_bytes, leftover.size());
        dispatch_file_write(stream_id, body, std::move(leftover), event_bytes, start_credit);
        return;
    }
    dispatch_request(stream_id, kind, std::move(body));
    // A preface and the next envelope may share a yamux DATA frame. Transfer
    // the suffix to the installed stream handler rather than discarding it.
    const auto installed = stream_role(stream_id);
    if (!leftover.empty()) {
        switch (installed) {
        case StreamRole::Request: {
            const auto starting = streams_.find(stream_id);
            if (starting->second.startup)
                starting->second.input.append(std::move(leftover));
            break;
        }
        case StreamRole::Export:
        case StreamRole::Import:
        case StreamRole::Transcript:
        case StreamRole::Exec:
            on_stream_data(stream_id, std::move(leftover));
            break;
        case StreamRole::None:
        case StreamRole::Control:
        case StreamRole::Forward:
            break;
        }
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
    if (!options_.connection_lease || !options_.connection_lease->valid.load()) {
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
        dispatch_transcript_open(stream_id, std::move(body));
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
                remote_exec::contract::ErrorKind::Unavailable,
                "unavailable",
                "mux RPC dispatcher unavailable",
                true
            );
            streams_.erase(stream_id);
            return;
        }
        dispatch_typed_rpc(stream_id, kind, std::move(body));
        return;
    }

    if (kind == remote_exec::contract::MessageKind::ExecRelease
        || kind == remote_exec::contract::MessageKind::ExecStop) {
        dispatch_exec_control(stream_id, kind, body);
        return;
    }

    send_error(
        stream_id,
        remote_exec::contract::ErrorKind::InvalidInput,
        "bad_request",
        "unexpected mux request kind",
        false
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
            remote_exec::contract::ErrorKind::Unavailable,
            "unavailable",
            "mux RPC dispatch is unavailable",
            true
        );
        streams_.erase(stream_id);
        return;
    }

    const std::uint64_t timeout_ms =
        static_cast<std::uint64_t>(options_.config->request_timeout_ms);
    std::weak_ptr<MuxSession> weak = shared_from_this();
    rpc_timers_[stream_id] = options_.loop->add_timer(
        platform::monotonic_ms() + timeout_ms,
        [weak, stream_id](EventLoop::TimerKey fired) {
            std::shared_ptr<MuxSession> self = weak.lock();
            if (self) {
                self->on_rpc_timeout(stream_id, fired);
            }
        }
    );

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
            if (interest->cancelled.load() || !lease || !lease->valid.load()
                || lease->owner->expired.load())
                return;
            auto body = request_body->take();
            if (interest->cancelled.load())
                return;
            const auto result = std::make_shared<MuxRpc::Result>(rpc->dispatch(kind, body, minor));
            result->defer_cleanup(pool);
            loop->post([weak, stream_id, result, interest, lease]() {
                const auto self = weak.lock();
                if (!self || self->closed_ || interest->cancelled.load() || !lease->valid.load())
                    return;
                const auto request = self->streams_.find(stream_id);
                if (request == self->streams_.end() || request->second.interest != interest)
                    return;
                const auto source = result->take_producer();
                if (source) {
                    self->replies_[stream_id].emplace_back(OwnedBytes(), false, source);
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
            remote_exec::contract::ErrorKind::Unavailable,
            "unavailable",
            "mux RPC worker queue is full",
            true
        );
        streams_.erase(stream_id);
    }
}

void MuxSession::on_preface_timeout(std::uint32_t stream_id, EventLoop::TimerKey fired) {
    if (!consume_rpc_timer(stream_id, fired))
        return;
    const auto it = streams_.find(stream_id);
    if (closed_ || it == streams_.end() || it->second.handled) {
        return;
    }
    streams_.erase(it);
    if (options_.reset) {
        options_.reset(stream_id);
    }
}

void MuxSession::on_rpc_timeout(std::uint32_t stream_id, EventLoop::TimerKey fired) {
    if (!consume_rpc_timer(stream_id, fired))
        return;
    if (replies_.count(stream_id)) {
        cancel_replies(stream_id);
        if (options_.reset)
            options_.reset(stream_id);
        return;
    }
    const auto starting = exec_attaches_.find(stream_id);
    if (starting != exec_attaches_.end() && starting->second->startup) {
        send_error(
            stream_id,
            remote_exec::contract::ErrorKind::Timeout,
            "request_timeout",
            "exec creation exceeded the daemon timeout",
            true
        );
        drop_exec_attach(stream_id);
        return;
    }
    if (closed_ || streams_.find(stream_id) == streams_.end()) {
        return;
    }
    if (streams_[stream_id].exec_input) {
        remote_exec::wire::Error error;
        error.kind = "timeout";
        error.code = "request_timeout";
        error.message = "exec input exceeded the daemon timeout";
        error.retryable = true;
        fail_exec_input(stream_id, error);
        return;
    }
    if (streams_[stream_id].file_write) {
        remote_exec::wire::Error error;
        error.kind = "timeout";
        error.code = "request_timeout";
        error.message = "file write exceeded the daemon timeout";
        error.retryable = true;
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
        remote_exec::contract::ErrorKind::Timeout,
        "request_timeout",
        "RPC request exceeded the daemon timeout",
        true
    );
    streams_.erase(stream_id);
}

bool MuxSession::consume_rpc_timer(std::uint32_t stream_id, EventLoop::TimerKey fired) {
    const auto it = rpc_timers_.find(stream_id);
    if (it == rpc_timers_.end() || !it->second.consume(fired))
        return false;
    rpc_timers_.erase(it);
    return true;
}

void MuxSession::cancel_rpc_timer(std::uint32_t stream_id) {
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
            remote_exec::contract::ErrorKind::Unavailable,
            "unavailable",
            "exec service unavailable",
            true
        );
        streams_.erase(stream_id);
        return;
    }

    remote_exec::wire::Error auth_error;
    const auto output = options_.exec->authorized_output(
        attach.daemon_session_id,
        options_.broker_owner,
        &auth_error
    );
    if (!output) {
        send_wire_error(stream_id, auth_error);
        streams_.erase(stream_id);
        return;
    }

    std::shared_ptr<ExecAttachState> state(new ExecAttachState());
    state->stream_id = stream_id;
    state->daemon_session_id = attach.daemon_session_id;
    state->output = output;
    state->next_offset = attach.from_offset;
    streams_.erase(stream_id);
    exec_attaches_[stream_id] = state;

    remote_exec::wire::ExecControlResponse opened;
    opened.daemon_session_id = attach.daemon_session_id;
    opened.daemon_instance_id = options_.metadata->daemon_instance_id;
    send_stream(
        stream_id,
        encode_message<remote_exec::contract::MessageKind::ExecOpened>(opened, protocol_minor_),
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
    pump_exec_attach(state->stream_id);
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
    case StreamRole::Transcript:
        writable_transcript(stream_id);
        return;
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
    // A blocked ExecOpened still owns the first bytes on this stream. Only a
    // writable notification retries it; source output must not overtake it.
    if (replies_.count(state->stream_id))
        return;
    while (!state->pending.empty()) {
        auto& frame = state->pending.front();
        const bool terminal = frame.kind == remote_exec::contract::MessageKind::ExecTerminal
                              || frame.kind == remote_exec::contract::MessageKind::ExecReadFailure;
        const auto result = options_.send(state->stream_id, frame.bytes, terminal);
        if (result == MuxSendResult::Backpressured)
            return;
        if (result == MuxSendResult::Closed) {
            drop_exec_attach(state->stream_id);
            return;
        }
        state->next_offset = frame.next_offset;
        state->pending.pop_front();
        if (terminal) {
            drop_exec_attach(state->stream_id);
            return;
        }
    }
    pump_exec_attach(state->stream_id);
}
void MuxSession::pump_exec_attach(std::uint32_t stream_id) {
    const auto found = exec_attaches_.find(stream_id);
    if (found == exec_attaches_.end())
        return;
    const auto state = found->second;
    if (state->startup || state->pump || !state->pending.empty())
        return;
    if (state->output->discarded()) {
        drop_exec_attach(stream_id);
        if (options_.reset)
            options_.reset(stream_id);
        return;
    }
    const auto version = state->output->version();
    if (state->observed && state->observed->version == version
        && state->next_offset >= state->observed->snapshot.total_bytes
        && !state->observed->snapshot.terminal)
        return;
    const auto result = std::make_shared<ExecPumpResult>();
    state->pump = result;
    const auto cursor = state->next_offset;
    const bool include_replay = !state->observed;
    const std::weak_ptr<MuxSession> weak = shared_from_this();
    EventLoop* loop = options_.loop;
    const std::uint16_t minor = protocol_minor_;
    state->output->enqueue_io(
        [weak, state, result, stream_id, loop, version, cursor, include_replay, minor]() {
            try {
                *result = compute_exec_pump(state->output, cursor, include_replay, minor);
            } catch (...) {
                result->snapshot = state->output->snapshot();
                result->read_failure = "failed to read exec replay output";
            }
            loop->post([weak, state, result, stream_id, version]() {
                const auto self = weak.lock();
                if (!self)
                    return;
                const auto found = self->exec_attaches_.find(stream_id);
                if (found == self->exec_attaches_.end() || found->second != state)
                    return;
                state->pump.reset();
                state->observed = std::make_shared<ExecObservedSnapshot>();
                state->observed->version = version;
                state->observed->snapshot = result->snapshot;
                if (!result->read_failure.empty()) {
                    remote_exec::wire::ExecReadFailure failure;
                    failure.error.kind = "internal";
                    failure.error.code = "internal_error";
                    failure.error.message = result->read_failure;
                    failure.error.operation.has = true;
                    failure.error.operation.value = "exec_replay";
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
                        {message.take_envelope(self->protocol_minor_),
                         state->next_offset,
                         message.kind()}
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
    if (state->input.size() > MAX_STREAM_INPUT_BYTES
        || data.size() > MAX_STREAM_INPUT_BYTES - state->input.size()) {
        drop_exec_attach(stream_id);
        if (options_.reset) {
            options_.reset(stream_id);
        }
        return;
    }
    state->input.append(std::move(data));
    process_exec_attach_input(stream_id);
}

void MuxSession::process_exec_attach_input(std::uint32_t stream_id) {
    const auto found = exec_attaches_.find(stream_id);
    if (found == exec_attaches_.end())
        return;
    if (!options_.connection_lease || !options_.connection_lease->valid.load()) {
        request_close();
        return;
    }
    const auto state = found->second;
    while (!state->input.empty()) {
        remote_exec::mux::Envelope message;
        const auto status = state->input.next(protocol_minor_, &message);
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
    EventLoop* loop = options_.loop;
    // One coalesced trim per attachment bounds source I/O work even when many
    // progress frames arrive while the disk worker is waiting for capacity.
    state->output->enqueue_io([weak, state, work, through, loop]() {
        if (!state->output->discarded() && !state->output->trim_to(through))
            log_message(LOG_WARN, "exec_replay", "failed to trim acknowledged exec output");
        loop->post([weak, state, work, through]() {
            const auto self = weak.lock();
            if (!self)
                return;
            const auto found = self->exec_attaches_.find(state->stream_id);
            if (found == self->exec_attaches_.end() || found->second != state)
                return;
            if (work->requested.load() > through)
                self->pump_exec_progress(state);
            else
                state->progress.reset();
        });
    });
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
    remote_exec::mux::EnvelopePieceReader input;
    std::shared_ptr<ExecControlWork> lease;
    std::uint64_t received = 0U;
    std::size_t uncredited = 0U;
    enum class Phase { Receiving, Writing, Finishing };
    Phase phase = Phase::Receiving;
    bool peer_fin = false;
};

void MuxSession::dispatch_exec_input(
    std::uint32_t id,
    const OwnedBytes& body,
    OwnedBytes remaining,
    std::size_t event_bytes,
    std::size_t start_credit
) {
    const auto state = std::make_shared<ExecInputState>();
    state->uncredited = event_bytes;
    streams_[id].exec_input = state;
    std::string error;
    if (!decode_message<remote_exec::contract::MessageKind::ExecWriteStart>(
            body,
            &state->request,
            protocol_minor_,
            &error
        )
        || !options_.exec || !options_.loop) {
        remote_exec::wire::Error failure;
        failure.kind = "invalid_input";
        failure.code = "bad_request";
        failure.message = error.empty() ? "exec service unavailable" : error;
        fail_exec_input(id, failure);
        return;
    }
    if (!state->input.append(std::move(remaining))) {
        remote_exec::wire::Error failure;
        failure.kind = "invalid_input";
        failure.code = "bad_request";
        failure.message = "exec input is too large";
        fail_exec_input(id, failure);
        return;
    }
    const auto timeout =
        options_.config ? options_.config->request_timeout_ms : DEFAULT_REQUEST_TIMEOUT_MS;
    const std::weak_ptr<MuxSession> weak = shared_from_this();
    EventLoop* loop = options_.loop;
    rpc_timers_[id] =
        loop->add_timer(platform::monotonic_ms() + timeout, [weak, id](EventLoop::TimerKey fired) {
            if (const auto self = weak.lock())
                self->on_rpc_timeout(id, fired);
        });
    const std::weak_ptr<ExecInputState> input = state;
    streams_[id].interest = options_.exec->open_input_async(
        state->request,
        options_.broker_owner,
        [weak, loop, id, input, start_credit](const std::shared_ptr<ExecControlWork>& lease) {
            loop->post([weak, id, input, lease, start_credit]() {
                const auto self = weak.lock();
                const auto state = input.lock();
                if (!self || self->closed_ || !state)
                    return;
                const auto found = self->streams_.find(id);
                if (found == self->streams_.end() || found->second.exec_input != state)
                    return;
                state->lease = lease;
                state->uncredited -= start_credit;
                if (self->options_.consume)
                    self->options_.consume(id, start_credit);
                self->process_exec_input(id);
            });
        },
        [weak, loop, id, input](const ExecRpcOutcome& result) {
            loop->post([weak, id, input, result]() {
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
                if (self->options_.consume && state->uncredited)
                    self->options_.consume(id, state->uncredited);
                self->send_stream(
                    id,
                    encode_message<remote_exec::contract::MessageKind::ExecWriteResponse>(
                        result.response,
                        self->protocol_minor_
                    ),
                    true
                );
                self->streams_.erase(id);
            });
        },
        timeout,
        options_.connection_lease
    );
}
void MuxSession::append_exec_input(std::uint32_t id, OwnedBytes bytes) {
    const auto state = streams_.find(id)->second.exec_input;
    state->uncredited += bytes.size();
    if (!state->input.append(std::move(bytes))) {
        remote_exec::wire::Error error;
        error.kind = "invalid_input";
        error.code = "bad_request";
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
    const auto status = state->input.next(protocol_minor_, 64U * 1024U, &piece);
    const auto fail = [&](const std::string& text) {
        remote_exec::wire::Error error;
        error.kind = "invalid_input";
        error.code = "bad_request";
        error.message = text;
        fail_exec_input(id, error);
    };
    if (status == remote_exec::mux::EnvelopeStatus::Invalid) {
        fail("invalid exec input envelope");
        return;
    }
    if (status == remote_exec::mux::EnvelopeStatus::Truncated) {
        if (!state->peer_fin)
            return;
        if (state->input.pending() || state->received != state->request.content_bytes) {
            fail("exec input ended before its declared content");
            return;
        }
        state->phase = ExecInputState::Phase::Finishing;
        options_.exec->finish_input_async(state->lease);
        return;
    }
    if (piece.kind != remote_exec::contract::MessageKind::RawData
        || (piece.first && piece.body_length > state->request.content_bytes - state->received)) {
        fail("exec input exceeds its declared length or has unexpected frame");
        return;
    }
    state->received += piece.body.size();
    if (piece.body.empty()) {
        state->uncredited -= piece.wire_bytes;
        if (options_.consume)
            options_.consume(id, piece.wire_bytes);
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
    EventLoop* loop = options_.loop;
    const std::weak_ptr<ExecInputState> input = state;
    options_.exec->write_input_async(
        state->lease,
        std::move(bytes),
        [weak, loop, id, input, credit](const ExecRpcOutcome&) {
            loop->post([weak, id, input, credit]() {
                const auto self = weak.lock();
                const auto state = input.lock();
                if (!self || self->closed_ || !state)
                    return;
                const auto found = self->streams_.find(id);
                if (found == self->streams_.end() || found->second.exec_input != state)
                    return;
                state->phase = ExecInputState::Phase::Receiving;
                state->uncredited -= credit;
                if (self->options_.consume)
                    self->options_.consume(id, credit);
                self->process_exec_input(id);
            });
        }
    );
}
void MuxSession::close_exec_input(std::uint32_t id) {
    const auto found = streams_.find(id);
    if (found == streams_.end() || !found->second.exec_input)
        return;
    found->second.exec_input->peer_fin = true;
    process_exec_input(id);
}
void MuxSession::cancel_exec_input(std::uint32_t id) {
    const auto found = streams_.find(id);
    if (found != streams_.end() && found->second.exec_input && found->second.interest)
        found->second.interest->cancel();
}
void MuxSession::fail_exec_input(std::uint32_t id, const remote_exec::wire::Error& error) {
    const auto found = streams_.find(id);
    if (found == streams_.end())
        return;
    cancel_exec_input(id);
    cancel_rpc_timer(id);
    if (found->second.exec_input && options_.consume)
        options_.consume(id, found->second.exec_input->uncredited);
    send_wire_error(id, error);
    streams_.erase(id);
}

void MuxSession::dispatch_exec(
    std::uint32_t stream_id,
    const remote_exec::wire::ExecStartRequest& start
) {
    if (options_.exec == nullptr || options_.loop == nullptr) {
        send_error(
            stream_id,
            remote_exec::contract::ErrorKind::Unavailable,
            "unavailable",
            "exec service unavailable",
            true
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
            [weak, stream_id](EventLoop::TimerKey fired) {
                std::shared_ptr<MuxSession> self = weak.lock();
                if (self) {
                    self->on_rpc_timeout(stream_id, fired);
                }
            }
        );
    }
    const auto owning_broker = options_.broker_owner;
    const auto startup =
        std::make_shared<ExecStartup>(options_.exec, owning_broker, options_.connection_lease);
    if (startup)
        streams_[stream_id].startup = startup;
    ExecCallback done = [weak, loop, stream_id, startup](const ExecRpcOutcome& outcome) {
        ExecRpcOutcome held = outcome;
        if (startup) {
            if (!held.has_error)
                startup->created(held.response.daemon_session_id);
        }
        loop->post([weak, stream_id, startup, held]() {
            const std::shared_ptr<MuxSession> self = weak.lock();
            if (!self || self->closed_ || self->streams_.find(stream_id) == self->streams_.end()) {
                if (startup)
                    startup->abandon();
                return;
            }
            if (held.has_error) {
                self->cancel_rpc_timer(stream_id);
                self->send_wire_error(stream_id, held.error);
                self->streams_.erase(stream_id);
                return;
            }
            const auto output = self->options_.exec->find_output(held.response.daemon_session_id);
            if (!output) {
                self->cancel_rpc_timer(stream_id);
                self->streams_.erase(stream_id);
                self->send_error(
                    stream_id,
                    remote_exec::contract::ErrorKind::Internal,
                    "internal_error",
                    "started exec output is unavailable",
                    false
                );
                return;
            }
            std::shared_ptr<ExecAttachState> state(new ExecAttachState());
            state->stream_id = stream_id;
            state->daemon_session_id = held.response.daemon_session_id;
            state->output = output;
            state->startup = startup;
            state->input = std::move(self->streams_[stream_id].input);
            self->exec_attaches_[stream_id] = state;
            self->streams_.erase(stream_id);
            self->send_stream(
                stream_id,
                encode_message<remote_exec::contract::MessageKind::ExecOpened>(
                    held.response,
                    self->protocol_minor_
                ),
                false
            );
            if (!state->input.empty())
                self->process_exec_attach_input(stream_id);
        });
    };

    streams_[stream_id].interest =
        options_.exec->start_async(start, options_.broker_owner, done, options_.connection_lease);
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
            remote_exec::contract::ErrorKind::InvalidInput,
            "bad_request",
            "invalid ExecOpen body",
            false
        );
        streams_.erase(stream_id);
    } else if (const auto start = open.as_start())
        dispatch_exec(stream_id, *start);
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
            remote_exec::contract::ErrorKind::Unavailable,
            "unavailable",
            "exec service unavailable",
            true
        );
        streams_.erase(stream_id);
        return;
    }
    std::string error;
    remote_exec::wire::ExecRelease release;
    remote_exec::wire::ExecStop stop;
    const bool releasing = kind == remote_exec::contract::MessageKind::ExecRelease;
    const bool valid =
        (releasing ? decode_message<remote_exec::contract::MessageKind::ExecRelease>(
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
                     ));
    if (!valid) {
        send_error(
            stream_id,
            remote_exec::contract::ErrorKind::InvalidInput,
            "bad_request",
            error.empty() ? "invalid exec control body" : error,
            false
        );
        streams_.erase(stream_id);
        return;
    }
    const std::weak_ptr<MuxSession> weak = shared_from_this();
    EventLoop* loop = options_.loop;
    const auto timeout = options_.config ? options_.config->request_timeout_ms : 300000UL;
    rpc_timers_[stream_id] = loop->add_timer(
        platform::monotonic_ms() + timeout,
        [weak, stream_id](EventLoop::TimerKey fired) {
            if (const auto self = weak.lock())
                self->on_rpc_timeout(stream_id, fired);
        }
    );
    const auto done = [weak, loop, stream_id, releasing](const ExecRpcOutcome& outcome) {
        loop->post([weak, stream_id, releasing, outcome]() {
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
        });
    };
    if (releasing)
        options_.exec->release_async(
            release.daemon_session_id,
            options_.broker_owner,
            release.mode,
            done,
            options_.connection_lease
        );
    else
        options_.exec->stop_async(
            stop.daemon_session_id,
            options_.broker_owner,
            stop.cause,
            done,
            options_.connection_lease
        );
}

void MuxSession::send_error(
    std::uint32_t stream_id,
    remote_exec::contract::ErrorKind kind,
    const std::string& code,
    const std::string& message,
    bool retryable
) {
    remote_exec::wire::Error error;
    error.kind = remote_exec::contract::error_kind_name(kind);
    error.code = code;
    error.message = message;
    error.retryable = retryable;
    send_wire_error(stream_id, error);
}

void MuxSession::send_wire_error(std::uint32_t stream_id, const remote_exec::wire::Error& error) {
    if (closed_) {
        return;
    }
    send_stream(
        stream_id,
        encode_message<remote_exec::contract::MessageKind::Error>(error, protocol_minor_),
        true
    );
}

void MuxSession::send_stream(std::uint32_t stream_id, EncodedMessage message, bool finish) {
    const auto kind = message.kind();
    if (closed_) {
        return;
    }
    if (!message_allowed(kind, protocol_minor_)) {
        send_error(
            stream_id,
            remote_exec::contract::ErrorKind::Internal,
            "internal_error",
            "response message requires a newer protocol minor",
            false
        );
        return;
    }
    auto encoded = message.take_envelope(protocol_minor_);
    if (encoded.empty()) {
        if (kind != remote_exec::contract::MessageKind::Error) {
            send_error(
                stream_id,
                remote_exec::contract::ErrorKind::ResourceExhausted,
                "response_too_large",
                "mux response exceeds the envelope limit",
                false
            );
        }
        return;
    }
    if (!options_.send)
        return;
    auto found = replies_.find(stream_id);
    if (found != replies_.end()) {
        if (!found->second.back().finish)
            found->second.push_back({std::move(encoded), finish});
        return;
    }
    if (options_.send(stream_id, encoded, finish) == MuxSendResult::Backpressured)
        replies_[stream_id].push_back({std::move(encoded), finish});
}

bool MuxSession::flush_replies(std::uint32_t stream_id) {
    const auto found = replies_.find(stream_id);
    if (found == replies_.end())
        return true;
    auto& replies = found->second;
    while (!replies.empty()) {
        auto& reply = replies.front();
        if (reply.read)
            return false;
        if (reply.bytes.empty() && reply.source) {
            // Only one producer chunk is resident. The connection notifies us
            // when its previous application chunk has drained into transport.
            if (options_.queued_bytes && options_.queued_bytes(stream_id))
                return false;
            read_reply(stream_id);
            return false;
        }
        const auto result = options_.send(stream_id, reply.bytes, reply.finish);
        if (result == MuxSendResult::Backpressured)
            return false;
        if (result == MuxSendResult::Closed) {
            cancel_rpc_timer(stream_id);
            replies_.erase(found);
            return false;
        }
        const bool finish = reply.finish;
        if (finish) {
            cancel_rpc_timer(stream_id);
            replies_.erase(found);
            return false;
        }
        if (!reply.source)
            replies.pop_front();
    }
    replies_.erase(found);
    return true;
}

void MuxSession::read_reply(std::uint32_t stream_id) {
    const auto found = replies_.find(stream_id);
    if (found == replies_.end() || found->second.empty() || !options_.pool || !options_.loop)
        return;
    auto& reply = found->second.front();
    if (!reply.source || reply.read)
        return;
    const auto work = std::make_shared<RpcResponseRead>();
    reply.read = work;
    const auto source = reply.source;
    const std::weak_ptr<MuxSession> weak = shared_from_this();
    EventLoop* loop = options_.loop;
    const bool posted = options_.pool->post([weak, source, work, stream_id, loop]() {
        if (source->cancelled.load())
            return;
        try {
            work->chunk = source->next(64U * 1024U);
            if (work->chunk.bytes.empty() && !work->chunk.finish)
                work->failure = "streamed response source made no progress";
        } catch (const std::exception& error) {
            work->failure = error.what();
        } catch (...) {
            work->failure = "streamed response source failed";
        }
        loop->post([weak, work, stream_id]() {
            const auto self = weak.lock();
            if (!self || self->closed_)
                return;
            const auto found = self->replies_.find(stream_id);
            if (found == self->replies_.end() || found->second.empty()
                || found->second.front().read != work)
                return;
            if (!work->failure.empty()) {
                log_message(LOG_WARN, "mux", work->failure);
                self->cancel_replies(stream_id);
                self->cancel_rpc_timer(stream_id);
                if (self->options_.reset)
                    self->options_.reset(stream_id);
                return;
            }
            auto& reply = found->second.front();
            reply.read.reset();
            reply.bytes = std::move(work->chunk.bytes);
            reply.finish = work->chunk.finish;
            self->flush_replies(stream_id);
        });
    });
    if (!posted) {
        if (!options_.pool->accepting()) {
            cancel_replies(stream_id);
            cancel_rpc_timer(stream_id);
            if (options_.reset)
                options_.reset(stream_id);
            return;
        }
        const std::weak_ptr<RpcResponseRead> pending = work;
        options_.pool->when_available([weak, pending, stream_id, loop]() {
            loop->post([weak, pending, stream_id]() {
                const auto self = weak.lock();
                const auto work = pending.lock();
                if (!self || self->closed_ || !work)
                    return;
                const auto found = self->replies_.find(stream_id);
                if (found == self->replies_.end() || found->second.empty()
                    || found->second.front().read != work)
                    return;
                found->second.front().read.reset();
                self->flush_replies(stream_id);
            });
        });
    }
}

void MuxSession::cancel_replies(std::uint32_t stream_id) {
    const auto found = replies_.find(stream_id);
    if (found == replies_.end())
        return;
    for (const auto& reply : found->second)
        if (reply.source)
            reply.source->cancelled.store(true);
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
    if (options_.mux_rpc)
        welcome.metadata = options_.mux_rpc->target_info(options_.transcript_store != nullptr);
    return EncodedMessage::welcome(welcome);
}

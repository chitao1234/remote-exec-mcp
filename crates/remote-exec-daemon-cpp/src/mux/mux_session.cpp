#include "mux/mux_session.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "core/blocking_pool.h"
#include "core/event_loop.h"
#include "core/json_value.h"
#include "core/logging.h"
#include "exec/exec_service.h"
#include "generated/wire_codecs.h"
#include "mux/envelope.h"
#include "mux/mux_forward.h"
#include "platform/platform.h"
#include "rpc/mux_rpc.h"
#include "rpc/rpc_failures.h"
#include "transfer/transfer_stream.h"

// Lives across spawn callbacks and connection teardown. The broker takes over
// only after its first complete ExecAck; until then this guard owns retirement.
struct ExecStartup {
    ExecStartup(
        ExecService* value,
        const std::shared_ptr<MuxOwnership>& auth,
        const ExecOwner& identity
    )
        : service(value), ownership(auth), owner(identity), phase(Phase::Pending) {}
    ~ExecStartup() { abandon(); }
    void created(const std::string& id) {
        {
            BasicLockGuard lock(mutex);
            session_id = id;
        }
        cleanup_if_abandoned();
    }
    void failed() {}
    bool adopt() {
        BasicLockGuard lock(mutex);
        if (phase != Phase::Pending || session_id.empty() || (owner && owner->expired.load()))
            return false;
        if (!service->adopt_session(session_id, owner))
            return false;
        if (ownership && !ownership->record_session(owner, session_id))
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
    std::shared_ptr<MuxOwnership> ownership;
    ExecOwner owner;
    std::string session_id;
    enum class Phase { Pending, Abandoned, Adopted };
    Phase phase;
};

struct ExecPendingFrame {
    std::vector<std::uint8_t> bytes;
    std::uint64_t next_offset;
    std::uint64_t seq;
    remote_exec::contract::MessageKind kind;
};
struct ExecAttachState {
    std::uint32_t stream_id = 0U;
    std::string daemon_session_id;
    std::shared_ptr<ExecReplayLog> output;
    std::uint64_t next_offset = 0U;
    std::uint64_t seq = 0U;
    std::uint64_t subscription = 0U;
    std::uint64_t observed_version = 0U;
    std::atomic<bool> wake_posted{false};
    bool input_busy = false;
    bool pump_busy = false;
    bool terminal_sent = false;
    bool replay_sent = false;
    std::uint64_t known_total = 0U;
    bool known_finished = false;
    bool peer_fin_received = false;
    bool pool_waiting = false;
    std::vector<std::uint8_t> input;
    std::deque<ExecPendingFrame> pending;
    std::shared_ptr<ExecStartup> startup;
};

struct ExecPumpResult {
    ExecPumpResult()
        : has_gap(false), gap(), has_chunk(false), chunk(), finished(false), exit(),
          next_offset(0U), seq(0U) {}

    ExecReplayLog::Snapshot snapshot;
    bool has_gap;
    remote_exec::wire::GapInfo gap;
    bool has_chunk;
    remote_exec::wire::ExecOutputChunk chunk;
    bool finished;
    remote_exec::wire::ExecExit exit;
    std::uint64_t next_offset;
    std::uint64_t seq;
};

ExecPumpResult compute_exec_pump(const std::shared_ptr<ExecAttachState>& state) {
    ExecPumpResult result;
    result.next_offset = state->next_offset;
    result.seq = state->seq;
    const ExecReplayLog::Snapshot snapshot = state->output->snapshot();
    result.snapshot = snapshot;
    if (!snapshot.failure.empty())
        return result;
    if (result.next_offset < snapshot.earliest_offset) {
        result.has_gap = true;
        result.gap.from_offset = result.next_offset;
        result.gap.to_offset = snapshot.earliest_offset;
        result.gap.reason = remote_exec::wire::GapReason::ReplayOverflow;
        result.next_offset = snapshot.earliest_offset;
    }
    if (result.next_offset < snapshot.total_bytes) {
        const ExecReplayLog::ReadResult read = state->output->read(result.next_offset, 64U * 1024U);
        if (read.bytes.empty())
            throw std::runtime_error("exec replay read made no progress");
        if (!read.bytes.empty()) {
            result.has_chunk = true;
            result.chunk.seq = result.seq++;
            result.chunk.stream = remote_exec::wire::OutputStream::Stdout;
            result.chunk.text = read.bytes;
            result.next_offset = read.from_offset + static_cast<std::uint64_t>(read.bytes.size());
        }
    }
    if (snapshot.finished && result.next_offset >= snapshot.total_bytes) {
        result.finished = true;
        result.exit.code = snapshot.exit_code;
        if (snapshot.signaled) {
            result.exit.signal.has = true;
            result.exit.signal.value = snapshot.signal;
        }
        result.exit.wall_time_ms = snapshot.wall_time_ms;
    }
    return result;
}

struct TranscriptSinkState {
    TranscriptSinkState()
        : stream_id(0U), session_id(), earliest_offset(0U), total_bytes(0U), pending_append(false),
          pending_from(0U), pending_length(0U), busy(false), peer_fin_received(false), input() {}

    std::uint32_t stream_id;
    std::string session_id;
    std::uint64_t earliest_offset;
    std::uint64_t total_bytes;
    bool pending_append;
    std::uint64_t pending_from;
    std::uint64_t pending_length;
    bool busy;
    bool peer_fin_received;
    std::vector<std::uint8_t> input;
};

struct TransferExportState {
    TransferExportState()
        : stream_id(0U), prepared(), root_plan(), stream(), input(), timer(0U), timer_armed(false),
          awaiting_accept(true), busy(false), peer_fin_received(false),
          stop(new transfer_stream::StopSignal()) {}

    std::uint32_t stream_id;
    transfer_stream::PreparedExport prepared;
    std::vector<std::string> root_plan;
    std::shared_ptr<transfer_stream::ExportStream> stream;
    std::vector<std::uint8_t> input;
    EventLoop::TimerId timer;
    bool timer_armed;
    bool awaiting_accept;
    bool busy;
    bool peer_fin_received;
    std::shared_ptr<transfer_stream::StopSignal> stop;
};

struct TransferImportState {
    TransferImportState()
        : stream_id(0U), writer(), input(), busy(false), peer_fin_received(false),
          stop(new transfer_stream::StopSignal()) {}

    std::uint32_t stream_id;
    std::shared_ptr<transfer_stream::ImportWriter> writer;
    std::vector<std::uint8_t> input;
    bool busy;
    bool peer_fin_received;
    std::shared_ptr<transfer_stream::StopSignal> stop;
};

namespace {

const std::size_t MAX_STREAM_INPUT_BYTES =
    static_cast<std::size_t>(remote_exec::contract::limits::kMaxEnvelopeBytes) + 10U;

std::string bytes_to_string(const std::vector<std::uint8_t>& bytes) {
    return std::string(bytes.begin(), bytes.end());
}

template <typename Frame>
Frame decode_transfer_body(const std::vector<std::uint8_t>& body, const char* name) {
    Frame frame;
    const Json parsed = Json::parse(bytes_to_string(body), nullptr, false);
    std::string error;
    if (parsed.is_discarded() || !remote_exec::wire::decode(parsed, &frame, &error)) {
        throw TransferFailure(
            TransferRpcCode::BadRequest,
            std::string("invalid ") + name + " body: " + error
        );
    }
    return frame;
}

remote_exec::wire::Error transfer_failure(const TransferFailure& failure) {
    remote_exec::wire::Error error;
    error.kind = remote_exec::contract::error_kind_name(transfer_error_kind(failure.code));
    error.code = transfer_error_code_name(failure.code);
    error.message = failure.what();
    error.details = Json::object();
    return error;
}

remote_exec::wire::Error transfer_exception(const std::exception& failure, bool sandbox = false) {
    remote_exec::wire::Error error;
    error.kind = sandbox ? "permission_denied" : "internal";
    error.code = sandbox ? "sandbox_denied" : "internal_error";
    error.message = failure.what();
    error.details = Json::object();
    return error;
}

void add_partial(
    remote_exec::wire::Error* error,
    const remote_exec::wire::TransferComplete& partial
) {
    if (!error->details.is_object()) {
        error->details = Json::object();
    }
    error->details["partial"] = remote_exec::wire::encode(partial);
    error->details["entries_copied"] = partial.entries;
    error->details["files_copied"] = partial.files;
    error->details["directories_copied"] = partial.directories;
    error->details["bytes_copied"] = partial.bytes;
    error->details["destination_state"] = error->details["partial"]["destination_state"];
    error->details["committed_paths"] = partial.committed_roots;
}

void add_partial(remote_exec::wire::Error* error, transfer_stream::ImportWriter& writer) {
    add_partial(error, writer.abort());
}

Json unchanged_partial_details() {
    remote_exec::wire::Error error;
    remote_exec::wire::TransferComplete partial;
    partial.destination_state = remote_exec::wire::DestinationState::Unchanged;
    add_partial(&error, partial);
    return error.details;
}

std::vector<std::uint8_t> string_to_bytes(const std::string& value) {
    return std::vector<std::uint8_t>(value.begin(), value.end());
}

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
    : config(nullptr), metadata(nullptr), exec(nullptr), forward_registry(), pool(nullptr),
      loop(nullptr), connection_id(0U), send(), reset(), open_stream(), queued_bytes(), hello(),
      close() {
}

MuxSession::MuxSession(const Options& options)
    : options_(options), closed_(false), handshake_stream_seen_(false), hello_complete_(false),
      handshake_stream_id_(0U), handshake_input_(), broker_id_(), streams_(), forward_() {
    MuxForwardManager::Options forward_options;
    forward_options.limits =
        options_.config != nullptr ? &options_.config->port_forward_limits : nullptr;
    forward_options.registry = options_.forward_registry;
    forward_options.loop = options_.loop;
    forward_options.pool = options_.pool;
    forward_options.open_stream = options_.open_stream;
    forward_options.queued_bytes = options_.queued_bytes;
    forward_options.send =
        [this](std::uint32_t stream_id, const std::vector<std::uint8_t>& bytes, bool finish) {
            send_raw(stream_id, bytes, finish);
        };
    forward_options.reset = [this](std::uint32_t stream_id) {
        if (options_.reset) {
            options_.reset(stream_id);
        }
    };
    forward_.reset(new MuxForwardManager(forward_options));
}

MuxSession::~MuxSession() {
    if (forward_) {
        forward_->close();
    }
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
    if (!hello_complete_) {
        if (options_.reset) {
            options_.reset(stream_id);
        }
        return;
    }
    streams_[stream_id] = StreamState();
    if (options_.loop != nullptr) {
        const std::weak_ptr<MuxSession> weak = shared_from_this();
        rpc_timers_[stream_id] =
            options_.loop->add_timer(platform::monotonic_ms() + 10000U, [weak, stream_id]() {
                const std::shared_ptr<MuxSession> self = weak.lock();
                if (self) {
                    self->on_preface_timeout(stream_id);
                }
            });
    }
}

void MuxSession::on_stream_data(std::uint32_t stream_id, const std::vector<std::uint8_t>& data) {
    if (closed_) {
        return;
    }
    if (handshake_stream_seen_ && stream_id == handshake_stream_id_) {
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
        handshake_input_.insert(handshake_input_.end(), data.begin(), data.end());
        process_handshake_stream();
        return;
    }
    if (!hello_complete_) {
        if (options_.reset) {
            options_.reset(stream_id);
        }
        return;
    }

    if ((forward_ && forward_->owns_stream(stream_id))) {
        if (forward_) {
            forward_->on_stream_data(stream_id, data);
        }
        return;
    }

    if (transfer_exports_.find(stream_id) != transfer_exports_.end()) {
        handle_transfer_data(stream_id, data, true);
        return;
    }

    if (transfer_imports_.find(stream_id) != transfer_imports_.end()) {
        handle_transfer_data(stream_id, data, false);
        return;
    }

    if (transcript_sinks_.find(stream_id) != transcript_sinks_.end()) {
        handle_transcript_sink_data(stream_id, data);
        return;
    }

    if (exec_attaches_.find(stream_id) != exec_attaches_.end()) {
        handle_exec_attach_data(stream_id, data);
        return;
    }

    std::map<std::uint32_t, StreamState>::iterator it = streams_.find(stream_id);
    if (it == streams_.end()) {
        // A reset can leave already-decoded data events in the current yamux
        // batch. Only on_stream_opened may create the request owner.
        return;
    }
    StreamState& stream = it->second;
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
    stream.input.insert(stream.input.end(), data.begin(), data.end());
    if (!stream.handled)
        process_request_stream(stream_id);
}

void MuxSession::on_stream_closed(std::uint32_t stream_id) {
    if (closed_) {
        return;
    }
    if (handshake_stream_seen_ && stream_id == handshake_stream_id_) {
        if (!hello_complete_ || !handshake_input_.empty())
            request_close();
        return;
    }
    const auto starting = streams_.find(stream_id);
    if (starting != streams_.end() && starting->second.startup) {
        cancel_rpc_timer(stream_id);
        streams_.erase(starting);
        return;
    }
    if ((forward_ && forward_->owns_stream(stream_id))) {
        if (forward_) {
            forward_->on_stream_closed(stream_id);
        }
        return;
    }
    const auto exporting = transfer_exports_.find(stream_id);
    if (exporting != transfer_exports_.end()) {
        const auto state = exporting->second;
        state->peer_fin_received = true;
        if (state->busy) {
            return;
        }
        if (state->awaiting_accept || !state->input.empty()) {
            send_error(
                stream_id,
                remote_exec::contract::ErrorKind::InvalidInput,
                "bad_request",
                "transfer export stream closed during a frame",
                false
            );
            drop_transfer(stream_id);
        }
        // A complete TransferAccept may be followed by FIN: export remains writable.
        return;
    }
    const auto importing = transfer_imports_.find(stream_id);
    if (importing != transfer_imports_.end()) {
        const auto state = importing->second;
        state->peer_fin_received = true;
        if (state->busy) {
            return;
        }
        process_transfer_import_input(stream_id);
        return;
    }
    if (exec_attaches_.find(stream_id) != exec_attaches_.end()) {
        const auto state = exec_attaches_[stream_id];
        state->peer_fin_received = true;
        if (!state->input_busy) {
            if (!state->input.empty() && options_.reset) {
                options_.reset(stream_id);
            }
            drop_exec_attach(stream_id);
        }
        return;
    }
    const auto sink = transcript_sinks_.find(stream_id);
    if (sink != transcript_sinks_.end()) {
        const auto state = sink->second;
        state->peer_fin_received = true;
        if (state->busy) {
            return;
        }
        if (state->pending_append || !state->input.empty()) {
            send_error(
                stream_id,
                remote_exec::contract::ErrorKind::InvalidInput,
                "bad_request",
                "transcript stream closed during an append or frame",
                false
            );
        } else if (options_.send) {
            options_.send(stream_id, std::vector<std::uint8_t>(), true);
        }
        drop_transcript_sink(stream_id);
        return;
    }
    // A request stream may half-close after writing its request; the response is
    // still sent on the same stream.
    std::map<std::uint32_t, StreamState>::iterator it = streams_.find(stream_id);
    if (it != streams_.end() && !it->second.handled) {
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
}

void MuxSession::on_stream_reset(std::uint32_t stream_id) {
    if (closed_) {
        return;
    }
    cancel_rpc_timer(stream_id);
    cancel_forward_request(stream_id);
    const auto request = streams_.find(stream_id);
    if (request != streams_.end() && request->second.interest)
        request->second.interest->cancel();
    if (stream_id == handshake_stream_id_) {
        if (!hello_complete_)
            request_close();
        return;
    }
    if ((forward_ && forward_->owns_stream(stream_id))) {
        if (forward_) {
            forward_->on_stream_reset(stream_id);
        }
        return;
    }
    if (transfer_exports_.find(stream_id) != transfer_exports_.end()
        || transfer_imports_.find(stream_id) != transfer_imports_.end()) {
        drop_transfer(stream_id);
        return;
    }
    if (exec_attaches_.find(stream_id) != exec_attaches_.end()) {
        drop_exec_attach(stream_id);
        return;
    }
    if (transcript_sinks_.find(stream_id) != transcript_sinks_.end()) {
        drop_transcript_sink(stream_id);
        return;
    }
    streams_.erase(stream_id);
}

void MuxSession::on_connection_closed() {
    closed_ = true;
    if (options_.loop != nullptr) {
        for (std::map<std::uint32_t, EventLoop::TimerId>::const_iterator it = rpc_timers_.begin();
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
    transcript_sinks_.clear();
    for (const auto& request : streams_)
        if (request.second.interest)
            request.second.interest->cancel();
    streams_.clear();
    handshake_input_.clear();
    if (forward_) {
        forward_->close();
    }
}

bool MuxSession::closed() const {
    return closed_;
}

bool MuxSession::hello_complete() const {
    return hello_complete_;
}

void MuxSession::process_handshake_stream() {
    for (;;) {
        remote_exec::contract::MessageKind kind = remote_exec::contract::MessageKind::Error;
        std::vector<std::uint8_t> body;
        std::size_t consumed = 0U;
        const remote_exec::mux::EnvelopeStatus status =
            remote_exec::mux::decode_envelope_status(handshake_input_, &kind, &body, &consumed);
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
        handshake_input_.erase(
            handshake_input_.begin(),
            handshake_input_.begin() + static_cast<std::ptrdiff_t>(consumed)
        );

        if (!hello_complete_) {
            if (kind != remote_exec::contract::MessageKind::Hello) {
                request_close();
                return;
            }
            if (!handle_hello(body)) {
                return;
            }
            continue;
        }
        log_message(LOG_WARN, "mux", "unexpected data after Hello handshake");
        request_close();
        return;
    }
}

bool MuxSession::handle_hello(const std::vector<std::uint8_t>& body) {
    if (options_.config == nullptr || options_.metadata == nullptr) {
        request_close();
        return false;
    }

    const Json parsed = Json::parse(bytes_to_string(body), nullptr, false);
    remote_exec::wire::Hello hello;
    std::string decode_error;
    if (parsed.is_discarded() || !remote_exec::wire::decode(parsed, &hello, &decode_error)) {
        send_error(
            handshake_stream_id_,
            remote_exec::contract::ErrorKind::InvalidInput,
            "bad_request",
            decode_error.empty() ? "invalid mux hello body" : decode_error,
            false
        );
        request_close();
        return false;
    }

    if (hello.protocol_version != remote_exec::contract::kProtocolVersion) {
        log_message(LOG_WARN, "mux", "mux hello protocol version mismatch");
        request_close();
        return false;
    }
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
        options_.broker_owner = options_.hello(broker_id_);
    if (!options_.broker_owner)
        options_.broker_owner = std::make_shared<MuxBrokerOwner>(broker_id_);
    if (forward_)
        forward_->set_owner(options_.broker_owner->token, options_.ownership);
    hello_complete_ = true;

    const std::string welcome = welcome_body();
    send_stream(
        remote_exec::contract::MessageKind::Welcome,
        handshake_stream_id_,
        string_to_bytes(welcome),
        true
    );
    return !closed_;
}

void MuxSession::handle_forward_register(
    std::uint32_t stream_id,
    const std::vector<std::uint8_t>& body
) {
    remote_exec::wire::ForwardRegister registration;
    const Json parsed = Json::parse(bytes_to_string(body), nullptr, false);
    std::string decode_error;
    if (parsed.is_discarded() || !remote_exec::wire::decode(parsed, &registration, &decode_error)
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
    rpc_timers_[stream_id] =
        options_.loop->add_timer(platform::monotonic_ms() + timeout, [weak, stream_id]() {
            const auto self = weak.lock();
            if (self)
                self->on_rpc_timeout(stream_id);
        });
    forward_->register_forward_async(
        registration,
        [weak, stream_id](const remote_exec::wire::ForwardRegisterAck& ack) {
            const auto self = weak.lock();
            if (!self || self->closed_ || self->streams_.find(stream_id) == self->streams_.end())
                return;
            self->cancel_rpc_timer(stream_id);
            self->send_stream(
                remote_exec::contract::MessageKind::ForwardRegisterAck,
                stream_id,
                string_to_bytes(remote_exec::wire::encode(ack).dump()),
                true
            );
            self->streams_.erase(stream_id);
        }
    );
}

void MuxSession::handle_forward_remove(
    std::uint32_t stream_id,
    const std::vector<std::uint8_t>& body
) {
    remote_exec::wire::ForwardRemove removal;
    const Json parsed = Json::parse(bytes_to_string(body), nullptr, false);
    std::string decode_error;
    if (parsed.is_discarded() || !remote_exec::wire::decode(parsed, &removal, &decode_error)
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
    rpc_timers_[stream_id] =
        options_.loop->add_timer(platform::monotonic_ms() + timeout, [weak, stream_id]() {
            const auto self = weak.lock();
            if (self)
                self->on_rpc_timeout(stream_id);
        });
    forward_->remove_forward_async(removal.forward_id, [weak, stream_id, removal]() {
        const auto self = weak.lock();
        if (!self || self->closed_ || self->streams_.find(stream_id) == self->streams_.end())
            return;
        self->cancel_rpc_timer(stream_id);
        remote_exec::wire::ForwardRemoveAck ack;
        ack.forward_id = removal.forward_id;
        self->send_stream(
            remote_exec::contract::MessageKind::ForwardRemoveAck,
            stream_id,
            string_to_bytes(remote_exec::wire::encode(ack).dump()),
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

void MuxSession::process_request_stream(std::uint32_t stream_id) {
    std::map<std::uint32_t, StreamState>::iterator it = streams_.find(stream_id);
    if (it == streams_.end() || it->second.handled) {
        return;
    }
    StreamState& stream = it->second;

    remote_exec::contract::MessageKind kind = remote_exec::contract::MessageKind::Error;
    std::vector<std::uint8_t> body;
    std::size_t consumed = 0U;
    const remote_exec::mux::EnvelopeStatus status =
        remote_exec::mux::decode_envelope_status(stream.input, &kind, &body, &consumed);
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
        stream.input.erase(
            stream.input.begin(),
            stream.input.begin() + static_cast<std::ptrdiff_t>(consumed)
        );
        const std::vector<std::uint8_t> leftover = stream.input;
        streams_.erase(it);

        remote_exec::wire::ForwardDial dial;
        const Json parsed = Json::parse(bytes_to_string(body), nullptr, false);
        std::string decode_error;
        if (parsed.is_discarded() || !remote_exec::wire::decode(parsed, &dial, &decode_error)
            || !forward_) {
            if (options_.reset) {
                options_.reset(stream_id);
            }
            return;
        }

        forward_->on_dial(stream_id, dial);
        if (!leftover.empty()) {
            forward_->on_stream_data(stream_id, leftover);
        }
        return;
    }

    stream.handled = true;
    std::vector<std::uint8_t> leftover(
        stream.input.begin() + static_cast<std::ptrdiff_t>(consumed),
        stream.input.end()
    );
    stream.input.clear();
    dispatch_request(stream_id, kind, body);
    // A preface and the next envelope may share a yamux DATA frame. Transfer
    // the suffix to the installed stream handler rather than discarding it.
    const auto starting = streams_.find(stream_id);
    if (!leftover.empty() && starting != streams_.end() && starting->second.startup) {
        starting->second.input = leftover;
    }
    if (!leftover.empty()
        && (transfer_exports_.count(stream_id) != 0U || transfer_imports_.count(stream_id) != 0U
            || transcript_sinks_.count(stream_id) != 0U || exec_attaches_.count(stream_id) != 0U)) {
        on_stream_data(stream_id, leftover);
    }
}

void MuxSession::send_raw(
    std::uint32_t stream_id,
    const std::vector<std::uint8_t>& bytes,
    bool finish
) {
    if (closed_ || !options_.send) {
        return;
    }
    options_.send(stream_id, bytes, finish);
}

namespace {

bool is_typed_mux_request(remote_exec::contract::MessageKind kind) {
    using remote_exec::contract::MessageKind;
    switch (kind) {
    case MessageKind::TargetInfoRequest:
    case MessageKind::FileReadRequest:
    case MessageKind::FileWriteRequest:
    case MessageKind::FileEditRequest:
    case MessageKind::ImageReadRequest:
    case MessageKind::PatchApplyRequest:
        return true;
    default:
        return false;
    }
}

remote_exec::contract::MessageKind typed_mux_response_kind(
    remote_exec::contract::MessageKind kind
) {
    using remote_exec::contract::MessageKind;
    switch (kind) {
    case MessageKind::TargetInfoRequest:
        return MessageKind::TargetInfoResponse;
    case MessageKind::FileReadRequest:
        return MessageKind::FileReadResponse;
    case MessageKind::FileWriteRequest:
        return MessageKind::FileWriteResponse;
    case MessageKind::FileEditRequest:
        return MessageKind::FileEditResponse;
    case MessageKind::ImageReadRequest:
        return MessageKind::ImageReadResponse;
    case MessageKind::PatchApplyRequest:
        return MessageKind::PatchApplyResponse;
    default:
        return MessageKind::Error;
    }
}

} // namespace

void MuxSession::dispatch_request(
    std::uint32_t stream_id,
    remote_exec::contract::MessageKind kind,
    const std::vector<std::uint8_t>& body
) {
    if (kind == remote_exec::contract::MessageKind::ForwardRegister) {
        handle_forward_register(stream_id, body);
        return;
    }
    if (kind == remote_exec::contract::MessageKind::ForwardRemove) {
        handle_forward_remove(stream_id, body);
        return;
    }
    if (kind == remote_exec::contract::MessageKind::TranscriptOpen) {
        dispatch_transcript_open(stream_id, body);
        return;
    }
    if (kind == remote_exec::contract::MessageKind::ExecAttach) {
        dispatch_exec_attach(stream_id, body);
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
        const Json parsed = Json::parse(bytes_to_string(body), nullptr, false);
        if (parsed.is_discarded()) {
            send_error(
                stream_id,
                remote_exec::contract::ErrorKind::InvalidInput,
                "bad_request",
                "invalid RPC request body",
                false
            );
            streams_.erase(stream_id);
            return;
        }
        dispatch_typed_rpc(stream_id, kind, parsed);
        return;
    }

    if (kind == remote_exec::contract::MessageKind::ExecStartRequest
        || kind == remote_exec::contract::MessageKind::ExecWriteRequest) {
        dispatch_exec(stream_id, kind, body);
        return;
    }
    if (kind == remote_exec::contract::MessageKind::ExecTerminateRequest) {
        dispatch_exec_terminate(stream_id, body);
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
    const Json& parsed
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
    const EventLoop::TimerId timer =
        options_.loop->add_timer(platform::monotonic_ms() + timeout_ms, [weak, stream_id]() {
            std::shared_ptr<MuxSession> self = weak.lock();
            if (self) {
                self->on_rpc_timeout(stream_id);
            }
        });
    rpc_timers_[stream_id] = timer;

    std::shared_ptr<MuxSession> keep_alive = shared_from_this();
    const bool posted = options_.pool->post([this, stream_id, kind, parsed, keep_alive]() {
        const MuxRpc::Result result = options_.mux_rpc->dispatch(kind, parsed);
        EventLoop* loop = options_.loop;
        loop->post([this, stream_id, kind, result, keep_alive]() {
            std::map<std::uint32_t, EventLoop::TimerId>::iterator timer_it =
                rpc_timers_.find(stream_id);
            if (timer_it != rpc_timers_.end()) {
                options_.loop->cancel_timer(timer_it->second);
                rpc_timers_.erase(timer_it);
            }
            if (closed_ || streams_.find(stream_id) == streams_.end()) {
                return;
            }
            if (!result.ok) {
                send_error(
                    stream_id,
                    result.error_kind,
                    result.code,
                    result.message,
                    result.retryable
                );
            } else {
                send_stream(
                    typed_mux_response_kind(kind),
                    stream_id,
                    string_to_bytes(result.body.dump()),
                    true
                );
            }
            streams_.erase(stream_id);
        });
    });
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

void MuxSession::on_preface_timeout(std::uint32_t stream_id) {
    rpc_timers_.erase(stream_id);
    const auto it = streams_.find(stream_id);
    if (closed_ || it == streams_.end() || it->second.handled) {
        return;
    }
    streams_.erase(it);
    if (options_.reset) {
        options_.reset(stream_id);
    }
}

void MuxSession::on_rpc_timeout(std::uint32_t stream_id) {
    rpc_timers_.erase(stream_id);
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
    cancel_forward_request(stream_id);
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

void MuxSession::cancel_rpc_timer(std::uint32_t stream_id) {
    std::map<std::uint32_t, EventLoop::TimerId>::iterator it = rpc_timers_.find(stream_id);
    if (it == rpc_timers_.end()) {
        return;
    }
    if (options_.loop != nullptr) {
        options_.loop->cancel_timer(it->second);
    }
    rpc_timers_.erase(it);
}

void MuxSession::dispatch_transcript_open(
    std::uint32_t stream_id,
    const std::vector<std::uint8_t>& body
) {
    if (!options_.transcript_store) {
        send_error(
            stream_id,
            remote_exec::contract::ErrorKind::Unavailable,
            "unavailable",
            "transcript sink is not configured",
            true
        );
        streams_.erase(stream_id);
        return;
    }
    remote_exec::wire::TranscriptOpen open;
    const Json parsed = Json::parse(bytes_to_string(body), nullptr, false);
    std::string decode_error;
    if (parsed.is_discarded() || !remote_exec::wire::decode(parsed, &open, &decode_error)
        || open.public_session_id.empty()) {
        send_error(
            stream_id,
            remote_exec::contract::ErrorKind::InvalidInput,
            "bad_request",
            "invalid TranscriptOpen body",
            false
        );
        streams_.erase(stream_id);
        return;
    }

    std::shared_ptr<TranscriptStore> store = options_.transcript_store;
    const std::string session_id = open.public_session_id;
    if (options_.ownership) {
        std::string ownership_error;
        if (!options_.ownership
                 ->claim_transcript(options_.broker_owner, session_id, &ownership_error)) {
            send_error(
                stream_id,
                remote_exec::contract::ErrorKind::PermissionDenied,
                "unauthorized",
                ownership_error,
                false
            );
            streams_.erase(stream_id);
            return;
        }
    }

    std::shared_ptr<TranscriptSinkState> pending(new TranscriptSinkState());
    pending->stream_id = stream_id;
    pending->session_id = session_id;
    pending->busy = true;
    transcript_sinks_[stream_id] = pending;
    streams_.erase(stream_id);

    if (options_.pool == nullptr || options_.loop == nullptr) {
        TranscriptOpenResult opened;
        std::string error;
        if (!store->open_session(session_id, "running", &opened, &error)) {
            send_error(
                stream_id,
                remote_exec::contract::ErrorKind::Internal,
                "internal_error",
                error.empty() ? "failed to open transcript" : error,
                false
            );
            drop_transcript_sink(stream_id);
            return;
        }
        std::shared_ptr<TranscriptSinkState> state = pending;
        state->busy = false;
        state->earliest_offset = opened.earliest_offset;
        state->total_bytes = opened.total_bytes;
        transcript_sinks_[stream_id] = state;
        remote_exec::wire::TranscriptOpenResult wire_result;
        wire_result.path = opened.path;
        wire_result.received_offset = opened.received_offset;
        wire_result.total_bytes = opened.total_bytes;
        wire_result.earliest_offset = opened.earliest_offset;
        wire_result.status = remote_exec::wire::TranscriptStatus::Running;
        send_stream(
            remote_exec::contract::MessageKind::TranscriptOpenResult,
            stream_id,
            string_to_bytes(remote_exec::wire::encode(wire_result).dump()),
            false
        );
        return;
    }

    struct OpenResult {
        OpenResult() : ok(false), opened(), error() {}

        bool ok;
        TranscriptOpenResult opened;
        std::string error;
    };

    std::shared_ptr<OpenResult> result(new OpenResult());
    std::weak_ptr<MuxSession> weak = shared_from_this();
    std::shared_ptr<MuxSession> keep_alive = shared_from_this();
    const std::uint32_t captured_stream = stream_id;
    const auto sink_owner = options_.broker_owner;
    const bool posted = options_.pool->post(
        [store, session_id, result, weak, captured_stream, keep_alive, sink_owner]() {
            if (sink_owner->expired.load()) {
                result->error = "transcript owner expired";
            } else
                result->ok =
                    store->open_session(session_id, "running", &result->opened, &result->error);
            std::shared_ptr<MuxSession> self = weak.lock();
            if (!self) {
                return;
            }
            EventLoop* loop = self->options_.loop;
            loop->post([weak, captured_stream, session_id, result]() {
                std::shared_ptr<MuxSession> owner = weak.lock();
                if (!owner) {
                    return;
                }
                const auto waiting = owner->transcript_sinks_.find(captured_stream);
                if (waiting == owner->transcript_sinks_.end()) {
                    return;
                }
                if (!result->ok) {
                    owner->send_error(
                        captured_stream,
                        remote_exec::contract::ErrorKind::Internal,
                        "internal_error",
                        result->error.empty() ? "failed to open transcript" : result->error,
                        false
                    );
                    owner->drop_transcript_sink(captured_stream);
                    return;
                }
                std::shared_ptr<TranscriptSinkState> state = waiting->second;
                state->busy = false;
                state->earliest_offset = result->opened.earliest_offset;
                state->total_bytes = result->opened.total_bytes;
                owner->transcript_sinks_[captured_stream] = state;
                remote_exec::wire::TranscriptOpenResult wire_result;
                wire_result.path = result->opened.path;
                wire_result.received_offset = result->opened.received_offset;
                wire_result.total_bytes = result->opened.total_bytes;
                wire_result.earliest_offset = result->opened.earliest_offset;
                wire_result.status = result->opened.status == "exited"
                                         ? remote_exec::wire::TranscriptStatus::Exited
                                     : result->opened.status == "capacity_evicted"
                                         ? remote_exec::wire::TranscriptStatus::Lost
                                     : result->opened.status == "lost"
                                         ? remote_exec::wire::TranscriptStatus::Lost
                                         : remote_exec::wire::TranscriptStatus::Running;
                owner->send_stream(
                    remote_exec::contract::MessageKind::TranscriptOpenResult,
                    captured_stream,
                    string_to_bytes(remote_exec::wire::encode(wire_result).dump()),
                    false
                );
                if (!state->input.empty()) {
                    owner->process_transcript_sink(captured_stream);
                } else if (state->peer_fin_received) {
                    owner->on_stream_closed(captured_stream);
                }
            });
        }
    );
    if (!posted) {
        send_error(
            stream_id,
            remote_exec::contract::ErrorKind::Unavailable,
            "unavailable",
            "transcript worker queue is full",
            true
        );
        drop_transcript_sink(stream_id);
    }
}

void MuxSession::handle_transcript_sink_data(
    std::uint32_t stream_id,
    const std::vector<std::uint8_t>& data
) {
    const std::map<std::uint32_t, std::shared_ptr<TranscriptSinkState>>::iterator it =
        transcript_sinks_.find(stream_id);
    if (it == transcript_sinks_.end()) {
        return;
    }
    std::shared_ptr<TranscriptSinkState> state = it->second;
    if (state->input.size() > MAX_STREAM_INPUT_BYTES
        || data.size() > MAX_STREAM_INPUT_BYTES - state->input.size()) {
        drop_transcript_sink(stream_id);
        if (options_.reset) {
            options_.reset(stream_id);
        }
        return;
    }
    state->input.insert(state->input.end(), data.begin(), data.end());
    process_transcript_sink(stream_id);
}

void MuxSession::process_transcript_sink(std::uint32_t stream_id) {
    const std::map<std::uint32_t, std::shared_ptr<TranscriptSinkState>>::iterator it =
        transcript_sinks_.find(stream_id);
    if (it == transcript_sinks_.end()) {
        return;
    }
    std::shared_ptr<TranscriptSinkState> state = it->second;
    if (state->busy || state->input.empty()) {
        return;
    }
    if (options_.pool == nullptr || options_.loop == nullptr
        || options_.transcript_store == nullptr) {
        send_error(
            stream_id,
            remote_exec::contract::ErrorKind::Unavailable,
            "unavailable",
            "transcript sink worker is unavailable",
            true
        );
        drop_transcript_sink(stream_id);
        return;
    }

    struct OutputFrame {
        remote_exec::contract::MessageKind kind;
        std::vector<std::uint8_t> bytes;
    };
    struct BatchResult {
        BatchResult()
            : leftover(), frames(), has_error(false), error_kind(), code(), message(),
              retryable(false), close_stream(false), reset_stream(false), details() {}

        std::vector<std::uint8_t> leftover;
        std::vector<OutputFrame> frames;
        bool has_error;
        remote_exec::contract::ErrorKind error_kind;
        std::string code;
        std::string message;
        bool retryable;
        bool close_stream;
        bool reset_stream;
        Json details;
    };

    state->busy = true;
    std::vector<std::uint8_t> batch;
    batch.swap(state->input);
    std::shared_ptr<TranscriptStore> store = options_.transcript_store;
    std::shared_ptr<MuxOwnership> ownership = options_.ownership;
    const auto owning_broker = options_.broker_owner;
    std::shared_ptr<BatchResult> result(new BatchResult());
    std::weak_ptr<MuxSession> weak = shared_from_this();
    std::shared_ptr<MuxSession> keep_alive = shared_from_this();
    const std::uint32_t captured_stream = stream_id;
    const bool posted = options_.pool->post([store,
                                             ownership,
                                             owning_broker,
                                             state,
                                             batch,
                                             result,
                                             weak,
                                             captured_stream,
                                             keep_alive]() {
        std::vector<std::uint8_t> input = batch;
        for (;;) {
            if (owning_broker->expired.load()) {
                result->has_error = true;
                result->error_kind = remote_exec::contract::ErrorKind::Unavailable;
                result->code = "unavailable";
                result->message = "transcript owner expired";
                result->reset_stream = true;
                break;
            }
            remote_exec::contract::MessageKind kind = remote_exec::contract::MessageKind::Error;
            std::vector<std::uint8_t> body;
            std::size_t consumed = 0U;
            const remote_exec::mux::EnvelopeStatus status =
                remote_exec::mux::decode_envelope_status(input, &kind, &body, &consumed);
            if (status == remote_exec::mux::EnvelopeStatus::Truncated) {
                result->leftover = input;
                break;
            }
            if (status == remote_exec::mux::EnvelopeStatus::Invalid) {
                result->has_error = true;
                result->error_kind = remote_exec::contract::ErrorKind::InvalidInput;
                result->code = "bad_request";
                result->message = "invalid transcript sink envelope";
                result->reset_stream = true;
                break;
            }
            input.erase(input.begin(), input.begin() + static_cast<std::ptrdiff_t>(consumed));
            const Json parsed = Json::parse(bytes_to_string(body), nullptr, false);
            std::string decode_error;

            if (state->pending_append) {
                if (kind != remote_exec::contract::MessageKind::RawData
                    || body.size() != static_cast<std::size_t>(state->pending_length)) {
                    result->has_error = true;
                    result->error_kind = remote_exec::contract::ErrorKind::InvalidInput;
                    result->code = "bad_request";
                    result->message = "transcript append payload does not match its header";
                    result->reset_stream = true;
                    break;
                }
                std::string error;
                const std::string bytes = bytes_to_string(body);
                const std::uint64_t delta =
                    state->pending_from + static_cast<std::uint64_t>(bytes.size())
                            > state->total_bytes
                        ? state->pending_from + static_cast<std::uint64_t>(bytes.size())
                              - state->total_bytes
                        : 0U;
                if (ownership) {
                    const std::uint64_t current =
                        ownership->transcript_bytes_for_session(state->session_id);
                    const std::uint64_t max = ownership->max_transcript_bytes_per_broker();
                    if (current <= max && delta > max - current) {
                        const std::uint64_t needed = current + delta - max;
                        std::uint64_t freed = 0U;
                        if (!store->rotate_for_quota(state->session_id, needed, &freed, &error)) {
                            result->has_error = true;
                            result->error_kind = remote_exec::contract::ErrorKind::Internal;
                            result->code = "internal_error";
                            result->message = error.empty() ? "failed to rotate transcript" : error;
                            result->reset_stream = true;
                            break;
                        }
                        ownership->subtract_transcript_bytes_for_session(state->session_id, freed);
                    }
                    if (!ownership->add_transcript_bytes(
                            owning_broker,
                            state->session_id,
                            delta,
                            &error
                        )) {
                        result->has_error = true;
                        result->error_kind = remote_exec::contract::ErrorKind::ResourceExhausted;
                        result->code = "transfer_limit_exceeded";
                        result->message = error;
                        result->details =
                            Json{{"limit", "broker"}, {"resource", "transcript_bytes"}};
                        result->reset_stream = true;
                        break;
                    }
                }
                std::vector<TranscriptRotation> rotations;
                if (!store->append(
                        state->session_id,
                        state->pending_from,
                        bytes,
                        &rotations,
                        &error
                    )) {
                    if (ownership) {
                        ownership->subtract_transcript_bytes(
                            owning_broker->token,
                            state->session_id,
                            delta
                        );
                    }
                    result->has_error = true;
                    result->error_kind = remote_exec::contract::ErrorKind::Internal;
                    result->code = "internal_error";
                    result->message = error.empty() ? "failed to append transcript" : error;
                    result->reset_stream = true;
                    break;
                }
                if (ownership) {
                    for (std::size_t i = 0U; i < rotations.size(); ++i) {
                        if (rotations[i].removed) {
                            ownership->release_transcript(rotations[i].session_id);
                        } else {
                            ownership->subtract_transcript_bytes_for_session(
                                rotations[i].session_id,
                                rotations[i].freed_bytes
                            );
                        }
                    }
                }
                state->pending_append = false;
                std::uint64_t earliest = 0U;
                std::uint64_t total = 0U;
                (void)store->offsets(state->session_id, &earliest, &total, nullptr);
                state->earliest_offset = earliest;
                state->total_bytes = total;
                remote_exec::wire::TranscriptAck ack;
                ack.through_offset = total;
                OutputFrame frame;
                frame.kind = remote_exec::contract::MessageKind::TranscriptAck;
                frame.bytes = string_to_bytes(remote_exec::wire::encode(ack).dump());
                result->frames.push_back(frame);
                continue;
            }

            if (kind == remote_exec::contract::MessageKind::TranscriptAppendHeader) {
                remote_exec::wire::TranscriptAppendHeader header;
                if (parsed.is_discarded()
                    || !remote_exec::wire::decode(parsed, &header, &decode_error)) {
                    result->has_error = true;
                    result->error_kind = remote_exec::contract::ErrorKind::InvalidInput;
                    result->code = "bad_request";
                    result->message = "invalid transcript append header";
                    break;
                }
                if (header.length > remote_exec::contract::limits::kMaxEnvelopeBytes - 1U
                    || header.from_offset > UINT64_MAX - header.length) {
                    result->has_error = true;
                    result->error_kind = remote_exec::contract::ErrorKind::InvalidInput;
                    result->code = "bad_request";
                    result->message = "transcript append range is out of bounds";
                    break;
                }
                state->pending_append = true;
                state->pending_from = header.from_offset;
                state->pending_length = header.length;
                continue;
            }
            if (kind == remote_exec::contract::MessageKind::ExecGap) {
                remote_exec::wire::GapInfo gap;
                std::string error;
                if (parsed.is_discarded() || !remote_exec::wire::decode(parsed, &gap, &decode_error)
                    || !store->record_gap(
                        state->session_id,
                        gap.from_offset,
                        gap.to_offset,
                        "replay_overflow",
                        &error
                    )) {
                    result->has_error = true;
                    result->error_kind = remote_exec::contract::ErrorKind::InvalidInput;
                    result->code = "bad_request";
                    result->message = error.empty() ? "invalid transcript gap" : error;
                    break;
                }
                (void)store->offsets(
                    state->session_id,
                    &state->earliest_offset,
                    &state->total_bytes,
                    nullptr
                );
                remote_exec::wire::TranscriptAck ack;
                ack.through_offset = state->total_bytes;
                result->frames.push_back(
                    {remote_exec::contract::MessageKind::TranscriptAck,
                     string_to_bytes(remote_exec::wire::encode(ack).dump())}
                );
                continue;
            }
            if (kind == remote_exec::contract::MessageKind::TranscriptRead) {
                remote_exec::wire::TranscriptRead read;
                if (parsed.is_discarded()
                    || !remote_exec::wire::decode(parsed, &read, &decode_error)) {
                    result->has_error = true;
                    result->error_kind = remote_exec::contract::ErrorKind::InvalidInput;
                    result->code = "bad_request";
                    result->message = "invalid transcript read";
                    break;
                }
                std::string bytes;
                std::uint64_t actual_from = 0U;
                std::uint64_t total = 0U;
                std::uint64_t earliest = 0U;
                std::uint64_t file_offset = 0U;
                std::string error;
                if (!store->read(
                        state->session_id,
                        read.from_offset,
                        static_cast<std::size_t>(read.max_bytes),
                        &bytes,
                        &actual_from,
                        &total,
                        &earliest,
                        &error,
                        &file_offset
                    )) {
                    result->has_error = true;
                    result->error_kind = remote_exec::contract::ErrorKind::Internal;
                    result->code = "internal_error";
                    result->message = error.empty() ? "failed to read transcript" : error;
                    break;
                }
                remote_exec::wire::TranscriptReadResult read_result;
                read_result.from_offset = actual_from;
                read_result.file_offset = file_offset;
                read_result.length = static_cast<std::uint64_t>(bytes.size());
                read_result.total_bytes = total;
                OutputFrame result_frame;
                result_frame.kind = remote_exec::contract::MessageKind::TranscriptReadResult;
                result_frame.bytes = string_to_bytes(remote_exec::wire::encode(read_result).dump());
                result->frames.push_back(result_frame);
                OutputFrame data_frame;
                data_frame.kind = remote_exec::contract::MessageKind::RawData;
                data_frame.bytes = string_to_bytes(bytes);
                result->frames.push_back(data_frame);
                continue;
            }
            if (kind == remote_exec::contract::MessageKind::TranscriptClose) {
                remote_exec::wire::TranscriptClose close;
                std::string status = "exited";
                if (parsed.is_discarded()
                    || !remote_exec::wire::decode(parsed, &close, &decode_error)) {
                    result->has_error = true;
                    result->error_kind = remote_exec::contract::ErrorKind::InvalidInput;
                    result->code = "bad_request";
                    result->message = "invalid transcript close";
                    break;
                }
                {
                    if (close.terminal_reason
                        == remote_exec::wire::TerminalReason::CapacityEvicted) {
                        status = "capacity_evicted";
                    } else if (close.terminal_reason != remote_exec::wire::TerminalReason::Exited) {
                        status = "lost";
                    }
                }
                (void)store->close(state->session_id, status, nullptr);
                result->close_stream = true;
                break;
            }
            result->has_error = true;
            result->error_kind = remote_exec::contract::ErrorKind::InvalidInput;
            result->code = "bad_request";
            result->message = "unexpected transcript sink message";
            break;
        }

        std::shared_ptr<MuxSession> self = weak.lock();
        if (!self) {
            return;
        }
        EventLoop* loop = self->options_.loop;
        loop->post([weak, captured_stream, result]() {
            std::shared_ptr<MuxSession> owner = weak.lock();
            if (!owner) {
                return;
            }
            const std::map<std::uint32_t, std::shared_ptr<TranscriptSinkState>>::iterator state_it =
                owner->transcript_sinks_.find(captured_stream);
            if (state_it == owner->transcript_sinks_.end()) {
                return;
            }
            std::shared_ptr<TranscriptSinkState> held = state_it->second;
            held->busy = false;
            const bool received_more = !held->input.empty();
            if (!result->leftover.empty()) {
                held->input
                    .insert(held->input.begin(), result->leftover.begin(), result->leftover.end());
            }
            for (std::size_t i = 0; i < result->frames.size(); ++i) {
                owner->send_stream(
                    result->frames[i].kind,
                    captured_stream,
                    result->frames[i].bytes,
                    false
                );
            }
            if (result->has_error) {
                owner->send_error_with_details(
                    captured_stream,
                    result->error_kind,
                    result->code,
                    result->message,
                    result->retryable,
                    result->details
                );
                owner->drop_transcript_sink(captured_stream);
                if (result->reset_stream && owner->options_.reset) {
                    owner->options_.reset(captured_stream);
                }
                return;
            }
            if (result->close_stream) {
                owner->drop_transcript_sink(captured_stream);
                if (owner->options_.send) {
                    owner->options_.send(captured_stream, std::vector<std::uint8_t>(), true);
                }
                return;
            }
            if (received_more) {
                owner->process_transcript_sink(captured_stream);
            } else if (held->peer_fin_received) {
                owner->on_stream_closed(captured_stream);
            }
        });
    });
    if (!posted) {
        state->busy = false;
        send_error(
            stream_id,
            remote_exec::contract::ErrorKind::Unavailable,
            "unavailable",
            "transcript sink worker queue is full",
            true
        );
        drop_transcript_sink(stream_id);
    }
}

void MuxSession::drop_transcript_sink(std::uint32_t stream_id) {
    const std::map<std::uint32_t, std::shared_ptr<TranscriptSinkState>>::iterator it =
        transcript_sinks_.find(stream_id);
    if (it == transcript_sinks_.end()) {
        return;
    }
    transcript_sinks_.erase(it);
}

void MuxSession::dispatch_exec_attach(
    std::uint32_t stream_id,
    const std::vector<std::uint8_t>& body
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

    remote_exec::wire::ExecAttach attach;
    const Json parsed = Json::parse(bytes_to_string(body), nullptr, false);
    std::string decode_error;
    if (parsed.is_discarded() || !remote_exec::wire::decode(parsed, &attach, &decode_error)) {
        send_error(
            stream_id,
            remote_exec::contract::ErrorKind::InvalidInput,
            "bad_request",
            "invalid ExecAttach body",
            false
        );
        streams_.erase(stream_id);
        return;
    }

    if (options_.ownership) {
        if (!options_.ownership->session_registered(attach.daemon_session_id)) {
            send_error(
                stream_id,
                remote_exec::contract::ErrorKind::NotFound,
                "unknown_session",
                "Unknown daemon session",
                false
            );
            streams_.erase(stream_id);
            return;
        }
        if (!options_.ownership->check_session(options_.broker_owner, attach.daemon_session_id)) {
            send_error(
                stream_id,
                remote_exec::contract::ErrorKind::PermissionDenied,
                "unauthorized",
                "session belongs to another broker",
                false
            );
            streams_.erase(stream_id);
            return;
        }
    }

    std::shared_ptr<ExecReplayLog> output = options_.exec->find_output(attach.daemon_session_id);
    if (!output) {
        send_error(
            stream_id,
            remote_exec::contract::ErrorKind::NotFound,
            "unknown_session",
            "Unknown daemon session",
            false
        );
        streams_.erase(stream_id);
        return;
    }

    std::shared_ptr<ExecAttachState> state(new ExecAttachState());
    state->stream_id = stream_id;
    state->daemon_session_id = attach.daemon_session_id;
    state->output = output;
    state->next_offset = attach.from_offset;
    state->seq = 0U;
    streams_.erase(stream_id);
    exec_attaches_[stream_id] = state;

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
    const auto it = exec_attaches_.find(stream_id);
    if (it != exec_attaches_.end())
        flush_exec_output(it->second);
}
void MuxSession::flush_exec_output(const std::shared_ptr<ExecAttachState>& state) {
    while (!state->pending.empty()) {
        const auto& frame = state->pending.front();
        const auto result = options_.send(state->stream_id, frame.bytes, false);
        if (result == MuxSendResult::Backpressured)
            return;
        if (result == MuxSendResult::Closed) {
            drop_exec_attach(state->stream_id);
            return;
        }
        state->next_offset = frame.next_offset;
        state->seq = frame.seq;
        const auto kind = frame.kind;
        state->pending.pop_front();
        if (kind == remote_exec::contract::MessageKind::ExecExit)
            state->terminal_sent = true;
        if (kind == remote_exec::contract::MessageKind::Error) {
            drop_exec_attach(state->stream_id);
            return;
        }
    }
    if (!state->terminal_sent)
        pump_exec_attach(state->stream_id);
}
void MuxSession::pump_exec_attach(std::uint32_t stream_id) {
    const auto found = exec_attaches_.find(stream_id);
    if (found == exec_attaches_.end())
        return;
    const auto state = found->second;
    if (state->startup || state->pump_busy || state->pool_waiting || !state->pending.empty()
        || state->terminal_sent)
        return;
    const auto version = state->output->version();
    if (state->output->discarded()) {
        drop_exec_attach(stream_id);
        if (options_.reset)
            options_.reset(stream_id);
        return;
    }
    if (state->replay_sent && state->observed_version == version
        && state->next_offset >= state->known_total && !state->known_finished)
        return;
    state->pump_busy = true;
    const std::weak_ptr<MuxSession> weak = shared_from_this();
    EventLoop* loop = options_.loop;
    const bool posted = options_.pool->post([weak, state, stream_id, loop, version]() {
        const auto result = std::make_shared<ExecPumpResult>();
        try {
            *result = compute_exec_pump(state);
        } catch (...) {
            result->snapshot.failure = "failed to read exec replay output";
            state->output->fail(result->snapshot.failure);
        }
        loop->post([weak, state, stream_id, result, version]() {
            const auto self = weak.lock();
            if (!self)
                return;
            const auto found = self->exec_attaches_.find(stream_id);
            if (found == self->exec_attaches_.end() || found->second != state)
                return;
            state->pump_busy = false;
            state->observed_version = version;
            auto queue = [&](remote_exec::contract::MessageKind kind,
                             const Json& body,
                             std::uint64_t offset,
                             std::uint64_t seq,
                             bool terminal) {
                state->pending.push_back(
                    {remote_exec::mux::encode_envelope(kind, string_to_bytes(body.dump())),
                     offset,
                     seq,
                     kind}
                );
                (void)terminal;
            };
            if (!result->snapshot.failure.empty()) {
                remote_exec::wire::Error error;
                error.kind = "internal";
                error.code = "internal_error";
                error.message = result->snapshot.failure;
                error.retryable = false;
                error.operation.has = true;
                error.operation.value = "exec_capture";
                queue(
                    remote_exec::contract::MessageKind::Error,
                    remote_exec::wire::encode(error),
                    state->next_offset,
                    state->seq,
                    true
                );
                self->flush_exec_output(state);
                return;
            }
            state->known_total = result->snapshot.total_bytes;
            state->known_finished = result->snapshot.finished;
            if (!state->replay_sent) {
                remote_exec::wire::ReplayInfo replay;
                replay.earliest_offset = result->snapshot.earliest_offset;
                replay.total_bytes = result->snapshot.total_bytes;
                for (const auto& gap : result->snapshot.gaps) {
                    remote_exec::wire::GapInfo info;
                    info.from_offset = gap.from_offset;
                    info.to_offset = gap.to_offset;
                    info.reason = remote_exec::wire::GapReason::ReplayOverflow;
                    replay.gaps.push_back(info);
                }
                queue(
                    remote_exec::contract::MessageKind::ReplayInfo,
                    remote_exec::wire::encode(replay),
                    state->next_offset,
                    state->seq,
                    false
                );
                state->replay_sent = true;
            }
            if (result->has_gap)
                queue(
                    remote_exec::contract::MessageKind::ExecGap,
                    remote_exec::wire::encode(result->gap),
                    result->gap.to_offset,
                    state->seq,
                    false
                );
            if (result->has_chunk)
                queue(
                    remote_exec::contract::MessageKind::ExecOutputChunk,
                    remote_exec::wire::encode(result->chunk),
                    result->next_offset,
                    result->seq,
                    false
                );
            if (result->finished)
                queue(
                    remote_exec::contract::MessageKind::ExecExit,
                    remote_exec::wire::encode(result->exit),
                    result->next_offset,
                    result->seq,
                    true
                );
            self->flush_exec_output(state);
        });
    });
    if (!posted) {
        state->pump_busy = false;
        state->pool_waiting = true;
        options_.pool->when_available([weak, state, stream_id, loop]() {
            loop->post([weak, state, stream_id]() {
                const auto self = weak.lock();
                if (!self)
                    return;
                const auto found = self->exec_attaches_.find(stream_id);
                if (found == self->exec_attaches_.end() || found->second != state)
                    return;
                state->pool_waiting = false;
                self->pump_exec_attach(stream_id);
            });
        });
    }
}

void MuxSession::handle_exec_attach_data(
    std::uint32_t stream_id,
    const std::vector<std::uint8_t>& data
) {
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
    state->input.insert(state->input.end(), data.begin(), data.end());
    process_exec_attach_input(stream_id);
}

void MuxSession::process_exec_attach_input(std::uint32_t stream_id) {
    const std::map<std::uint32_t, std::shared_ptr<ExecAttachState>>::iterator it =
        exec_attaches_.find(stream_id);
    if (it == exec_attaches_.end()) {
        return;
    }
    std::shared_ptr<ExecAttachState> state = it->second;
    if (state->startup) {
        remote_exec::contract::MessageKind kind = remote_exec::contract::MessageKind::Error;
        std::vector<std::uint8_t> body;
        std::size_t consumed = 0U;
        const auto status =
            remote_exec::mux::decode_envelope_status(state->input, &kind, &body, &consumed);
        if (status == remote_exec::mux::EnvelopeStatus::Truncated)
            return;
        remote_exec::wire::ExecAck ack;
        std::string error;
        const Json parsed = Json::parse(bytes_to_string(body), nullptr, false);
        if (status != remote_exec::mux::EnvelopeStatus::Ok
            || kind != remote_exec::contract::MessageKind::ExecAck || parsed.is_discarded()
            || !remote_exec::wire::decode(parsed, &ack, &error) || ack.through_offset != 0U
            || ack.terminal || ack.caller_fetch || !state->startup->adopt()) {
            drop_exec_attach(stream_id);
            if (options_.reset)
                options_.reset(stream_id);
            return;
        }
        state->startup.reset();
        cancel_rpc_timer(stream_id);
        state->input.erase(
            state->input.begin(),
            state->input.begin() + static_cast<std::ptrdiff_t>(consumed)
        );
        begin_exec_output(state);
        if (state->input.empty())
            return;
    }
    if (state->input_busy || state->input.empty()) {
        return;
    }
    if (options_.pool == nullptr || options_.loop == nullptr) {
        drop_exec_attach(stream_id);
        if (options_.reset) {
            options_.reset(stream_id);
        }
        return;
    }

    struct BatchResult {
        BatchResult()
            : leftover(), invalid(false), terminal_ack(false), caller_fetch(false),
              terminal_offset(0U) {}

        std::vector<std::uint8_t> leftover;
        bool invalid;
        bool terminal_ack;
        bool caller_fetch;
        std::uint64_t terminal_offset;
    };

    state->input_busy = true;
    std::vector<std::uint8_t> batch;
    batch.swap(state->input);
    std::shared_ptr<BatchResult> result(new BatchResult());
    std::weak_ptr<MuxSession> weak = shared_from_this();
    std::shared_ptr<MuxSession> keep_alive = shared_from_this();
    const std::uint32_t captured_stream = stream_id;
    const bool posted =
        options_.pool->post([state, batch, result, weak, captured_stream, keep_alive]() {
            std::vector<std::uint8_t> input = batch;
            for (;;) {
                remote_exec::contract::MessageKind kind = remote_exec::contract::MessageKind::Error;
                std::vector<std::uint8_t> body;
                std::size_t consumed = 0U;
                const remote_exec::mux::EnvelopeStatus status =
                    remote_exec::mux::decode_envelope_status(input, &kind, &body, &consumed);
                if (status == remote_exec::mux::EnvelopeStatus::Truncated) {
                    result->leftover = input;
                    break;
                }
                if (status == remote_exec::mux::EnvelopeStatus::Invalid) {
                    result->invalid = true;
                    break;
                }
                input.erase(input.begin(), input.begin() + static_cast<std::ptrdiff_t>(consumed));
                if (kind == remote_exec::contract::MessageKind::ExecAck) {
                    remote_exec::wire::ExecAck ack;
                    const Json parsed = Json::parse(bytes_to_string(body), nullptr, false);
                    std::string decode_error;
                    if (!parsed.is_discarded()
                        && remote_exec::wire::decode(parsed, &ack, &decode_error)) {
                        const auto snapshot = state->output->snapshot();
                        if (ack.through_offset > snapshot.total_bytes
                            || (ack.terminal
                                && (!snapshot.finished
                                    || ack.through_offset != snapshot.total_bytes))) {
                            result->invalid = true;
                            break;
                        }
                        state->output->trim_to(ack.through_offset, false);
                        if (ack.caller_fetch) {
                            result->caller_fetch = true;
                        }
                        if (ack.terminal) {
                            result->terminal_ack = true;
                            result->terminal_offset = ack.through_offset;
                        }
                    } else {
                        result->invalid = true;
                        break;
                    }
                } else {
                    result->invalid = true;
                    break;
                }
            }
            std::shared_ptr<MuxSession> self = weak.lock();
            if (!self) {
                return;
            }
            EventLoop* loop = self->options_.loop;
            loop->post([weak, captured_stream, result]() {
                std::shared_ptr<MuxSession> owner = weak.lock();
                if (!owner) {
                    return;
                }
                const std::map<std::uint32_t, std::shared_ptr<ExecAttachState>>::iterator state_it =
                    owner->exec_attaches_.find(captured_stream);
                if (state_it == owner->exec_attaches_.end()) {
                    return;
                }
                std::shared_ptr<ExecAttachState> held = state_it->second;
                held->input_busy = false;
                const bool received_more = !held->input.empty();
                if (result->caller_fetch && owner->options_.exec != nullptr) {
                    owner->options_.exec->touch_session(held->daemon_session_id);
                }
                if (!result->leftover.empty()) {
                    held->input.insert(
                        held->input.begin(),
                        result->leftover.begin(),
                        result->leftover.end()
                    );
                }
                if (result->invalid) {
                    owner->drop_exec_attach(captured_stream);
                    if (owner->options_.reset) {
                        owner->options_.reset(captured_stream);
                    }
                    return;
                }
                if (result->terminal_ack && !held->terminal_sent) {
                    owner->drop_exec_attach(captured_stream);
                    if (owner->options_.reset)
                        owner->options_.reset(captured_stream);
                    return;
                }
                if (result->terminal_ack && held->terminal_sent && held->output->finished()
                    && result->terminal_offset == held->output->total_bytes()) {
                    const std::string session_id = held->daemon_session_id;
                    remote_exec::wire::ExecAck retired;
                    retired.through_offset = held->output->snapshot().total_bytes;
                    retired.terminal = true;
                    retired.caller_fetch = false;
                    owner->drop_exec_attach(captured_stream);
                    const auto loop = owner->options_.loop;
                    owner->options_.exec->retire_finished_async(
                        session_id,
                        [weak, loop, session_id, retired, captured_stream](bool complete) {
                            loop->post([weak, session_id, retired, captured_stream, complete]() {
                                const auto self = weak.lock();
                                if (!self)
                                    return;
                                if (!complete) {
                                    if (self->options_.reset)
                                        self->options_.reset(captured_stream);
                                    return;
                                }
                                if (self->options_.ownership)
                                    self->options_.ownership->release_session(session_id);
                                self->send_stream(
                                    remote_exec::contract::MessageKind::ExecAck,
                                    captured_stream,
                                    string_to_bytes(remote_exec::wire::encode(retired).dump()),
                                    true
                                );
                            });
                        }
                    );
                    return;
                }
                if (received_more) {
                    owner->process_exec_attach_input(captured_stream);
                } else if (held->peer_fin_received) {
                    if (!held->input.empty() && owner->options_.reset) {
                        owner->options_.reset(captured_stream);
                    }
                    owner->drop_exec_attach(captured_stream);
                }
            });
        });
    if (!posted) {
        state->input_busy = false;
        state->input.insert(state->input.begin(), batch.begin(), batch.end());
        EventLoop* loop = options_.loop;
        options_.pool->when_available([weak, state, stream_id, loop]() {
            loop->post([weak, state, stream_id]() {
                const auto self = weak.lock();
                if (!self)
                    return;
                const auto found = self->exec_attaches_.find(stream_id);
                if (found != self->exec_attaches_.end() && found->second == state)
                    self->process_exec_attach_input(stream_id);
            });
        });
    }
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
    if (!state->output->failure().empty() && options_.exec)
        options_.exec->abandon_async(state->daemon_session_id, []() {});
    exec_attaches_.erase(it);
}

void MuxSession::dispatch_exec(
    std::uint32_t stream_id,
    remote_exec::contract::MessageKind kind,
    const std::vector<std::uint8_t>& body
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

    const Json parsed = Json::parse(bytes_to_string(body), nullptr, false);
    if (parsed.is_discarded()) {
        send_error(
            stream_id,
            remote_exec::contract::ErrorKind::InvalidInput,
            "bad_request",
            "invalid exec request body",
            false
        );
        streams_.erase(stream_id);
        return;
    }

    std::string decode_error;
    const bool start_request = kind == remote_exec::contract::MessageKind::ExecStartRequest;
    remote_exec::wire::ExecStartRequest start;
    remote_exec::wire::ExecWriteRequest write;
    const bool decoded = start_request ? remote_exec::wire::decode(parsed, &start, &decode_error)
                                       : remote_exec::wire::decode(parsed, &write, &decode_error);
    if (!decoded) {
        send_error(
            stream_id,
            remote_exec::contract::ErrorKind::InvalidInput,
            "bad_request",
            decode_error,
            false
        );
        streams_.erase(stream_id);
        return;
    }

    if (!start_request && options_.ownership) {
        if (!options_.ownership->session_registered(write.daemon_session_id)) {
            send_error(
                stream_id,
                remote_exec::contract::ErrorKind::NotFound,
                "unknown_session",
                "Unknown daemon session",
                false
            );
            streams_.erase(stream_id);
            return;
        }
        if (!options_.ownership->check_session(options_.broker_owner, write.daemon_session_id)) {
            send_error(
                stream_id,
                remote_exec::contract::ErrorKind::PermissionDenied,
                "unauthorized",
                "session belongs to another broker",
                false
            );
            streams_.erase(stream_id);
            return;
        }
    }

    const remote_exec::contract::MessageKind response_kind =
        start_request ? remote_exec::contract::MessageKind::ExecStartResponse
                      : remote_exec::contract::MessageKind::ExecWriteResponse;
    std::uint64_t timeout_ms =
        options_.config != nullptr ? options_.config->request_timeout_ms : 300000UL;
    std::weak_ptr<MuxSession> weak = shared_from_this();
    EventLoop* loop = options_.loop;
    const EventLoop::TimerId timer =
        loop->add_timer(platform::monotonic_ms() + timeout_ms, [weak, stream_id]() {
            std::shared_ptr<MuxSession> self = weak.lock();
            if (self) {
                self->on_rpc_timeout(stream_id);
            }
        });
    rpc_timers_[stream_id] = timer;
    const std::shared_ptr<MuxOwnership> ownership = options_.ownership;
    const auto owning_broker = options_.broker_owner;
    const std::shared_ptr<ExecStartup> startup =
        start_request
            ? std::shared_ptr<ExecStartup>(new ExecStartup(options_.exec, ownership, owning_broker))
            : std::shared_ptr<ExecStartup>();
    if (startup)
        streams_[stream_id].startup = startup;
    ExecCallback done = [weak, loop, stream_id, response_kind, startup, ownership, owning_broker](
                            const ExecRpcOutcome& outcome
                        ) {
        ExecRpcOutcome held = outcome;
        if (startup) {
            if (held.has_error)
                startup->failed();
            else
                startup->created(held.response.daemon_session_id);
        }
        loop->post([weak, stream_id, response_kind, startup, held]() {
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
            if (!startup) {
                self->cancel_rpc_timer(stream_id);
                self->send_stream(
                    response_kind,
                    stream_id,
                    string_to_bytes(remote_exec::wire::encode(held.response).dump()),
                    true
                );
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
            state->input.swap(self->streams_[stream_id].input);
            self->exec_attaches_[stream_id] = state;
            self->streams_.erase(stream_id);
            self->send_stream(
                response_kind,
                stream_id,
                string_to_bytes(remote_exec::wire::encode(held.response).dump()),
                false
            );
            if (!state->input.empty())
                self->process_exec_attach_input(stream_id);
        });
    };

    if (start_request) {
        streams_[stream_id].interest =
            options_.exec->start_async(start, options_.broker_owner, done);
    } else {
        streams_[stream_id].interest = options_.exec->write_async(write, done, timeout_ms);
    }
}

void MuxSession::dispatch_exec_terminate(
    std::uint32_t stream_id,
    const std::vector<std::uint8_t>& body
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
    const Json parsed = Json::parse(bytes_to_string(body), nullptr, false);
    remote_exec::wire::ExecTerminateRequest request;
    std::string decode_error;
    if (parsed.is_discarded() || !remote_exec::wire::decode(parsed, &request, &decode_error)
        || request.daemon_session_id.empty()) {
        send_error(
            stream_id,
            remote_exec::contract::ErrorKind::InvalidInput,
            "bad_request",
            decode_error.empty() ? "invalid exec terminate request" : decode_error,
            false
        );
        streams_.erase(stream_id);
        return;
    }
    if (options_.ownership) {
        if (!options_.ownership->session_registered(request.daemon_session_id)) {
            send_error(
                stream_id,
                remote_exec::contract::ErrorKind::NotFound,
                "unknown_session",
                "Unknown daemon session",
                false
            );
            streams_.erase(stream_id);
            return;
        }
        if (!options_.ownership->check_session(options_.broker_owner, request.daemon_session_id)) {
            send_error(
                stream_id,
                remote_exec::contract::ErrorKind::PermissionDenied,
                "unauthorized",
                "session belongs to another broker",
                false
            );
            streams_.erase(stream_id);
            return;
        }
    }

    const std::uint64_t timeout_ms =
        options_.config != nullptr ? options_.config->request_timeout_ms : 300000UL;
    std::weak_ptr<MuxSession> weak = shared_from_this();
    EventLoop* loop = options_.loop;
    rpc_timers_[stream_id] =
        loop->add_timer(platform::monotonic_ms() + timeout_ms, [weak, stream_id]() {
            std::shared_ptr<MuxSession> self = weak.lock();
            if (self) {
                self->on_rpc_timeout(stream_id);
            }
        });
    options_.exec->terminate_async(
        request.daemon_session_id,
        [weak, loop, stream_id](bool terminated, const std::string& error) {
            loop->post([weak, stream_id, terminated, error]() {
                std::shared_ptr<MuxSession> self = weak.lock();
                if (!self) {
                    return;
                }
                self->cancel_rpc_timer(stream_id);
                if (self->closed_ || self->streams_.find(stream_id) == self->streams_.end()) {
                    return;
                }
                if (!terminated) {
                    self->send_error(
                        stream_id,
                        remote_exec::contract::ErrorKind::Timeout,
                        "request_timeout",
                        error.empty() ? "timed out waiting for terminated exec output to drain"
                                      : error,
                        true
                    );
                } else {
                    remote_exec::wire::ExecTerminateResponse response;
                    response.terminated = true;
                    self->send_stream(
                        remote_exec::contract::MessageKind::ExecTerminateResponse,
                        stream_id,
                        string_to_bytes(remote_exec::wire::encode(response).dump()),
                        true
                    );
                }
                self->streams_.erase(stream_id);
            });
        }
    );
}

void MuxSession::send_error(
    std::uint32_t stream_id,
    remote_exec::contract::ErrorKind kind,
    const std::string& code,
    const std::string& message,
    bool retryable
) {
    send_error_with_details(stream_id, kind, code, message, retryable, Json());
}

void MuxSession::send_wire_error(std::uint32_t stream_id, const remote_exec::wire::Error& error) {
    if (closed_) {
        return;
    }
    send_stream(
        remote_exec::contract::MessageKind::Error,
        stream_id,
        string_to_bytes(remote_exec::wire::encode(error).dump()),
        true
    );
}

void MuxSession::send_error_with_details(
    std::uint32_t stream_id,
    remote_exec::contract::ErrorKind kind,
    const std::string& code,
    const std::string& message,
    bool retryable,
    const Json& details
) {
    if (closed_) {
        return;
    }
    remote_exec::wire::Error error;
    error.kind = remote_exec::contract::error_kind_name(kind);
    error.code = code;
    error.message = message;
    error.details = details;
    error.retryable = retryable;
    send_stream(
        remote_exec::contract::MessageKind::Error,
        stream_id,
        string_to_bytes(remote_exec::wire::encode(error).dump()),
        true
    );
}

void MuxSession::send_stream(
    remote_exec::contract::MessageKind kind,
    std::uint32_t stream_id,
    const std::vector<std::uint8_t>& body,
    bool finish
) {
    if (closed_) {
        return;
    }
    const std::vector<std::uint8_t> encoded = remote_exec::mux::encode_envelope(kind, body);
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
    if (options_.send) {
        options_.send(stream_id, encoded, finish);
    }
}

void MuxSession::request_close() {
    if (closed_) {
        return;
    }
    closed_ = true;
    if (options_.close) {
        options_.close();
    }
}

std::string MuxSession::welcome_body() const {
    const DaemonConfig& config = *options_.config;
    const AppMetadata& metadata = *options_.metadata;

    std::vector<std::string> capabilities;
    capabilities.push_back("mux");
    capabilities.push_back("file");
    capabilities.push_back("forward");
    if (config.allow_exec) {
        capabilities.push_back("exec");
        capabilities.push_back("exec_stream");
    }
    if (config.allow_apply_patch) {
        capabilities.push_back("apply_patch");
    }
    if (metadata.capabilities.supports_pty) {
        capabilities.push_back("pty");
    }
    if (config.allow_exec) {
        capabilities.push_back("image");
    }
    if (options_.transcript_store) {
        capabilities.push_back("transcript_sink");
    }
    capabilities.push_back("transfer");

    const std::string daemon_id = config.daemon_id.empty() ? config.target : config.daemon_id;
    remote_exec::wire::Welcome welcome;
    welcome.protocol_version = remote_exec::contract::kProtocolVersion;
    welcome.daemon_id = daemon_id;
    welcome.instance_id = instance_id_from_string(metadata.daemon_instance_id);
    welcome.connection_id = make_connection_id(options_.connection_id);
    welcome.capabilities = capabilities;
    return remote_exec::wire::encode(welcome).dump();
}

void MuxSession::dispatch_transfer_export(
    std::uint32_t stream_id,
    const std::vector<std::uint8_t>& body
) {
    if (options_.mux_rpc == nullptr || options_.config == nullptr || options_.metadata == nullptr) {
        send_error(
            stream_id,
            remote_exec::contract::ErrorKind::Unavailable,
            "unavailable",
            "mux transfer support is unavailable",
            true
        );
        streams_.erase(stream_id);
        return;
    }
    const Json parsed = Json::parse(bytes_to_string(body), nullptr, false);
    remote_exec::wire::ExportOpen open;
    std::string error;
    if (parsed.is_discarded() || !remote_exec::wire::decode(parsed, &open, &error)) {
        send_error(
            stream_id,
            remote_exec::contract::ErrorKind::InvalidInput,
            "bad_request",
            "invalid ExportOpen body: " + error,
            false
        );
        streams_.erase(stream_id);
        return;
    }

    const DaemonConfig& config = *options_.config;
    const AppMetadata& metadata = *options_.metadata;
    const std::string endpoint = (config.daemon_id.empty() ? config.target : config.daemon_id) + "/"
                                 + metadata.daemon_instance_id;

    std::shared_ptr<TransferExportState> state(new TransferExportState());
    state->stream_id = stream_id;
    state->busy = true;
    transfer_exports_[stream_id] = state;
    streams_.erase(stream_id);

    if (options_.pool == nullptr || options_.loop == nullptr) {
        try {
            state->prepared = transfer_stream::prepare_export(
                config,
                options_.mux_rpc->paths(),
                endpoint,
                open,
                state->stop
            );
            state->busy = false;
            remote_exec::wire::Roots roots;
            roots.source_endpoint_id = state->prepared.source_endpoint_id;
            roots.roots = state->prepared.roots;
            roots.compression = remote_exec::wire::TransferCompression::None;
            send_stream(
                remote_exec::contract::MessageKind::Roots,
                stream_id,
                string_to_bytes(remote_exec::wire::encode(roots).dump()),
                false
            );
        } catch (const TransferFailure& failure) {
            state->busy = false;
            send_error(
                stream_id,
                transfer_error_kind(failure.code),
                transfer_error_code_name(failure.code),
                failure.what(),
                false
            );
            drop_transfer(stream_id);
        } catch (const SandboxError& failure) {
            state->busy = false;
            send_wire_error(stream_id, transfer_exception(failure, true));
            drop_transfer(stream_id);
        } catch (const std::exception& failure) {
            state->busy = false;
            send_error(
                stream_id,
                remote_exec::contract::ErrorKind::Internal,
                "internal_error",
                failure.what(),
                false
            );
            drop_transfer(stream_id);
        }
        return;
    }

    struct PrepareResult {
        PrepareResult()
            : prepared(), has_error(false), error_kind(), code(), message(), retryable(false) {}

        transfer_stream::PreparedExport prepared;
        bool has_error;
        remote_exec::contract::ErrorKind error_kind;
        std::string code;
        std::string message;
        bool retryable;
    };

    const DaemonConfig* config_ptr = options_.config;
    const MuxRpc* mux_rpc = options_.mux_rpc;
    std::shared_ptr<PrepareResult> result(new PrepareResult());
    std::weak_ptr<MuxSession> weak = shared_from_this();
    std::shared_ptr<MuxSession> keep_alive = shared_from_this();
    const std::uint32_t captured_stream = stream_id;
    const bool posted = options_.pool->post(
        [config_ptr, mux_rpc, endpoint, open, result, weak, captured_stream, keep_alive, state]() {
            try {
                result->prepared = transfer_stream::prepare_export(
                    *config_ptr,
                    mux_rpc->paths(),
                    endpoint,
                    open,
                    state->stop
                );
            } catch (const TransferFailure& failure) {
                result->has_error = true;
                result->error_kind = transfer_error_kind(failure.code);
                result->code = transfer_error_code_name(failure.code);
                result->message = failure.what();
            } catch (const SandboxError& failure) {
                result->has_error = true;
                result->error_kind = remote_exec::contract::ErrorKind::PermissionDenied;
                result->code = "sandbox_denied";
                result->message = failure.what();
            } catch (const std::exception& failure) {
                result->has_error = true;
                result->error_kind = remote_exec::contract::ErrorKind::Internal;
                result->code = "internal_error";
                result->message = failure.what();
            }
            std::shared_ptr<MuxSession> self = weak.lock();
            if (!self) {
                return;
            }
            EventLoop* loop = self->options_.loop;
            loop->post([weak, captured_stream, result]() {
                std::shared_ptr<MuxSession> owner = weak.lock();
                if (!owner) {
                    return;
                }
                const std::map<std::uint32_t, std::shared_ptr<TransferExportState>>::iterator
                    state_it = owner->transfer_exports_.find(captured_stream);
                if (state_it == owner->transfer_exports_.end()) {
                    return;
                }
                std::shared_ptr<TransferExportState> held = state_it->second;
                held->busy = false;
                if (result->has_error) {
                    owner->send_error(
                        captured_stream,
                        result->error_kind,
                        result->code,
                        result->message,
                        result->retryable
                    );
                    owner->drop_transfer(captured_stream);
                    return;
                }
                held->prepared = result->prepared;
                remote_exec::wire::Roots roots;
                roots.source_endpoint_id = held->prepared.source_endpoint_id;
                roots.roots = held->prepared.roots;
                roots.compression = remote_exec::wire::TransferCompression::None;
                owner->send_stream(
                    remote_exec::contract::MessageKind::Roots,
                    captured_stream,
                    string_to_bytes(remote_exec::wire::encode(roots).dump()),
                    false
                );
                if (!held->input.empty()) {
                    owner->process_transfer_export_input(captured_stream);
                } else if (held->peer_fin_received) {
                    owner->on_stream_closed(captured_stream);
                }
            });
        }
    );
    if (!posted) {
        state->busy = false;
        drop_transfer(stream_id);
    }
}

void MuxSession::dispatch_transfer_import(
    std::uint32_t stream_id,
    const std::vector<std::uint8_t>& body
) {
    if (options_.mux_rpc == nullptr || options_.config == nullptr) {
        send_error_with_details(
            stream_id,
            remote_exec::contract::ErrorKind::Unavailable,
            "unavailable",
            "mux transfer support is unavailable",
            true,
            unchanged_partial_details()
        );
        streams_.erase(stream_id);
        return;
    }
    const Json parsed = Json::parse(bytes_to_string(body), nullptr, false);
    remote_exec::wire::ImportOpen open;
    std::string error;
    if (parsed.is_discarded() || !remote_exec::wire::decode(parsed, &open, &error)) {
        send_error_with_details(
            stream_id,
            remote_exec::contract::ErrorKind::InvalidInput,
            "bad_request",
            "invalid ImportOpen body: " + error,
            false,
            unchanged_partial_details()
        );
        streams_.erase(stream_id);
        return;
    }

    const std::string endpoint =
        options_.metadata == nullptr
            ? std::string()
            : (options_.config->daemon_id.empty() ? options_.config->target
                                                  : options_.config->daemon_id)
                  + "/" + options_.metadata->daemon_instance_id;
    std::shared_ptr<TransferImportState> state(new TransferImportState());
    state->stream_id = stream_id;
    state->busy = true;
    transfer_imports_[stream_id] = state;
    streams_.erase(stream_id);

    if (options_.pool == nullptr || options_.loop == nullptr) {
        try {
            const transfer_stream::PreparedImport plan = transfer_stream::prepare_import(
                *options_.config,
                options_.mux_rpc->paths(),
                open,
                state->stop,
                endpoint
            );
            state->writer.reset(new transfer_stream::ImportWriter(plan));
            state->busy = false;
            send_stream(
                remote_exec::contract::MessageKind::TransferAccept,
                stream_id,
                string_to_bytes(remote_exec::wire::encode(plan.accept).dump()),
                false
            );
        } catch (const TransferFailure& failure) {
            state->busy = false;
            send_error_with_details(
                stream_id,
                transfer_error_kind(failure.code),
                transfer_error_code_name(failure.code),
                failure.what(),
                false,
                unchanged_partial_details()
            );
            drop_transfer(stream_id);
        } catch (const SandboxError& failure) {
            state->busy = false;
            send_error_with_details(
                stream_id,
                remote_exec::contract::ErrorKind::PermissionDenied,
                "sandbox_denied",
                failure.what(),
                false,
                unchanged_partial_details()
            );
            drop_transfer(stream_id);
        } catch (const std::exception& failure) {
            state->busy = false;
            send_error_with_details(
                stream_id,
                remote_exec::contract::ErrorKind::Internal,
                "internal_error",
                failure.what(),
                false,
                unchanged_partial_details()
            );
            drop_transfer(stream_id);
        }
        return;
    }

    struct PrepareResult {
        PrepareResult()
            : plan(), writer(), has_error(false), error_kind(), code(), message(),
              retryable(false) {}

        transfer_stream::PreparedImport plan;
        std::shared_ptr<transfer_stream::ImportWriter> writer;
        bool has_error;
        remote_exec::contract::ErrorKind error_kind;
        std::string code;
        std::string message;
        bool retryable;
    };

    const DaemonConfig* config_ptr = options_.config;
    const MuxRpc* mux_rpc = options_.mux_rpc;
    std::shared_ptr<PrepareResult> result(new PrepareResult());
    std::weak_ptr<MuxSession> weak = shared_from_this();
    std::shared_ptr<MuxSession> keep_alive = shared_from_this();
    const std::uint32_t captured_stream = stream_id;
    const bool posted = options_.pool->post(
        [config_ptr, mux_rpc, open, result, weak, captured_stream, keep_alive, state, endpoint]() {
            try {
                result->plan = transfer_stream::prepare_import(
                    *config_ptr,
                    mux_rpc->paths(),
                    open,
                    state->stop,
                    endpoint
                );
                result->writer.reset(new transfer_stream::ImportWriter(result->plan));
            } catch (const TransferFailure& failure) {
                result->has_error = true;
                result->error_kind = transfer_error_kind(failure.code);
                result->code = transfer_error_code_name(failure.code);
                result->message = failure.what();
            } catch (const SandboxError& failure) {
                result->has_error = true;
                result->error_kind = remote_exec::contract::ErrorKind::PermissionDenied;
                result->code = "sandbox_denied";
                result->message = failure.what();
            } catch (const std::exception& failure) {
                result->has_error = true;
                result->error_kind = remote_exec::contract::ErrorKind::Internal;
                result->code = "internal_error";
                result->message = failure.what();
            }
            std::shared_ptr<MuxSession> self = weak.lock();
            if (!self) {
                return;
            }
            EventLoop* loop = self->options_.loop;
            loop->post([weak, captured_stream, result]() {
                std::shared_ptr<MuxSession> owner = weak.lock();
                if (!owner) {
                    return;
                }
                const std::map<std::uint32_t, std::shared_ptr<TransferImportState>>::iterator
                    state_it = owner->transfer_imports_.find(captured_stream);
                if (state_it == owner->transfer_imports_.end()) {
                    return;
                }
                std::shared_ptr<TransferImportState> held = state_it->second;
                held->busy = false;
                if (result->has_error) {
                    owner->send_error_with_details(
                        captured_stream,
                        result->error_kind,
                        result->code,
                        result->message,
                        result->retryable,
                        unchanged_partial_details()
                    );
                    owner->drop_transfer(captured_stream);
                    return;
                }
                held->writer = result->writer;
                owner->send_stream(
                    remote_exec::contract::MessageKind::TransferAccept,
                    captured_stream,
                    string_to_bytes(remote_exec::wire::encode(result->plan.accept).dump()),
                    false
                );
                if (!held->input.empty()) {
                    owner->process_transfer_import_input(captured_stream);
                } else if (held->peer_fin_received) {
                    owner->on_stream_closed(captured_stream);
                }
            });
        }
    );
    if (!posted) {
        state->busy = false;
        drop_transfer(stream_id);
    }
}

void MuxSession::handle_transfer_data(
    std::uint32_t stream_id,
    const std::vector<std::uint8_t>& data,
    bool export_role
) {
    std::vector<std::uint8_t>* input = nullptr;
    if (export_role) {
        const std::map<std::uint32_t, std::shared_ptr<TransferExportState>>::iterator it =
            transfer_exports_.find(stream_id);
        if (it == transfer_exports_.end()) {
            return;
        }
        input = &it->second->input;
    } else {
        const std::map<std::uint32_t, std::shared_ptr<TransferImportState>>::iterator it =
            transfer_imports_.find(stream_id);
        if (it == transfer_imports_.end()) {
            return;
        }
        input = &it->second->input;
    }
    if (input->size() > MAX_STREAM_INPUT_BYTES
        || data.size() > MAX_STREAM_INPUT_BYTES - input->size()) {
        drop_transfer(stream_id);
        if (options_.reset) {
            options_.reset(stream_id);
        }
        return;
    }
    input->insert(input->end(), data.begin(), data.end());
    if (export_role) {
        process_transfer_export_input(stream_id);
    } else {
        process_transfer_import_input(stream_id);
    }
}

void MuxSession::process_transfer_export_input(std::uint32_t stream_id) {
    const auto it = transfer_exports_.find(stream_id);
    if (it == transfer_exports_.end())
        return;
    const auto state = it->second;
    if (state->busy || state->input.empty())
        return;
    if (options_.pool == nullptr || options_.loop == nullptr) {
        drop_transfer(stream_id);
        if (options_.reset)
            options_.reset(stream_id);
        return;
    }
    struct BatchResult {
        BatchResult() : leftover(), failed(false), stopped(false), accepted(false), error() {}
        std::vector<std::uint8_t> leftover;
        bool failed;
        bool stopped;
        bool accepted;
        remote_exec::wire::Error error;
    };
    state->busy = true;
    std::vector<std::uint8_t> batch;
    batch.swap(state->input);
    const auto result = std::make_shared<BatchResult>();
    const std::weak_ptr<MuxSession> weak = shared_from_this();
    const auto keep_alive = shared_from_this();
    const bool posted = options_.pool->post([state, batch, result, weak, stream_id, keep_alive]() {
        std::vector<std::uint8_t> input = batch;
        try {
            for (;;) {
                if (state->stop->stopped())
                    throw TransferFailure(TransferRpcCode::TransferFailed, "transfer cancelled");
                remote_exec::contract::MessageKind kind = remote_exec::contract::MessageKind::Error;
                std::vector<std::uint8_t> body;
                std::size_t consumed = 0U;
                const auto status =
                    remote_exec::mux::decode_envelope_status(input, &kind, &body, &consumed);
                if (status == remote_exec::mux::EnvelopeStatus::Truncated) {
                    result->leftover.swap(input);
                    break;
                }
                if (status != remote_exec::mux::EnvelopeStatus::Ok)
                    throw TransferFailure(TransferRpcCode::BadRequest, "invalid transfer envelope");
                input.erase(input.begin(), input.begin() + static_cast<std::ptrdiff_t>(consumed));
                if (kind == remote_exec::contract::MessageKind::Error) {
                    (void)decode_transfer_body<remote_exec::wire::Error>(body, "Error");
                    result->stopped = true;
                    break;
                }
                if (kind != remote_exec::contract::MessageKind::TransferAccept
                    || !state->awaiting_accept) {
                    throw TransferFailure(
                        TransferRpcCode::BadRequest,
                        "unexpected transfer export message"
                    );
                }
                const auto accept =
                    decode_transfer_body<remote_exec::wire::TransferAccept>(body, "TransferAccept");
                if (accept.compression != remote_exec::wire::TransferCompression::None) {
                    throw TransferFailure(
                        TransferRpcCode::CompressionUnsupported,
                        "this daemon does not support transfer compression"
                    );
                }
                state->root_plan = accept.root_plan;
                state->stream.reset(new transfer_stream::ExportStream(
                    state->prepared,
                    accept.root_plan,
                    std::vector<TransferWarning>()
                ));
                state->awaiting_accept = false;
                result->accepted = true;
            }
        } catch (const TransferFailure& failure) {
            result->error = transfer_failure(failure);
            result->failed = true;
        } catch (const SandboxError& failure) {
            result->error = transfer_exception(failure, true);
            result->failed = true;
        } catch (const std::exception& failure) {
            result->error = transfer_exception(failure);
            result->failed = true;
        }
        const auto self = weak.lock();
        if (!self)
            return;
        self->options_.loop->post([weak, stream_id, result]() {
            const auto owner = weak.lock();
            if (!owner)
                return;
            const auto waiting = owner->transfer_exports_.find(stream_id);
            if (waiting == owner->transfer_exports_.end())
                return;
            const auto held = waiting->second;
            held->busy = false;
            const bool received_more = !held->input.empty();
            held->input
                .insert(held->input.begin(), result->leftover.begin(), result->leftover.end());
            if (result->failed || result->stopped) {
                if (result->failed)
                    owner->send_wire_error(stream_id, result->error);
                owner->drop_transfer(stream_id);
                return;
            }
            if (result->accepted)
                owner->schedule_export(stream_id);
            if (received_more)
                owner->process_transfer_export_input(stream_id);
            else if (held->peer_fin_received)
                owner->on_stream_closed(stream_id);
        });
    });
    if (!posted) {
        state->busy = false;
        drop_transfer(stream_id);
        if (options_.reset)
            options_.reset(stream_id);
    }
}

void MuxSession::process_transfer_import_input(std::uint32_t stream_id) {
    const auto it = transfer_imports_.find(stream_id);
    if (it == transfer_imports_.end())
        return;
    const std::shared_ptr<TransferImportState> state = it->second;
    if (state->busy || !state->writer || (state->input.empty() && !state->peer_fin_received))
        return;
    if (options_.pool == nullptr || options_.loop == nullptr) {
        drop_transfer(stream_id);
        if (options_.reset)
            options_.reset(stream_id);
        return;
    }
    struct BatchResult {
        BatchResult() : leftover(), terminal(false), failed(false), complete(), error() {}
        std::vector<std::uint8_t> leftover;
        bool terminal;
        bool failed;
        remote_exec::wire::TransferComplete complete;
        remote_exec::wire::Error error;
    };
    state->busy = true;
    std::vector<std::uint8_t> batch;
    batch.swap(state->input);
    const bool at_eof = state->peer_fin_received;
    const auto result = std::make_shared<BatchResult>();
    const std::weak_ptr<MuxSession> weak = shared_from_this();
    const auto keep_alive = shared_from_this();
    const bool posted = options_.pool->post([state,
                                             batch,
                                             at_eof,
                                             result,
                                             weak,
                                             stream_id,
                                             keep_alive]() {
        std::vector<std::uint8_t> input = batch;
        try {
            for (;;) {
                if (state->stop->stopped())
                    throw TransferFailure(TransferRpcCode::TransferFailed, "transfer cancelled");
                remote_exec::contract::MessageKind kind = remote_exec::contract::MessageKind::Error;
                std::vector<std::uint8_t> body;
                std::size_t consumed = 0U;
                const auto status =
                    remote_exec::mux::decode_envelope_status(input, &kind, &body, &consumed);
                if (status == remote_exec::mux::EnvelopeStatus::Truncated) {
                    if (at_eof)
                        throw TransferFailure(
                            TransferRpcCode::BadRequest,
                            "transfer import stream closed before completion"
                        );
                    result->leftover.swap(input);
                    break;
                }
                if (status != remote_exec::mux::EnvelopeStatus::Ok)
                    throw TransferFailure(TransferRpcCode::BadRequest, "invalid transfer envelope");
                input.erase(input.begin(), input.begin() + static_cast<std::ptrdiff_t>(consumed));
                if (kind == remote_exec::contract::MessageKind::RootStart) {
                    const auto frame =
                        decode_transfer_body<remote_exec::wire::RootStart>(body, "RootStart");
                    state->writer->begin_root(frame.root_index, frame.name);
                } else if (kind == remote_exec::contract::MessageKind::EntryStart) {
                    state->writer->begin_entry(
                        decode_transfer_body<remote_exec::wire::EntryStart>(body, "EntryStart")
                    );
                } else if (kind == remote_exec::contract::MessageKind::RawData) {
                    state->writer->data(body);
                } else if (kind == remote_exec::contract::MessageKind::EntryEnd) {
                    (void)decode_transfer_body<remote_exec::wire::EntryEnd>(body, "EntryEnd");
                    state->writer->end_entry();
                } else if (kind == remote_exec::contract::MessageKind::TransferComplete) {
                    (void)decode_transfer_body<remote_exec::wire::TransferComplete>(
                        body,
                        "TransferComplete"
                    );
                    if (!input.empty())
                        throw TransferFailure(
                            TransferRpcCode::BadRequest,
                            "transfer data follows completion"
                        );
                    result->complete = state->writer->finish();
                    result->terminal = true;
                    break;
                } else if (kind == remote_exec::contract::MessageKind::Error) {
                    result->error = decode_transfer_body<remote_exec::wire::Error>(body, "Error");
                    result->failed = result->terminal = true;
                    break;
                } else {
                    throw TransferFailure(
                        TransferRpcCode::BadRequest,
                        "unexpected transfer import message"
                    );
                }
            }
        } catch (const TransferFailure& failure) {
            result->error = transfer_failure(failure);
            result->failed = result->terminal = true;
        } catch (const SandboxError& failure) {
            result->error = transfer_exception(failure, true);
            result->failed = result->terminal = true;
        } catch (const std::exception& failure) {
            result->error = transfer_exception(failure);
            result->failed = result->terminal = true;
        }
        if (result->failed)
            add_partial(&result->error, *state->writer);
        const auto self = weak.lock();
        if (!self)
            return;
        self->options_.loop->post([weak, stream_id, result]() {
            const auto owner = weak.lock();
            if (!owner)
                return;
            const auto waiting = owner->transfer_imports_.find(stream_id);
            if (waiting == owner->transfer_imports_.end())
                return;
            const auto held = waiting->second;
            held->busy = false;
            if (result->terminal) {
                if (result->failed)
                    owner->send_wire_error(stream_id, result->error);
                else
                    owner->send_stream(
                        remote_exec::contract::MessageKind::TransferComplete,
                        stream_id,
                        string_to_bytes(remote_exec::wire::encode(result->complete).dump()),
                        true
                    );
                owner->drop_transfer(stream_id);
                return;
            }
            const bool received_more = !held->input.empty();
            held->input
                .insert(held->input.begin(), result->leftover.begin(), result->leftover.end());
            if (received_more || held->peer_fin_received)
                owner->process_transfer_import_input(stream_id);
        });
    });
    if (!posted) {
        state->busy = false;
        drop_transfer(stream_id);
        if (options_.reset)
            options_.reset(stream_id);
    }
}

void MuxSession::schedule_export(std::uint32_t stream_id) {
    const std::map<std::uint32_t, std::shared_ptr<TransferExportState>>::iterator it =
        transfer_exports_.find(stream_id);
    if (it == transfer_exports_.end() || options_.loop == nullptr) {
        return;
    }
    const std::shared_ptr<TransferExportState> state = it->second;
    state->timer_armed = true;
    std::weak_ptr<MuxSession> weak = shared_from_this();
    state->timer = options_.loop->add_timer(platform::monotonic_ms() + 5U, [weak, stream_id]() {
        std::shared_ptr<MuxSession> self = weak.lock();
        if (self) {
            self->pump_export(stream_id);
        }
    });
}

void MuxSession::pump_export(std::uint32_t stream_id) {
    const std::map<std::uint32_t, std::shared_ptr<TransferExportState>>::iterator it =
        transfer_exports_.find(stream_id);
    if (it == transfer_exports_.end()) {
        return;
    }
    const std::shared_ptr<TransferExportState> state = it->second;
    state->timer_armed = false;
    if (!state->stream || state->busy) {
        return;
    }
    if (options_.pool == nullptr || options_.loop == nullptr) {
        drop_transfer(stream_id);
        return;
    }

    struct StepResult {
        StepResult() : ok(false), step(), error() {}

        bool ok;
        transfer_stream::ExportStep step;
        remote_exec::wire::Error error;
    };

    state->busy = true;
    std::shared_ptr<StepResult> result(new StepResult());
    std::weak_ptr<MuxSession> weak = shared_from_this();
    std::shared_ptr<MuxSession> keep_alive = shared_from_this();
    const std::uint32_t captured_stream = stream_id;
    const bool posted = options_.pool->post([state, result, weak, captured_stream, keep_alive]() {
        try {
            std::string message;
            result->ok = state->stream->next(&result->step, &message);
            if (!result->ok && !message.empty()) {
                result->error.kind = "internal";
                result->error.code = "transfer_failed";
                result->error.message = message;
            }
        } catch (const TransferFailure& failure) {
            result->error = transfer_failure(failure);
        } catch (const SandboxError& failure) {
            result->error = transfer_exception(failure, true);
        } catch (const std::exception& failure) {
            result->error = transfer_exception(failure);
        }
        std::shared_ptr<MuxSession> self = weak.lock();
        if (!self) {
            return;
        }
        EventLoop* loop = self->options_.loop;
        loop->post([weak, captured_stream, result]() {
            std::shared_ptr<MuxSession> owner = weak.lock();
            if (!owner) {
                return;
            }
            const std::map<std::uint32_t, std::shared_ptr<TransferExportState>>::iterator state_it =
                owner->transfer_exports_.find(captured_stream);
            if (state_it == owner->transfer_exports_.end()) {
                return;
            }
            std::shared_ptr<TransferExportState> held = state_it->second;
            held->busy = false;
            if (!result->ok) {
                if (!result->error.message.empty())
                    owner->send_wire_error(captured_stream, result->error);
                owner->drop_transfer(captured_stream);
                return;
            }
            switch (result->step.kind) {
            case transfer_stream::ExportStep::RootStart:
                owner->send_stream(
                    remote_exec::contract::MessageKind::RootStart,
                    captured_stream,
                    string_to_bytes(remote_exec::wire::encode(result->step.root_start).dump()),
                    false
                );
                break;
            case transfer_stream::ExportStep::EntryStart:
                owner->send_stream(
                    remote_exec::contract::MessageKind::EntryStart,
                    captured_stream,
                    string_to_bytes(remote_exec::wire::encode(result->step.entry_start).dump()),
                    false
                );
                break;
            case transfer_stream::ExportStep::Data:
                owner->send_stream(
                    remote_exec::contract::MessageKind::RawData,
                    captured_stream,
                    result->step.data,
                    false
                );
                break;
            case transfer_stream::ExportStep::EntryEnd:
                owner->send_stream(
                    remote_exec::contract::MessageKind::EntryEnd,
                    captured_stream,
                    string_to_bytes(
                        remote_exec::wire::encode(remote_exec::wire::EntryEnd()).dump()
                    ),
                    false
                );
                break;
            case transfer_stream::ExportStep::Complete:
                owner->send_stream(
                    remote_exec::contract::MessageKind::TransferComplete,
                    captured_stream,
                    string_to_bytes(remote_exec::wire::encode(result->step.complete).dump()),
                    true
                );
                owner->drop_transfer(captured_stream);
                return;
            }
            if (!held->input.empty())
                owner->process_transfer_export_input(captured_stream);
            else
                owner->schedule_export(captured_stream);
        });
    });
    if (!posted) {
        state->busy = false;
        drop_transfer(stream_id);
    }
}

void MuxSession::drop_transfer(std::uint32_t stream_id) {
    const auto exporting = transfer_exports_.find(stream_id);
    if (exporting != transfer_exports_.end()) {
        const auto state = exporting->second;
        state->stop->cancel();
        if (state->timer_armed && options_.loop != nullptr)
            options_.loop->cancel_timer(state->timer);
        // A running step owns its files until it observes stop and returns.
        if (!state->busy && options_.pool != nullptr) {
            (void)options_.pool->post([state]() { state->stream.reset(); });
        }
        transfer_exports_.erase(exporting);
    }
    const auto importing = transfer_imports_.find(stream_id);
    if (importing != transfer_imports_.end()) {
        const auto state = importing->second;
        state->stop->cancel();
        if (!state->busy && state->writer && options_.pool != nullptr) {
            (void)options_.pool->post([state]() { (void)state->writer->abort(); });
        }
        transfer_imports_.erase(importing);
    }
}

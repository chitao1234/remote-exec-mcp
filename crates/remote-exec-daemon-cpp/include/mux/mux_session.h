#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "core/config.h"
#include "core/event_loop.h"
#include "core/owned_bytes.h"
#include "core/stream.h"
#include "exec/exec_replay_log.h"
#ifdef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
#include "exec/transcript_store.h"
#endif
#include "generated/contract.h"
#include "generated/wire_types.h"
#include "mux/envelope.h"
#include "mux/mux_ownership.h"
#include "mux/pending_send.h"
#include "mux/receive_input.h"
#include "rpc/mux_rpc.h"
#include "runtime/app_state.h"

namespace mux_session_detail {
class EncodedMessage;
}

class BlockingPool;
struct ExecRpcOutcome;
class EventLoop;
class ExecService;
class MuxForwardManager;
class MuxForwardRegistry;
class MuxRpc;

// One listener-side yamux session. The first inbound stream carries the
// Hello/Welcome/Activate/Activated handshake; management requests use separate streams. ExecOpen
// starts/resumes output; a new source waits for explicit broker takeover.
struct ExecAttachState;
struct ExecStartup;
struct ExecRequestInterest;
#ifdef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
struct TranscriptSinkState;
#endif
struct TransferExportState;
struct TransferImportState;
struct RpcResponseRead;
struct FileWriteState;
struct ExecInputState;

class MuxSession : public std::enable_shared_from_this<MuxSession> {
public:
    struct Options {
        Options();

        const DaemonConfig* config;
        const AppMetadata* metadata;
        const MuxRpc* mux_rpc;
        ExecService* exec;
        std::shared_ptr<MuxOwnership> ownership;
        std::shared_ptr<MuxForwardRegistry> forward_registry;
        std::vector<std::string> allowed_brokers;
        std::function<std::string()> authenticated_broker_id;
#ifdef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
        std::shared_ptr<TranscriptStore> transcript_store;
#endif
        BlockingPool* pool;
        EventLoop* loop;
        std::uint64_t connection_id;
        std::function<MuxSendResult(std::uint32_t, OwnedBytes&, bool)> send;
        std::function<void(std::uint32_t)> reset;
        std::function<bool(std::uint32_t*)> open_stream;
        std::function<std::size_t(std::uint32_t)> queued_bytes;
        std::function<void(std::uint32_t, std::size_t)> consume;
        std::function<void(const std::string&)> hello;
        std::function<std::shared_ptr<MuxConnectionLease>(const std::string&)> activate;
        // Once valid Activate has committed and its reply is transport-owned.
        std::function<void()> activated;
        std::shared_ptr<MuxConnectionLease> connection_lease;
        std::function<void()> close;
#ifdef REMOTE_EXEC_CPP_TESTING
        std::function<void()> dispatched_for_testing;
        std::function<void()> destroyed_for_testing;
#endif
    };

    explicit MuxSession(const Options& options);
    ~MuxSession();

    void on_stream_opened(std::uint32_t stream_id);
    void on_stream_data(std::uint32_t stream_id, std::vector<std::uint8_t> data);
    void on_stream_data(std::uint32_t stream_id, OwnedBytes data);
    void on_stream_closed(std::uint32_t stream_id);
    void on_stream_reset(std::uint32_t stream_id);
    void on_connection_closed();
    void on_stream_writable(std::uint32_t stream_id);
    void on_response_written(std::uint32_t stream_id, bool fin);
    bool closed() const;

    MuxSession(const MuxSession&) = delete;
    MuxSession& operator=(const MuxSession&) = delete;

private:
#ifdef REMOTE_EXEC_CPP_TESTING
    friend struct MuxSessionTestAccess;
#endif
    // Derived from the existing loop-owned handlers, never stored separately.
    enum class StreamRole : std::uint8_t {
        None,
        Control,
        Request,
        Exec,
#ifdef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
        Transcript,
#endif
        Export,
        Import,
        Forward
    };
    StreamRole stream_role(std::uint32_t stream_id) const;
    struct StreamState {
        StreamState()
            : input(), handled(false), startup(), registering_forward(),
              registering_role(remote_exec::wire::ForwardRole::Listen), opened_at_ms(0U),
              request_started_at_ms(0U) {}

        std::shared_ptr<remote_exec::mux::ReceiveInput> input;
        bool handled;
        std::shared_ptr<ExecStartup> startup;
        std::shared_ptr<ExecRequestInterest> interest;
        std::shared_ptr<FileWriteState> file_write;
        std::shared_ptr<ExecInputState> exec_input;
        std::shared_ptr<std::function<void(const ExecRpcOutcome&)>> exec_release;
        std::string registering_forward;
        remote_exec::wire::ForwardRole registering_role;
        std::uint64_t opened_at_ms;
        std::uint64_t request_started_at_ms;
    };

    void process_handshake_stream();
    bool handle_hello(const OwnedBytes& body);
    bool handle_activate(const OwnedBytes& body);
    void handle_forward_register(std::uint32_t stream_id, const OwnedBytes& body);
    void handle_forward_remove(std::uint32_t stream_id, const OwnedBytes& body);
    void process_request_stream(std::uint32_t stream_id);
    void dispatch_file_write(std::uint32_t stream_id, const OwnedBytes& body);
    void process_incremental_file_write(std::uint32_t stream_id);
    void append_file_write(std::uint32_t stream_id, OwnedBytes bytes);
    void run_file_write(std::uint32_t stream_id);
    void close_file_write(std::uint32_t stream_id);
    void cancel_file_write(std::uint32_t stream_id);
    void fail_file_write(std::uint32_t stream_id, const RpcFailure& error);
    void dispatch_typed_rpc(
        std::uint32_t stream_id,
        remote_exec::contract::MessageKind kind,
        OwnedBytes body
    );
    void arm_rpc_timer(std::uint32_t stream_id, std::uint64_t deadline);
    void begin_stream_idle(std::uint32_t stream_id, bool response);
    void refresh_stream_idle(std::uint32_t stream_id, bool response);
    void on_rpc_timeout(std::uint32_t stream_id, const EventLoop::TimerKey& fired);
    void on_preface_timeout(std::uint32_t stream_id, const EventLoop::TimerKey& fired);
    bool consume_rpc_timer(std::uint32_t stream_id, const EventLoop::TimerKey& fired);
    void cancel_rpc_timer(std::uint32_t stream_id);
    void cancel_forward_request(std::uint32_t stream_id);
    void dispatch_request(
        std::uint32_t stream_id,
        remote_exec::contract::MessageKind kind,
        OwnedBytes body
    );
#ifdef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
    void dispatch_transcript_open(std::uint32_t stream_id, OwnedBytes body);
    void handle_transcript_sink_data(std::uint32_t stream_id, OwnedBytes data);
    void process_transcript_sink(std::uint32_t stream_id);
    void submit_transcript(
        std::uint32_t stream_id,
        remote_exec::contract::MessageKind kind,
        OwnedBytes body,
        std::size_t input_bytes = 0U
    );
    void fail_transcript(
        std::uint32_t stream_id,
        remote_exec::contract::RpcErrorCode code,
        const std::string& message
    );
    void close_transcript_input(std::uint32_t stream_id);
    void writable_transcript(std::uint32_t stream_id);
#endif
    void close_transfer_input(std::uint32_t stream_id);
    void writable_transfer(std::uint32_t stream_id);
    void process_transfer_import_input(std::uint32_t stream_id);
    void process_transfer_export_input(std::uint32_t stream_id);
#ifdef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
    void drop_transcript_sink(std::uint32_t stream_id);
#endif
    void dispatch_exec_open(std::uint32_t stream_id, const OwnedBytes& body);
    void dispatch_exec_interrupt(std::uint32_t stream_id, const OwnedBytes& body);
    void dispatch_exec_attach(std::uint32_t stream_id, const remote_exec::wire::ExecResume& attach);
    void begin_exec_output(const std::shared_ptr<ExecAttachState>& state);
    void pump_exec_attach(std::uint32_t stream_id);
    void process_exec_attach_input(std::uint32_t stream_id);
    void pump_exec_progress(const std::shared_ptr<ExecAttachState>& state);
    void flush_exec_output(const std::shared_ptr<ExecAttachState>& state);
    void handle_exec_attach_data(std::uint32_t stream_id, OwnedBytes data);
    void drop_exec_attach(std::uint32_t stream_id);
    void dispatch_exec_input(std::uint32_t stream_id, const OwnedBytes& body);
    void append_exec_input(std::uint32_t stream_id, OwnedBytes bytes);
    void process_exec_input(std::uint32_t stream_id);
    void close_exec_input(std::uint32_t stream_id);
    void cancel_exec_input(std::uint32_t stream_id);
    void fail_exec_input(std::uint32_t stream_id, const RpcFailure& error);
    void dispatch_exec(std::uint32_t stream_id, remote_exec::wire::ExecOpen start);
    void dispatch_exec_control(
        std::uint32_t stream_id,
        remote_exec::contract::MessageKind kind,
        const OwnedBytes& body
    );
    void dispatch_transfer_export(std::uint32_t stream_id, const OwnedBytes& body);
    void dispatch_transfer_import(std::uint32_t stream_id, const OwnedBytes& body);
    void handle_transfer_data(std::uint32_t stream_id, OwnedBytes data, bool export_role);
    void pump_export(std::uint32_t stream_id);
    void pump_import(std::uint32_t stream_id);
    void drop_transfer(std::uint32_t stream_id);
    void send_error(
        std::uint32_t stream_id,
        remote_exec::contract::RpcErrorCode code,
        const std::string& message
    );
    void send_wire_error(std::uint32_t stream_id, const remote_exec::wire::ErrorReply& error);
    void send_wire_error(std::uint32_t stream_id, const RpcFailure& error);
    void send_stream(
        std::uint32_t stream_id,
        mux_session_detail::EncodedMessage message,
        bool finish
    );
    bool flush_replies(std::uint32_t stream_id);
    void read_reply(std::uint32_t stream_id);
    void cancel_replies(std::uint32_t stream_id);
    void request_close();
    mux_session_detail::EncodedMessage welcome_message() const;

    Options options_;
    bool closed_;
    bool handshake_stream_seen_;
    enum class Handshake : std::uint8_t { Hello, Activate, Active };
    Handshake handshake_;
    std::uint16_t protocol_minor_;
    std::string candidate_id_;
    std::uint32_t handshake_stream_id_;
    std::shared_ptr<remote_exec::mux::ReceiveInput> handshake_input_;
    std::string broker_id_;
    std::map<std::uint32_t, StreamState> streams_;
    // An egress queue, independent of whether the producer has retired its
    // request handler or transferred the stream to exec output.
    struct Reply {
        Reply()
            : request_started_at_ms(0U), source_started_at_ms(0U), source_read_count(0U),
              source_send_attempt(0U) {}

        std::deque<PendingSend> pending;
        std::shared_ptr<MuxRpc::Result::Producer> source;
        std::shared_ptr<RpcResponseRead> read;
        std::uint64_t request_started_at_ms;
        std::uint64_t source_started_at_ms;
        std::uint64_t source_read_count;
        std::uint64_t source_send_attempt;
    };
    std::map<std::uint32_t, Reply> replies_;
    std::map<std::uint32_t, EventLoop::Timer> rpc_timers_;
    struct StreamIdle {
        std::uint64_t deadline;
        bool response;
    };
    std::map<std::uint32_t, StreamIdle> stream_idle_;
    std::map<std::uint32_t, std::shared_ptr<ExecAttachState>> exec_attaches_;
#ifdef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
    std::map<std::uint32_t, std::shared_ptr<TranscriptSinkState>> transcript_sinks_;
#endif
    std::map<std::uint32_t, std::shared_ptr<TransferExportState>> transfer_exports_;
    std::map<std::uint32_t, std::shared_ptr<TransferImportState>> transfer_imports_;
    std::shared_ptr<MuxForwardManager> forward_;
};

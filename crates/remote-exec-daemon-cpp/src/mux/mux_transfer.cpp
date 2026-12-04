#include "mux/mux_session.h"
#include <mutex>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "core/blocking_pool.h"
#include "core/event_loop.h"
#include "core/logging.h"
#include "mux/envelope.h"
#include "mux/error_reply.h"
#include "mux/mux_session_io.h"
#include "rpc/error_context.h"
#include "rpc/mux_rpc.h"
#include "rpc/rpc_failures.h"
#include "transfer/transfer_stream.h"

using namespace mux_session_detail;

namespace {

template <remote_exec::contract::MessageKind Kind>
typename remote_exec::contract::MessageTraits<Kind>::Payload decode_body(
    const OwnedBytes& body,
    std::uint16_t minor
) {
    typename remote_exec::contract::MessageTraits<Kind>::Payload value;
    std::string error;
    if (!decode_message<Kind>(body, &value, minor, &error))
        throw TransferFailure(
            TransferRpcCode::BadRequest,
            std::string("invalid ") + remote_exec::contract::message_kind_name(Kind)
                + " body: " + error
        );
    return value;
}

RpcFailure error_value(TransferRpcCode code, const std::string& message) {
    RpcFailure error(transfer_error_code(code));
    error.message = utf8_text::diagnostic(message);
    return error;
}

void set_destination_result(RpcFailure& error, const remote_exec::wire::TransferComplete& partial) {
    error.transfer_result.has = true;
    error.transfer_result.value.outcome = remote_exec::wire::TransferOutcome::snapshot(partial);
}

void set_destination_result(
    remote_exec::wire::ErrorReply& error,
    const remote_exec::wire::TransferComplete& partial
) {
    error.transfer_result.has = true;
    error.transfer_result.value.outcome = remote_exec::wire::TransferOutcome::snapshot(partial);
}

using TransferFrame = PendingSend;
TransferFrame frame(EncodedMessage message, std::uint16_t minor, bool terminal) {
    return {message.take_envelope(minor), terminal};
}
struct TransferResult {
    enum class Kind : std::uint8_t {
        Progress,
        Ready,
        Accepted,
        Output,
        Terminal,
        Failed,
        PeerError
    };
    Kind kind = Kind::Progress;
    std::unique_ptr<TransferFrame> output;
};
class TransferBackend;
struct TransferWork {
    enum class Phase : std::uint8_t { WaitingPool, Accepted, Complete };
    Phase phase = Phase::WaitingPool;
    std::function<void(TransferBackend&, TransferResult&)> run;
    std::function<
        void(const std::shared_ptr<TransferWork>&, const std::shared_ptr<TransferResult>&)>
        done;
};

// This independent lane owns every file, traversal and pending filesystem
// operation. MuxSession owns only its subscription to lightweight results.
class TransferBackend : public std::enable_shared_from_this<TransferBackend> {
public:
    TransferBackend(
        BlockingPool* value,
        EventLoop* owner,
        const std::shared_ptr<MuxConnectionLease>& identity,
        bool receiving,
        std::uint16_t protocol_minor,
        std::uint32_t stream_id
    )
        : pool(value), loop(owner), lease(identity), importing(receiving),
          protocol_minor(protocol_minor), stream_id(stream_id),
          stop(new transfer_stream::StopSignal([identity]() {
              return !identity || !identity->available();
          })) {}

    void submit(const std::shared_ptr<TransferWork>& work) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (active || stop->stopped())
                return;
            active = work;
        }
        dispatch(work);
    }
    bool working() const {
        std::lock_guard<std::mutex> lock(mutex);
        return bool(active);
    }
    bool consume(const std::shared_ptr<TransferWork>& work) {
        std::lock_guard<std::mutex> lock(mutex);
        if (active != work || work->phase != TransferWork::Phase::Complete)
            return false;
        active.reset();
        return true;
    }
    void cancel() {
        stop->cancel();
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (active && active->phase == TransferWork::Phase::Accepted)
                return; // Its worker owns cleanup, even if its loop result disappears.
            active.reset();
        }
        finalizer();
    }

    BlockingPool* pool;
    EventLoop* loop;
    const std::shared_ptr<MuxConnectionLease> lease;
    const bool importing;
    const std::uint16_t protocol_minor;
    const std::uint32_t stream_id;
    const std::shared_ptr<transfer_stream::StopSignal> stop;
    // The following fields are touched only by an accepted worker/finalizer.
    transfer_stream::PreparedExport prepared;
    std::unique_ptr<transfer_stream::ExportStream> exporter;
    std::unique_ptr<transfer_stream::ImportWriter> writer;

private:
    void cleanup() {
        if (writer) {
            try {
                (void)writer->abort();
            } catch (const std::exception& error) {
                REMOTE_EXEC_CPP_LOG(
                    LOG_WARN,
                    "transfer",
                    std::string("transfer abort failed: ")
                        + exception_message(std::current_exception())
                );
            } catch (...) {
                REMOTE_EXEC_CPP_LOG(
                    LOG_WARN,
                    "transfer",
                    "transfer abort failed: " + exception_message(std::current_exception())
                );
            }
            writer.reset();
        }
        exporter.reset();
        prepared = transfer_stream::PreparedExport();
    }
    void finalizer() {
        const auto self = shared_from_this();
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (cleanup_work)
                return;
            cleanup_work = std::make_shared<TransferWork>();
        }
        if (!pool->post_cleanup([self]() { self->cleanup(); })) {
            // post_cleanup closes only after every worker has exited. The
            // runtime stops/joins owner loops before that shutdown boundary.
            cleanup();
        }
    }
    void dispatch(const std::shared_ptr<TransferWork>& work) {
        const auto self = shared_from_this();
        bool retry = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (active != work || work->phase != TransferWork::Phase::WaitingPool)
                return;
            if (!pool->accepting() || stop->stopped()) {
                active.reset();
            } else {
                work->phase = TransferWork::Phase::Accepted;
                if (pool->post([self, work]() { self->execute(work); }))
                    return;
                work->phase = TransferWork::Phase::WaitingPool;
                retry = true;
            }
        }
        if (!retry) {
            stop->cancel();
            finalizer();
            return;
        }
        const std::weak_ptr<TransferBackend> waiting = self;
        const std::weak_ptr<TransferWork> pending = work;
        pool->when_available([waiting, pending]() {
            const auto owner = waiting.lock();
            const auto work = pending.lock();
            if (owner && work)
                owner->dispatch(work);
        });
    }
    void execute(const std::shared_ptr<TransferWork>& work) {
        const auto result = std::make_shared<TransferResult>();
        try {
            if (stop->stopped())
                throw TransferFailure(TransferRpcCode::TransferFailed, "transfer cancelled");
            work->run(*this, *result);
        } catch (...) {
            const auto failure = std::current_exception();
            result->kind = TransferResult::Kind::Failed;
            result->output.reset();
            try {
                failed(*result, rpc_failure(failure));
            } catch (...) {
                // Even the reduced error may be impossible to construct (for
                // example under allocation failure). Complete physical cleanup
                // and hand back Failed without output so the loop resets only
                // this stream instead of leaving an Accepted worker stranded.
                result->output.reset();
                REMOTE_EXEC_CPP_LOG(
                    LOG_ERROR,
                    "transfer",
                    LogMessageBuilder("unable to construct transfer failure reply")
                        .field("stream", stream_id)
                        .quoted_field("operation_error", exception_message(failure))
                        .quoted_field("reply_error", exception_message(std::current_exception()))
                        .str()
                );
            }
        }
        // Publish completion only after the actual backend is gone on terminal
        // or cancelled work. No owner-loop callback is needed for this cleanup.
        const bool terminal = result->kind == TransferResult::Kind::Terminal
                              || result->kind == TransferResult::Kind::Failed
                              || result->kind == TransferResult::Kind::PeerError;
        bool must_clean = terminal || stop->stopped();
        if (must_clean)
            cleanup();
        {
            std::lock_guard<std::mutex> lock(mutex);
            // If cancellation raced the last stop check, leave this work
            // Accepted until the worker performs the required final cleanup.
            must_clean = !must_clean && stop->stopped();
            if (!must_clean)
                work->phase = TransferWork::Phase::Complete;
        }
        if (must_clean) {
            cleanup();
            std::lock_guard<std::mutex> lock(mutex);
            work->phase = TransferWork::Phase::Complete;
        }
        work->run = {};
        const auto done = work->done;
        loop->post([work, result, done]() { done(work, result); });
    }
    void failed(TransferResult& result, RpcFailure error) {
        if (importing) {
            if (writer) {
                try {
                    set_destination_result(error, writer->abort());
                } catch (...) {
                    REMOTE_EXEC_CPP_LOG(
                        LOG_WARN,
                        "transfer",
                        std::string("partial summary failed: ")
                            + exception_message(std::current_exception())
                    );
                    error.transfer_result.has = true;
                    error.transfer_result.value.outcome =
                        remote_exec::wire::TransferOutcome::unconfirmed({});
                }
            } else {
                remote_exec::wire::TransferComplete partial;
                partial.destination_state = remote_exec::wire::DestinationState::Unchanged;
                set_destination_result(error, partial);
            }
        }
        error.operation.has = true;
        error.operation.value = importing ? "transfer_import" : "transfer_export";
        report_rpc_failure("transfer", stream_id, error);
        result.kind = TransferResult::Kind::Failed;
        result.output.reset(new TransferFrame(frame(
            encode_error_response(std::move(error), protocol_minor, stream_id),
            protocol_minor,
            true
        )));
    }
    mutable std::mutex mutex;
    std::shared_ptr<TransferWork> active;
    std::shared_ptr<TransferWork> cleanup_work;
};

} // namespace

struct TransferExportState {
    enum class Phase : std::uint8_t { AwaitAccept, Streaming };
    std::uint32_t stream_id;
    Phase phase = Phase::AwaitAccept;
    std::shared_ptr<TransferBackend> backend;
    std::shared_ptr<remote_exec::mux::ReceiveInput> input;
    std::deque<PendingSend> pending;
};
struct TransferImportState {
    std::uint32_t stream_id;
    std::shared_ptr<TransferBackend> backend;
    std::shared_ptr<remote_exec::mux::ReceiveInput> input;
    std::deque<PendingSend> pending;
};

void MuxSession::dispatch_transfer_export(std::uint32_t stream_id, const OwnedBytes& body) {
    if (!options_.pool || !options_.loop || !options_.mux_rpc || !options_.config
        || !options_.metadata) {
        send_error(
            stream_id,
            remote_exec::contract::RpcErrorCode::DaemonUnavailable,
            "mux transfer runtime is unavailable"
        );
        streams_.erase(stream_id);
        return;
    }
    remote_exec::wire::ExportOpen open;
    try {
        open = decode_body<remote_exec::contract::MessageKind::ExportOpen>(body, protocol_minor_);
    } catch (const std::exception& error) {
        send_error(
            stream_id,
            remote_exec::contract::RpcErrorCode::BadRequest,
            exception_message(std::current_exception())
        );
        streams_.erase(stream_id);
        return;
    }
    const auto state = std::make_shared<TransferExportState>();
    state->stream_id = stream_id;
    state->input = std::move(streams_[stream_id].input);
    state->backend = std::make_shared<TransferBackend>(
        options_.pool,
        options_.loop,
        options_.connection_lease,
        false,
        protocol_minor_,
        stream_id
    );
    transfer_exports_[stream_id] = state;
    streams_.erase(stream_id);
    const auto backend = state->backend;
    const auto config = *options_.config;
    const auto paths = options_.mux_rpc->paths();
    const auto endpoint = (config.daemon_id.empty() ? config.target : config.daemon_id) + "/"
                          + options_.metadata->daemon_instance_id;
    const auto work = std::make_shared<TransferWork>();
    work->run = [config, paths, endpoint, open](TransferBackend& backend, TransferResult& result) {
        backend.prepared =
            transfer_stream::prepare_export(config, paths, endpoint, open, backend.stop);
        remote_exec::wire::Roots roots;
        roots.source_endpoint_id = backend.prepared.source_endpoint_id;
        roots.roots = backend.prepared.roots;
        roots.compression = remote_exec::wire::TransferCompression::None;
        result.kind = TransferResult::Kind::Ready;
        result.output.reset(new TransferFrame(frame(
            encode_message<remote_exec::contract::MessageKind::Roots>(
                roots,
                backend.protocol_minor
            ),
            backend.protocol_minor,
            false
        )));
    };
    const std::weak_ptr<MuxSession> weak = shared_from_this();
    const std::weak_ptr<TransferExportState> weak_state = state;
    work->done = [weak, weak_state, stream_id](
                     const std::shared_ptr<TransferWork>& work,
                     const std::shared_ptr<TransferResult>& result
                 ) {
        const auto owner = weak.lock();
        const auto state = weak_state.lock();
        if (!owner || !state || !state->backend->consume(work))
            return;
        if (result->kind == TransferResult::Kind::Failed && !result->output) {
            owner->drop_transfer(stream_id);
            if (owner->options_.reset)
                owner->options_.reset(stream_id);
            return;
        }
        if (result->output)
            state->pending.push_back(std::move(*result->output));
        owner->pump_export(stream_id);
    };
    backend->submit(work);
}

void MuxSession::dispatch_transfer_import(std::uint32_t stream_id, const OwnedBytes& body) {
    if (!options_.pool || !options_.loop || !options_.mux_rpc || !options_.config) {
        auto error = rpc_failure(
            remote_exec::contract::RpcErrorCode::DaemonUnavailable,
            "mux transfer runtime is unavailable"
        );
        remote_exec::wire::TransferComplete partial;
        partial.destination_state = remote_exec::wire::DestinationState::Unchanged;
        set_destination_result(error, partial);
        send_wire_error(stream_id, error);
        streams_.erase(stream_id);
        return;
    }
    remote_exec::wire::ImportOpen open;
    try {
        open = decode_body<remote_exec::contract::MessageKind::ImportOpen>(body, protocol_minor_);
    } catch (const std::exception&) {
        auto error =
            error_value(TransferRpcCode::BadRequest, exception_message(std::current_exception()));
        remote_exec::wire::TransferComplete partial;
        partial.destination_state = remote_exec::wire::DestinationState::Unchanged;
        set_destination_result(error, partial);
        send_wire_error(stream_id, error);
        streams_.erase(stream_id);
        return;
    }
    const auto state = std::make_shared<TransferImportState>();
    state->stream_id = stream_id;
    state->input = std::move(streams_[stream_id].input);
    state->backend = std::make_shared<TransferBackend>(
        options_.pool,
        options_.loop,
        options_.connection_lease,
        true,
        protocol_minor_,
        stream_id
    );
    transfer_imports_[stream_id] = state;
    streams_.erase(stream_id);
    const auto config = *options_.config;
    const auto paths = options_.mux_rpc->paths();
    const auto endpoint = options_.metadata
                              ? (config.daemon_id.empty() ? config.target : config.daemon_id) + "/"
                                    + options_.metadata->daemon_instance_id
                              : std::string();
    const auto work = std::make_shared<TransferWork>();
    work->run = [config, paths, endpoint, open](TransferBackend& backend, TransferResult& result) {
        const auto plan =
            transfer_stream::prepare_import(config, paths, open, backend.stop, endpoint);
        backend.writer.reset(new transfer_stream::ImportWriter(plan));
        result.kind = TransferResult::Kind::Ready;
        result.output.reset(new TransferFrame(frame(
            encode_message<remote_exec::contract::MessageKind::TransferAccept>(
                plan.accept,
                backend.protocol_minor
            ),
            backend.protocol_minor,
            false
        )));
    };
    const std::weak_ptr<MuxSession> weak = shared_from_this();
    const std::weak_ptr<TransferImportState> weak_state = state;
    work->done = [weak, weak_state, stream_id](
                     const std::shared_ptr<TransferWork>& work,
                     const std::shared_ptr<TransferResult>& result
                 ) {
        const auto owner = weak.lock();
        const auto state = weak_state.lock();
        if (!owner || !state || !state->backend->consume(work))
            return;
        if (result->kind == TransferResult::Kind::Failed && !result->output) {
            owner->drop_transfer(stream_id);
            if (owner->options_.reset)
                owner->options_.reset(stream_id);
            return;
        }
        if (result->output)
            state->pending.push_back(std::move(*result->output));
        owner->pump_import(stream_id);
    };
    state->backend->submit(work);
}

void MuxSession::handle_transfer_data(std::uint32_t id, OwnedBytes data, bool exporting) {
    std::shared_ptr<remote_exec::mux::ReceiveInput> input;
    if (exporting) {
        const auto found = transfer_exports_.find(id);
        if (found != transfer_exports_.end())
            input = found->second->input;
    } else {
        const auto found = transfer_imports_.find(id);
        if (found != transfer_imports_.end())
            input = found->second->input;
    }
    if (!input)
        return;
    const auto queued_bytes = input->size();
    const auto received_bytes = data.size();
    if (!input->append(std::move(data))) {
        REMOTE_EXEC_CPP_LOG(
            LOG_WARN,
            "transfer",
            LogMessageBuilder("transfer input exceeds receive buffer limit")
                .field("stream_id", id)
                .field("queued_bytes", queued_bytes)
                .field("received_bytes", received_bytes)
                .str()
        );
        drop_transfer(id);
        if (options_.reset)
            options_.reset(id);
        return;
    }
    // One loop notification coalesces already received yamux DATA events. It
    // never waits for a target size or for another network read.
    const std::weak_ptr<MuxSession> weak = shared_from_this();
    options_.loop->post([weak, id, exporting]() {
        if (const auto owner = weak.lock()) {
            if (exporting)
                owner->pump_export(id);
            else
                owner->pump_import(id);
        }
    });
}

void MuxSession::pump_export(std::uint32_t id) {
    const auto found = transfer_exports_.find(id);
    if (found == transfer_exports_.end())
        return;
    const auto state = found->second;
    if (state->backend->stop->stopped()) {
        drop_transfer(id);
        return;
    }
    const auto sent = drain_pending(state->pending, [&](OwnedBytes& bytes, bool finish) {
        return options_.send(id, bytes, finish);
    });
    if (sent == PendingDrain::Backpressured)
        return;
    if (sent == PendingDrain::Closed || sent == PendingDrain::TerminalAccepted) {
        drop_transfer(id);
        return;
    }
    if (state->backend->working())
        return;
    if (!state->input->empty()) {
        process_transfer_export_input(id);
        return;
    }
    if (state->phase == TransferExportState::Phase::AwaitAccept) {
        if (state->input->peer_fin()) {
            send_error(
                id,
                remote_exec::contract::RpcErrorCode::BadRequest,
                "transfer export stream closed during acceptance"
            );
            drop_transfer(id);
        }
        return;
    }
    const auto queued = options_.queued_bytes ? options_.queued_bytes(id) : 0U;
    if (!source_can_advance(state->pending.empty(), state->backend->working(), queued))
        return;
    const auto work = std::make_shared<TransferWork>();
    work->run = [](TransferBackend& backend, TransferResult& result) {
        transfer_stream::ExportStep step;
        std::string error;
        if (!backend.exporter->next(&step, &error)) {
            if (error.empty())
                throw TransferFailure(
                    TransferRpcCode::Internal,
                    "transfer source ended without completion"
                );
            throw TransferFailure(TransferRpcCode::TransferFailed, error);
        }
        result.kind = TransferResult::Kind::Output;
        switch (step.kind) {
        case transfer_stream::ExportStep::RootStart:
            result.output.reset(new TransferFrame(frame(
                encode_message<remote_exec::contract::MessageKind::RootStart>(
                    step.root_start,
                    backend.protocol_minor
                ),
                backend.protocol_minor,
                false
            )));
            break;
        case transfer_stream::ExportStep::EntryStart:
            result.output.reset(new TransferFrame(frame(
                encode_message<remote_exec::contract::MessageKind::EntryStart>(
                    step.entry_start,
                    backend.protocol_minor
                ),
                backend.protocol_minor,
                false
            )));
            break;
        case transfer_stream::ExportStep::Data:
            result.output.reset(new TransferFrame(
                frame(EncodedMessage::raw_data(std::move(step.data)), backend.protocol_minor, false)
            ));
            break;
        case transfer_stream::ExportStep::EntryEnd:
            result.output.reset(new TransferFrame(frame(
                encode_message<remote_exec::contract::MessageKind::EntryEnd>(
                    remote_exec::wire::EntryEnd(),
                    backend.protocol_minor
                ),
                backend.protocol_minor,
                false
            )));
            break;
        case transfer_stream::ExportStep::Complete:
            result.kind = TransferResult::Kind::Terminal;
            result.output.reset(new TransferFrame(frame(
                encode_message<remote_exec::contract::MessageKind::TransferComplete>(
                    step.complete,
                    backend.protocol_minor
                ),
                backend.protocol_minor,
                true
            )));
            break;
        }
    };
    const std::weak_ptr<MuxSession> weak = shared_from_this();
    const std::weak_ptr<TransferExportState> weak_state = state;
    work->done = [weak, weak_state, id](
                     const std::shared_ptr<TransferWork>& work,
                     const std::shared_ptr<TransferResult>& result
                 ) {
        const auto owner = weak.lock();
        const auto state = weak_state.lock();
        if (!owner || !state || !state->backend->consume(work))
            return;
        if (result->kind == TransferResult::Kind::Failed && !result->output) {
            owner->drop_transfer(id);
            if (owner->options_.reset)
                owner->options_.reset(id);
            return;
        }
        if (result->output)
            state->pending.push_back(std::move(*result->output));
        owner->pump_export(id);
    };
    state->backend->submit(work);
}

void MuxSession::process_transfer_export_input(std::uint32_t id) {
    const auto found = transfer_exports_.find(id);
    if (found == transfer_exports_.end())
        return;
    const auto state = found->second;
    const auto batch = std::make_shared<std::vector<remote_exec::mux::Envelope>>();
    std::size_t input_bytes = 0U;
    remote_exec::mux::EnvelopeStatus status = remote_exec::mux::EnvelopeStatus::Ok;
    while (batch->size() < 32U) {
        remote_exec::mux::Envelope message;
        status = state->input->next(protocol_minor_, &message);
        if (status != remote_exec::mux::EnvelopeStatus::Ok)
            break;
        input_bytes += message.wire_bytes;
        batch->push_back(std::move(message));
    }
    const bool eof = state->input->peer_fin();
    if (batch->empty() && status == remote_exec::mux::EnvelopeStatus::Truncated && !eof)
        return;
    const bool malformed = status == remote_exec::mux::EnvelopeStatus::Invalid;
    const bool incomplete = eof && !state->input->empty();
    const bool awaiting = state->phase == TransferExportState::Phase::AwaitAccept;
    const auto work = std::make_shared<TransferWork>();
    work->run =
        [batch, awaiting, malformed, incomplete](TransferBackend& backend, TransferResult& result) {
            bool needs_accept = awaiting;
            for (const auto& message : *batch) {
                if (backend.stop->stopped())
                    throw TransferFailure(TransferRpcCode::TransferFailed, "transfer cancelled");
                const auto kind = message.kind;
                const auto& body = message.body;
                if (kind == remote_exec::contract::MessageKind::Error) {
                    (void)decode_body<remote_exec::contract::MessageKind::Error>(
                        body,
                        backend.protocol_minor
                    );
                    result.kind = TransferResult::Kind::PeerError;
                    return;
                }
                if (kind != remote_exec::contract::MessageKind::TransferAccept || !needs_accept)
                    throw TransferFailure(
                        TransferRpcCode::BadRequest,
                        "unexpected transfer export message"
                    );
                const auto accept = decode_body<remote_exec::contract::MessageKind::TransferAccept>(
                    body,
                    backend.protocol_minor
                );
                if (accept.compression != remote_exec::wire::TransferCompression::None)
                    throw TransferFailure(
                        TransferRpcCode::CompressionUnsupported,
                        "this daemon does not support transfer compression"
                    );
                backend.exporter.reset(
                    new transfer_stream::ExportStream(backend.prepared, accept.root_plan, {})
                );
                needs_accept = false;
                result.kind = TransferResult::Kind::Accepted;
            }
            if (malformed || incomplete)
                throw TransferFailure(
                    TransferRpcCode::BadRequest,
                    "invalid or truncated transfer envelope"
                );
        };
    const std::weak_ptr<MuxSession> weak = shared_from_this();
    const std::weak_ptr<TransferExportState> weak_state = state;
    work->done = [weak, weak_state, id, input_bytes](
                     const std::shared_ptr<TransferWork>& work,
                     const std::shared_ptr<TransferResult>& result
                 ) {
        const auto owner = weak.lock();
        const auto state = weak_state.lock();
        if (!owner || !state || !state->backend->consume(work))
            return;
        if (result->kind == TransferResult::Kind::Failed && !result->output) {
            owner->drop_transfer(id);
            if (owner->options_.reset)
                owner->options_.reset(id);
            return;
        }
        state->input->complete(input_bytes);
        if (result->kind == TransferResult::Kind::PeerError) {
            owner->drop_transfer(id);
            return;
        }
        if (result->kind == TransferResult::Kind::Accepted)
            state->phase = TransferExportState::Phase::Streaming;
        if (result->output)
            state->pending.push_back(std::move(*result->output));
        owner->pump_export(id);
    };
    state->backend->submit(work);
}

void MuxSession::pump_import(std::uint32_t id) {
    const auto found = transfer_imports_.find(id);
    if (found == transfer_imports_.end())
        return;
    const auto state = found->second;
    if (state->backend->stop->stopped()) {
        drop_transfer(id);
        return;
    }
    const auto sent = drain_pending(state->pending, [&](OwnedBytes& bytes, bool finish) {
        return options_.send(id, bytes, finish);
    });
    if (sent == PendingDrain::Backpressured)
        return;
    if (sent == PendingDrain::Closed || sent == PendingDrain::TerminalAccepted) {
        drop_transfer(id);
        return;
    }
    if (!state->backend->working() && (!state->input->empty() || state->input->peer_fin()))
        process_transfer_import_input(id);
}
void MuxSession::process_transfer_import_input(std::uint32_t id) {
    const auto found = transfer_imports_.find(id);
    if (found == transfer_imports_.end())
        return;
    const auto state = found->second;
    const auto batch = std::make_shared<std::vector<remote_exec::mux::EnvelopePiece>>();
    std::size_t input_bytes = 0U;
    std::size_t data_bytes = 0U;
    remote_exec::mux::EnvelopeStatus status = remote_exec::mux::EnvelopeStatus::Ok;
    while (batch->size() < 32U && data_bytes < 256U * 1024U) {
        remote_exec::mux::EnvelopePiece message;
        status = state->input->next_data(protocol_minor_, 256U * 1024U - data_bytes, &message);
        if (status != remote_exec::mux::EnvelopeStatus::Ok)
            break;
        input_bytes += message.wire_bytes;
        data_bytes += message.body.size();
        batch->push_back(std::move(message));
    }
    const bool eof = state->input->peer_fin();
    if (batch->empty() && status == remote_exec::mux::EnvelopeStatus::Truncated && !eof)
        return;
    const bool malformed = status == remote_exec::mux::EnvelopeStatus::Invalid;
    const bool trailing = !state->input->empty();
    const bool incomplete = eof && status == remote_exec::mux::EnvelopeStatus::Truncated;
    const auto work = std::make_shared<TransferWork>();
    work->run =
        [batch, malformed, incomplete, trailing](TransferBackend& backend, TransferResult& result) {
            for (std::size_t index = 0U; index < batch->size(); ++index) {
                if (backend.stop->stopped())
                    throw TransferFailure(TransferRpcCode::TransferFailed, "transfer cancelled");
                const auto& message = (*batch)[index];
                const auto kind = message.kind;
                const auto& body = message.body;
                if (kind == remote_exec::contract::MessageKind::RootStart) {
                    const auto root = decode_body<remote_exec::contract::MessageKind::RootStart>(
                        body,
                        backend.protocol_minor
                    );
                    backend.writer->begin_root(root.root_index, root.name);
                } else if (kind == remote_exec::contract::MessageKind::EntryStart)
                    backend.writer->begin_entry(
                        decode_body<remote_exec::contract::MessageKind::EntryStart>(
                            body,
                            backend.protocol_minor
                        )
                    );
                else if (kind == remote_exec::contract::MessageKind::RawData) {
                    if (message.first)
                        backend.writer->validate_data_length(message.body_length);
                    backend.writer->data(body);
                } else if (kind == remote_exec::contract::MessageKind::EntryEnd) {
                    (void)decode_body<remote_exec::contract::MessageKind::EntryEnd>(
                        body,
                        backend.protocol_minor
                    );
                    backend.writer->end_entry();
                } else if (kind == remote_exec::contract::MessageKind::TransferComplete) {
                    (void)decode_body<remote_exec::contract::MessageKind::TransferComplete>(
                        body,
                        backend.protocol_minor
                    );
                    if (index + 1U != batch->size() || trailing)
                        throw TransferFailure(
                            TransferRpcCode::BadRequest,
                            "transfer data follows completion"
                        );
                    const auto complete = backend.writer->finish();
                    result.kind = TransferResult::Kind::Terminal;
                    result.output.reset(new TransferFrame(frame(
                        encode_message<remote_exec::contract::MessageKind::TransferComplete>(
                            complete,
                            backend.protocol_minor
                        ),
                        backend.protocol_minor,
                        true
                    )));
                    return;
                } else if (kind == remote_exec::contract::MessageKind::Error) {
                    auto error = decode_body<remote_exec::contract::MessageKind::Error>(
                        body,
                        backend.protocol_minor
                    );
                    error.transfer_result = {};
                    set_destination_result(error, backend.writer->abort());
                    result.kind = TransferResult::Kind::Failed;
                    result.output.reset(new TransferFrame(frame(
                        encode_error_response(
                            std::move(error),
                            backend.protocol_minor,
                            backend.stream_id
                        ),
                        backend.protocol_minor,
                        true
                    )));
                    return;
                } else
                    throw TransferFailure(
                        TransferRpcCode::BadRequest,
                        "unexpected transfer import message"
                    );
            }
            if (malformed || incomplete)
                throw TransferFailure(
                    TransferRpcCode::BadRequest,
                    "transfer import stream ended during a frame or before completion"
                );
        };
    const std::weak_ptr<MuxSession> weak = shared_from_this();
    const std::weak_ptr<TransferImportState> weak_state = state;
    work->done = [weak, weak_state, id, input_bytes](
                     const std::shared_ptr<TransferWork>& work,
                     const std::shared_ptr<TransferResult>& result
                 ) {
        const auto owner = weak.lock();
        const auto state = weak_state.lock();
        if (!owner || !state || !state->backend->consume(work))
            return;
        if (result->kind == TransferResult::Kind::Failed && !result->output) {
            owner->drop_transfer(id);
            if (owner->options_.reset)
                owner->options_.reset(id);
            return;
        }
        state->input->complete(input_bytes);
        if (result->output)
            state->pending.push_back(std::move(*result->output));
        owner->pump_import(id);
    };
    state->backend->submit(work);
}

void MuxSession::drop_transfer(std::uint32_t id) {
    const auto exported = transfer_exports_.find(id);
    if (exported != transfer_exports_.end()) {
        exported->second->backend->cancel();
        transfer_exports_.erase(exported);
    }
    const auto imported = transfer_imports_.find(id);
    if (imported != transfer_imports_.end()) {
        imported->second->backend->cancel();
        transfer_imports_.erase(imported);
    }
}
void MuxSession::close_transfer_input(std::uint32_t id) {
    const auto exported = transfer_exports_.find(id);
    if (exported != transfer_exports_.end()) {
        exported->second->input->finish_input();
        pump_export(id);
    }
    const auto imported = transfer_imports_.find(id);
    if (imported != transfer_imports_.end()) {
        imported->second->input->finish_input();
        pump_import(id);
    }
}
void MuxSession::writable_transfer(std::uint32_t id) {
    if (transfer_exports_.count(id))
        pump_export(id);
    else if (transfer_imports_.count(id))
        pump_import(id);
}

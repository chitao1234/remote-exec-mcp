#include "mux/mux_session.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "core/blocking_pool.h"
#include "core/event_loop.h"
#include "core/id_tlv_extensions_json.h"
#include "core/logging.h"
#include "generated/wire_codecs.h"
#include "generated/wire_tlv.h"
#include "mux/envelope.h"
#include "mux/mux_session_io.h"
#include "rpc/mux_rpc.h"
#include "rpc/rpc_failures.h"
#include "transfer/transfer_stream.h"

using namespace mux_session_detail;

namespace {

template <typename Frame>
Frame decode_body(const std::vector<std::uint8_t>& body, const char* name, std::uint16_t minor) {
    Frame frame;
    std::string error;
    if (!remote_exec::id_tlv::decode(body, &frame, minor, &error))
        throw TransferFailure(
            TransferRpcCode::BadRequest,
            std::string("invalid ") + name + " body: " + error
        );
    return frame;
}

remote_exec::wire::Error error_value(TransferRpcCode code, const std::string& message) {
    remote_exec::wire::Error error;
    error.kind = remote_exec::contract::error_kind_name(transfer_error_kind(code));
    error.code = transfer_error_code_name(code);
    error.message = message;
    return error;
}

void add_partial(
    remote_exec::wire::Error& error,
    const remote_exec::wire::TransferComplete& partial
) {
    const Json partial_json = remote_exec::wire::encode(partial);
    error.details.set("partial", remote_exec::id_tlv::extension_json::from_json(partial_json));
    error.details.set("entries_copied", remote_exec::id_tlv::ExtensionValue::uint(partial.entries));
    error.details.set("files_copied", remote_exec::id_tlv::ExtensionValue::uint(partial.files));
    error.details.set(
        "directories_copied",
        remote_exec::id_tlv::ExtensionValue::uint(partial.directories)
    );
    error.details.set("bytes_copied", remote_exec::id_tlv::ExtensionValue::uint(partial.bytes));
    error.details.set(
        "destination_state",
        remote_exec::id_tlv::extension_json::from_json(partial_json.at("destination_state"))
    );
    error.details.set(
        "committed_paths",
        remote_exec::id_tlv::extension_json::from_json(partial_json.at("committed_roots"))
    );
}

struct TransferFrame {
    remote_exec::contract::MessageKind kind;
    std::vector<std::uint8_t> bytes;
    bool terminal;
};
TransferFrame frame(
    remote_exec::contract::MessageKind kind,
    const std::vector<std::uint8_t>& body,
    std::uint16_t minor,
    bool terminal
) {
    return {kind, encode_protocol_envelope(kind, body, minor), terminal};
}
struct TransferResult {
    enum class Kind { Progress, Ready, Accepted, Output, Terminal, Failed, PeerError };
    Kind kind = Kind::Progress;
    std::vector<std::uint8_t> leftover;
    std::unique_ptr<TransferFrame> output;
};
class TransferBackend;
struct TransferWork {
    enum class Phase { WaitingPool, Accepted, Complete };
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
        std::uint16_t protocol_minor
    )
        : pool(value), loop(owner), lease(identity), importing(receiving), minor(protocol_minor),
          stop(new transfer_stream::StopSignal([identity]() {
              return !identity || !identity->valid.load() || identity->owner->expired.load();
          })) {}

    void submit(const std::shared_ptr<TransferWork>& work) {
        {
            BasicLockGuard lock(mutex);
            if (active || stop->stopped())
                return;
            active = work;
        }
        dispatch(work);
    }
    bool working() const {
        BasicLockGuard lock(mutex);
        return bool(active);
    }
    bool consume(const std::shared_ptr<TransferWork>& work) {
        BasicLockGuard lock(mutex);
        if (active != work || work->phase != TransferWork::Phase::Complete)
            return false;
        active.reset();
        return true;
    }
    void cancel() {
        stop->cancel();
        {
            BasicLockGuard lock(mutex);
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
    const std::uint16_t minor;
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
                log_message(
                    LOG_WARN,
                    "transfer",
                    std::string("transfer abort failed: ") + error.what()
                );
            } catch (...) {
                log_message(LOG_WARN, "transfer", "transfer abort failed");
            }
            writer.reset();
        }
        exporter.reset();
        prepared = transfer_stream::PreparedExport();
    }
    void finalizer() {
        const auto self = shared_from_this();
        {
            BasicLockGuard lock(mutex);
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
            BasicLockGuard lock(mutex);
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
        pool->when_available([self, work]() { self->dispatch(work); });
    }
    void execute(const std::shared_ptr<TransferWork>& work) {
        const auto result = std::make_shared<TransferResult>();
        try {
            if (stop->stopped())
                throw TransferFailure(TransferRpcCode::TransferFailed, "transfer cancelled");
            work->run(*this, *result);
        } catch (const TransferFailure& failure) {
            failed(*result, error_value(failure.code, failure.what()));
        } catch (const SandboxError& failure) {
            auto error = error_value(TransferRpcCode::Internal, failure.what());
            error.kind = "permission_denied";
            error.code = "sandbox_denied";
            failed(*result, error);
        } catch (const std::exception& failure) {
            failed(*result, error_value(TransferRpcCode::Internal, failure.what()));
        } catch (...) {
            failed(*result, error_value(TransferRpcCode::Internal, "transfer worker failed"));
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
            BasicLockGuard lock(mutex);
            // If cancellation raced the last stop check, leave this work
            // Accepted until the worker performs the required final cleanup.
            must_clean = !must_clean && stop->stopped();
            if (!must_clean)
                work->phase = TransferWork::Phase::Complete;
        }
        if (must_clean) {
            cleanup();
            BasicLockGuard lock(mutex);
            work->phase = TransferWork::Phase::Complete;
        }
        const auto done = work->done;
        loop->post([work, result, done]() { done(work, result); });
    }
    void failed(TransferResult& result, remote_exec::wire::Error error) {
        if (importing) {
            remote_exec::wire::TransferComplete partial;
            partial.destination_state = remote_exec::wire::DestinationState::Unchanged;
            if (writer) {
                try {
                    partial = writer->abort();
                } catch (const std::exception& cleanup_error) {
                    log_message(
                        LOG_WARN,
                        "transfer",
                        std::string("partial summary failed: ") + cleanup_error.what()
                    );
                    partial.destination_state = remote_exec::wire::DestinationState::Partial;
                }
            }
            add_partial(error, partial);
        }
        result.kind = TransferResult::Kind::Failed;
        result.output.reset(new TransferFrame(frame(
            remote_exec::contract::MessageKind::Error,
            remote_exec::id_tlv::encode(error, minor),
            minor,
            true
        )));
    }
    mutable BasicMutex mutex;
    std::shared_ptr<TransferWork> active;
    std::shared_ptr<TransferWork> cleanup_work;
};

} // namespace

struct TransferExportState {
    enum class Phase { AwaitAccept, Streaming };
    std::uint32_t stream_id;
    Phase phase = Phase::AwaitAccept;
    std::shared_ptr<TransferBackend> backend;
    std::vector<std::uint8_t> input;
    bool peer_fin = false;
    std::unique_ptr<TransferFrame> pending;
};
struct TransferImportState {
    std::uint32_t stream_id;
    std::shared_ptr<TransferBackend> backend;
    std::vector<std::uint8_t> input;
    bool peer_fin = false;
    std::unique_ptr<TransferFrame> pending;
};

void MuxSession::dispatch_transfer_export(
    std::uint32_t stream_id,
    const std::vector<std::uint8_t>& body
) {
    if (!options_.pool || !options_.loop || !options_.mux_rpc || !options_.config
        || !options_.metadata) {
        send_error(
            stream_id,
            remote_exec::contract::ErrorKind::Unavailable,
            "unavailable",
            "mux transfer runtime is unavailable",
            true
        );
        streams_.erase(stream_id);
        return;
    }
    remote_exec::wire::ExportOpen open;
    try {
        open = decode_body<remote_exec::wire::ExportOpen>(body, "ExportOpen", protocol_minor_);
    } catch (const std::exception& error) {
        send_error(
            stream_id,
            remote_exec::contract::ErrorKind::InvalidInput,
            "bad_request",
            error.what(),
            false
        );
        streams_.erase(stream_id);
        return;
    }
    const auto state = std::make_shared<TransferExportState>();
    state->stream_id = stream_id;
    state->backend = std::make_shared<TransferBackend>(
        options_.pool,
        options_.loop,
        options_.connection_lease,
        false,
        protocol_minor_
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
            remote_exec::contract::MessageKind::Roots,
            remote_exec::id_tlv::encode(roots, backend.minor),
            backend.minor,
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
        state->pending = result->output
                             ? std::unique_ptr<TransferFrame>(new TransferFrame(*result->output))
                             : nullptr;
        owner->pump_export(stream_id);
    };
    backend->submit(work);
}

void MuxSession::dispatch_transfer_import(
    std::uint32_t stream_id,
    const std::vector<std::uint8_t>& body
) {
    if (!options_.pool || !options_.loop || !options_.mux_rpc || !options_.config) {
        auto error = error_value(TransferRpcCode::Internal, "mux transfer runtime is unavailable");
        error.kind = "unavailable";
        error.code = "unavailable";
        error.retryable = true;
        remote_exec::wire::TransferComplete partial;
        partial.destination_state = remote_exec::wire::DestinationState::Unchanged;
        add_partial(error, partial);
        send_wire_error(stream_id, error);
        streams_.erase(stream_id);
        return;
    }
    remote_exec::wire::ImportOpen open;
    try {
        open = decode_body<remote_exec::wire::ImportOpen>(body, "ImportOpen", protocol_minor_);
    } catch (const std::exception& failure) {
        auto error = error_value(TransferRpcCode::BadRequest, failure.what());
        remote_exec::wire::TransferComplete partial;
        partial.destination_state = remote_exec::wire::DestinationState::Unchanged;
        add_partial(error, partial);
        send_wire_error(stream_id, error);
        streams_.erase(stream_id);
        return;
    }
    const auto state = std::make_shared<TransferImportState>();
    state->stream_id = stream_id;
    state->backend = std::make_shared<TransferBackend>(
        options_.pool,
        options_.loop,
        options_.connection_lease,
        true,
        protocol_minor_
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
            remote_exec::contract::MessageKind::TransferAccept,
            remote_exec::id_tlv::encode(plan.accept, backend.minor),
            backend.minor,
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
        state->pending = result->output
                             ? std::unique_ptr<TransferFrame>(new TransferFrame(*result->output))
                             : nullptr;
        owner->pump_import(stream_id);
    };
    state->backend->submit(work);
}

void MuxSession::handle_transfer_data(
    std::uint32_t id,
    const std::vector<std::uint8_t>& data,
    bool exporting
) {
    std::vector<std::uint8_t>* input = nullptr;
    if (exporting) {
        const auto found = transfer_exports_.find(id);
        if (found != transfer_exports_.end())
            input = &found->second->input;
    } else {
        const auto found = transfer_imports_.find(id);
        if (found != transfer_imports_.end())
            input = &found->second->input;
    }
    if (!input)
        return;
    if (input->size() > MAX_STREAM_INPUT_BYTES
        || data.size() > MAX_STREAM_INPUT_BYTES - input->size()) {
        drop_transfer(id);
        if (options_.reset)
            options_.reset(id);
        return;
    }
    input->insert(input->end(), data.begin(), data.end());
    if (exporting)
        pump_export(id);
    else
        pump_import(id);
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
    if (state->pending) {
        const auto sent = options_.send(id, state->pending->bytes, state->pending->terminal);
        if (sent == MuxSendResult::Backpressured)
            return;
        if (sent == MuxSendResult::Closed || state->pending->terminal) {
            drop_transfer(id);
            return;
        }
        state->pending.reset();
    }
    if (state->backend->working())
        return;
    if (!state->input.empty()) {
        process_transfer_export_input(id);
        return;
    }
    if (state->phase == TransferExportState::Phase::AwaitAccept) {
        if (state->peer_fin) {
            send_error(
                id,
                remote_exec::contract::ErrorKind::InvalidInput,
                "bad_request",
                "transfer export stream closed during acceptance",
                false
            );
            drop_transfer(id);
        }
        return;
    }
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
                remote_exec::contract::MessageKind::RootStart,
                remote_exec::id_tlv::encode(step.root_start, backend.minor),
                backend.minor,
                false
            )));
            break;
        case transfer_stream::ExportStep::EntryStart:
            result.output.reset(new TransferFrame(frame(
                remote_exec::contract::MessageKind::EntryStart,
                remote_exec::id_tlv::encode(step.entry_start, backend.minor),
                backend.minor,
                false
            )));
            break;
        case transfer_stream::ExportStep::Data:
            result.output.reset(new TransferFrame{
                remote_exec::contract::MessageKind::RawData,
                encode_protocol_envelope(
                    remote_exec::contract::MessageKind::RawData,
                    step.data,
                    backend.minor
                ),
                false
            });
            break;
        case transfer_stream::ExportStep::EntryEnd:
            result.output.reset(new TransferFrame(frame(
                remote_exec::contract::MessageKind::EntryEnd,
                remote_exec::id_tlv::encode(remote_exec::wire::EntryEnd(), backend.minor),
                backend.minor,
                false
            )));
            break;
        case transfer_stream::ExportStep::Complete:
            result.kind = TransferResult::Kind::Terminal;
            result.output.reset(new TransferFrame(frame(
                remote_exec::contract::MessageKind::TransferComplete,
                remote_exec::id_tlv::encode(step.complete, backend.minor),
                backend.minor,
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
        state->pending = result->output
                             ? std::unique_ptr<TransferFrame>(new TransferFrame(*result->output))
                             : nullptr;
        owner->pump_export(id);
    };
    state->backend->submit(work);
}

void MuxSession::process_transfer_export_input(std::uint32_t id) {
    const auto found = transfer_exports_.find(id);
    if (found == transfer_exports_.end())
        return;
    const auto state = found->second;
    const auto batch = std::make_shared<std::vector<std::uint8_t>>();
    batch->swap(state->input);
    const bool awaiting = state->phase == TransferExportState::Phase::AwaitAccept;
    const bool eof = state->peer_fin;
    const auto work = std::make_shared<TransferWork>();
    work->run = [batch, awaiting, eof](TransferBackend& backend, TransferResult& result) {
        std::size_t offset = 0U;
        bool needs_accept = awaiting;
        while (offset < batch->size()) {
            if (backend.stop->stopped())
                throw TransferFailure(TransferRpcCode::TransferFailed, "transfer cancelled");
            std::vector<std::uint8_t> remaining(
                batch->begin() + static_cast<std::ptrdiff_t>(offset),
                batch->end()
            );
            remote_exec::contract::MessageKind kind;
            std::vector<std::uint8_t> body;
            std::size_t consumed;
            const auto status =
                decode_protocol_envelope(remaining, backend.minor, &kind, &body, &consumed);
            if (status == remote_exec::mux::EnvelopeStatus::Truncated) {
                if (eof)
                    throw TransferFailure(
                        TransferRpcCode::BadRequest,
                        "transfer export stream closed during a frame"
                    );
                result.leftover.swap(remaining);
                break;
            }
            if (status != remote_exec::mux::EnvelopeStatus::Ok)
                throw TransferFailure(TransferRpcCode::BadRequest, "invalid transfer envelope");
            offset += consumed;
            if (kind == remote_exec::contract::MessageKind::Error) {
                (void)decode_body<remote_exec::wire::Error>(body, "Error", backend.minor);
                result.kind = TransferResult::Kind::PeerError;
                return;
            }
            if (kind != remote_exec::contract::MessageKind::TransferAccept || !needs_accept)
                throw TransferFailure(
                    TransferRpcCode::BadRequest,
                    "unexpected transfer export message"
                );
            const auto accept = decode_body<remote_exec::wire::TransferAccept>(
                body,
                "TransferAccept",
                backend.minor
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
        if (result->kind == TransferResult::Kind::PeerError) {
            owner->drop_transfer(id);
            return;
        }
        if (result->kind == TransferResult::Kind::Accepted)
            state->phase = TransferExportState::Phase::Streaming;
        state->input.insert(state->input.begin(), result->leftover.begin(), result->leftover.end());
        if (result->output)
            state->pending.reset(new TransferFrame(*result->output));
        // A partial frame waits for new input, never repeatedly requeues itself.
        if (!result->leftover.empty() && state->input.size() == result->leftover.size()
            && !state->peer_fin)
            return;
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
    if (state->pending) {
        const auto sent = options_.send(id, state->pending->bytes, state->pending->terminal);
        if (sent == MuxSendResult::Backpressured)
            return;
        if (sent == MuxSendResult::Closed || state->pending->terminal) {
            drop_transfer(id);
            return;
        }
        state->pending.reset();
    }
    if (!state->backend->working() && (!state->input.empty() || state->peer_fin))
        process_transfer_import_input(id);
}
void MuxSession::process_transfer_import_input(std::uint32_t id) {
    const auto found = transfer_imports_.find(id);
    if (found == transfer_imports_.end())
        return;
    const auto state = found->second;
    const auto batch = std::make_shared<std::vector<std::uint8_t>>();
    batch->swap(state->input);
    const bool eof = state->peer_fin;
    const auto work = std::make_shared<TransferWork>();
    work->run = [batch, eof](TransferBackend& backend, TransferResult& result) {
        std::size_t offset = 0U;
        for (;;) {
            if (backend.stop->stopped())
                throw TransferFailure(TransferRpcCode::TransferFailed, "transfer cancelled");
            std::vector<std::uint8_t> remaining(
                batch->begin() + static_cast<std::ptrdiff_t>(offset),
                batch->end()
            );
            remote_exec::contract::MessageKind kind;
            std::vector<std::uint8_t> body;
            std::size_t consumed;
            const auto status =
                decode_protocol_envelope(remaining, backend.minor, &kind, &body, &consumed);
            if (status == remote_exec::mux::EnvelopeStatus::Truncated) {
                if (eof)
                    throw TransferFailure(
                        TransferRpcCode::BadRequest,
                        "transfer import stream closed before completion"
                    );
                result.leftover.swap(remaining);
                break;
            }
            if (status != remote_exec::mux::EnvelopeStatus::Ok)
                throw TransferFailure(TransferRpcCode::BadRequest, "invalid transfer envelope");
            offset += consumed;
            if (kind == remote_exec::contract::MessageKind::RootStart) {
                const auto root =
                    decode_body<remote_exec::wire::RootStart>(body, "RootStart", backend.minor);
                backend.writer->begin_root(root.root_index, root.name);
            } else if (kind == remote_exec::contract::MessageKind::EntryStart)
                backend.writer->begin_entry(
                    decode_body<remote_exec::wire::EntryStart>(body, "EntryStart", backend.minor)
                );
            else if (kind == remote_exec::contract::MessageKind::RawData)
                backend.writer->data(body);
            else if (kind == remote_exec::contract::MessageKind::EntryEnd) {
                (void)decode_body<remote_exec::wire::EntryEnd>(body, "EntryEnd", backend.minor);
                backend.writer->end_entry();
            } else if (kind == remote_exec::contract::MessageKind::TransferComplete) {
                (void)decode_body<remote_exec::wire::TransferComplete>(
                    body,
                    "TransferComplete",
                    backend.minor
                );
                if (offset != batch->size())
                    throw TransferFailure(
                        TransferRpcCode::BadRequest,
                        "transfer data follows completion"
                    );
                const auto complete = backend.writer->finish();
                result.kind = TransferResult::Kind::Terminal;
                result.output.reset(new TransferFrame(frame(
                    remote_exec::contract::MessageKind::TransferComplete,
                    remote_exec::id_tlv::encode(complete, backend.minor),
                    backend.minor,
                    true
                )));
                break;
            } else if (kind == remote_exec::contract::MessageKind::Error) {
                auto error = decode_body<remote_exec::wire::Error>(body, "Error", backend.minor);
                add_partial(error, backend.writer->abort());
                result.kind = TransferResult::Kind::Failed;
                result.output.reset(new TransferFrame(frame(
                    remote_exec::contract::MessageKind::Error,
                    remote_exec::id_tlv::encode(error, backend.minor),
                    backend.minor,
                    true
                )));
                break;
            } else
                throw TransferFailure(
                    TransferRpcCode::BadRequest,
                    "unexpected transfer import message"
                );
        }
    };
    const std::weak_ptr<MuxSession> weak = shared_from_this();
    const std::weak_ptr<TransferImportState> weak_state = state;
    work->done = [weak, weak_state, id](
                     const std::shared_ptr<TransferWork>& work,
                     const std::shared_ptr<TransferResult>& result
                 ) {
        const auto owner = weak.lock();
        const auto state = weak_state.lock();
        if (!owner || !state || !state->backend->consume(work))
            return;
        state->input.insert(state->input.begin(), result->leftover.begin(), result->leftover.end());
        if (result->output)
            state->pending.reset(new TransferFrame(*result->output));
        if (!result->leftover.empty() && state->input.size() == result->leftover.size()
            && !state->peer_fin)
            return;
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
        exported->second->peer_fin = true;
        pump_export(id);
    }
    const auto imported = transfer_imports_.find(id);
    if (imported != transfer_imports_.end()) {
        imported->second->peer_fin = true;
        pump_import(id);
    }
}
void MuxSession::writable_transfer(std::uint32_t id) {
    if (transfer_exports_.count(id))
        pump_export(id);
    else if (transfer_imports_.count(id))
        pump_import(id);
}

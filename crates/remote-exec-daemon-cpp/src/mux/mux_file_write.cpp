#include "mux/mux_session.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <memory>
#include <string>
#include <utility>

#include "core/blocking_pool.h"
#include "mux/mux_session_io.h"
#include "platform/deadline.h"
#include "platform/platform.h"
#include "policy/file_ops.h"
#include "rpc/file_request_utils.h"
#include "rpc/rpc_failures.h"

using namespace mux_session_detail;

namespace {

struct FileWriteBackend {
    std::unique_ptr<FileWriteStream> writer;
    std::atomic<bool> cancelled{false};
};

std::shared_ptr<FileWriteBackend> make_backend(BlockingPool* pool) {
    return std::shared_ptr<FileWriteBackend>(
        new FileWriteBackend(),
        [pool](FileWriteBackend* source) {
            // Accepted writes retain the backend until their actual worker returns.
            // The last loop reference schedules final descriptor cleanup even when
            // ordinary work capacity is full. False means shutdown is quiescent.
            if (!pool->post_cleanup([source]() { delete source; }))
                delete source;
        }
    );
}

remote_exec::wire::Error write_error(const char* code, const std::string& message) {
    const auto spec = rpc_error_spec(code);
    remote_exec::wire::Error error;
    error.kind = remote_exec::contract::error_kind_name(spec->kind);
    error.code = spec->wire;
    error.retryable = spec->retryable;
    error.message = message;
    return error;
}

struct FileWriteWork {
    enum class Operation { Open, Write, Finish };
    explicit FileWriteWork(Operation operation) : operation(operation) {}
    const Operation operation;
    OwnedBytes bytes;
    std::size_t credit = 0U;
    std::unique_ptr<EncodedMessage> response;
    std::unique_ptr<remote_exec::wire::Error> error;
};

} // namespace

// StreamState is the one owner of the request. Framing and the active worker
// survive individual callbacks; only file/backend state crosses worker calls.
struct FileWriteState {
    remote_exec::wire::FileWriteStart request;
    remote_exec::mux::EnvelopePieceReader input;
    std::shared_ptr<FileWriteBackend> backend;
    std::shared_ptr<FileWriteWork> work;
    std::uint64_t received = 0U;
    std::size_t uncredited = 0U;
    bool peer_fin = false;
};

void MuxSession::dispatch_file_write(
    std::uint32_t stream_id,
    const OwnedBytes& body,
    OwnedBytes remaining,
    std::size_t event_bytes,
    std::size_t start_credit
) {
    const auto state = std::make_shared<FileWriteState>();
    state->uncredited = event_bytes;
    streams_[stream_id].file_write = state;
    std::string error;
    if (!decode_message<remote_exec::contract::MessageKind::FileWriteStart>(
            body,
            &state->request,
            protocol_minor_,
            &error
        )) {
        fail_file_write(stream_id, write_error("bad_request", error));
        return;
    }
    if (!options_.pool || !options_.loop || !options_.mux_rpc || !options_.connection_lease
        || !options_.connection_lease->valid.load()) {
        fail_file_write(stream_id, write_error("unavailable", "file write worker is unavailable"));
        return;
    }
    state->backend = make_backend(options_.pool);
    if (!state->input.append(std::move(remaining))) {
        fail_file_write(stream_id, write_error("bad_request", "file write input is too large"));
        return;
    }
    const auto timeout =
        options_.config ? options_.config->request_timeout_ms : DEFAULT_REQUEST_TIMEOUT_MS;
    const std::weak_ptr<MuxSession> weak = shared_from_this();
    rpc_timers_[stream_id] = options_.loop->add_timer(
        platform::monotonic_deadline_after_ms(timeout),
        [weak, stream_id](EventLoop::TimerKey fired) {
            if (const auto self = weak.lock())
                self->on_rpc_timeout(stream_id, fired);
        }
    );
    state->work = std::make_shared<FileWriteWork>(FileWriteWork::Operation::Open);
    state->work->credit = start_credit;
    run_file_write(stream_id);
}

void MuxSession::append_file_write(std::uint32_t stream_id, OwnedBytes bytes) {
    const auto found = streams_.find(stream_id);
    if (found == streams_.end() || !found->second.file_write)
        return;
    const auto state = found->second.file_write;
    state->uncredited += bytes.size();
    if (!state->input.append(std::move(bytes))) {
        fail_file_write(stream_id, write_error("bad_request", "file write input is too large"));
        return;
    }
    process_incremental_file_write(stream_id);
}

void MuxSession::process_incremental_file_write(std::uint32_t stream_id) {
    const auto found = streams_.find(stream_id);
    if (found == streams_.end() || !found->second.file_write)
        return;
    const auto state = found->second.file_write;
    if (state->work)
        return;
    remote_exec::mux::EnvelopePiece piece;
    const auto status = state->input.next(protocol_minor_, 64U * 1024U, &piece);
    if (status == remote_exec::mux::EnvelopeStatus::Invalid) {
        fail_file_write(stream_id, write_error("bad_request", "invalid file write envelope"));
        return;
    }
    if (status == remote_exec::mux::EnvelopeStatus::Truncated) {
        if (!state->peer_fin)
            return;
        if (state->input.pending() || state->received != state->request.content_bytes) {
            fail_file_write(
                stream_id,
                write_error("bad_request", "file write ended before its declared content")
            );
            return;
        }
        state->work = std::make_shared<FileWriteWork>(FileWriteWork::Operation::Finish);
    } else {
        if (piece.kind != remote_exec::contract::MessageKind::RawData
            || (piece.first
                && piece.body_length > state->request.content_bytes - state->received)) {
            fail_file_write(
                stream_id,
                write_error("bad_request", "file write content exceeds its declared length")
            );
            return;
        }
        state->received += piece.body.size();
        state->work = std::make_shared<FileWriteWork>(FileWriteWork::Operation::Write);
        state->work->bytes = std::move(piece.body);
        state->work->credit = piece.wire_bytes;
    }
    run_file_write(stream_id);
}

void MuxSession::run_file_write(std::uint32_t stream_id) {
    const auto found = streams_.find(stream_id);
    if (found == streams_.end() || !found->second.file_write)
        return;
    const auto state = found->second.file_write;
    const auto work = state->work;
    const auto backend = state->backend;
    const auto request = state->request;
    const auto lease = options_.connection_lease;
    const auto rpc = options_.mux_rpc;
    EventLoop* loop = options_.loop;
    const auto minor = protocol_minor_;
    const std::weak_ptr<MuxSession> weak = shared_from_this();
    const bool posted =
        options_.pool->post([weak, backend, work, request, lease, rpc, loop, minor, stream_id]() {
            if (backend->cancelled.load())
                return;
            if (!lease->valid.load() || lease->owner->expired.load())
                work->error.reset(new remote_exec::wire::Error(
                    write_error("unavailable", "file write connection owner is no longer active")
                ));
            else
                try {
                    switch (work->operation) {
                    case FileWriteWork::Operation::Open:
                        backend->writer = rpc->open_file_write(request);
                        break;
                    case FileWriteWork::Operation::Write:
                        work->bytes.for_each([&](ByteView bytes) {
                            backend->writer->write(
                                reinterpret_cast<const char*>(bytes.data),
                                bytes.size
                            );
                        });
                        break;
                    case FileWriteWork::Operation::Finish: {
                        const auto result = backend->writer->finish();
                        backend->writer.reset();
                        remote_exec::wire::FileWriteResponse response;
                        response.created = result.created;
                        response.line_count = result.line_count;
                        work->response.reset(new EncodedMessage(
                            encode_message<remote_exec::contract::MessageKind::FileWriteResponse>(
                                response,
                                minor
                            )
                        ));
                        break;
                    }
                    }
                } catch (const SandboxError& error) {
                    work->error.reset(
                        new remote_exec::wire::Error(write_error("sandbox_denied", error.what()))
                    );
                } catch (const FileFailure& error) {
                    work->error.reset(new remote_exec::wire::Error(
                        write_error(file_error_code_name(error.code), error.what())
                    ));
                } catch (const std::exception& error) {
                    work->error.reset(
                        new remote_exec::wire::Error(write_error("internal_error", error.what()))
                    );
                } catch (...) {
                    work->error.reset(new remote_exec::wire::Error(
                        write_error("internal_error", "file write worker failed")
                    ));
                }
            work->bytes.clear();
            loop->post([weak, work, stream_id]() {
                const auto self = weak.lock();
                if (!self || self->closed_)
                    return;
                const auto found = self->streams_.find(stream_id);
                if (found == self->streams_.end() || !found->second.file_write
                    || found->second.file_write->work != work)
                    return;
                const auto state = found->second.file_write;
                if (work->error) {
                    self->fail_file_write(stream_id, *work->error);
                    return;
                }
                if (work->credit) {
                    assert(work->credit <= state->uncredited);
                    state->uncredited -= work->credit;
                    if (self->options_.consume)
                        self->options_.consume(stream_id, work->credit);
                }
                state->work.reset();
                if (work->response) {
                    self->cancel_rpc_timer(stream_id);
                    self->send_stream(stream_id, std::move(*work->response), true);
                    self->streams_.erase(stream_id);
                } else
                    self->process_incremental_file_write(stream_id);
            });
        });
    if (!posted) {
        if (!options_.pool->accepting()) {
            fail_file_write(stream_id, write_error("unavailable", "file write worker is stopping"));
            return;
        }
        const std::weak_ptr<FileWriteWork> pending = work;
        options_.pool->when_available([weak, pending, stream_id, loop]() {
            loop->post([weak, pending, stream_id]() {
                const auto self = weak.lock();
                const auto work = pending.lock();
                if (!self || self->closed_ || !work)
                    return;
                const auto found = self->streams_.find(stream_id);
                if (found != self->streams_.end() && found->second.file_write
                    && found->second.file_write->work == work)
                    self->run_file_write(stream_id);
            });
        });
    }
}

void MuxSession::close_file_write(std::uint32_t stream_id) {
    const auto found = streams_.find(stream_id);
    if (found == streams_.end() || !found->second.file_write)
        return;
    found->second.file_write->peer_fin = true;
    process_incremental_file_write(stream_id);
}

void MuxSession::cancel_file_write(std::uint32_t stream_id) {
    const auto found = streams_.find(stream_id);
    if (found != streams_.end() && found->second.file_write) {
        const auto backend = found->second.file_write->backend;
        if (backend)
            backend->cancelled.store(true);
    }
}

void MuxSession::fail_file_write(std::uint32_t stream_id, const remote_exec::wire::Error& error) {
    const auto found = streams_.find(stream_id);
    if (found == streams_.end())
        return;
    cancel_file_write(stream_id);
    cancel_rpc_timer(stream_id);
    if (found->second.file_write && options_.consume)
        options_.consume(stream_id, found->second.file_write->uncredited);
    send_wire_error(stream_id, error);
    streams_.erase(stream_id);
}

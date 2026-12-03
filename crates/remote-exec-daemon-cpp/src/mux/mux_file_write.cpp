#include "mux/mux_session.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>

#include "core/blocking_pool.h"
#include "core/worker_notify.h"
#include "mux/mux_session_io.h"
#include "platform/deadline.h"
#include "platform/platform.h"
#include "policy/file_ops.h"
#include "rpc/error_context.h"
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

RpcFailure write_error(remote_exec::contract::RpcErrorCode code, const std::string& message) {
    RpcFailure error(code);
    error.message = message;
    return error;
}

struct FileWriteWork {
    enum class Operation : std::uint8_t { Open, Write, Finish };
    explicit FileWriteWork(Operation operation) : operation(operation) {}
    const Operation operation;
    OwnedBytes bytes;
    std::size_t credit = 0U;
    std::unique_ptr<EncodedMessage> response;
    std::unique_ptr<RpcFailure> error;
};

} // namespace

// StreamState is the one owner of the request. Framing and the active worker
// survive individual callbacks; only file/backend state crosses worker calls.
struct FileWriteState {
    remote_exec::wire::FileWriteStart request;
    remote_exec::mux::FiniteBodyInput input;
    std::shared_ptr<FileWriteBackend> backend;
    std::shared_ptr<FileWriteWork> work;
};

void MuxSession::dispatch_file_write(std::uint32_t stream_id, const OwnedBytes& body) {
    const auto state = std::make_shared<FileWriteState>();
    streams_[stream_id].file_write = state;
    std::string error;
    if (!decode_message<remote_exec::contract::MessageKind::FileWriteStart>(
            body,
            &state->request,
            protocol_minor_,
            &error
        )) {
        fail_file_write(
            stream_id,
            write_error(remote_exec::contract::RpcErrorCode::BadRequest, error)
        );
        return;
    }
    if (!options_.pool || !options_.loop || !options_.mux_rpc || !options_.connection_lease
        || !options_.connection_lease->valid.load()) {
        fail_file_write(
            stream_id,
            write_error(
                remote_exec::contract::RpcErrorCode::DaemonUnavailable,
                "file write worker is unavailable"
            )
        );
        return;
    }
    state->backend = make_backend(options_.pool);
    state->input = remote_exec::mux::FiniteBodyInput(
        std::move(streams_[stream_id].input),
        state->request.content_bytes
    );
    const auto timeout =
        options_.config ? options_.config->request_timeout_ms : DEFAULT_REQUEST_TIMEOUT_MS;
    arm_rpc_timer(stream_id, platform::monotonic_deadline_after_ms(timeout));
    state->work = std::make_shared<FileWriteWork>(FileWriteWork::Operation::Open);
    run_file_write(stream_id);
}

void MuxSession::append_file_write(std::uint32_t stream_id, OwnedBytes bytes) {
    const auto found = streams_.find(stream_id);
    if (found == streams_.end() || !found->second.file_write)
        return;
    const auto state = found->second.file_write;
    const bool progressed = !bytes.empty();
    if (!state->input.owner()->append(std::move(bytes))) {
        fail_file_write(
            stream_id,
            write_error(
                remote_exec::contract::RpcErrorCode::BadRequest,
                "file write input is too large"
            )
        );
        return;
    }
    if (progressed)
        refresh_stream_idle(stream_id, false);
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
    const auto step = state->input.next(protocol_minor_, 64U * 1024U, &piece);
    using Step = remote_exec::mux::FiniteBodyInput::Step;
    if (step == Step::Waiting)
        return;
    if (step != Step::Data && step != Step::End) {
        auto error = write_error(
            remote_exec::contract::RpcErrorCode::BadRequest,
            step == Step::LengthMismatch ? "file write input is truncated or has the wrong length"
            : step == Step::UnexpectedFrame ? "unexpected file write frame"
            : step == Step::LimitExceeded   ? "file write frame exceeds its input limit"
                                            : "invalid file write input"
        );
        error.details.set(
            "reason",
            remote_exec::id_tlv::ExtensionValue::string(
                step == Step::LengthMismatch    ? "file_write_length"
                : step == Step::UnexpectedFrame ? "unexpected_file_frame"
                : step == Step::LimitExceeded   ? "file_frame_limit"
                                                : "invalid_file_stream"
            )
        );
        fail_file_write(stream_id, error);
        return;
    }
    if (step == Step::End) {
        // The accepted FIN owns the commit result independently of upload idle.
        cancel_rpc_timer(stream_id);
        state->work = std::make_shared<FileWriteWork>(FileWriteWork::Operation::Finish);
    } else {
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
                work->error.reset(new RpcFailure(write_error(
                    remote_exec::contract::RpcErrorCode::DaemonUnavailable,
                    "file write connection owner is no longer active"
                )));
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
                } catch (...) {
                    work->error.reset(new RpcFailure(rpc_failure(std::current_exception())));
                    work->error->operation.has = true;
                    work->error->operation.value =
                        work->operation == FileWriteWork::Operation::Open     ? "file_write_open"
                        : work->operation == FileWriteWork::Operation::Finish ? "file_write_finish"
                                                                              : "file_write";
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
                if (work->operation == FileWriteWork::Operation::Open)
                    self->begin_stream_idle(stream_id, false);
                if (work->credit)
                    state->input.owner()->complete(work->credit);
                state->work.reset();
                if (work->response) {
                    self->begin_stream_idle(stream_id, true);
                    self->send_stream(stream_id, std::move(*work->response), true);
                    self->streams_.erase(stream_id);
                } else
                    self->process_incremental_file_write(stream_id);
            });
        });
    if (!posted) {
        if (!options_.pool->accepting()) {
            fail_file_write(
                stream_id,
                write_error(
                    remote_exec::contract::RpcErrorCode::DaemonUnavailable,
                    "file write worker is stopping"
                )
            );
            return;
        }
        const std::weak_ptr<FileWriteWork> pending = work;
        when_available_on(
            *options_.pool,
            *loop,
            pending,
            [weak, stream_id](const std::shared_ptr<FileWriteWork>& work) {
                const auto self = weak.lock();
                if (!self || self->closed_)
                    return;
                const auto found = self->streams_.find(stream_id);
                if (found != self->streams_.end() && found->second.file_write
                    && found->second.file_write->work == work)
                    self->run_file_write(stream_id);
            }
        );
    }
}

void MuxSession::close_file_write(std::uint32_t stream_id) {
    const auto found = streams_.find(stream_id);
    if (found == streams_.end() || !found->second.file_write)
        return;
    found->second.file_write->input.owner()->finish_input();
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

void MuxSession::fail_file_write(std::uint32_t stream_id, const RpcFailure& error) {
    const auto found = streams_.find(stream_id);
    if (found == streams_.end())
        return;
    auto contextual = error;
    if (found->second.file_write)
        attach_error_path(contextual, found->second.file_write->request.path);
    report_rpc_failure("file_write", stream_id, contextual);
    cancel_file_write(stream_id);
    cancel_rpc_timer(stream_id);
    if (found->second.file_write && found->second.file_write->input.owner())
        found->second.file_write->input.owner()->clear();
    send_wire_error(stream_id, contextual);
    streams_.erase(stream_id);
}

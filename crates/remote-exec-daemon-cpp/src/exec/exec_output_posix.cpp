#include "exec_session_internal.h"

#include "rpc/exec_request_utils.h"

void ExecService::attach_output(const std::shared_ptr<ExecSession>& session) {
    update_output_interest(session);
}

void ExecService::update_output_interest(const std::shared_ptr<ExecSession>& session) {
    if (session->output_fd < 0 || session->output->discarded())
        return;
    int events = (session->output_finished || session->capture) ? 0 : IO_READ;
    if (!session->controls.empty() && !session->close && !session->process_exit
        && !session->controls.front()->prepared->chars.empty())
        events |= IO_WRITE;
    if (session->output_registered)
        session_loop_->set_interest(session->output_fd, events);
    else {
        const std::weak_ptr<ExecSession> weak = session;
        session->output_registered =
            session_loop_->add(session->output_fd, events, [this, weak](int bits) {
                if (const auto held = weak.lock()) {
                    if (bits & IO_READ)
                        drain_session(held);
                    if (bits & IO_WRITE)
                        pump_controls(held);
                }
            });
        if (!session->output_registered)
            stop_session(session, true);
    }
}

void ExecService::drain_native_output(const std::shared_ptr<ExecSession>& session) {
    if (!session->output_finished && !session->capture) {
        const auto batch = std::make_shared<ExecCaptureBatch>();
        try {
            batch->bytes =
                session->process->read_output(false, &batch->eof, &session->decode_carry);
            batch->eof = batch->eof || bool(session->output_finish);
            if (batch->eof)
                batch->bytes += session->process->flush_carry(&session->decode_carry);
        } catch (...) {
            batch->failure = std::current_exception();
            batch->eof = true;
        }
        if (!batch->bytes.empty() || batch->eof) {
            session->capture = batch;
            capture_output(session);
        }
    }
    update_output_interest(session);
}

void ExecService::finish_native_output(
    const std::shared_ptr<ExecSession>& session,
    const std::shared_ptr<ExecCleanupWork>& work
) {
    work->phase = ExecCleanupWork::Phase::Complete;
    // One final bounded read uses the same physical reader and accepted batch.
    detach_output(session);
    drain_session(session);
}

void ExecService::detach_output(const std::shared_ptr<ExecSession>& session) {
    if (session->output_registered) {
        session_loop_->remove(session->output_fd);
        session->output_registered = false;
    }
}

void ExecService::stop_output_reader(const std::shared_ptr<ExecSession>& session) {
    (void)session;
}

void ExecService::join_output_reader(const std::shared_ptr<ExecSession>& session) {
    (void)session;
}

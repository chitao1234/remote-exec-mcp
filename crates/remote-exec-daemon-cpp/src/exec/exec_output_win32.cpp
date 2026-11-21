#include "exec_session_internal.h"

#include "core/exception_message.h"

struct ExecReaderWork {
    enum class Interest { Capture, Finish, Abandon };
    std::atomic<Interest> interest{Interest::Capture};
    bool abandoned() const { return interest.load() == Interest::Abandon; }
    bool finishing() const { return interest.load() == Interest::Finish; }
    void request_finish() {
        auto expected = Interest::Capture;
        (void)interest.compare_exchange_strong(expected, Interest::Finish);
    }
    std::thread worker;
    BasicMutex mutex;
    std::shared_ptr<ExecCaptureAcceptance> waiting;
    bool begin(const std::shared_ptr<ExecCaptureAcceptance>& acceptance) {
        BasicLockGuard lock(mutex);
        if (abandoned()) {
            acceptance->accept();
            return false;
        }
        waiting = acceptance;
        return true;
    }
    void finish(const std::shared_ptr<ExecCaptureAcceptance>& acceptance) {
        BasicLockGuard lock(mutex);
        if (waiting == acceptance)
            waiting.reset();
    }
    void stop() {
        std::shared_ptr<ExecCaptureAcceptance> acceptance;
        {
            BasicLockGuard lock(mutex);
            interest.store(Interest::Abandon);
            acceptance.swap(waiting);
        }
        if (acceptance)
            acceptance->accept();
    }
};

void ExecService::attach_output(const std::shared_ptr<ExecSession>& session) {
    const auto reader = std::make_shared<ExecReaderWork>();
    session->reader = reader;
    reader->worker = std::thread([this, session, reader]() {
        for (;;) {
            if (reader->abandoned())
                break;
            const auto batch = std::make_shared<ExecCaptureBatch>();
            try {
                batch->bytes =
                    session->process->read_output(true, &batch->eof, &session->decode_carry);
                batch->eof = batch->eof || reader->finishing();
                if (batch->eof)
                    batch->bytes += session->process->flush_carry(&session->decode_carry);
            } catch (...) {
                batch->failure = std::current_exception();
                batch->eof = true;
            }
            batch->acceptance = std::make_shared<ExecCaptureAcceptance>();
            if (!reader->begin(batch->acceptance))
                break;
            session_loop_->post([this, session, batch]() {
                session->capture = batch;
                capture_output(session);
            });
            batch->acceptance->wait();
            reader->finish(batch->acceptance);
            if (batch->eof || reader->abandoned())
                break;
        }
        session_loop_->post([this, session, reader]() {
            if (reader->worker.joinable())
                reader->worker.join();
            if (session->reader == reader)
                session->reader.reset();
            maybe_complete(session);
        });
    });
}

void ExecService::update_output_interest(const std::shared_ptr<ExecSession>& session) {
    (void)session;
}

void ExecService::drain_native_output(const std::shared_ptr<ExecSession>& session) {
    (void)session;
}

void ExecService::finish_native_output(
    const std::shared_ptr<ExecSession>& session,
    const std::shared_ptr<ExecCleanupWork>& work
) {
    // The backend's agent/control RPC can block. The existing reader continues
    // accepting its final output while this owned finish work runs.
    const auto reader = session->reader;
    work->worker = std::thread([this, session, work, reader]() {
        OutputFinish finish = OutputFinish::CancelReader;
        try {
            finish = session->process->finish_output();
        } catch (...) {
            work->failure = std::current_exception();
        }
        if (finish == OutputFinish::CancelReader) {
            if (reader)
                reader->request_finish();
            session->process->cancel_output();
        }
        session_loop_->post([this, session, work]() {
            if (work->worker.joinable())
                work->worker.join();
            work->phase = ExecCleanupWork::Phase::Complete;
            if (work->failure)
                record_capture_failure(session, "exec_capture", exception_message(work->failure));
            maybe_complete(session);
        });
    });
}

void ExecService::detach_output(const std::shared_ptr<ExecSession>& session) {
    (void)session;
}

void ExecService::stop_output_reader(const std::shared_ptr<ExecSession>& session) {
    if (session->reader)
        session->reader->stop();
}

void ExecService::join_output_reader(const std::shared_ptr<ExecSession>& session) {
    if (session->reader && session->reader->worker.joinable())
        session->reader->worker.join();
}

#include "exec/exec_service.h"

#include <algorithm>
#include <cstdint>
#include <exception>
#include <sstream>
#include <thread>
#include <utility>
#include <vector>

#include "core/blocking_pool.h"
#include "core/logging.h"
#include "core/text_utils.h"
#include "exec/bounded_transcript.h"
#include "exec/exec_types.h"
#include "exec/process_session.h"
#include "output_renderer.h"
#include "platform/platform.h"
#include "policy/filesystem_sandbox.h"
#include "rpc/exec_request_utils.h"
#include "rpc/rpc_failures.h"

namespace {

const std::size_t EXEC_OUTPUT_LIMIT = 1024U * 1024U;
const unsigned long EXIT_DRAIN_IDLE_MS = 250UL;
const unsigned long EXIT_DRAIN_MAX_MS = 2000UL;
const unsigned long RECENT_PROTECTED_SESSION_COUNT = 8UL;
const unsigned long WARNING_THRESHOLD_HEADROOM = 4UL;
const unsigned long POLL_SLOT_WAIT_SLICE_MS = 1000UL;

std::atomic<unsigned long> g_next_session_id(1UL);
std::atomic<unsigned long> g_next_chunk_id(1UL);
std::atomic<std::uint64_t> g_next_touch_order(1ULL);

std::string make_session_id() {
    std::ostringstream out;
    out << "sess_" << platform::monotonic_ms() << "_" << g_next_session_id.fetch_add(1UL);
    return out.str();
}

std::uint64_t make_touch_order() {
    return g_next_touch_order.fetch_add(1ULL);
}

unsigned long warning_threshold(unsigned long max_open_sessions) {
    return max_open_sessions > WARNING_THRESHOLD_HEADROOM
               ? max_open_sessions - WARNING_THRESHOLD_HEADROOM
               : 0UL;
}

bool crosses_warning_threshold(std::size_t open_sessions, unsigned long max_open_sessions) {
    const unsigned long threshold = warning_threshold(max_open_sessions);
    const std::size_t next_open_sessions = open_sessions + 1U;
    return open_sessions < threshold && next_open_sessions >= threshold;
}

std::string make_chunk_id() {
    std::ostringstream out;
    out << platform::monotonic_ms() << '-' << g_next_chunk_id.fetch_add(1UL);
    return out.str();
}

double wall_time_seconds(std::uint64_t started_at_ms) {
    const std::uint64_t now = platform::monotonic_ms();
    if (now < started_at_ms) {
        return 0.0;
    }
    return static_cast<double>(now - started_at_ms) / 1000.0;
}

ExecRpcOutcome error_outcome(
    remote_exec::contract::ErrorKind kind,
    const std::string& code,
    const std::string& message,
    bool retryable = false
) {
    ExecRpcOutcome outcome;
    outcome.has_error = true;
    outcome.error.kind = remote_exec::contract::error_kind_name(kind);
    outcome.error.code = code;
    outcome.error.message = message;
    outcome.error.retryable = retryable;
    return outcome;
}

ExecRpcOutcome catalog_error(const char* wire, const std::string& message) {
    const remote_exec::contract::ErrorSpec* spec = rpc_error_spec(wire);
    return error_outcome(spec->kind, spec->wire, message, spec->retryable);
}

ExecRpcOutcome outcome_from_exception(const char* route, std::exception_ptr error) {
    try {
        if (error) {
            std::rethrow_exception(error);
        }
    } catch (const SessionLimitError& ex) {
        log_message(LOG_WARN, "exec_service", std::string(route) + " rejected: " + ex.what());
        ExecRpcOutcome outcome = catalog_error("exec_session_limit_exceeded", ex.what());
        outcome.error.details = Json{{"limit", "daemon"}, {"resource", "sessions"}};
        return outcome;
    } catch (const SandboxError& ex) {
        log_message(LOG_WARN, "exec_service", std::string(route) + " denied: " + ex.what());
        return catalog_error("sandbox_denied", ex.what());
    } catch (const UnknownSessionError& ex) {
        return catalog_error("unknown_session", ex.what());
    } catch (const StdinClosedError& ex) {
        return catalog_error("stdin_closed", ex.what());
    } catch (const StdinWriteTimeoutError& ex) {
        return catalog_error("stdin_write_timeout", ex.what());
    } catch (const ProcessPtyResizeUnsupportedError& ex) {
        return catalog_error("tty_unsupported", ex.what());
    } catch (const ExecRequestFailure& ex) {
        return error_outcome(ex.kind, ex.code, ex.message);
    } catch (const std::exception& ex) {
        log_message(LOG_ERROR, "exec_service", std::string(route) + " failed: " + ex.what());
        return catalog_error("internal_error", ex.what());
    }
    return catalog_error("internal_error", "exec request failed");
}

} // namespace

struct ExecSession {
    ExecSession()
        : started_at_ms(0U), last_touched(0U), output_fd(-1), output_registered(false), output(),
          output_finished(false), poll_offset(0U), exited(false), exit_code(0), exit_signal(0),
          exited_at_ms(0U), eof(false), descendant_cleanup_requested(false), completed(false),
          retired(false), stdin_open(false), poll_active(false), waiter_started(false) {}

    std::string id;
    std::unique_ptr<ProcessSession> process;
    std::uint64_t started_at_ms;
    std::atomic<std::uint64_t> last_touched;
    int output_fd;
    bool output_registered;
    std::shared_ptr<ExecReplayLog> output;
    bool output_finished;
    std::uint64_t poll_offset;
    std::string decode_carry;
    std::atomic<bool> exited;
    int exit_code;
    int exit_signal;
    std::uint64_t exited_at_ms;
    bool eof;
    bool descendant_cleanup_requested;
    std::atomic<bool> completed;
    std::atomic<bool> retired;
    bool stdin_open;
    std::atomic<bool> poll_active;
    std::atomic<bool> waiter_started;
    std::thread exit_waiter;
    BasicMutex poll_mutex;
    BasicCondVar poll_cond;
};

struct ExecWaiter {
    ExecWaiter()
        : deadline_ms(0U), max_output_tokens(0U), from_offset(0U), start_offset(0U),
          output(EXEC_OUTPUT_LIMIT), original_bytes(0U), timer(0U), timer_armed(false),
          retain_finished_session(false) {}

    std::shared_ptr<ExecSession> session;
    std::uint64_t deadline_ms;
    unsigned long max_output_tokens;
    std::uint64_t from_offset;
    std::uint64_t start_offset;
    BoundedTranscript output;
    std::uint64_t original_bytes;
    std::vector<ExecSessionWarning> warnings;
    EventLoop::TimerId timer;
    bool timer_armed;
    bool retain_finished_session;
    ExecCallback done;
};

struct ExecService::StartReservation {
    explicit StartReservation(ExecService* service) : service_(service), active_(true) {}

    ~StartReservation() { release(); }

    void release_locked() {
        if (!active_) {
            return;
        }
        if (service_->pending_starts_ > 0UL) {
            --service_->pending_starts_;
        }
        active_ = false;
    }

    void release() {
        if (!active_) {
            return;
        }
        BasicLockGuard lock(service_->mutex_);
        release_locked();
    }

    ExecService* service_;
    bool active_;
};

ExecService::ExecService(
    const ExecRequestContext& request_context,
    const std::string& target,
    const std::string& daemon_instance_id,
    const YieldTimeConfig& yield_time,
    unsigned long stdin_write_timeout_ms,
    unsigned long max_open_sessions,
    bool allow_exec,
    EventLoop* session_loop,
    BlockingPool* pool,
    const ExecReplayConfig& exec_replay,
    const std::string& replay_daemon_id
)
    : request_(request_context), target_(target), daemon_instance_id_(daemon_instance_id),
      yield_time_(yield_time), stdin_write_timeout_ms_(stdin_write_timeout_ms),
      max_open_sessions_(max_open_sessions), allow_exec_(allow_exec), session_loop_(session_loop),
      pool_(pool), replay_root_(exec_replay, replay_daemon_id, daemon_instance_id),
      pending_starts_(0UL), next_waiter_id_(1U), cancelled_(false) {
}

ExecService::~ExecService() {
    cancel_all();
}

bool ExecService::supports_pty() const {
    return process_session_supports_pty();
}

std::shared_ptr<ExecReplayLog> ExecService::find_output(const std::string& id) const {
    BasicLockGuard lock(mutex_);
    const std::map<std::string, std::shared_ptr<ExecSession>>::const_iterator it =
        sessions_.find(id);
    if (it == sessions_.end()) {
        return std::shared_ptr<ExecReplayLog>();
    }
    return it->second->output;
}

void ExecService::retire_finished(const std::string& id) {
    std::shared_ptr<ExecSession> session;
    {
        BasicLockGuard lock(mutex_);
        const std::map<std::string, std::shared_ptr<ExecSession>>::iterator it = sessions_.find(id);
        if (it == sessions_.end()) {
            return;
        }
        session = it->second;
        if (!session->output || !session->output->finished()) {
            return;
        }
        sessions_.erase(it);
    }
    session->retired.store(true);
    if (session->output) {
        session->output->mark_discard();
    }
    join_exit_waiter(session);
    release_poll_slot(session);
    if (session_loop_ != nullptr) {
        std::shared_ptr<ExecSession> captured = session;
        session_loop_->post([this, captured]() {
            detach_output(captured);
            complete_waiters_for_session(captured);
        });
    }
}

void ExecService::start_async(
    const remote_exec::wire::ExecStartRequest& request,
    const ExecCallback& done
) {
    if (!allow_exec_) {
        done(disabled_response());
        return;
    }
    if (cancelled_.load()) {
        done(busy_response());
        return;
    }
    const bool posted = pool_->post([this, request, done]() {
        if (cancelled_.load()) {
            done(busy_response());
            return;
        }
        try {
            const ExecStartRequestSpec spec = prepare_exec_start_request(request_, request);
            start_prologue(spec, done);
        } catch (...) {
            done(outcome_from_exception("exec/start", std::current_exception()));
        }
    });
    if (!posted) {
        done(busy_response());
    }
}

void ExecService::write_async(
    const remote_exec::wire::ExecWriteRequest& request,
    const ExecCallback& done
) {
    if (!allow_exec_) {
        done(disabled_response());
        return;
    }
    if (cancelled_.load()) {
        done(busy_response());
        return;
    }
    const bool posted = pool_->post([this, request, done]() {
        if (cancelled_.load()) {
            done(busy_response());
            return;
        }
        try {
            const ExecWriteRequestSpec spec = prepare_exec_write_request(request);
            write_prologue(spec, done);
        } catch (...) {
            done(outcome_from_exception("exec/write", std::current_exception()));
        }
    });
    if (!posted) {
        done(busy_response());
    }
}

void ExecService::terminate_async(
    const std::string& session_id,
    const ExecTerminateCallback& done
) {
    if (!allow_exec_) {
        done(false, "command execution is disabled by daemon config");
        return;
    }
    if (cancelled_.load()) {
        done(false, "exec service is shutting down");
        return;
    }
    std::shared_ptr<ExecSession> session = find_session(session_id);
    if (!session) {
        done(false, "Unknown daemon session");
        return;
    }
    if (session_loop_ == nullptr) {
        done(false, "exec session loop is unavailable");
        return;
    }
    std::weak_ptr<ExecSession> weak_session = session;
    session_loop_->post([this, weak_session, done]() {
        std::shared_ptr<ExecSession> session = weak_session.lock();
        if (!session || session->retired.load()) {
            done(false, "Unknown daemon session");
            return;
        }
        try {
            if (session->process) {
                session->process->terminate();
            }
            drain_session(session);
        } catch (const std::exception& error) {
            done(false, error.what());
            return;
        } catch (...) {
            done(false, "failed to terminate exec process");
            return;
        }
        ExecCallback waited = [done](const ExecRpcOutcome& outcome) {
            if (outcome.has_error) {
                done(false, outcome.error.message);
            } else if (outcome.response.output.running) {
                done(false, "timed out waiting for terminated exec output to drain");
            } else {
                done(true, std::string());
            }
        };
        register_start(session, 0UL, 5000UL, std::vector<ExecSessionWarning>(), waited);
    });
}

std::shared_ptr<ExecSession> ExecService::find_session(const std::string& id) const {
    BasicLockGuard lock(mutex_);
    std::map<std::string, std::shared_ptr<ExecSession>>::const_iterator it = sessions_.find(id);
    if (it == sessions_.end()) {
        return std::shared_ptr<ExecSession>();
    }
    return it->second;
}

void ExecService::touch_session(const std::string& session_id) {
    std::shared_ptr<ExecSession> session = find_session(session_id);
    if (session) {
        session->last_touched.store(make_touch_order());
    }
}

std::shared_ptr<ExecSession> ExecService::spawn_session(const ExecStartRequestSpec& spec) {
    std::shared_ptr<ExecSession> session(new ExecSession());
    session->id = make_session_id();
    session->process = ProcessSession::launch(
        spec.cmd,
        spec.workdir,
        spec.shell,
        spec.windows_posix_root,
        spec.login_requested,
        spec.tty_requested,
        stdin_write_timeout_ms_
    );
    session->output = replay_root_.open(session->id);
    session->started_at_ms = platform::monotonic_ms();
    session->output_fd = session->process->output_fd();
    session->stdin_open = spec.tty_requested;
    session->last_touched.store(make_touch_order());
    session->poll_active.store(true);
    return session;
}

bool ExecService::reserve_start_slot() {
    BasicLockGuard lock(mutex_);
    if (sessions_.size() + pending_starts_ >= max_open_sessions_) {
        return false;
    }
    ++pending_starts_;
    return true;
}

void ExecService::start_prologue(const ExecStartRequestSpec& spec, const ExecCallback& done) {
    if (!reserve_start_slot()) {
        throw SessionLimitError("too many open exec sessions");
    }
    StartReservation reservation(this);

    const unsigned long yield_ms =
        resolve_yield_time_ms(yield_time_.exec_command, spec.has_yield_time_ms, spec.yield_time_ms);
    std::shared_ptr<ExecSession> session = spawn_session(spec);
    const unsigned long max_output_tokens = spec.max_output_tokens;

    std::vector<ExecSessionWarning> warnings;
    {
        BasicLockGuard lock(mutex_);
        const std::size_t open_before = sessions_.size();
        reservation.release_locked();
        session->last_touched.store(make_touch_order());
        sessions_[session->id] = session;
        start_exit_waiter(session);
        if (crosses_warning_threshold(open_before, max_open_sessions_)) {
            ExecSessionWarning warning(
                "exec_session_limit_approaching",
                "Target `" + target_ + "` now has " + std::to_string(open_before + 1U)
                    + " open exec sessions."
            );
            warnings.push_back(warning);
        }
    }

    LogMessageBuilder message("start_command");
    message.quoted_field("cmd_preview", preview_text(spec.cmd, LOG_PREVIEW_LIMIT))
        .quoted_field("workdir", spec.workdir)
        .quoted_field("shell", spec.shell)
        .bool_field("login", spec.login_requested)
        .bool_field("tty", spec.tty_requested)
        .quoted_field("daemon_session_id", session->id);
    log_message(LOG_INFO, "exec_service", message.str());

    session_loop_->post([this, session, max_output_tokens, yield_ms, warnings, done]() {
        register_start(session, max_output_tokens, yield_ms, warnings, done);
    });
}

void ExecService::write_prologue(const ExecWriteRequestSpec& spec, const ExecCallback& done) {
    std::shared_ptr<ExecSession> session = find_session(spec.daemon_session_id);
    if (!session) {
        throw UnknownSessionError("Unknown daemon session");
    }
    session->last_touched.store(make_touch_order());
    if (!acquire_poll_slot(session)) {
        throw UnknownSessionError("Unknown daemon session");
    }

    bool slot_released = false;
    struct SlotGuard {
        SlotGuard(
            ExecService* service_value,
            const std::shared_ptr<ExecSession>& session_value,
            bool* released_value
        )
            : service(service_value), session(session_value), released(released_value) {}

        ~SlotGuard() {
            if (released != nullptr && !*released) {
                service->release_poll_slot(session);
            }
        }

        ExecService* service;
        std::shared_ptr<ExecSession> session;
        bool* released;
    } guard(this, session, &slot_released);

    if (spec.pty_size.present) {
        if (spec.pty_size.rows == 0U || spec.pty_size.cols == 0U) {
            throw ProcessPtyResizeUnsupportedError("PTY rows and cols must be greater than zero");
        }
    }
    if (!spec.chars.empty() && !session->stdin_open) {
        throw StdinClosedError(
            "stdin is closed for this session; rerun exec_command with tty=true to keep stdin open"
        );
    }

    if (spec.pty_size.present) {
        session->process->resize_pty(spec.pty_size.rows, spec.pty_size.cols);
    }

    if (!spec.chars.empty()) {
        try {
            session->process->write_stdin(spec.chars);
        } catch (const ProcessStdinWriteTimeoutError& ex) {
            session->stdin_open = false;
            retire_session(session);
            throw StdinWriteTimeoutError(ex.what());
        } catch (const ProcessStdinClosedError& ex) {
            session->stdin_open = false;
            throw StdinClosedError(ex.what());
        }
    }

    LogMessageBuilder message("write_stdin");
    message.quoted_field("daemon_session_id", spec.daemon_session_id)
        .field("chars_len", spec.chars.size());
    log_message(LOG_INFO, "exec_service", message.str());

    const unsigned long yield_ms = resolve_yield_time_ms(
        spec.chars.empty() ? yield_time_.write_stdin_poll : yield_time_.write_stdin_input,
        spec.has_yield_time_ms,
        spec.yield_time_ms
    );
    const unsigned long max_output_tokens = spec.max_output_tokens;
    session_loop_->post([this, session, max_output_tokens, yield_ms, done]() {
        register_write(session, max_output_tokens, yield_ms, done);
    });
    slot_released = true;
}

bool ExecService::acquire_poll_slot(const std::shared_ptr<ExecSession>& session) {
    BasicLockGuard lock(session->poll_mutex);
    while (session->poll_active.load() && !session->retired.load() && !cancelled_.load()) {
        (void)session->poll_cond.timed_wait_ms(session->poll_mutex, POLL_SLOT_WAIT_SLICE_MS);
    }
    if (session->retired.load() || cancelled_.load()) {
        return false;
    }
    session->poll_active.store(true);
    return true;
}

void ExecService::release_poll_slot(const std::shared_ptr<ExecSession>& session) {
    BasicLockGuard lock(session->poll_mutex);
    session->poll_active.store(false);
    session->poll_cond.broadcast();
}

std::shared_ptr<ExecWaiter> ExecService::make_waiter(
    const std::shared_ptr<ExecSession>& session,
    unsigned long max_output_tokens,
    unsigned long yield_ms,
    const ExecCallback& done
) {
    std::shared_ptr<ExecWaiter> waiter(new ExecWaiter());
    waiter->session = session;
    waiter->deadline_ms = platform::monotonic_ms() + static_cast<std::uint64_t>(yield_ms);
    waiter->max_output_tokens = max_output_tokens;
    waiter->start_offset = session->poll_offset;
    waiter->from_offset = waiter->start_offset;
    waiter->done = done;
    return waiter;
}

void ExecService::enqueue_waiter(const std::shared_ptr<ExecWaiter>& waiter) {
    if (waiter->session->output) {
        waiter->session->output->set_retention_floor(waiter->from_offset);
    }
    const std::uint64_t waiter_id = next_waiter_id_++;
    if (session_loop_ != nullptr) {
        waiter->timer = session_loop_->add_timer(waiter->deadline_ms, [this, waiter_id]() {
            const std::map<std::uint64_t, std::shared_ptr<ExecWaiter>>::iterator it =
                waiters_.find(waiter_id);
            if (it == waiters_.end()) {
                return;
            }
            std::shared_ptr<ExecWaiter> due = it->second;
            waiters_.erase(it);
            complete_waiter(due);
        });
        waiter->timer_armed = true;
    }
    waiters_[waiter_id] = waiter;
}

void ExecService::register_start(
    const std::shared_ptr<ExecSession>& session,
    unsigned long max_output_tokens,
    unsigned long yield_ms,
    const std::vector<ExecSessionWarning>& warnings,
    const ExecCallback& done
) {
    attach_output(session);
    std::shared_ptr<ExecWaiter> waiter = make_waiter(session, max_output_tokens, yield_ms, done);
    waiter->warnings = warnings;
    if (session->retired.load() || session->completed.load()) {
        complete_waiter(waiter);
        return;
    }
    enqueue_waiter(waiter);
}

void ExecService::register_write(
    const std::shared_ptr<ExecSession>& session,
    unsigned long max_output_tokens,
    unsigned long yield_ms,
    const ExecCallback& done
) {
    attach_output(session);
    std::shared_ptr<ExecWaiter> waiter = make_waiter(session, max_output_tokens, yield_ms, done);
    waiter->retain_finished_session = true;
    if (session->retired.load() || session->completed.load()) {
        complete_waiter(waiter);
        return;
    }
    enqueue_waiter(waiter);
}

void ExecService::tick() {
    // Output is delivered by the output descriptor callback and pollers read
    // the replay store when their deadline timer fires. The periodic tick only
    // advances process exit and descendant cleanup state.
    drain_all();
}

void ExecService::sync_waiter_output(const std::shared_ptr<ExecWaiter>& waiter) {
    const std::shared_ptr<ExecSession>& session = waiter->session;
    if (!session->output) {
        return;
    }
    const std::uint64_t total = session->output->total_bytes();
    const std::uint64_t earliest = session->output->earliest_offset();
    if (waiter->from_offset < earliest) {
        waiter->from_offset = earliest;
    }
    while (waiter->output.total_bytes() < EXEC_OUTPUT_LIMIT && waiter->from_offset < total) {
        std::size_t remaining =
            static_cast<std::size_t>(EXEC_OUTPUT_LIMIT - waiter->output.total_bytes());
        // Leave room for a complete UTF-8 sequence at the preview boundary.
        if (remaining < 4U) {
            remaining = 4U;
        }
        const ExecReplayLog::ReadResult chunk =
            session->output->read(waiter->from_offset, remaining);
        if (chunk.bytes.empty()) {
            break;
        }
        waiter->output.append(chunk.bytes);
        waiter->from_offset = chunk.from_offset + static_cast<std::uint64_t>(chunk.bytes.size());
    }
    waiter->original_bytes = total > waiter->start_offset ? total - waiter->start_offset : 0U;
}

void ExecService::complete_waiters_for_session(const std::shared_ptr<ExecSession>& session) {
    std::vector<std::shared_ptr<ExecWaiter>> due;
    for (std::map<std::uint64_t, std::shared_ptr<ExecWaiter>>::iterator it = waiters_.begin();
         it != waiters_.end();) {
        if (it->second->session == session) {
            due.push_back(it->second);
            it = waiters_.erase(it);
        } else {
            ++it;
        }
    }
    for (std::size_t i = 0; i < due.size(); ++i) {
        complete_waiter(due[i]);
    }
}

void ExecService::drain_all() {
    std::vector<std::shared_ptr<ExecSession>> sessions;
    {
        BasicLockGuard lock(mutex_);
        sessions.reserve(sessions_.size());
        for (std::map<std::string, std::shared_ptr<ExecSession>>::const_iterator it =
                 sessions_.begin();
             it != sessions_.end();
             ++it) {
            sessions.push_back(it->second);
        }
    }
    for (std::size_t i = 0; i < sessions.size(); ++i) {
        drain_session(sessions[i]);
    }
}

void ExecService::drain_session(const std::shared_ptr<ExecSession>& session) {
    if (session->retired.load()) {
        return;
    }

    const std::uint64_t now = platform::monotonic_ms();
    if (!session->exited.load() && !session->waiter_started.load()) {
        int exit_code = 0;
        int exit_signal = 0;
        if (session->process->has_exited(&exit_code, &exit_signal)) {
            session->exit_code = exit_code;
            session->exit_signal = exit_signal;
            session->exited_at_ms = now;
            session->exited.store(true);
        }
    }

    if (!session->eof) {
        bool eof = false;
        const std::string chunk =
            session->process->read_output(false, &eof, &session->decode_carry);
        if (!chunk.empty() && session->output) {
            session->output->append(chunk);
        }
        if (eof) {
            const std::string flushed = session->process->flush_carry(&session->decode_carry);
            if (!flushed.empty() && session->output) {
                session->output->append(flushed);
            }
            session->eof = true;
            detach_output(session);
        }
    }

    if (session->exited.load() && !session->eof) {
        if (!session->descendant_cleanup_requested
            && now - session->exited_at_ms >= static_cast<std::uint64_t>(EXIT_DRAIN_IDLE_MS)) {
            session->descendant_cleanup_requested = true;
            std::shared_ptr<ExecSession> captured = session;
            if (pool_ != nullptr) {
                (void)pool_->post([captured]() {
                    if (captured->process) {
                        captured->process->terminate_descendants();
                    }
                });
            }
        }
        if (now - session->exited_at_ms >= static_cast<std::uint64_t>(EXIT_DRAIN_MAX_MS)) {
            session->completed.store(true);
            detach_output(session);
        }
    }

    if (session->exited.load() && session->eof) {
        session->completed.store(true);
    }

    if (session->completed.load() && !session->output_finished && session->output) {
        session->output
            ->finish(session->exit_code, session->exit_signal, now - session->started_at_ms);
        session->output_finished = true;
    }
    if (session->completed.load() || session->retired.load()) {
        complete_waiters_for_session(session);
    }
}

void ExecService::complete_waiter(const std::shared_ptr<ExecWaiter>& waiter) {
    if (waiter->timer_armed && session_loop_ != nullptr) {
        session_loop_->cancel_timer(waiter->timer);
        waiter->timer_armed = false;
    }

    const std::shared_ptr<ExecSession>& session = waiter->session;
    sync_waiter_output(waiter);
    if (session->output) {
        session->poll_offset = session->output->total_bytes();
        session->output->clear_retention_floor();
    }

    const bool completed = session->completed.load() || session->retired.load();
    ExecSessionResult result;
    result.started_at_ms = session->started_at_ms;
    result.running = !completed;
    result.has_daemon_session_id = !completed;
    if (!completed) {
        result.daemon_session_id = session->id;
    }
    // An exited process can still have output to drain through a live session.
    result.has_exit_code = completed && session->exited.load();
    result.exit_code = session->exit_code;
    result.output = waiter->output.take();
    result.original_output_bytes = waiter->original_bytes;
    result.warnings = waiter->warnings;

    if (completed && !waiter->retain_finished_session) {
        remove_session(session);
    } else {
        release_poll_slot(session);
    }

    if (waiter->done) {
        waiter->done(make_response(result, waiter->max_output_tokens));
    }
}

void ExecService::attach_output(const std::shared_ptr<ExecSession>& session) {
    if (session_loop_ == nullptr || session->output_registered || session->output_fd < 0) {
        return;
    }
    std::weak_ptr<ExecSession> weak = session;
    if (session_loop_->add(session->output_fd, IO_READ, [this, weak](int) {
            std::shared_ptr<ExecSession> session = weak.lock();
            if (session) {
                drain_session(session);
            }
        })) {
        session->output_registered = true;
    }
}

void ExecService::start_exit_waiter(const std::shared_ptr<ExecSession>& session) {
    if (!session || !session->process || session_loop_ == nullptr) {
        return;
    }
    try {
        session->waiter_started.store(true);
        session->exit_waiter = std::thread([this, session]() {
            int exit_code = 1;
            int exit_signal = 0;
            try {
                session->process->wait_for_exit(&exit_code, &exit_signal);
            } catch (const std::exception& error) {
                log_message(
                    LOG_ERROR,
                    "exec_service",
                    std::string("exec exit waiter failed: ") + error.what()
                );
            } catch (...) {
                log_message(LOG_ERROR, "exec_service", "exec exit waiter failed");
            }
            session_loop_->post([this, session, exit_code, exit_signal]() {
                if (session->retired.load()) {
                    return;
                }
                session->exit_code = exit_code;
                session->exit_signal = exit_signal;
                session->exited_at_ms = platform::monotonic_ms();
                session->exited.store(true);
                drain_session(session);
            });
        });
    } catch (const std::exception& error) {
        session->waiter_started.store(false);
        log_message(
            LOG_ERROR,
            "exec_service",
            std::string("failed to start exec exit waiter: ") + error.what()
        );
    }
}

void ExecService::join_exit_waiter(const std::shared_ptr<ExecSession>& session) {
    if (session && session->exit_waiter.joinable()
        && session->exit_waiter.get_id() != std::this_thread::get_id()) {
        session->exit_waiter.join();
    }
}

void ExecService::detach_output(const std::shared_ptr<ExecSession>& session) {
    if (!session->output_registered || session_loop_ == nullptr) {
        return;
    }
    session_loop_->remove(session->output_fd);
    session->output_registered = false;
}

void ExecService::remove_session(const std::shared_ptr<ExecSession>& session) {
    bool removed = false;
    {
        BasicLockGuard lock(mutex_);
        std::map<std::string, std::shared_ptr<ExecSession>>::iterator it =
            sessions_.find(session->id);
        if (it != sessions_.end() && it->second == session) {
            sessions_.erase(it);
            removed = true;
        }
    }
    if (!removed) {
        return;
    }
    if (session->output && !session->output->finished()) {
        session->output->finish(
            session->exit_code,
            session->exit_signal,
            platform::monotonic_ms() - session->started_at_ms
        );
    }
    if (session->output) {
        session->output->mark_discard();
    }
    join_exit_waiter(session);
    detach_output(session);
    session->retired.store(true);
    release_poll_slot(session);

    std::shared_ptr<ExecSession> captured = session;
    if (pool_ == nullptr || !pool_->post([captured]() {
            if (captured->process) {
                captured->process->terminate();
            }
        })) {
        if (session->process) {
            session->process->terminate();
        }
    }
}

void ExecService::retire_session(const std::shared_ptr<ExecSession>& session) {
    session->retired.store(true);
    if (session->output) {
        session->output->mark_discard();
    }
    join_exit_waiter(session);
    release_poll_slot(session);
    if (session_loop_ != nullptr) {
        std::shared_ptr<ExecSession> captured = session;
        session_loop_->post([this, captured]() {
            detach_output(captured);
            complete_waiters_for_session(captured);
        });
    }

    std::shared_ptr<ExecSession> captured = session;
    if (pool_ == nullptr || !pool_->post([captured]() {
            if (captured->process) {
                captured->process->terminate();
            }
        })) {
        if (session->process) {
            session->process->terminate();
        }
    }
}

void ExecService::cancel_all() {
    cancelled_.store(true);
    std::vector<std::shared_ptr<ExecSession>> sessions;
    {
        BasicLockGuard lock(mutex_);
        sessions.reserve(sessions_.size());
        for (std::map<std::string, std::shared_ptr<ExecSession>>::const_iterator it =
                 sessions_.begin();
             it != sessions_.end();
             ++it) {
            sessions.push_back(it->second);
        }
        sessions_.clear();
        pending_starts_ = 0UL;
    }
    for (std::map<std::uint64_t, std::shared_ptr<ExecWaiter>>::iterator it = waiters_.begin();
         it != waiters_.end();
         ++it) {
        if (it->second->timer_armed && session_loop_ != nullptr) {
            session_loop_->cancel_timer(it->second->timer);
            it->second->timer_armed = false;
        }
    }
    waiters_.clear();

    for (std::size_t i = 0; i < sessions.size(); ++i) {
        sessions[i]->retired.store(true);
        sessions[i]->completed.store(true);
        if (sessions[i]->output) {
            sessions[i]->output->clear_retention_floor();
            sessions[i]->output->mark_discard();
        }
        release_poll_slot(sessions[i]);
        detach_output(sessions[i]);
        if (sessions[i]->process) {
            sessions[i]->process->terminate();
        }
        join_exit_waiter(sessions[i]);
    }
}

ExecRpcOutcome ExecService::make_response(
    const ExecSessionResult& result,
    unsigned long max_output_tokens
) const {
    ExecRpcOutcome outcome;
    remote_exec::wire::ExecResponseEnvelope& envelope = outcome.response;
    envelope.daemon_session_id.has = result.has_daemon_session_id;
    envelope.daemon_session_id.value = result.daemon_session_id;
    remote_exec::wire::ExecOutputResponse& output = envelope.output;
    output.daemon_instance_id = daemon_instance_id_;
    output.running = result.running;
    output.chunk_id.has = true;
    output.chunk_id.value = make_chunk_id();
    output.wall_time_seconds = wall_time_seconds(result.started_at_ms);
    output.exit_code.has = result.has_exit_code;
    output.exit_code.value = result.exit_code;
    output.original_token_count.has = true;
    const std::uint64_t original_bytes = result.original_output_bytes > 0
                                             ? result.original_output_bytes
                                             : static_cast<std::uint64_t>(result.output.size());
    output.original_token_count.value = approximate_output_token_count(
        original_bytes > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max())
            ? std::numeric_limits<std::size_t>::max()
            : static_cast<std::size_t>(original_bytes)
    );
    output.output = render_output(result.output, max_output_tokens);
    for (std::size_t i = 0U; i < result.warnings.size(); ++i) {
        remote_exec::wire::ExecWarning warning;
        warning.code = result.warnings[i].code;
        warning.message = result.warnings[i].message;
        output.warnings.push_back(warning);
    }
    return outcome;
}

ExecRpcOutcome ExecService::disabled_response() const {
    return catalog_error("exec_disabled", "command execution is disabled by daemon config");
}

ExecRpcOutcome ExecService::busy_response() const {
    return catalog_error("busy", "exec service is busy");
}

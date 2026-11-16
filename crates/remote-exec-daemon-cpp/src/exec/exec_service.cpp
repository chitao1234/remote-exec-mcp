#include "exec/exec_service.h"

#include "mux/mux_ownership.h"
#include <algorithm>
#include <cstdint>
#include <deque>
#include <exception>
#include <future>
#include <sstream>
#include <thread>
#include <utility>
#include <vector>

#include "core/blocking_pool.h"
#include "core/logging.h"
#include "core/text_utils.h"
#include "exec/exec_types.h"
#include "exec/process_session.h"
#include "platform/platform.h"
#include "policy/filesystem_sandbox.h"
#include "rpc/exec_request_utils.h"
#include "rpc/rpc_failures.h"

namespace {

const unsigned long EXIT_DRAIN_IDLE_MS = 250UL;
const unsigned long RETIREMENT_RETRY_MS = 250UL;
const std::size_t CONTROL_QUEUE_LIMIT = 32U;

std::atomic<unsigned long> g_next_session_id(1UL);
std::atomic<std::uint64_t> g_next_touch_order(1ULL);

std::string make_session_id() {
    std::ostringstream out;
    out << "sess_" << platform::monotonic_ms() << "_" << g_next_session_id.fetch_add(1UL);
    return out.str();
}

std::uint64_t make_touch_order() {
    return g_next_touch_order.fetch_add(1ULL);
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

struct ExecControlWork {
    remote_exec::wire::ExecWriteRequest request;
    std::shared_ptr<ExecWriteRequestSpec> prepared;
    ExecCallback done;
    std::shared_ptr<ExecRequestInterest> interest;
    std::size_t offset = 0U;
    bool started = false;
    EventLoop::TimerId timer = 0U;
};
struct ExecStartWork {
    remote_exec::wire::ExecStartRequest request;
    ExecOwner owner;
    std::shared_ptr<ExecStartRequestSpec> prepared;
    ExecCallback done;
    std::shared_ptr<ExecRequestInterest> interest;
    bool running = false;
    std::weak_ptr<ExecSession> victim;
};
struct ExecSession {
    std::string id;
    ExecOwner owner;
    BasicMutex handoff_mutex;
    std::shared_ptr<ExecRequestInterest> creation;
    bool provisional() {
        BasicLockGuard lock(handoff_mutex);
        return creation != nullptr;
    }
    std::unique_ptr<ProcessSession> process;
    std::shared_ptr<ExecReplayLog> output;
    std::atomic<std::uint64_t> last_touched{0U};
    std::uint64_t started_at_ms = 0U;
    bool stdin_open = false;
    bool exited = false;
    bool eof = false;
    bool completed = false;
    bool finalizing = false;
    bool finish_waiting = false;
    std::atomic<bool> stopping{false};
    std::atomic<bool> discard{false};
    bool control_busy = false;
    bool pool_waiting = false;
    bool capture_busy = false;
    bool capture_waiting = false;
    bool capture_eof = false;
    std::string capture;
    std::function<void()> capture_accepted;
    std::atomic<bool> retired{false};
    std::atomic<bool> reader_stop{false};
    int exit_code = 0;
    int exit_signal = 0;
    int output_fd = -1;
    bool output_registered = false;
    EventLoop::TimerId drain_timer = 0U;
    EventLoop::TimerId retirement_timer = 0U;
    std::string decode_carry;
    std::thread exit_waiter;
    std::thread output_reader;
    std::thread stopper;
    bool stop_running = false;
    bool process_cleanup_done = false;
    std::deque<std::shared_ptr<ExecControlWork>> controls;
    std::vector<ExecTerminateCallback> terminations;
    std::vector<std::function<void()>> abandoned;
    std::vector<std::function<void(bool)>> retirement_done;
};

ExecService::ExecService(
    const ExecRequestContext& request,
    const std::string& target,
    const std::string& instance,
    unsigned long stdin_timeout,
    unsigned long max_sessions,
    bool enabled,
    EventLoop* loop,
    BlockingPool* pool,
    const ExecReplayConfig& replay,
    const std::string& replay_id,
    unsigned long max_owner_sessions
)
    : request_(request), target_(target), daemon_instance_id_(instance),
      stdin_write_timeout_ms_(stdin_timeout), max_open_sessions_(max_sessions),
      allow_exec_(enabled), session_loop_(loop), pool_(pool),
      replay_root_(replay, replay_id, instance),
      owner_capacity_(max_owner_sessions ? max_owner_sessions : max_sessions), cancelled_(false) {
}
ExecService::~ExecService() {
    cancel_all();
}
bool ExecService::supports_pty() const {
    return process_session_supports_pty();
}
void ExecService::set_owner_capacity(unsigned long limit) {
    owner_capacity_ = limit;
}
void ExecService::set_retired_callback(const std::function<void(const std::string&)>& callback) {
    retired_callback_ = callback;
}
std::shared_ptr<ExecSession> ExecService::find_session(const std::string& id) const {
    BasicLockGuard lock(mutex_);
    const auto it = sessions_.find(id);
    return it == sessions_.end() ? std::shared_ptr<ExecSession>() : it->second;
}
std::shared_ptr<ExecReplayLog> ExecService::find_output(const std::string& id) const {
    const auto session = find_session(id);
    return session ? session->output : std::shared_ptr<ExecReplayLog>();
}
bool ExecService::adopt_session(const std::string& id, const ExecOwner& owner) {
    const auto session = find_session(id);
    if (!session)
        return false;
    BasicLockGuard lock(session->handoff_mutex);
    if (session->owner != owner || session->discard.load() || session->retired.load()
        || !session->creation || session->creation->cancelled.load()
        || (owner && owner->expired.load()))
        return false;
    session->creation.reset();
    return true;
}
void ExecService::touch_session(const std::string& id) {
    if (const auto session = find_session(id))
        session->last_touched.store(make_touch_order());
}
void ExecService::start_async(
    const remote_exec::wire::ExecStartRequest& request,
    const ExecCallback& done
) {
    start_async(request, ExecOwner(), done);
}
std::shared_ptr<ExecRequestInterest> ExecService::start_async(
    const remote_exec::wire::ExecStartRequest& request,
    const ExecOwner& owner,
    const ExecCallback& done
) {
    const auto work = std::make_shared<ExecStartWork>();
    work->request = request;
    work->owner = owner;
    work->done = done;
    work->interest = std::make_shared<ExecRequestInterest>();
    work->interest->wake = [this]() { session_loop_->post([this]() { admit_starts(); }); };
    session_loop_->post([this, work]() {
        if (!allow_exec_) {
            work->done(disabled_response());
            return;
        }
        if (starts_.size() >= CONTROL_QUEUE_LIMIT) {
            work->done(busy_response());
            return;
        }
        starts_.push_back(work);
        admit_starts();
    });
    return work->interest;
}
void ExecService::admit_starts() {
    for (std::size_t index = 0U; index < starts_.size();) {
        const auto work = starts_[index];
        if (work->running) {
            ++index;
            continue;
        }
        if (cancelled_.load() || work->interest->cancelled.load()
            || (work->owner && work->owner->expired.load())) {
            starts_.erase(starts_.begin() + index);
            work->done(catalog_error("request_timeout", "exec creation was cancelled"));
            continue;
        }
        if (!work->prepared) {
            work->running = true;
            launch_start(work);
            ++index;
            continue;
        }
        std::vector<std::shared_ptr<ExecSession>> sessions;
        {
            BasicLockGuard lock(mutex_);
            for (const auto& entry : sessions_)
                sessions.push_back(entry.second);
        }
        std::size_t pending = 0U, same_pending = 0U, same = 0U;
        for (const auto& start : starts_)
            if (start->running && start->prepared) {
                ++pending;
                if (start->owner == work->owner)
                    ++same_pending;
            }
        for (const auto& session : sessions)
            if (session->owner == work->owner)
                ++same;
        const bool global_full = sessions.size() + pending >= max_open_sessions_;
        const bool owner_full = same + same_pending >= owner_capacity_;
        if (global_full || owner_full) {
            if (const auto victim = work->victim.lock()) {
                if (find_session(victim->id)) {
                    ++index;
                    continue;
                }
                work->victim.reset();
            }
            std::shared_ptr<ExecSession> victim;
            for (const auto& session : sessions) {
                if (session->owner != work->owner || (session->stopping && !session->completed)
                    || session->retired || session->provisional())
                    continue;
                if (!victim || (session->completed && !victim->completed)
                    || (session->completed == victim->completed
                        && session->last_touched.load() < victim->last_touched.load()))
                    victim = session;
            }
            if (victim) {
                work->victim = victim;
                const bool detached = !victim->output->has_subscribers();
                if (victim->completed && detached)
                    retire_session(victim->id, true);
                else
                    stop_session(victim, detached);
                // Stop/ACK completion wakes admission; do not claim another victim for this
                // request.
                if (find_session(victim->id)) {
                    ++index;
                    continue;
                }
                continue;
            }
            bool cleaning = false;
            for (const auto& session : sessions)
                if (session->owner == work->owner && session->stopping)
                    cleaning = true;
            if (cleaning || same_pending) {
                ++index;
                continue;
            }
            starts_.erase(starts_.begin() + index);
            auto error =
                catalog_error("exec_session_limit_exceeded", "too many open exec sessions");
            error.error.details =
                Json{{"limit", owner_full ? "broker" : "daemon"}, {"resource", "sessions"}};
            work->done(error);
            continue;
        }
        work->running = true;
        launch_start(work);
        ++index;
    }
    check_owner_evictions();
}
void ExecService::launch_start(const std::shared_ptr<ExecStartWork>& work) {
    const bool preparing = !work->prepared;
    const bool posted = pool_->post([this, work, preparing]() {
        std::shared_ptr<ExecSession> session;
        std::shared_ptr<ExecStartRequestSpec> prepared;
        ExecRpcOutcome error;
        try {
            if (preparing)
                prepared = std::make_shared<ExecStartRequestSpec>(
                    prepare_exec_start_request(request_, work->request)
                );
            else
                session = spawn_session(*work->prepared);
        } catch (...) {
            error = outcome_from_exception("exec/start", std::current_exception());
        }
        if (preparing && prepared) {
            session_loop_->post([this, work, prepared]() {
                work->running = false;
                work->prepared = prepared;
                admit_starts();
            });
            return;
        }
        session_loop_->post([this, work, session, error]() {
            const auto found = std::find(starts_.begin(), starts_.end(), work);
            if (found != starts_.end())
                starts_.erase(found);
            if (!session)
                work->done(error);
            else {
                session->owner = work->owner;
                session->creation = work->interest;
                {
                    BasicLockGuard lock(mutex_);
                    sessions_[session->id] = session;
                }
                start_exit_waiter(session);
                attach_output(session);
                if (cancelled_.load() || work->interest->cancelled.load()
                    || (work->owner && work->owner->expired.load())) {
                    stop_session(session, true);
                    work->done(catalog_error("request_timeout", "exec creation was cancelled"));
                } else
                    work->done(acknowledgement(session));
            }
            admit_starts();
        });
    });
    if (!posted) {
        work->running = false;
        pool_->when_available([this]() { session_loop_->post([this]() { admit_starts(); }); });
    }
}
std::shared_ptr<ExecSession> ExecService::spawn_session(const ExecStartRequestSpec& spec) {
    const auto session = std::make_shared<ExecSession>();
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
    return session;
}
std::shared_ptr<ExecRequestInterest> ExecService::write_async(
    const remote_exec::wire::ExecWriteRequest& request,
    const ExecCallback& done,
    unsigned long timeout_ms
) {
    const auto work = std::make_shared<ExecControlWork>();
    work->request = request;
    work->done = done;
    work->interest = std::make_shared<ExecRequestInterest>();
    work->interest->wake = [this, request]() {
        session_loop_->post([this, request]() {
            if (const auto session = find_session(request.daemon_session_id))
                pump_controls(session);
        });
    };
    session_loop_->post([this, work, timeout_ms]() {
        const auto session = find_session(work->request.daemon_session_id);
        if (!session || session->stopping) {
            work->done(catalog_error("unknown_session", "Unknown daemon session"));
            return;
        }
        if (session->controls.size() >= CONTROL_QUEUE_LIMIT) {
            work->done(busy_response());
            return;
        }
        try {
            work->prepared =
                std::make_shared<ExecWriteRequestSpec>(prepare_exec_write_request(work->request));
        } catch (...) {
            work->done(outcome_from_exception("exec/write", std::current_exception()));
            return;
        }
        session->last_touched.store(make_touch_order());
        const std::weak_ptr<ExecSession> weak = session;
        work->timer = session_loop_->add_timer(
            platform::monotonic_ms() + std::min(timeout_ms, stdin_write_timeout_ms_),
            [this, weak, work]() {
                work->interest->cancelled.store(true);
                if (const auto held = weak.lock()) {
                    if (!held->controls.empty() && held->controls.front() == work && work->started)
                        stop_session(held, false);
                    pump_controls(held);
                }
            }
        );
        session->controls.push_back(work);
        pump_controls(session);
    });
    return work->interest;
}
void ExecService::finish_control(
    const std::shared_ptr<ExecSession>& session,
    const ExecRpcOutcome& result
) {
    if (session->controls.empty())
        return;
    const auto work = session->controls.front();
    session->controls.pop_front();
    session_loop_->cancel_timer(work->timer);
    session->control_busy = false;
    work->done(result);
    pump_controls(session);
    maybe_complete(session);
}
void ExecService::pump_controls(const std::shared_ptr<ExecSession>& session) {
    if (session->retired || session->controls.empty())
        return;
    if (session->control_busy) {
        if (session->controls.front()->interest->cancelled.load() && !session->stopping.load())
            stop_session(session, false);
        return;
    }
    const auto work = session->controls.front();
    if (work->interest->cancelled.load() || session->stopping) {
        const bool partial = work->offset != 0U;
        if (partial)
            session->stopping = true;
        finish_control(
            session,
            catalog_error("stdin_write_timeout", "stdin control was cancelled or timed out")
        );
        if (partial)
            stop_session(session, false);
        return;
    }
    try {
        work->started = true;
        const auto& spec = *work->prepared;
        if (!spec.chars.empty() && !session->stdin_open)
            throw StdinClosedError("stdin is closed");
        if (spec.pty_size.present && !work->offset)
            session->process->resize_pty(spec.pty_size.rows, spec.pty_size.cols);
#ifndef _WIN32
        for (unsigned batch = 0U; batch < 4U && work->offset < spec.chars.size(); ++batch) {
            const auto count = session->process->write_stdin_some(
                spec.chars.data() + work->offset,
                std::min<std::size_t>(65536U, spec.chars.size() - work->offset)
            );
            work->offset += count;
            if (!count)
                break;
        }
        if (work->offset < spec.chars.size()) {
            update_output_interest(session);
            return;
        }
        finish_control(session, acknowledgement(session));
        update_output_interest(session);
#else
        if (spec.chars.empty()) {
            finish_control(session, acknowledgement(session));
            return;
        }
        session->control_busy = true;
        const bool posted = pool_->post([this, session, work, spec]() {
            ExecRpcOutcome result;
            try {
                session->process->write_stdin(spec.chars);
                result = acknowledgement(session);
            } catch (...) {
                result = outcome_from_exception("exec/write", std::current_exception());
            }
            session_loop_->post([this, session, result]() {
                if (result.has_error && result.error.code == "stdin_write_timeout")
                    stop_session(session, false);
                finish_control(session, result);
            });
        });
        if (!posted) {
            session->control_busy = false;
            if (!session->pool_waiting) {
                session->pool_waiting = true;
                pool_->when_available([this, session]() {
                    session_loop_->post([this, session]() {
                        session->pool_waiting = false;
                        pump_controls(session);
                    });
                });
            }
        }
#endif
    } catch (...) {
        finish_control(session, outcome_from_exception("exec/write", std::current_exception()));
    }
}
void ExecService::terminate_async(const std::string& id, const ExecTerminateCallback& done) {
    session_loop_->post([this, id, done]() {
        const auto session = find_session(id);
        if (!session) {
            done(false, "Unknown daemon session");
            return;
        }
        session->terminations.push_back(done);
        stop_session(session, false);
    });
}
void ExecService::abandon_async(const std::string& id, const std::function<void()>& done) {
    session_loop_->post([this, id, done]() {
        const auto session = find_session(id);
        if (!session) {
            done();
            return;
        }
        session->abandoned.push_back(done);
        stop_session(session, true);
    });
}
void ExecService::stop_session(const std::shared_ptr<ExecSession>& session, bool discard) {
    if (discard)
        session->discard.store(true);
    session->stopping = true;
    session->stdin_open = false;
    pump_controls(session);
    if (!session->stop_running && !session->process_cleanup_done) {
        session->stop_running = true;
        session->stopper = std::thread([this, session]() {
            session->process->terminate_descendants();
            session->process->terminate();
            session_loop_->post([this, session]() {
                if (session->stopper.joinable())
                    session->stopper.join();
                session->stop_running = false;
                session->process_cleanup_done = true;
                drain_session(session);
                maybe_complete(session);
            });
        });
    }
    maybe_complete(session);
}
void ExecService::attach_output(const std::shared_ptr<ExecSession>& session) {
#ifndef _WIN32
    update_output_interest(session);
#else
    session->output_reader = std::thread([this, session]() {
        for (;;) {
            bool eof = false;
            std::string text;
            try {
                text = session->process->read_output(true, &eof, &session->decode_carry);
            } catch (...) {
                session->output->fail("failed to read exec output");
                eof = true;
            }
            if (eof)
                text += session->process->flush_carry(&session->decode_carry);
            // One bounded batch waits for capture acceptance before another read.
            const auto accepted = std::make_shared<std::promise<void>>();
            auto ready = accepted->get_future();
            session_loop_->post([this, session, text, eof, accepted]() {
                if (session->retired) {
                    accepted->set_value();
                    return;
                }
                session->capture = text;
                session->capture_eof = eof;
                session->capture_accepted = [accepted]() { accepted->set_value(); };
                capture_output(session);
            });
            while (ready.wait_for(std::chrono::milliseconds(100)) != std::future_status::ready
                   && !session->reader_stop.load()) {
            }
            if (eof || session->reader_stop.load())
                break;
        }
    });
#endif
}
void ExecService::update_output_interest(const std::shared_ptr<ExecSession>& session) {
#ifdef _WIN32
    (void)session;
#else
    if (session->output_fd < 0 || session->retired)
        return;
    int events = (session->eof || session->capture_busy || session->capture_waiting) ? 0 : IO_READ;
    if (!session->controls.empty() && !session->stopping)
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
#endif
}
void ExecService::capture_output(const std::shared_ptr<ExecSession>& session) {
    if (session->capture_busy || session->capture_waiting)
        return;
    if (session->capture.empty() && !session->capture_eof) {
        if (session->capture_accepted) {
            const auto done = session->capture_accepted;
            session->capture_accepted = {};
            done();
        }
        update_output_interest(session);
        return;
    }
    session->capture_busy = true;
    const bool posted = pool_->post([this, session]() {
        const bool ok = session->capture.empty() || session->output->append(session->capture);
        session_loop_->post([this, session, ok]() {
            session->capture_busy = false;
            session->capture.clear();
            if (session->capture_eof) {
                session->eof = true;
                session->capture_eof = false;
            }
            if (session->capture_accepted) {
                const auto done = session->capture_accepted;
                session->capture_accepted = {};
                done();
            }
            if (!ok) {
                session->output->fail("failed to capture exec output");
                stop_session(session, false);
            }
            update_output_interest(session);
            maybe_complete(session);
        });
    });
    if (!posted) {
        session->capture_busy = false;
        session->capture_waiting = true;
        pool_->when_available([this, session]() {
            session_loop_->post([this, session]() {
                session->capture_waiting = false;
                capture_output(session);
            });
        });
    }
    update_output_interest(session);
}
void ExecService::drain_session(const std::shared_ptr<ExecSession>& session) {
    if (session->retired)
        return;
#ifndef _WIN32
    if (!session->eof && !session->capture_busy && !session->capture_waiting) {
        bool eof = false;
        try {
            session->capture = session->process->read_output(false, &eof, &session->decode_carry);
            if (eof)
                session->capture += session->process->flush_carry(&session->decode_carry);
            session->capture_eof = eof;
            capture_output(session);
        } catch (...) {
            session->output->fail("failed to read exec output");
            session->eof = true;
            stop_session(session, false);
        }
    }
    update_output_interest(session);
#endif
    maybe_complete(session);
}
void ExecService::start_exit_waiter(const std::shared_ptr<ExecSession>& session) {
    session->exit_waiter = std::thread([this, session]() {
        int code = 1, signal = 0;
        session->process->wait_for_exit(&code, &signal);
        session_loop_->post([this, session, code, signal]() {
            if (session->retired)
                return;
            session->exited = true;
            session->exit_code = code;
            session->exit_signal = signal;
            if (!session->eof)
                session->drain_timer = session_loop_->add_timer(
                    platform::monotonic_ms() + EXIT_DRAIN_IDLE_MS,
                    [this, session]() {
                        session->drain_timer = 0U;
                        // Cleanup is an owned job, not a best-effort ordinary pool post.
                        stop_session(session, session->discard);
                    }
                );
            if (session->eof)
                stop_session(session, session->discard);
            drain_session(session);
        });
    });
}
void ExecService::maybe_complete(const std::shared_ptr<ExecSession>& session) {
    if (session->retired)
        return;
    if (session->exited && session->eof && !session->process_cleanup_done
        && !session->stop_running) {
        stop_session(session, session->discard);
        return;
    }
    if (session->exited && session->eof && !session->control_busy && !session->stop_running
        && !session->capture_busy && !session->capture_waiting) {
        if (!session->completed) {
            if (session->finalizing || session->finish_waiting)
                return;
            session->finalizing = true;
            const bool posted = pool_->post([this, session]() {
                session->output->finish(
                    session->exit_code,
                    session->exit_signal,
                    platform::monotonic_ms() - session->started_at_ms
                );
                session_loop_->post([this, session]() {
                    session->finalizing = false;
                    session->completed = true;
                    detach_output(session);
                    complete_terminations(session);
                    maybe_complete(session);
                });
            });
            if (!posted) {
                session->finalizing = false;
                session->finish_waiting = true;
                pool_->when_available([this, session]() {
                    session_loop_->post([this, session]() {
                        session->finish_waiting = false;
                        maybe_complete(session);
                    });
                });
            }
            return;
        }
        if (session->discard)
            retire_session(session->id, true);
    }
}
void ExecService::complete_terminations(const std::shared_ptr<ExecSession>& session) {
    const auto callbacks = session->terminations;
    session->terminations.clear();
    for (const auto& done : callbacks)
        done(true, "");
}
void ExecService::join_exit_waiter(const std::shared_ptr<ExecSession>& session) {
    if (session->exit_waiter.joinable())
        session->exit_waiter.join();
}
void ExecService::detach_output(const std::shared_ptr<ExecSession>& session) {
    if (session->output_registered) {
        session_loop_->remove(session->output_fd);
        session->output_registered = false;
    }
}
void ExecService::retire_finished(const std::string& id) {
    session_loop_->post([this, id]() { retire_session(id, false); });
}
void ExecService::retire_finished_async(
    const std::string& id,
    const std::function<void(bool)>& done
) {
    session_loop_->post([this, id, done]() {
        const auto session = find_session(id);
        if (!session) {
            done(true);
            return;
        }
        if (!session->completed) {
            done(false);
            return;
        }
        session->retirement_done.push_back(done);
        retire_session(id, false);
    });
}
void ExecService::retire_session(const std::string& id, bool abandoned) {
    const auto session = find_session(id);
    if (!session || session->retired || !session->completed || session->control_busy
        || session->stop_running)
        return;
    session->retired = true;
    detach_output(session);
    if (session->drain_timer)
        session_loop_->cancel_timer(session->drain_timer);
    session->output->mark_discard();
    join_exit_waiter(session);
    if (session->output_reader.joinable())
        session->output_reader.join();
    (void)abandoned;
    finish_retirement(session);
}
void ExecService::finish_retirement(const std::shared_ptr<ExecSession>& session) {
    const bool posted = pool_->post([this, session]() {
        const bool removed = session->output->discard_files();
        session_loop_->post([this, session, removed]() {
            if (!removed) {
                session->retirement_timer = session_loop_->add_timer(
                    platform::monotonic_ms() + RETIREMENT_RETRY_MS,
                    [this, session]() {
                        session->retirement_timer = 0U;
                        finish_retirement(session);
                    }
                );
                return;
            }
            {
                BasicLockGuard lock(mutex_);
                sessions_.erase(session->id);
            }
            if (retired_callback_)
                retired_callback_(session->id);
            for (const auto& done : session->abandoned)
                done();
            session->abandoned.clear();
            for (const auto& done : session->retirement_done)
                done(true);
            session->retirement_done.clear();
            admit_starts();
            check_owner_evictions();
        });
    });
    if (!posted)
        pool_->when_available([this, session]() {
            session_loop_->post([this, session]() { finish_retirement(session); });
        });
}
void ExecService::evict_owner_async(const ExecOwner& owner, const std::function<void()>& done) {
    session_loop_->post([this, owner, done]() {
        owner_evictions_.push_back({owner, done});
        for (const auto& work : starts_)
            if (work->owner == owner)
                work->interest->cancelled.store(true);
        std::vector<std::shared_ptr<ExecSession>> sessions;
        {
            BasicLockGuard lock(mutex_);
            for (const auto& entry : sessions_)
                if (entry.second->owner == owner)
                    sessions.push_back(entry.second);
        }
        for (const auto& session : sessions)
            stop_session(session, true);
        admit_starts();
        check_owner_evictions();
    });
}
void ExecService::check_owner_evictions() {
    for (auto it = owner_evictions_.begin(); it != owner_evictions_.end();) {
        bool alive = false;
        for (const auto& work : starts_)
            if (work->owner == it->first)
                alive = true;
        {
            BasicLockGuard lock(mutex_);
            for (const auto& entry : sessions_)
                if (entry.second->owner == it->first)
                    alive = true;
        }
        if (alive)
            ++it;
        else {
            const auto done = it->second;
            it = owner_evictions_.erase(it);
            if (done)
                done();
        }
    }
}
void ExecService::cancel_all() {
    if (cancelled_.exchange(true))
        return;
    std::vector<std::shared_ptr<ExecSession>> sessions;
    {
        BasicLockGuard lock(mutex_);
        for (const auto& entry : sessions_)
            sessions.push_back(entry.second);
        sessions_.clear();
    }
    for (const auto& session : sessions) {
        if (session->retirement_timer)
            session_loop_->cancel_timer(session->retirement_timer);
        session->reader_stop.store(true);
        session->process->terminate();
        join_exit_waiter(session);
        if (session->output_reader.joinable())
            session->output_reader.join();
        if (session->stopper.joinable())
            session->stopper.join();
        // Production stops loop threads before final teardown; pending reader
        // handoffs are released while the loop is still alive in normal stop.
        detach_output(session);
        session->output->mark_discard();
    }
}

ExecRpcOutcome ExecService::acknowledgement(
    const std::shared_ptr<ExecSession>& session,
    const std::vector<ExecSessionWarning>& warnings
) const {
    ExecRpcOutcome outcome;
    outcome.response.daemon_session_id = session->id;
    outcome.response.daemon_instance_id = daemon_instance_id_;
    for (const auto& entry : warnings) {
        remote_exec::wire::ExecWarning warning;
        warning.code = entry.code;
        warning.message = entry.message;
        outcome.response.warnings.push_back(warning);
    }
    return outcome;
}

ExecRpcOutcome ExecService::disabled_response() const {
    return catalog_error("exec_disabled", "command execution is disabled by daemon config");
}

ExecRpcOutcome ExecService::busy_response() const {
    return catalog_error("busy", "exec service is busy");
}

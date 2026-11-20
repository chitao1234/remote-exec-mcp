#include "exec/exec_service.h"
#include "core/utf8_text.h"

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

const unsigned long RETIREMENT_MIN_RETRY_MS = 250UL;
const unsigned long RETIREMENT_MAX_RETRY_MS = 5000UL;
const std::size_t CONTROL_QUEUE_LIMIT = 32U;
const unsigned long INTERRUPT_GRACE_MS = 250UL;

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

ExecRpcOutcome request_availability(
    const ExecOwner& owner,
    const std::shared_ptr<MuxConnectionLease>& lease
) {
    if (!owner || owner->expired.load())
        return catalog_error("unavailable", "broker resource owner has expired");
    if (lease && (!lease->valid.load() || lease->owner != owner))
        return catalog_error("unavailable", "broker connection was replaced or disconnected");
    return ExecRpcOutcome();
}

ExecRpcOutcome outcome_from_exception(const char* route, std::exception_ptr error) {
    try {
        if (error) {
            std::rethrow_exception(error);
        }
    } catch (const SessionLimitError& ex) {
        log_message(LOG_WARN, "exec_service", std::string(route) + " rejected: " + ex.what());
        ExecRpcOutcome outcome = catalog_error("exec_session_limit_exceeded", ex.what());
        outcome.error.quota.has = true;
        outcome.error.quota.value.scope = "daemon";
        outcome.error.quota.value.resource = "sessions";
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
    enum class Kind { Write, Poll, InterruptCandidate };
    enum class Phase { Queued, Active, WaitingPool, Running, Finished };
    std::shared_ptr<ExecWriteRequestSpec> prepared;
    ExecCallback done;
    std::function<void(const std::shared_ptr<ExecControlWork>&)> ready;
    ExecCallback consumed;
    std::shared_ptr<ExecRpcOutcome> failure;
    std::weak_ptr<ExecSession> session;
    std::uint64_t expected = 0U;
    std::uint64_t received = 0U;
    std::string carry;
    bool last_was_cr = false;
    bool input_finished = false;
    Kind kind = Kind::Write;
    std::uint64_t deadline = 0U;
    std::atomic<bool> input_started{false};
    std::shared_ptr<ExecRequestInterest> interest;
    std::shared_ptr<MuxConnectionLease> lease;
    std::size_t offset = 0U;
    Phase phase = Phase::Queued;
    EventLoop::Timer timer;
};
struct ExecStartWork {
    remote_exec::wire::ExecOpen request;
    ExecOwner owner;
    std::shared_ptr<MuxConnectionLease> lease;
    std::shared_ptr<ExecStartRequestSpec> prepared;
    ExecCallback done;
    std::shared_ptr<ExecRequestInterest> interest;
    bool running = false;
    std::weak_ptr<ExecSession> victim;
};
struct ExecCaptureBatch {
    std::string bytes;
    bool eof = false;
    std::string failure;
    std::shared_ptr<ExecCaptureAcceptance> acceptance;
};
struct ExecCleanupWork {
    enum class Phase { Running, Complete };
    Phase phase = Phase::Running;
    std::thread worker;
    std::string failure;
};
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
struct ExecCloseRequest {
    remote_exec::wire::ExecCloseCause cause;
    EventLoop::Timer interrupt_grace;
};
struct ExecFinalizeWork {
    remote_exec::wire::SourceTerminal terminal;
};
struct ExecRetirementWork {
    enum class Policy { Committed, Abandon };
    Policy policy = Policy::Committed;
    enum class Phase { Waiting, Deleting, Retry };
    Phase phase = Phase::Waiting;
    EventLoop::Timer retry;
    unsigned long retry_delay_ms = RETIREMENT_MIN_RETRY_MS;
    std::vector<std::function<void(bool)>> done;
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
    bool accepts_stdin = false; // Immutable launch capability, not a lifecycle mirror.
    bool output_finished = false;
    std::shared_ptr<const ProcessExitResult> process_exit;
    std::shared_ptr<ExecCloseRequest> close;
    std::shared_ptr<ExecCaptureBatch> capture;
    std::shared_ptr<ExecCleanupWork> cleanup;
    std::shared_ptr<ExecCleanupWork> output_finish;
    std::shared_ptr<ExecFinalizeWork> finalize;
    std::shared_ptr<ExecRetirementWork> retirement;
    std::shared_ptr<ExecReaderWork> reader;
    std::shared_ptr<const remote_exec::wire::Error> capture_failure;
    int output_fd = -1;
    bool output_registered = false;
    EventLoop::Timer drain_timer;
    std::string decode_carry;
    std::thread exit_waiter;
    std::deque<std::shared_ptr<ExecControlWork>> controls;
};

// A child is launch-owned until its event-loop callback installs the source.
// Shutdown may discard that callback after draining accepted pool work.
struct ExecLaunch {
    std::shared_ptr<ExecSession> session = std::make_shared<ExecSession>();
    ~ExecLaunch() {
        if (!session)
            return;
        if (session->process) {
            // No reader, exit observer or control operation has been installed.
            session->process->cancel_output();
            try {
                session->process->terminate();
            } catch (const std::exception& error) {
                log_message(LOG_WARN, "exec_cleanup", error.what());
            }
            session->process->close_io();
        }
        if (session->output) {
            session->output->stop_io();
            session->output->discard_files();
        }
    }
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
      allow_exec_(enabled), session_loop_(loop), pool_(pool), replay_root_(replay, replay_id),
      owner_capacity_(max_owner_sessions ? max_owner_sessions : max_sessions), cancelled_(false) {
}
ExecService::~ExecService() {
    cancel_all();
}
bool ExecService::supports_pty() const {
    return process_session_supports_pty();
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
std::shared_ptr<ExecSession> ExecService::authorized_session(
    const std::string& id,
    const ExecOwner& owner,
    remote_exec::wire::Error* error,
    const std::shared_ptr<MuxConnectionLease>& lease
) const {
    const auto available = request_availability(owner, lease);
    if (available.has_error) {
        *error = available.error;
        return {};
    }
    const auto session = find_session(id);
    if (!session) {
        *error = catalog_error("unknown_session", "Unknown daemon session").error;
        return {};
    }
    if (session->owner != owner) {
        *error = catalog_error("unauthorized", "session belongs to another broker").error;
        return {};
    }
    return session;
}
std::shared_ptr<ExecReplayLog> ExecService::authorized_output(
    const std::string& id,
    const ExecOwner& owner,
    remote_exec::wire::Error* error
) const {
    const auto session = authorized_session(id, owner, error);
    if (!session)
        return {};
    if (session->output->discarded()) {
        *error = catalog_error("unknown_session", "Unknown daemon session").error;
        return {};
    }
    return session->output;
}
bool ExecService::adopt_session(
    const std::string& id,
    const ExecOwner& owner,
    const std::shared_ptr<MuxConnectionLease>& lease
) {
    if (request_availability(owner, lease).has_error)
        return false;
    const auto session = find_session(id);
    if (!session)
        return false;
    BasicLockGuard lock(session->handoff_mutex);
    if (session->owner != owner || session->output->discarded() || !session->creation
        || session->creation->cancelled.load() || (owner && owner->expired.load()))
        return false;
    session->creation.reset();
    return true;
}
std::shared_ptr<ExecRequestInterest> ExecService::start_async(
    remote_exec::wire::ExecOpen request,
    const ExecOwner& owner,
    const ExecCallback& done,
    const std::shared_ptr<MuxConnectionLease>& lease
) {
    const auto work = std::make_shared<ExecStartWork>();
    work->request = std::move(request);
    work->owner = owner;
    work->lease = lease;
    work->done = done;
    work->interest = std::make_shared<ExecRequestInterest>();
    work->interest->wake = [this]() { session_loop_->post([this]() { admit_starts(); }); };
    session_loop_->post([this, work]() {
        const auto available = request_availability(work->owner, work->lease);
        if (available.has_error) {
            work->done(available);
            return;
        }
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
#ifdef REMOTE_EXEC_CPP_TESTING
bool ExecService::process_exited_for_testing(const std::string& id) const {
    const auto session = find_session(id);
    return session && session->process_exit;
}

std::weak_ptr<const ExecStartRequestSpec> ExecService::waiting_start_for_testing(
    const std::shared_ptr<ExecRequestInterest>& interest,
    std::size_t* wire_bytes
) const {
    for (const auto& work : starts_)
        if (work->interest == interest && !work->running) {
            const auto start = work->request.as_start();
            *wire_bytes = start ? start->cmd.capacity() : 0U;
            return work->prepared;
        }
    return {};
}
#endif
void ExecService::admit_starts() {
    for (std::size_t index = 0U; index < starts_.size();) {
        const auto work = starts_[index];
        if (work->running) {
            ++index;
            continue;
        }
        const auto available = request_availability(work->owner, work->lease);
        if (cancelled_.load() || work->interest->cancelled.load() || available.has_error) {
            starts_.erase(starts_.begin() + index);
            work->done(
                available.has_error
                    ? available
                    : catalog_error("request_timeout", "exec creation was cancelled")
            );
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
                if (session->owner != work->owner || session->close || session->retirement
                    || session->provisional())
                    continue;
                if (!victim || (session->output->terminal() && !victim->output->terminal())
                    || (bool(session->output->terminal()) == bool(victim->output->terminal())
                        && session->last_touched.load() < victim->last_touched.load()))
                    victim = session;
            }
            if (victim) {
                work->victim = victim;
                const bool detached = !victim->output->has_subscribers();
                if (victim->output->terminal() && detached)
                    stop_session(victim, true, remote_exec::wire::ExecCloseCause::CapacityEvicted);
                else
                    stop_session(
                        victim,
                        detached,
                        remote_exec::wire::ExecCloseCause::CapacityEvicted
                    );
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
                if (session->owner == work->owner && (session->close || session->retirement))
                    cleaning = true;
            if (cleaning || same_pending) {
                ++index;
                continue;
            }
            starts_.erase(starts_.begin() + index);
            auto error =
                catalog_error("exec_session_limit_exceeded", "too many open exec sessions");
            error.error.quota.has = true;
            error.error.quota.value.scope = owner_full ? "broker" : "daemon";
            error.error.quota.value.resource = "sessions";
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
    if (cancelled_.load() || work->interest->cancelled.load()
        || request_availability(work->owner, work->lease).has_error) {
        work->running = false;
        admit_starts();
        return;
    }
    const bool preparing = !work->prepared;
    const bool posted = pool_->post([this, work, preparing]() {
        std::shared_ptr<ExecLaunch> launch;
        std::shared_ptr<ExecStartRequestSpec> prepared;
        ExecRpcOutcome error;
        try {
            error = request_availability(work->owner, work->lease);
            if (!error.has_error && (cancelled_.load() || work->interest->cancelled.load()))
                error = catalog_error("request_timeout", "exec creation was cancelled");
            // A queued pool job may outlive the connection which admitted it.
            if (!error.has_error) {
                if (preparing) {
                    // Own the immutable wire payload only through preparation.
                    // Capacity waits retain the validated spawn inputs alone.
                    const auto request = std::move(work->request);
                    const auto start = request.as_start();
                    if (!start)
                        throw ExecRequestFailure(
                            remote_exec::contract::ErrorKind::InvalidInput,
                            "bad_request",
                            "exec start requires a Start payload"
                        );
                    prepared = std::make_shared<ExecStartRequestSpec>(
                        prepare_exec_start_request(request_, *start)
                    );
                } else {
                    // Keep the nonempty prepared pointer as the existing spawn
                    // reservation, but consume its strings on this worker.
                    launch = spawn_session(std::move(*work->prepared));
#ifdef REMOTE_EXEC_CPP_TESTING
                    if (spawned_for_testing)
                        spawned_for_testing(launch->session->output);
#endif
                }
            }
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
        session_loop_->post([this, work, launch, error]() {
            const auto found = std::find(starts_.begin(), starts_.end(), work);
            if (found != starts_.end())
                starts_.erase(found);
            work->prepared.reset();
            if (!launch)
                work->done(error);
            else {
                const auto session = launch->session;
                session->owner = work->owner;
                session->creation = work->interest;
                {
                    BasicLockGuard lock(mutex_);
                    sessions_[session->id] = session;
                }
                launch->session.reset(); // The service now owns physical cleanup.
                start_exit_waiter(session);
                attach_output(session);
                const auto available = request_availability(work->owner, work->lease);
                if (cancelled_.load() || work->interest->cancelled.load() || available.has_error) {
                    stop_session(
                        session,
                        true,
                        work->owner && work->owner->expired.load()
                            ? remote_exec::wire::ExecCloseCause::OwnerExpired
                            : remote_exec::wire::ExecCloseCause::Cancelled
                    );
                    work->done(
                        available.has_error
                            ? available
                            : catalog_error("request_timeout", "exec creation was cancelled")
                    );
                } else
                    work->done(acknowledgement(session));
            }
            admit_starts();
        });
    });
    if (!posted) {
        // The retained start owns its one admission retry, including its spawn
        // reservation. Other admission wakes cannot submit it a second time.
        pool_->when_available([this, work]() {
            session_loop_->post([this, work]() { launch_start(work); });
        });
    }
}
std::shared_ptr<ExecLaunch> ExecService::spawn_session(ExecStartRequestSpec spec) {
    const auto launch = std::make_shared<ExecLaunch>();
    const auto session = launch->session;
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
    // A successfully spawned child remains launch-owned until replay/setup
    // installs it in the source registry.
    std::string().swap(spec.cmd);
    session->output = replay_root_.open();
    session->output->configure_io(session_loop_, pool_);
    session->started_at_ms = platform::monotonic_ms();
    session->output_fd = session->process->output_fd();
    session->accepts_stdin = spec.tty_requested;
    session->last_touched.store(make_touch_order());
    return launch;
}
std::shared_ptr<ExecRequestInterest> ExecService::open_input_async(
    const remote_exec::wire::ExecWriteStart& request,
    const ExecOwner& owner,
    const std::function<void(const std::shared_ptr<ExecControlWork>&)>& ready,
    const ExecCallback& done,
    unsigned long timeout_ms,
    const std::shared_ptr<MuxConnectionLease>& lease
) {
    const auto interest = std::make_shared<ExecRequestInterest>();
    const auto work = std::make_shared<ExecControlWork>();
    work->deadline = platform::monotonic_ms() + timeout_ms;
    const std::weak_ptr<ExecControlWork> weak = work;
    interest->wake = [this, weak]() {
        session_loop_->post([this, weak]() {
            if (const auto input = weak.lock()) {
                if (input->kind != ExecControlWork::Kind::Write)
                    finish_input_async(input);
                else if (const auto session = input->session.lock())
                    pump_controls(session);
            }
        });
    };
    session_loop_->post([this, request, owner, ready, done, interest, timeout_ms, lease, work]() {
        ExecRpcOutcome result;
        const auto session =
            authorized_session(request.daemon_session_id, owner, &result.error, lease);
        if (!session) {
            result.has_error = true;
            done(result);
            return;
        }
        if (interest->cancelled.load()) {
            done(catalog_error("request_timeout", "exec control was cancelled"));
            return;
        }
        if (session->retirement) {
            done(catalog_error("unknown_session", "Unknown daemon session"));
            return;
        }
        work->done = done;
        work->ready = ready;
        work->interest = interest;
        work->lease = lease;
        work->session = session;
        work->expected = request.content_bytes;
        if (!request.pty_size.has) {
            if (request.content_bytes == 0U)
                work->kind = ExecControlWork::Kind::Poll;
            else if (!session->accepts_stdin
                     && (request.content_bytes == 1U || request.content_bytes == 2U
                         || request.content_bytes == 6U))
                work->kind = ExecControlWork::Kind::InterruptCandidate;
        }
        try {
            work->prepared =
                std::make_shared<ExecWriteRequestSpec>(prepare_exec_write_request(request));
        } catch (...) {
            done(outcome_from_exception("exec/write", std::current_exception()));
            return;
        }
        session->last_touched.store(make_touch_order());
        // Polls and interrupt candidates don't need a physical input lease.
        if (work->kind != ExecControlWork::Kind::Write) {
            auto admitted = std::move(work->ready);
            admitted(work);
            return;
        }
        if (session->close || session->process_exit) {
            done(catalog_error("unknown_session", "Unknown daemon session"));
            return;
        }
        if (request.content_bytes && !session->accepts_stdin) {
            done(catalog_error("stdin_closed", "stdin is closed"));
            return;
        }
        if (session->controls.size() >= CONTROL_QUEUE_LIMIT) {
            done(busy_response());
            return;
        }
        const std::weak_ptr<ExecSession> weak = session;
        work->timer = session_loop_->add_timer(
            platform::monotonic_ms() + std::min(timeout_ms, stdin_write_timeout_ms_),
            [this, weak, work](EventLoop::TimerKey fired) {
                if (!work->timer.consume(fired))
                    return;
                work->interest->cancelled.store(true);
                if (const auto held = weak.lock())
                    pump_controls(held);
            }
        );
        session->controls.push_back(work);
        pump_controls(session);
    });
    return interest;
}

void ExecService::write_input_async(
    const std::shared_ptr<ExecControlWork>& work,
    std::string bytes,
    const ExecCallback& consumed
) {
    const auto incoming = std::make_shared<std::string>(std::move(bytes));
    session_loop_->post([this, work, incoming, consumed]() {
        auto bytes = std::move(*incoming);
        const auto session = work->session.lock();
        if (work->kind == ExecControlWork::Kind::InterruptCandidate) {
            if (work->phase == ExecControlWork::Phase::Finished || work->interest->cancelled.load())
                return;
            if (bytes.size() > work->expected - work->received) {
                work->failure = std::make_shared<ExecRpcOutcome>(
                    catalog_error("bad_request", "exec input exceeds its declared length")
                );
                finish_input_async(work);
                return;
            }
            work->carry.append(bytes);
            work->received += bytes.size();
            consumed(ExecRpcOutcome());
            return;
        }
        if (!session || session->controls.empty() || session->controls.front() != work)
            return;
        if (work->phase != ExecControlWork::Phase::Active || work->consumed
            || work->input_finished) {
            work->failure = std::make_shared<ExecRpcOutcome>(
                catalog_error("bad_request", "exec input is not ready")
            );
            work->interest->cancelled.store(true);
            pump_controls(session);
            return;
        }
        work->consumed = consumed;
        try {
            if (bytes.size() > work->expected - work->received)
                throw std::runtime_error("exec input exceeds its declared length");
            work->received += bytes.size();
            if (!work->carry.empty()) {
                auto combined = std::move(work->carry);
                combined.append(bytes);
                bytes = std::move(combined);
                work->carry.clear();
            }
            std::size_t valid = 0U;
            while (valid < bytes.size()) {
                const auto lead = static_cast<unsigned char>(bytes[valid]);
                const auto width = utf8_text::sequence_length(lead);
                if (!width)
                    throw std::runtime_error("exec input is not valid UTF-8");
                for (std::size_t i = 1U; i < width && valid + i < bytes.size(); ++i)
                    if (!utf8_text::is_valid_sequence_byte(
                            lead,
                            i,
                            static_cast<unsigned char>(bytes[valid + i])
                        ))
                        throw std::runtime_error("exec input is not valid UTF-8");
                if (width > bytes.size() - valid)
                    break;
                valid += width;
            }
            work->carry.assign(bytes, valid, bytes.size() - valid);
            auto& chars = work->prepared->chars;
            chars.clear();
            chars.reserve(valid);
            for (std::size_t i = 0U; i < valid; ++i) {
                const char ch = bytes[i];
                if (ch == '\n') {
                    if (!work->last_was_cr)
                        chars.push_back('\r');
                    work->last_was_cr = false;
                } else {
                    chars.push_back(ch);
                    work->last_was_cr = ch == '\r';
                }
            }
            pump_controls(session);
        } catch (const std::exception& error) {
            work->failure =
                std::make_shared<ExecRpcOutcome>(catalog_error("bad_request", error.what()));
            work->interest->cancelled.store(true);
            pump_controls(session);
        }
    });
}
void ExecService::finish_input_async(const std::shared_ptr<ExecControlWork>& work) {
    session_loop_->post([this, work]() {
        const auto session = work->session.lock();
        if (!session) {
            if (work->phase == ExecControlWork::Phase::Finished)
                return;
            work->phase = ExecControlWork::Phase::Finished;
            auto done = std::move(work->done);
            work->ready = {};
            work->consumed = {};
            done(catalog_error("unknown_session", "Unknown daemon session"));
            return;
        }
        if (work->kind != ExecControlWork::Kind::Write) {
            if (work->phase == ExecControlWork::Phase::Finished)
                return;
            work->phase = ExecControlWork::Phase::Finished;
            auto result = request_availability(session->owner, work->lease);
            if (!result.has_error
                && (work->interest->cancelled.load() || platform::monotonic_ms() >= work->deadline))
                result = catalog_error("request_timeout", "exec input was cancelled or timed out");
            if (!result.has_error && work->kind == ExecControlWork::Kind::InterruptCandidate) {
                if (session->retirement)
                    result = catalog_error("unknown_session", "Unknown daemon session");
                else if (work->failure)
                    result = *work->failure;
                else if (work->received != work->expected)
                    result = catalog_error("bad_request", "exec input is truncated");
                else {
                    const auto input = lowercase_ascii(std::move(work->carry));
                    if (input == "\x03" || input == "^c" || input == "ctrl+c" || input == "ctrl-c")
                        interrupt_session(session);
                    else
                        result = catalog_error("stdin_closed", "stdin is closed");
                }
            }
            auto done = std::move(work->done);
            work->ready = {};
            done(result.has_error ? result : acknowledgement(session));
            return;
        }
        if (session->controls.empty() || session->controls.front() != work)
            return;
        work->input_finished = true;
        if (work->received != work->expected || !work->carry.empty()) {
            work->failure = std::make_shared<ExecRpcOutcome>(
                catalog_error("bad_request", "exec input is truncated or ends in incomplete UTF-8")
            );
            work->interest->cancelled.store(true);
        }
        pump_controls(session);
    });
}
void ExecService::finish_control(
    const std::shared_ptr<ExecSession>& session,
    const ExecRpcOutcome& result
) {
    if (session->controls.empty())
        return;
    const auto work = session->controls.front();
    session->controls.pop_front();
    work->phase = ExecControlWork::Phase::Finished;
    session_loop_->cancel_timer(work->timer);
    work->prepared->chars.clear();
    auto done = std::move(work->done);
    work->ready = {};
    work->consumed = {};
    done(result);
    pump_controls(session);
    update_output_interest(session);
    maybe_complete(session);
}
void ExecService::complete_input_chunk(const std::shared_ptr<ExecSession>& session) {
    const auto work = session->controls.front();
    work->prepared->chars.clear();
    work->offset = 0U;
    work->phase = ExecControlWork::Phase::Active;
    if (work->input_finished) {
        pump_controls(session);
        return;
    }
    auto consumed = std::move(work->consumed);
    work->consumed = ExecCallback();
    update_output_interest(session);
    if (consumed)
        consumed(acknowledgement(session));
    pump_controls(session);
}
void ExecService::pump_controls(const std::shared_ptr<ExecSession>& session) {
    if (session->controls.empty())
        return;
    const auto work = session->controls.front();
    const auto available = request_availability(session->owner, work->lease);
    const bool request_cancelled = work->interest->cancelled.load() || available.has_error;
    // Active means resize completed. Empty pending bytes then distinguish a
    // physically completed finite input from one still waiting to be written.
    const bool applied = work->phase == ExecControlWork::Phase::Active
                         && work->received == work->expected && work->carry.empty()
                         && work->prepared->chars.empty();
    const bool cancelled =
        request_cancelled || (!applied && (session->close || session->process_exit));
    if (work->phase == ExecControlWork::Phase::Running) {
        // A source exit cannot tell whether an in-flight native write completed.
        // Its physical result returns first, then completion reconciles this loop.
        if (request_cancelled && work->input_started.load() && !session->close)
            stop_session(session, false, remote_exec::wire::ExecCloseCause::Cancelled);
        return;
    }
    if (work->phase == ExecControlWork::Phase::WaitingPool && !cancelled)
        return;
    if (cancelled) {
        if (work->input_started.load() && !session->close)
            stop_session(session, false, remote_exec::wire::ExecCloseCause::Cancelled);
        // stop_session can reenter and finish this same control.
        if (session->controls.empty() || session->controls.front() != work)
            return;
        finish_control(
            session,
            work->failure ? *work->failure
            : available.has_error
                ? available
                : catalog_error("stdin_write_timeout", "stdin control was cancelled or timed out")
        );
        return;
    }
    try {
        auto& spec = *work->prepared;
        if (work->phase == ExecControlWork::Phase::Queued) {
            work->phase = ExecControlWork::Phase::Active;
            if (spec.pty_size.present)
                session->process->resize_pty(spec.pty_size.rows, spec.pty_size.cols);
            auto ready = std::move(work->ready);
            if (ready)
                ready(work);
        }
        if (spec.chars.empty()) {
            if (work->input_finished)
                finish_control(session, acknowledgement(session));
            else if (work->consumed)
                complete_input_chunk(session);
            return;
        }
#ifndef _WIN32
        for (unsigned batch = 0U; batch < 4U && work->offset < spec.chars.size(); ++batch) {
            work->input_started.store(true);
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
        complete_input_chunk(session);
#else
        work->phase = ExecControlWork::Phase::Running;
        const bool posted = pool_->post([this, session, work]() {
            ExecRpcOutcome result = request_availability(session->owner, work->lease);
            try {
                if (!result.has_error && work->interest->cancelled.load())
                    result = catalog_error("stdin_write_timeout", "stdin control was cancelled");
                if (!result.has_error) {
                    work->input_started.store(true);
                    session->process->write_stdin(work->prepared->chars);
                    result = acknowledgement(session);
                }
            } catch (...) {
                result = outcome_from_exception("exec/write", std::current_exception());
            }
            session_loop_->post([this, session, work, result]() {
                if (session->controls.empty() || session->controls.front() != work)
                    return;
                work->phase = ExecControlWork::Phase::Active;
                if (result.has_error) {
                    work->failure = std::make_shared<ExecRpcOutcome>(result);
                    work->interest->cancelled.store(true);
                }
                if (result.has_error || work->interest->cancelled.load())
                    pump_controls(session);
                else
                    complete_input_chunk(session);
            });
        });
        if (!posted) {
            work->phase = ExecControlWork::Phase::WaitingPool;
            pool_->when_available([this, session, work]() {
                session_loop_->post([this, session, work]() {
                    if (session->controls.empty() || session->controls.front() != work)
                        return;
                    work->phase = ExecControlWork::Phase::Active;
                    pump_controls(session);
                });
            });
        }
#endif
    } catch (...) {
        work->failure = std::make_shared<ExecRpcOutcome>(
            outcome_from_exception("exec/write", std::current_exception())
        );
        work->interest->cancelled.store(true);
        pump_controls(session);
    }
}
void ExecService::abandon_async(const std::string& id, const std::function<void()>& done) {
    session_loop_->post([this, id, done]() {
        const auto session = find_session(id);
        if (!session) {
            done();
            return;
        }
        if (!session->retirement)
            session->retirement = std::make_shared<ExecRetirementWork>();
        session->retirement->done.push_back([done](bool) { done(); });
        stop_session(session, true);
    });
}
void ExecService::interrupt_session(const std::shared_ptr<ExecSession>& session) {
    if (session->close || session->process_exit)
        return;
    const auto cause = remote_exec::wire::ExecCloseCause::Cancelled;
    if (!session->process->try_interrupt()) {
        stop_session(session, false, cause);
        return;
    }
    session->close = std::make_shared<ExecCloseRequest>();
    session->close->cause = cause;
    const std::weak_ptr<ExecSession> weak = session;
    session->close->interrupt_grace = session_loop_->add_timer(
        platform::monotonic_ms() + INTERRUPT_GRACE_MS,
        [this, weak, cause](EventLoop::TimerKey fired) {
            const auto held = weak.lock();
            if (held && held->close->interrupt_grace.consume(fired))
                stop_session(held, false, cause);
        }
    );
}
void ExecService::stop_session(
    const std::shared_ptr<ExecSession>& session,
    bool discard,
    remote_exec::wire::ExecCloseCause cause
) {
    if (session->output->terminal()) {
        if (discard && !session->retirement)
            session->retirement = std::make_shared<ExecRetirementWork>();
        if (session->retirement)
            retire_session(session->id);
        return;
    }
    {
        BasicLockGuard lock(session->handoff_mutex);
        if (session->creation)
            session->creation->cancelled.store(true);
    }
    if (!session->close) {
        session->close = std::make_shared<ExecCloseRequest>();
        session->close->cause = cause;
    }
    session->close->interrupt_grace.cancel();
    if (discard) {
        if (!session->retirement)
            session->retirement = std::make_shared<ExecRetirementWork>();
        session->retirement->policy = ExecRetirementWork::Policy::Abandon;
        abandon_output(session);
    }
    pump_controls(session);
    cleanup_process(session);
    maybe_complete(session);
}
void ExecService::abandon_output(const std::shared_ptr<ExecSession>& session) {
    detach_output(session);
    if (session->drain_timer) {
        session_loop_->cancel_timer(session->drain_timer);
    }
    session->output->mark_discard();
    if (session->reader)
        session->reader->stop();
    session->process->cancel_output();
}
void ExecService::cleanup_process(const std::shared_ptr<ExecSession>& session) {
    if (session->cleanup)
        return;
    const auto work = std::make_shared<ExecCleanupWork>();
    session->cleanup = work;
    work->worker = std::thread([this, session, work]() {
        try {
            session->process->terminate();
        } catch (const std::exception& error) {
            work->failure = error.what();
        }
        session_loop_->post([this, session, work]() {
            if (work->worker.joinable())
                work->worker.join();
            work->phase = ExecCleanupWork::Phase::Complete;
            if (!work->failure.empty()) {
                auto error = catalog_error("internal_error", work->failure).error;
                error.operation.has = true;
                error.operation.value = "exec_cleanup";
                session->capture_failure = std::make_shared<const remote_exec::wire::Error>(error);
            }
            drain_session(session);
            maybe_complete(session);
        });
    });
}
void ExecService::attach_output(const std::shared_ptr<ExecSession>& session) {
#ifndef _WIN32
    update_output_interest(session);
#else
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
                batch->failure = "failed to read exec output";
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
#endif
}
void ExecService::update_output_interest(const std::shared_ptr<ExecSession>& session) {
#ifdef _WIN32
    (void)session;
#else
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
#endif
}
void ExecService::capture_output(const std::shared_ptr<ExecSession>& session) {
    const auto batch = session->capture;
    if (!batch)
        return;
    const bool capture_enabled = !session->capture_failure;
    session->output->enqueue_io([this, session, batch, capture_enabled]() {
        bool ok = false;
        try {
            ok = !capture_enabled || batch->bytes.empty()
                 || session->output->append(std::move(batch->bytes));
        } catch (...) {
        }
        session_loop_->post([this, session, batch, ok]() {
            session->capture.reset();
            if (batch->eof) {
                session->output_finished = true;
                session->drain_timer.cancel();
            }
            if (batch->acceptance)
                batch->acceptance->accept();
            if (session->output->discarded()) {
                maybe_complete(session);
                return;
            }
            if (!ok || !batch->failure.empty()) {
                if (!session->capture_failure) {
                    auto error = catalog_error(
                                     "internal_error",
                                     batch->failure.empty() ? "failed to capture exec output"
                                                            : batch->failure
                    )
                                     .error;
                    error.operation.has = true;
                    error.operation.value = "exec_capture";
                    session->capture_failure =
                        std::make_shared<const remote_exec::wire::Error>(error);
                }
                stop_session(session, false);
            }
            update_output_interest(session);
            if (session->output_finish && !session->output_finished)
                drain_session(session);
            else
                maybe_complete(session);
        });
    });
    update_output_interest(session);
}
void ExecService::drain_session(const std::shared_ptr<ExecSession>& session) {
    if (session->output->discarded()) {
        // Output abandonment stops capture, but a later exit/cleanup event
        // must still advance the authoritative source retirement.
        maybe_complete(session);
        return;
    }
#ifndef _WIN32
    if (!session->output_finished && !session->capture) {
        const auto batch = std::make_shared<ExecCaptureBatch>();
        try {
            batch->bytes =
                session->process->read_output(false, &batch->eof, &session->decode_carry);
            batch->eof = batch->eof || bool(session->output_finish);
            if (batch->eof)
                batch->bytes += session->process->flush_carry(&session->decode_carry);
        } catch (...) {
            batch->failure = "failed to read exec output";
            batch->eof = true;
        }
        if (!batch->bytes.empty() || batch->eof) {
            session->capture = batch;
            capture_output(session);
        }
    }
    update_output_interest(session);
#endif
    maybe_complete(session);
}
void ExecService::start_exit_waiter(const std::shared_ptr<ExecSession>& session) {
    const std::weak_ptr<ExecSession> weak = session;
    const auto observed = [this, weak](const ProcessExitResult& result) {
        session_loop_->post([this, weak, result]() {
            if (const auto held = weak.lock())
                process_exited(held, result);
        });
    };
    if (session->process->observe_exit(observed))
        return;
    session->exit_waiter = std::thread([session, observed]() {
        ProcessExitResult result;
        try {
            session->process->wait_for_exit(&result.exit_code, &result.signal);
        } catch (const std::exception& error) {
            result.failure = error.what();
        }
        observed(result);
    });
}
void ExecService::process_exited(
    const std::shared_ptr<ExecSession>& session,
    const ProcessExitResult& result
) {
    if (session->process_exit)
        return;
    session->process_exit = std::make_shared<const ProcessExitResult>(result);
    if (session->close)
        session->close->interrupt_grace.cancel();
    if (!result.failure.empty()) {
        auto error = catalog_error("internal_error", result.failure).error;
        error.operation.has = true;
        error.operation.value = "exec_wait";
        session->capture_failure = std::make_shared<const remote_exec::wire::Error>(error);
        stop_session(session, false);
    }
    if (!session->output_finished && !session->output->discarded()) {
        session->drain_timer = session_loop_->add_timer(
            platform::monotonic_ms() + session->process->post_exit_drain_ms(),
            [this, session](EventLoop::TimerKey fired) {
                if (session->drain_timer.consume(fired))
                    finish_output(session);
            }
        );
    }
    pump_controls(session);
    drain_session(session);
}
void ExecService::finish_output(const std::shared_ptr<ExecSession>& session) {
    if (session->output_finish || session->output_finished || session->output->discarded())
        return;
    const auto work = std::make_shared<ExecCleanupWork>();
    session->output_finish = work;
#ifdef _WIN32
    // The backend's agent/control RPC can block. The existing reader continues
    // accepting its final output while this owned finish work runs.
    const auto reader = session->reader;
    work->worker = std::thread([this, session, work, reader]() {
        try {
            session->process->finish_output();
        } catch (const std::exception& error) {
            work->failure = error.what();
        }
        if (reader)
            reader->request_finish();
        session->process->cancel_output();
        session_loop_->post([this, session, work]() {
            if (work->worker.joinable())
                work->worker.join();
            work->phase = ExecCleanupWork::Phase::Complete;
            if (!work->failure.empty()) {
                auto error = catalog_error("internal_error", work->failure).error;
                error.operation.has = true;
                error.operation.value = "exec_capture";
                session->capture_failure = std::make_shared<const remote_exec::wire::Error>(error);
            }
            maybe_complete(session);
        });
    });
#else
    work->phase = ExecCleanupWork::Phase::Complete;
    // One final bounded read uses the same physical reader and accepted batch.
    detach_output(session);
    drain_session(session);
#endif
}
void ExecService::maybe_complete(const std::shared_ptr<ExecSession>& session) {
    if (session->retirement && session->retirement->policy == ExecRetirementWork::Policy::Abandon) {
        // Abandon relinquishes capture/replay rights. Its physical cleanup must
        // not require a successful terminal or EOF from an escaped pipe writer.
        if (session->process_exit && session->cleanup
            && session->cleanup->phase == ExecCleanupWork::Phase::Complete && !session->capture
            && !session->finalize && session->controls.empty() && !session->reader
            && (!session->output_finish
                || session->output_finish->phase == ExecCleanupWork::Phase::Complete))
            retire_session(session->id);
        return;
    }
    if (session->output->terminal()) {
        if (session->retirement)
            retire_session(session->id);
        return;
    }
    if (!session->process_exit || !session->output_finished || session->capture
        || !session->controls.empty())
        return;
    if (session->reader || session->finalize
        || (session->cleanup && session->cleanup->phase != ExecCleanupWork::Phase::Complete)
        || (session->output_finish
            && session->output_finish->phase != ExecCleanupWork::Phase::Complete))
        return;
    session->drain_timer.cancel();
    detach_output(session);
    session->process->close_io();
    const auto work = std::make_shared<ExecFinalizeWork>();
    session->finalize = work;
    work->terminal.final_offset = session->output->total_bytes();
    work->terminal.wall_time_ms = platform::monotonic_ms() - session->started_at_ms;
    if (session->capture_failure) {
        remote_exec::wire::CaptureFailure failure;
        failure.error = *session->capture_failure;
        failure.process_exit.has = session->process_exit->failure.empty();
        failure.process_exit.value =
            session->process_exit->signal
                ? remote_exec::wire::ProcessExit::signal(session->process_exit->signal)
                : remote_exec::wire::ProcessExit::code(session->process_exit->exit_code);
        work->terminal.outcome = remote_exec::wire::SourceOutcome::capture_failed(failure);
    } else
        work->terminal.outcome = remote_exec::wire::SourceOutcome::exited(
            session->process_exit->signal
                ? remote_exec::wire::ProcessExit::signal(session->process_exit->signal)
                : remote_exec::wire::ProcessExit::code(session->process_exit->exit_code)
        );
    session->output->enqueue_io([this, session, work]() {
        bool written = false;
        try {
            written = session->output->finish_capture();
        } catch (...) {
        }
        session_loop_->post([this, session, work, written]() {
            if (!written && !session->capture_failure) {
                remote_exec::wire::CaptureFailure failure;
                failure.error =
                    catalog_error("internal_error", "failed to finalize exec output").error;
                failure.error.operation.has = true;
                failure.error.operation.value = "exec_capture";
                failure.process_exit.has = session->process_exit->failure.empty();
                failure.process_exit.value =
                    session->process_exit->signal
                        ? remote_exec::wire::ProcessExit::signal(session->process_exit->signal)
                        : remote_exec::wire::ProcessExit::code(session->process_exit->exit_code);
                work->terminal.outcome = remote_exec::wire::SourceOutcome::capture_failed(failure);
            }
            session->finalize.reset();
            if (session->output->discarded()) {
                maybe_complete(session);
                return;
            }
            session->output->publish_terminal(work->terminal);
            session->capture_failure.reset();
            detach_output(session);
            maybe_complete(session);
        });
    });
}
void ExecService::join_exit_waiter(const std::shared_ptr<ExecSession>& session) {
    if (session->exit_waiter.joinable())
        session->exit_waiter.join();
#ifndef _WIN32
    else {
        // The shared reaper also owns delivery of the source notification.
        // Join that handoff before the service/loop can be destroyed.
        int code = 1, signal = 0;
        try {
            session->process->wait_for_exit(&code, &signal);
        } catch (const std::exception& error) {
            log_message(LOG_WARN, "exec_wait", error.what());
        }
    }
#endif
}
void ExecService::detach_output(const std::shared_ptr<ExecSession>& session) {
    if (session->output_registered) {
        session_loop_->remove(session->output_fd);
        session->output_registered = false;
    }
}
void ExecService::stop_async(
    const std::string& id,
    const ExecOwner& owner,
    remote_exec::wire::ExecCloseCause cause,
    const ExecCallback& done,
    const std::shared_ptr<MuxConnectionLease>& lease
) {
    session_loop_->post([this, id, owner, cause, done, lease]() {
        ExecRpcOutcome result;
        const auto session = authorized_session(id, owner, &result.error, lease);
        if (!session) {
            result.has_error = true;
            done(result);
            return;
        }
        stop_session(session, false, cause);
        done(ExecRpcOutcome());
    });
}
void ExecService::release_async(
    const std::string& id,
    const ExecOwner& owner,
    const remote_exec::wire::ExecReleaseMode& mode,
    const ExecCallback& done,
    const std::shared_ptr<MuxConnectionLease>& lease
) {
    session_loop_->post([this, id, owner, mode, done, lease]() {
        ExecRpcOutcome result;
        const auto session = authorized_session(id, owner, &result.error, lease);
        // This is the actual source registry, within this verified daemon instance.
        if (!session) {
            if (result.error.code == "unknown_session")
                done(ExecRpcOutcome());
            else {
                result.has_error = true;
                done(result);
            }
            return;
        }
        if (const auto final_offset = mode.as_committed()) {
            const auto terminal = session->output->terminal();
            if (!terminal || terminal->final_offset != *final_offset) {
                done(
                    catalog_error("bad_request", "release does not match committed source terminal")
                );
                return;
            }
        }
        if (!session->retirement)
            session->retirement = std::make_shared<ExecRetirementWork>();
        session->retirement->done.push_back([done](bool) { done(ExecRpcOutcome()); });
        if (const auto cause = mode.as_abandon())
            stop_session(session, true, *cause);
        else
            retire_session(id);
    });
}
void ExecService::retire_session(const std::string& id) {
    const auto session = find_session(id);
    if (!session || !session->retirement
        || (session->retirement->policy == ExecRetirementWork::Policy::Committed
            && !session->output->terminal())
        || session->retirement->phase != ExecRetirementWork::Phase::Waiting)
        return;
    session->retirement->phase = ExecRetirementWork::Phase::Deleting;
    detach_output(session);
    if (session->drain_timer)
        session_loop_->cancel_timer(session->drain_timer);
    session->output->mark_discard();
    join_exit_waiter(session);
    if (session->reader) {
        session->reader->stop();
        if (session->reader->worker.joinable())
            session->reader->worker.join();
    }
    finish_retirement(session);
}
void ExecService::finish_retirement(const std::shared_ptr<ExecSession>& session) {
    const auto work = session->retirement;
    work->phase = ExecRetirementWork::Phase::Deleting;
    session->output->enqueue_io([this, session, work]() {
        bool removed = false;
        try {
            removed = session->output->discard_files();
        } catch (...) {
        }
        session_loop_->post([this, session, work, removed]() {
            if (!removed) {
                work->phase = ExecRetirementWork::Phase::Retry;
                work->retry = session_loop_->add_timer(
                    platform::monotonic_ms() + work->retry_delay_ms,
                    [this, session, work](EventLoop::TimerKey fired) {
                        if (work->retry.consume(fired))
                            finish_retirement(session);
                    }
                );
                work->retry_delay_ms =
                    std::min(work->retry_delay_ms * 2UL, RETIREMENT_MAX_RETRY_MS);
                return;
            }
            {
                BasicLockGuard lock(mutex_);
                sessions_.erase(session->id);
            }
            const auto callbacks = work->done;
            work->done.clear();
            for (const auto& done : callbacks)
                done(true);
            admit_starts();
            check_owner_evictions();
        });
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
            stop_session(session, true, remote_exec::wire::ExecCloseCause::OwnerExpired);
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
        session->drain_timer.cancel();
        if (session->close)
            session->close->interrupt_grace.cancel();
        for (const auto& control : session->controls)
            control->timer.cancel();
        if (session->retirement && session->retirement->retry)
            session_loop_->cancel_timer(session->retirement->retry);
        if (session->reader)
            session->reader->stop();
        session->process->cancel_output();
        session->output->stop_io();
        if (!session->output->terminal()) {
            try {
                session->process->terminate();
            } catch (const std::exception& error) {
                log_message(LOG_WARN, "exec_cleanup", error.what());
            }
        }
        join_exit_waiter(session);
        if (session->reader && session->reader->worker.joinable())
            session->reader->worker.join();
        if (session->cleanup && session->cleanup->worker.joinable())
            session->cleanup->worker.join();
        if (session->output_finish && session->output_finish->worker.joinable())
            session->output_finish->worker.join();
        session->process->close_io();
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
